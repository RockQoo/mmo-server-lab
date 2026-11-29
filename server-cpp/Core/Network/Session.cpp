#include "Network/Session.h"

#include <format>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <WinSock2.h> // Windows.h 보다 먼저

#include <Windows.h>

namespace Network
{
    namespace
    {
        OVERLAPPED* ToOverlapped(IoOperation& operation)
        {
            return reinterpret_cast<OVERLAPPED*>(operation.overlapped.data());
        }

        std::atomic<uint64_t> g_nextSessionId{1}; // Session::Id. 64비트라 다 쓸 일이 없다

        // _closeCause: 아래 8비트 = 이유(None = 아직 없음), 위 32비트 = OS 오류
        constexpr uint64_t EncodeCause(const DisconnectReason reason, const uint32_t osError) noexcept
        {
            return uint64_t{static_cast<uint8_t>(reason)} | (uint64_t{osError} << 32);
        }
    } // namespace

    Session::Session(PrivateTag, Socket socket, SessionEvents& events, Messaging::Lane& lane,
                     const std::size_t maxPacketSize, const std::size_t maxSendQueueBytes,
                     const std::size_t maxPendingRecvBytes)
        : _id{g_nextSessionId.fetch_add(1, std::memory_order_relaxed)}, _socket{std::move(socket)}, _events{events},
          _lane{lane}, _framer{maxPacketSize}, _recv{maxPacketSize}, _maxPendingRecvBytes{maxPendingRecvBytes},
          _maxSendQueueBytes{maxSendQueueBytes}
    {
        // 초기화 목록에서 this 를 넘기면 C4355
        _recvOperation = IoOperation(&OnRecv, this);
        _sendOperation = IoOperation(&OnSend, this);
    }

    Session::~Session() = default; // _socket 이 닫힌다

    std::expected<std::shared_ptr<Session>, std::string> Session::Start(IoEngine& engine, Socket socket,
                                                                        SessionEvents& events, Messaging::Lane& lane,
                                                                        const std::size_t maxPacketSize,
                                                                        const std::size_t maxSendQueueBytes,
                                                                        const std::size_t maxPendingRecvBytes)
    {
        if (!socket.IsValid())
        {
            return std::unexpected(std::string{"invalid socket"});
        }
        const auto native = reinterpret_cast<HANDLE>(socket.Native()); // NOLINT(performance-no-int-to-ptr)
        if (CreateIoCompletionPort(native, reinterpret_cast<HANDLE>(engine.NativeHandle()), 0, 0) == nullptr)
        {
            return std::unexpected(std::format("CreateIoCompletionPort(session) failed ({})", GetLastError()));
        }
        auto session = std::make_shared<Session>(PrivateTag{}, std::move(socket), events, lane, maxPacketSize,
                                                 maxSendQueueBytes, maxPendingRecvBytes);
        // 첫 수신은 부른 스레드에서 건다. 그 완료부터는 Lane 에서 처리하므로 수신 버퍼를 두 스레드가 동시에 만지지
        // 않는다.
        if (!session->PostRecv())
        {
            return std::unexpected(std::format("first WSARecv failed (WSA {})", WSAGetLastError()));
        }
        return session;
    }

    bool Session::ReserveRecv(const std::size_t bytes) noexcept
    {
        if (_pendingRecvBytes.fetch_add(bytes, std::memory_order_relaxed) + bytes > _maxPendingRecvBytes)
        {
            _pendingRecvBytes.fetch_sub(bytes, std::memory_order_relaxed);
            Close(DisconnectReason::RecvOverflow, 0);
            return false;
        }
        return true;
    }

    void Session::ReleaseRecv(const std::size_t bytes) noexcept
    {
        _pendingRecvBytes.fetch_sub(bytes, std::memory_order_relaxed);
    }

    void Session::Disconnect() noexcept
    {
        Close(DisconnectReason::Requested, 0);
    }

    void Session::Close(const DisconnectReason reason, const uint32_t osError) noexcept
    {
        DEBUG_ASSERT(reason != DisconnectReason::None, "끊긴 이유가 없다");
        auto none = uint64_t{0};
        _closeCause.compare_exchange_strong(none, EncodeCause(reason, osError), std::memory_order_acq_rel);
        if (!_disconnecting.exchange(true, std::memory_order_acq_rel))
        {
            CancelAll();
        }
    }

