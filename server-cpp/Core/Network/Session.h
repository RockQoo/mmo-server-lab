#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "Messaging/Lane.h"
#include "Network/IoEngine.h"
#include "Network/PacketFramer.h"
#include "Network/PacketHeader.h"
#include "Network/RecvBuffer.h"
#include "Network/Socket.h"

// 연결 하나. 받은 바이트를 패킷으로 잘라 SessionEvents::OnPacket 을 부르고, Send 로 패킷을 보내고, 끊기면
// OnDisconnected 를 한 번 부른다.
//
// 수명(세션 수명 R&D A안, performance.html 계획 I): std::shared_ptr. 걸어 둔 수신(WSARecv)과 송신(WSASend)이 각각
// 세션의 shared_ptr 을 하나 쥔다. 그래서 아무도 세션을 들고 있지 않아도 I/O 가 걸려 있는 동안은 살아 있고, 끊겨서
// 마지막 완료를 처리하면 사라진다. 완료 통지가 지워진 세션을 가리키는 일이 없다. 게임 코드는 shared_ptr 이나 weak_ptr
// 로 들고 있는다.
//
//     auto& lane = groups.Get(LaneGroupKind::Network).LaneFor(key);  // 세션의 Network Lane(키 = 세션)
//     auto session = Network::Session::Start(engine, std::move(socket), events, lane);
//     session->Send(packet);   // 머리까지 쓴 완성 패킷. 어느 스레드에서든
//     session->Disconnect();   // 어느 스레드에서든. 끊김은 OnDisconnected 로 알린다
//
// 스레드(Network 그룹, docs/journal/network-group.html): IOCP 스레드는 완료를 꺼내 세션의 Network Lane 에 넘기기만
// 한다. 받은 바이트 자르기, OnPacket, 보내기 버퍼, WSASend 는 모두 그 Lane 에서 돈다. 그래서 보내기 버퍼에 락이 없다.
//
// 송신(묶음 끝 보내기): Lane 안에서 부른 Send 는 보내기 버퍼에 쌓기만 하고, 처음 한 번만 Flush 일을 Lane 에 하나 더
// 넣는다. Flush 는 지금 묶음의 다른 일(다른 수신 완료의 OnPacket 들) 뒤에 돌아 쌓인 것을 WSASend 한 번에 보낸다.
// WSASend 는 한 번에 하나만 걸고, 그것이 끝나면 그사이 쌓인 것을 한 번에 보낸다(보낸 순서 = 도착 순서).
// Lane 밖에서 부른 Send 는 패킷을 복사해 Lane 에 넘긴다. 그것이 아직 Lane 에서 처리되지 않았으면 Lane 안의 Send 도
// 그 뒤에 줄을 선다(먼저 돌아온 Send 가 먼저 나간다). 상대가 받지 않아 쌓인 양이 상한을 넘으면 SendOverflow 로 끊는다.
//
// 규칙
//   - OnPacket·OnDisconnected 는 세션의 Network Lane 에서 돈다. 한 세션의 이벤트는 한 번에 하나씩, 받은 순서대로다.
//   - Network Lane 은 전달만 한다(담당 부서). OnPacket 은 PacketDispatcher 로 넘기고, OnDisconnected 도 정리를 여기서
//     하지 않고 처리 함수와 같은 그룹 Lane(LaneFor(Id()))에 넘긴다. 그래야 앞서 넘긴 패킷 처리 뒤에 정리가 돈다
//     (끊김 정리가 로그인 처리보다 먼저 돌면 방금 만든 플레이어가 남는다). 게임 상태는 그 그룹 Lane 만 만진다.
//   - Lane 은 세션보다 오래 살아야 한다. 멈추는 순서: IoEngine → Lane(흐름 순서). 이 순서만으로 세션이 정리되지는
//     않는다: 엔진이 멈출 때 걸려 있던 I/O(또는 그 뒤 Lane 이 다시 건 I/O)는 완료되지 않아 세션이 남는다(바꾸기 전에도
//     같았다). 모든 세션을 끊고 걸린 I/O 가 0 이 될 때까지 기다리는 서버 종료 절차는 정상 종료(graceful close)와 함께
//     만든다(Codex 리뷰 R1, 나중).
//   - body 는 OnPacket 안에서만 유효하다(수신 버퍼를 가리킨다). 남기려면 복사하거나 역직렬화한다.
//   - SessionEvents 는 모든 세션보다 오래 살아야 한다.
//   - Disconnect 는 바로 끊는다: 보낼 줄에 남은 것과 보내는 중인 것은 버린다(다 보내고 끊기는 나중에 추가).
namespace Network
{
    class Session;

