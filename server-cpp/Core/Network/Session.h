#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>

#include "Network/IoEngine.h"
#include "Network/PacketFramer.h"
#include "Network/PacketHeader.h"
#include "Network/RecvBuffer.h"
#include "Network/Socket.h"

// 연결 하나. 받은 바이트를 패킷으로 잘라 SessionEvents::OnPacket 을 부르고, 끊기면 OnDisconnected 를 한 번 부른다.
// (지금은 수신만. 송신은 다음 조각)
//
// 수명(세션 수명 R&D A안, performance.html 계획 I): std::shared_ptr. 걸어 둔 수신(WSARecv)이 세션의 shared_ptr 을 하나
// 쥔다. 그래서 아무도 세션을 들고 있지 않아도 수신이 걸려 있는 동안은 살아 있고, 끊겨서 마지막 완료를 처리하면
// 사라진다. 완료 통지가 지워진 세션을 가리키는 일이 없다. 게임 코드는 shared_ptr 이나 weak_ptr 로 들고 있는다.
//
//     auto session = Network::Session::Start(engine, std::move(socket), events);
//     session->Disconnect();   // 어느 스레드에서든. 끊김은 OnDisconnected 로 알린다
//
// 규칙
//   - OnPacket·OnDisconnected 는 IOCP 스레드에서 돈다. 한 세션의 이벤트는 한 번에 하나씩, 받은 순서대로다.
//   - body 는 OnPacket 안에서만 유효하다(수신 버퍼를 가리킨다). 남기려면 복사하거나 역직렬화한다.
//   - SessionEvents 는 모든 세션보다 오래 살아야 한다.
namespace Network
{
    class Session;

    enum class DisconnectReason : uint8_t
    {
        Closed,    // 상대가 연결을 닫았다
        Requested, // 이쪽에서 Disconnect() 를 불렀다
        BadPacket, // 패킷 크기가 이상하다(너무 작거나 상한보다 큼)
        Error,     // 소켓 오류(osError 에 OS 오류 번호)
    };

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
        static std::expected<std::shared_ptr<Session>, std::string> Start(IoEngine& engine, Socket socket,
                                                                          SessionEvents& events,
                                                                          std::size_t maxPacketSize = MaxPacketSize);

        // make_shared 를 쓰려고 public 이지만 PrivateTag 때문에 밖에서는 만들 수 없다(Start 를 쓴다).
        Session(PrivateTag, Socket socket, SessionEvents& events, std::size_t maxPacketSize);
        ~Session();

        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;
        Session(Session&&) = delete;
        Session& operator=(Session&&) = delete;

        // 연결을 끊는다. 걸어 둔 수신을 취소하고, 그 완료에서 OnDisconnected(Requested) 를 부른다.
        // 어느 스레드에서든(OnPacket 안에서도) 불러도 되고 두 번 불러도 된다.
        void Disconnect() noexcept;

        [[nodiscard]] bool IsConnected() const noexcept
        {
            return !_disconnecting.load(std::memory_order_acquire);
        }

    private:
        bool PostRecv();
        static void OnRecv(IoOperation& operation, uint32_t bytes, uint32_t error);
        void Finish(DisconnectReason reason, uint32_t osError);

        Socket _socket; // 세션이 사라질 때 닫는다(그 전에는 다른 스레드가 쓰는 중일 수 있다)
        SessionEvents& _events;
        PacketFramer _framer;
        RecvBuffer _recv;
        IoOperation _recvOperation;
        std::shared_ptr<Session> _recvSelf; // 걸어 둔 수신이 쥐는 참조(A안의 핵심). 수신 완료에서 놓는다
        std::atomic<bool> _disconnecting{false};
        std::atomic<bool> _requested{false}; // Disconnect() 로 끊었나(끊긴 이유)
    };
} // namespace Network