    // 걸어 둔 수신·송신을 취소한다 → 오류로 완료 → HandleRecv 가 Finish. 소켓은 닫지 않는다(완료가 아직 쓰는 중일 수
    // 있다). 닫는 것은 세션이 사라질 때다. 부르는 쪽은 세션 참조를 쥐고 있으므로 이 사이 소켓은 살아 있다.
    void Session::CancelAll() noexcept
    {
        CancelIoEx(reinterpret_cast<HANDLE>(_socket.Native()), nullptr); // NOLINT(performance-no-int-to-ptr)
    }

    bool Session::Send(const std::span<const std::byte> packet)
    {
        ASSERT(packet.size() >= PacketHeaderSize &&
                   ReadPacketHeader(packet.first<PacketHeaderSize>()).size == packet.size(),
               "Send 는 머리까지 쓴 완성 패킷을 받는다(머리의 크기 = packet.size())");
        if (!IsConnected() || !Reserve(packet.size()))
        {
            return false;
        }
        if (CanEnqueueHere())
        {
            Enqueue(packet);
            return true;
        }
        return PostEnqueue(
            std::vector<std::byte>(packet.begin(), packet.end())); // 버퍼는 Lane 만 만진다: 복사해 넘긴다
    }

    bool Session::Send(std::vector<std::byte>&& packet)
    {
        ASSERT(packet.size() >= PacketHeaderSize &&
                   ReadPacketHeader(std::span{packet}.first<PacketHeaderSize>()).size == packet.size(),
               "Send 는 머리까지 쓴 완성 패킷을 받는다(머리의 크기 = packet.size())");
        if (!IsConnected() || !Reserve(packet.size()))
        {
            return false;
        }
        if (CanEnqueueHere())
        {
            Enqueue(packet);
            return true;
        }
        return PostEnqueue(std::move(packet)); // 만든 쪽이 더 쓰지 않으므로 복사 없이 옮긴다
    }

    // 보통 길: OnPacket 안(같은 Lane)에서 답을 보내고, 앞서 Lane 에 넘긴 Send 가 없다 → 바로 쌓는다.
    // 앞선 것이 있으면 바로 쌓으면 그것을 앞지른다. 그때는 같이 Lane 에 넘겨 뒤에 줄을 세운다.
    bool Session::CanEnqueueHere() const noexcept
    {
        return _lane.IsInLane() && _sendsInFlight.load(std::memory_order_acquire) == 0;
    }