    enum class DisconnectReason : uint8_t
    {
        None,         // 아직 끊기지 않았다(기본값)
        Closed,       // 상대가 연결을 닫았다
        Requested,    // 이쪽에서 Disconnect() 를 불렀다
        BadPacket,    // 패킷 크기가 이상하다(너무 작거나 상한보다 큼)
        Error,        // 소켓 오류(osError 에 OS 오류 번호)
        SendOverflow, // 보낼 줄이 상한을 넘었다(상대가 받지 않는다)
        RecvOverflow, // 넘겼지만 처리되지 않은 받은 패킷이 상한을 넘었다(처리보다 빨리 보낸다)
    };

    // 보낼 줄 상한 기본값. 패킷 최대(64KB)의 4배.
    inline constexpr std::size_t DefaultMaxSendQueueBytes{std::size_t{256} * 1024};

    // 넘겼지만 처리되지 않은 받은 패킷 상한 기본값(PacketDispatcher 가 센다). 보낼 줄과 같다.
    inline constexpr std::size_t DefaultMaxPendingRecvBytes{std::size_t{256} * 1024};

    class PacketDispatcher;

    // 서버가 구현한다. 모든 세션이 같은 객체를 쓴다(세션마다 함수 객체를 할당하지 않는다).
    class SessionEvents
    {
    public:
        virtual void OnPacket(Session& session, PacketHeader header, std::span<const std::byte> body) = 0;
        virtual void OnDisconnected(Session& session, DisconnectReason reason, uint32_t osError) = 0;

    protected:
        SessionEvents() = default;
        ~SessionEvents() = default;
        SessionEvents(const SessionEvents&) = default;
        SessionEvents& operator=(const SessionEvents&) = default;
        SessionEvents(SessionEvents&&) = default;
        SessionEvents& operator=(SessionEvents&&) = default;
    };

    class Session : public std::enable_shared_from_this<Session>
    {
        struct PrivateTag
        {
            explicit PrivateTag() = default;
        };

    public:
        // socket 을 엔진에 붙이고 첫 수신을 건다. 실패하면 오류 글(이벤트는 불리지 않는다).
        // maxPacketSize: 이 연결의 최대 패킷(머리 포함). 수신 버퍼도 이 크기다(클라이언트 연결은 작게 둘 수 있다).
        // maxSendQueueBytes: 보내지 못하고 쌓인 바이트 상한. 넘으면 SendOverflow 로 끊는다.
        // lane: 이 세션의 Network Lane. 세션보다 오래 살아야 한다.
        // maxPendingRecvBytes: PacketDispatcher 가 그룹에 넘겼지만 아직 처리되지 않은 받은 패킷의 바이트 상한. 넘으면
        // RecvOverflow 로 끊는다.
        static std::expected<std::shared_ptr<Session>, std::string> Start(
            IoEngine& engine, Socket socket, SessionEvents& events, Messaging::Lane& lane,
            std::size_t maxPacketSize = MaxPacketSize, std::size_t maxSendQueueBytes = DefaultMaxSendQueueBytes,
            std::size_t maxPendingRecvBytes = DefaultMaxPendingRecvBytes);

        // make_shared 를 쓰려고 public 이지만 PrivateTag 때문에 밖에서는 만들 수 없다(Start 를 쓴다).
        Session(PrivateTag, Socket socket, SessionEvents& events, Messaging::Lane& lane, std::size_t maxPacketSize,
                std::size_t maxSendQueueBytes, std::size_t maxPendingRecvBytes);
        ~Session();

        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;
        Session(Session&&) = delete;
        Session& operator=(Session&&) = delete;

        // 연결을 끊는다. 걸어 둔 수신을 취소하고, 그 완료에서 OnDisconnected(Requested) 를 부른다.
        // 어느 스레드에서든(OnPacket 안에서도) 불러도 되고 두 번 불러도 된다.
        void Disconnect() noexcept;

        // 완성 패킷(머리 포함, 머리의 크기 = packet.size())을 보내기 버퍼에 복사한다. 어느 스레드에서든(OnPacket
        // 안에서도) 불러도 된다. 끊겼거나 끊기는 중이면 false(보내지 않는다). 쌓인 양(Lane 으로 가는 중인 복사본 +
        // 보내기 버퍼)이 상한을 넘으면 SendOverflow 로 끊고 false. 어느 스레드에서 불러도 복사하기 전에 검사한다.
        bool Send(std::span<const std::byte> packet);

        // 위와 같되 만든 패킷을 넘겨받는다. Lane 밖(Basic 등)에서 부르면 복사 없이 그대로 Lane 에 옮긴다(만든 쪽은 더
        // 쓰지 않으므로). Lane 안이면 위 Send 와 같다.
        bool Send(std::vector<std::byte>&& packet);

        // 세션 번호. 프로세스 안에서 1 부터 차례로 매기고 다시 쓰지 않는다. 같은 세션의 일을 같은 Lane 으로 보내는 키,
        // 로그에 쓴다. 0 은 쓰지 않는다(없음).
        [[nodiscard]] uint64_t Id() const noexcept
        {
            return _id;
        }

        [[nodiscard]] bool IsConnected() const noexcept
        {
            return !_disconnecting.load(std::memory_order_acquire);
        }

    private:
        friend class PacketDispatcher; // 아래 받은 패킷 상한 두 함수만 쓴다

        // 넘기기 전에 bytes 를 더한다. 상한을 넘으면 RecvOverflow 로 끊고 false. 처리가 끝나면(또는 넘기지 못하면)
        // ReleaseRecv. 어느 스레드에서든.
        bool ReserveRecv(std::size_t bytes) noexcept;
        void ReleaseRecv(std::size_t bytes) noexcept;

        // 끊긴 이유를 처음 한 번만 적고(먼저 끊은 쪽이 이긴다) 걸린 I/O 를 모두 취소한다.
        void Close(DisconnectReason reason, uint32_t osError) noexcept;
        void CancelAll() noexcept;

        bool PostRecv();
        static void OnRecv(IoOperation& operation, uint32_t bytes, uint32_t error); // IOCP 스레드: Lane 에 넘김
        void HandleRecv(uint32_t bytes, uint32_t error);                            // Lane
        void Finish(DisconnectReason reason, uint32_t osError);

        bool Reserve(std::size_t bytes);                 // 쌓인 양에 bytes 를 더한다. 상한을 넘으면 끊고 false
        void Enqueue(std::span<const std::byte> packet); // Lane: 자리를 잡아 둔 패킷을 쌓고 Flush 를 한 번 넣는다
        bool PostEnqueue(std::vector<std::byte> packet); // Lane 에 넘긴다(Lane 밖, 또는 앞선 것이 있을 때)
        bool CanEnqueueHere() const noexcept;            // 지금 이 스레드에서 바로 쌓아도 되나
        void Flush();                                    // Lane: 걸린 송신이 없으면 쌓인 것을 보낸다
        void PostSend();                                 // Lane: _sending[_sendOffset..] 을 보낸다
        static void OnSend(IoOperation& operation, uint32_t bytes, uint32_t error); // IOCP 스레드: Lane 에 넘김
        void HandleSend(uint32_t bytes, uint32_t error);                            // Lane

        uint64_t _id;
        Socket _socket; // 세션이 사라질 때 닫는다(그 전에는 다른 스레드가 쓰는 중일 수 있다)
        SessionEvents& _events;
        Messaging::Lane& _lane;
        PacketFramer _framer;
        RecvBuffer _recv;
        IoOperation _recvOperation;
        std::shared_ptr<Session> _recvSelf; // 걸어 둔 수신이 쥐는 참조(A안의 핵심). 수신 완료에서 놓는다
        std::atomic<bool> _disconnecting{false};
        // 처음 끊은 쪽의 이유(None = 아직 없음)와 OS 오류를 한 값에 담는다(둘을 따로 쓰면 그 사이에 읽힐 수 있다)
        std::atomic<uint64_t> _closeCause{0};

        // 송신. 아래는 모두 Lane 만 만진다(락 없음).
        std::vector<std::byte> _sendQueue; // Send 가 쌓는 곳
        std::vector<std::byte> _sending;   // 보내는 중인 것(완료되면 _sendQueue 와 바꾼다. 용량은 남아 재할당 없음)
        std::size_t _sendOffset{};         // _sending 에서 이미 보낸 바이트(일부만 보내고 완료된 경우)
        bool _sendPosted{};                // WSASend 가 걸려 있다(완료를 Lane 에서 처리할 때까지)
        bool _flushPosted{};               // Flush 일을 Lane 에 넣었고 아직 돌지 않았다
        // Lane 으로 가는 중인 복사본 + _sendQueue 의 바이트(Codex 리뷰 R1). Send 가 복사 전에 더하고, _sendQueue 를
        // _sending 으로 넘길 때 뺀다. 어느 스레드의 Send 든 같은 상한을 본다.
        std::atomic<std::size_t> _queuedBytes{};
        // Lane 에 넘겼지만 아직 쌓지 않은 Send 수(Codex 리뷰 R2). 0 이 아니면 Lane 안의 Send 도 Lane 에 넘겨 순서를
        // 지킨다.
        std::atomic<uint32_t> _sendsInFlight{};
        std::size_t _maxPendingRecvBytes;
        std::atomic<std::size_t>
            _pendingRecvBytes{}; // PacketDispatcher 가 넘겼지만 아직 처리되지 않은 바이트(Codex 리뷰)
        std::size_t _maxSendQueueBytes;
        IoOperation _sendOperation;
        std::shared_ptr<Session> _sendSelf; // 걸어 둔 송신이 쥐는 참조. 송신 완료에서 놓는다
    };
} // namespace Network