    // 보내기 버퍼는 Lane 만 만진다. 패킷을 Lane 에 넘긴다. 세는 것은 넘기기 전에 해야, 이 Send 가 돌아온 뒤 부른
    // Lane 안의 Send 가 반드시 0 이 아닌 값을 본다.
    bool Session::PostEnqueue(std::vector<std::byte> packet)
    {
        const auto bytes = packet.size();
        _sendsInFlight.fetch_add(1, std::memory_order_acq_rel);
        if (!_lane.Post(
                [self = shared_from_this(), owned = std::move(packet)]
                {
                    self->Enqueue(owned);
                    self->_sendsInFlight.fetch_sub(1, std::memory_order_acq_rel);
                }))
        {
            _sendsInFlight.fetch_sub(1, std::memory_order_acq_rel);
            _queuedBytes.fetch_sub(bytes, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    bool Session::Reserve(const std::size_t bytes)
    {
        if (_queuedBytes.fetch_add(bytes, std::memory_order_relaxed) + bytes > _maxSendQueueBytes)
        {
            _queuedBytes.fetch_sub(bytes, std::memory_order_relaxed);
            Close(DisconnectReason::SendOverflow, 0);
            return false;
        }
        return true;
    }

    void Session::Enqueue(const std::span<const std::byte> packet)
    {
        DEBUG_ASSERT(_lane.IsInLane(), "보내기 버퍼는 세션의 Lane 에서만 만진다");
        if (!IsConnected())
        {
            _queuedBytes.fetch_sub(packet.size(), std::memory_order_relaxed); // 끊는 중: 버린다
            return;
        }
        _sendQueue.insert(_sendQueue.end(), packet.begin(), packet.end());
        // 걸린 송신이 있으면 그 완료가 보낸다. 없으면 Flush 를 한 번만 넣는다: 지금 묶음의 다른 일 뒤에 돌아 그사이
        // 쌓인 것을 같이 보낸다(묶음 끝 보내기).
        if (!_sendPosted && !_flushPosted)
        {
            _flushPosted = _lane.Post([self = shared_from_this()] { self->Flush(); });
        }
    }

    void Session::Flush()
    {
        _flushPosted = false;
        if (_sendPosted || _sendQueue.empty() || !IsConnected())
        {
            return;
        }
        _sendPosted = true;
        std::swap(_sendQueue, _sending); // _sending 은 비어 있었다(걸린 송신이 없으므로)
        _queuedBytes.fetch_sub(_sending.size(), std::memory_order_relaxed);
        PostSend();
    }

    bool Session::PostRecv()
    {
        const auto writable = _recv.Writable();
        DEBUG_ASSERT(!writable.empty(), "수신 버퍼가 가득 찼다(버퍼 크기 >= 최대 패킷이면 생기지 않는다)");
        _recvSelf = shared_from_this(); // 완료가 올 때까지 세션을 살려 둔다(A안)
        _recvOperation.ResetOverlapped();
        WSABUF buffer{.len = static_cast<ULONG>(writable.size()), .buf = reinterpret_cast<char*>(writable.data())};
        DWORD flags{};
        if (WSARecv(static_cast<SOCKET>(_socket.Native()), &buffer, 1, nullptr, &flags, ToOverlapped(_recvOperation),
                    nullptr) == SOCKET_ERROR &&
            WSAGetLastError() != WSA_IO_PENDING)
        {
            _recvSelf.reset();
            return false;
        }
        // 확인한 뒤 걸기 전에 Close 가 끼어들었으면 그 CancelIoEx 는 취소할 것이 없었다. 다시 취소한다.
        if (_disconnecting.load(std::memory_order_acquire))
        {
            CancelAll();
        }
        return true;
    }

    // IOCP 스레드. 완료가 쥐고 있던 참조를 일에 옮겨 Lane 에 넘긴다. Lane 이 이미 멈췄으면 일이 버려지며 참조도 놓인다
    // (멈추는 순서를 어긴 경우. Session.h 규칙).
    void Session::OnRecv(IoOperation& operation, const uint32_t bytes, const uint32_t error)
    {
        auto& session = *static_cast<Session*>(operation.owner);
        static_cast<void>(session._lane.Post([self = std::move(session._recvSelf), bytes, error]
                                             { self->HandleRecv(bytes, error); }));
    }

    void Session::HandleRecv(const uint32_t bytes, const uint32_t error)
    {
        // 부른 일이 이 세션의 참조를 쥐고 있다. 다시 걸지 않으면 일이 끝날 때 놓이고, 마지막 참조였으면 세션이
        // 사라진다.
        if (_disconnecting.load(std::memory_order_acquire))
        {
            Finish(DisconnectReason::Requested, 0); // 실제 이유는 Close 가 적어 두었다
            return;
        }
        if (error != 0)
        {
            Finish(DisconnectReason::Error, error);
            return;
        }
        if (bytes == 0)
        {
            Finish(DisconnectReason::Closed, 0); // 상대가 정상적으로 닫았다
            return;
        }

        _recv.Commit(bytes);
        for (;;)
        {
            const auto frame = _framer.Next(_recv.Readable());
            if (frame.status == FrameStatus::NeedMore)
            {
                break;
            }
            if (frame.status != FrameStatus::Packet)
            {
                Finish(DisconnectReason::BadPacket, 0);
                return;
            }
            _events.OnPacket(*this, frame.header, frame.body);
            _recv.Consume(frame.header.size);
            if (_disconnecting.load(std::memory_order_acquire))
            {
                Finish(DisconnectReason::Requested, 0); // OnPacket 안에서 끊김: 남은 패킷은 버린다
                return;
            }
        }
        _recv.Compact();
        if (!PostRecv())
        {
            Finish(DisconnectReason::Error, static_cast<uint32_t>(WSAGetLastError()));
        }
    }

    // 수신 완료에서만 부른다(수신은 한 번에 하나만 걸려 있으므로 한 번만 불린다). Close 가 먼저 이유를 적었으면 그
    // 이유를 알린다. 걸린 송신이 남아 있으면 취소한다(상대가 받지 않으면 송신이 세션을 계속 붙잡는다).
    void Session::Finish(const DisconnectReason reason, const uint32_t osError)
    {
        if (!_disconnecting.exchange(true, std::memory_order_acq_rel))
        {
            CancelAll();
        }
        // 연결을 끝낸다(상대가 FIN 을 본다). 세션 참조를 누가 쥐고 있어도 끊김이 전해진다. 핸들은 닫지 않는다: 다른
        // 스레드의 Disconnect 가 같은 값으로 CancelIoEx 를 부를 수 있고, 닫으면 그 값이 다른 소켓에 다시 쓰일 수 있다.
        // 핸들은 세션이 사라질 때 닫는다. 정상 종료(보낼 것 다 보내고 닫기, graceful close)는 나중 일이다.
        shutdown(static_cast<SOCKET>(_socket.Native()), SD_BOTH);
        auto actual = reason;
        auto actualError = osError;
        if (const auto cause = _closeCause.load(std::memory_order_acquire); cause != 0)
        {
            actual = static_cast<DisconnectReason>(static_cast<uint8_t>(cause & 0xFF));
            actualError = static_cast<uint32_t>(cause >> 32);
        }
        _events.OnDisconnected(*this, actual, actualError);
    }

    void Session::PostSend()
    {
        _sendSelf = shared_from_this(); // 완료가 올 때까지 세션을 살려 둔다(A안)
        _sendOperation.ResetOverlapped();
        WSABUF buffer{.len = static_cast<ULONG>(_sending.size() - _sendOffset),
                      .buf = reinterpret_cast<char*>(_sending.data() + _sendOffset)};
        if (WSASend(static_cast<SOCKET>(_socket.Native()), &buffer, 1, nullptr, 0, ToOverlapped(_sendOperation),
                    nullptr) == SOCKET_ERROR)
        {
            if (const auto error = WSAGetLastError(); error != WSA_IO_PENDING)
            {
                _sendSelf.reset(); // 부르는 쪽(Flush·HandleSend 를 부른 일)이 아직 세션을 쥐고 있다
                Close(DisconnectReason::Error, static_cast<uint32_t>(error));
                return;
            }
        }
        if (_disconnecting.load(std::memory_order_acquire))
        {
            CancelAll(); // PostRecv 와 같은 이유
        }
    }

    // IOCP 스레드. OnRecv 와 같다.
    void Session::OnSend(IoOperation& operation, const uint32_t bytes, const uint32_t error)
    {
        auto& session = *static_cast<Session*>(operation.owner);
        static_cast<void>(session._lane.Post([self = std::move(session._sendSelf), bytes, error]
                                             { self->HandleSend(bytes, error); }));
    }

    void Session::HandleSend(const uint32_t bytes, const uint32_t error)
    {
        if (_disconnecting.load(std::memory_order_acquire))
        {
            return; // 끊는 중: 남은 것은 버린다. OnDisconnected 는 수신 완료가 부른다
        }
        if (error != 0 || bytes == 0)
        {
            Close(DisconnectReason::Error, error);
            return;
        }
        _sendOffset += bytes;
        if (_sendOffset < _sending.size())
        {
            PostSend(); // 일부만 보냈다: 남은 것을 다시 건다
            return;
        }
        _sending.clear();
        _sendOffset = 0;
        if (_sendQueue.empty())
        {
            _sendPosted = false;
            return;
        }
        std::swap(_sendQueue, _sending); // 그사이 쌓인 것을 한 번에
        _queuedBytes.fetch_sub(_sending.size(), std::memory_order_relaxed);
        PostSend();
    }
} // namespace Network
