#include "Network/Session.h"

#include <format>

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
    } // namespace

    Session::Session(PrivateTag, Socket socket, SessionEvents& events, const std::size_t maxPacketSize)
        : _socket{std::move(socket)}, _events{events}, _framer{maxPacketSize}, _recv{maxPacketSize}
    {
        _recvOperation = IoOperation(&OnRecv, this); // 초기화 목록에서 this 를 넘기면 C4355
    }

    Session::~Session() = default; // _socket 이 닫힌다

    std::expected<std::shared_ptr<Session>, std::string> Session::Start(IoEngine& engine, Socket socket,
                                                                        SessionEvents& events,
                                                                        const std::size_t maxPacketSize)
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
        auto session = std::make_shared<Session>(PrivateTag{}, std::move(socket), events, maxPacketSize);
        if (!session->PostRecv())
        {
            return std::unexpected(std::format("first WSARecv failed (WSA {})", WSAGetLastError()));
        }
        return session;
    }

    void Session::Disconnect() noexcept
    {
        _requested.store(true, std::memory_order_release);
        if (!_disconnecting.exchange(true, std::memory_order_acq_rel))
        {
            // 걸어 둔 수신을 취소한다 → 오류로 완료 → OnRecv 가 Finish. 소켓은 닫지 않는다(수신 완료가 아직 쓰는 중일
            // 수 있다). 닫는 것은 세션이 사라질 때다. 부르는 쪽은 세션 참조를 쥐고 있으므로 이 사이 소켓은 살아 있다.
            CancelIoEx(reinterpret_cast<HANDLE>(_socket.Native()), nullptr); // NOLINT(performance-no-int-to-ptr)
        }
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
        // 확인한 뒤 걸기 전에 Disconnect 가 끼어들었으면 그 CancelIoEx 는 취소할 것이 없었다. 다시 취소한다.
        if (_disconnecting.load(std::memory_order_acquire))
        {
            CancelIoEx(reinterpret_cast<HANDLE>(_socket.Native()), nullptr); // NOLINT(performance-no-int-to-ptr)
        }
        return true;
    }

    void Session::OnRecv(IoOperation& operation, const uint32_t bytes, const uint32_t error)
    {
        auto& session = *static_cast<Session*>(operation.owner);
        // 이 완료가 쥐고 있던 참조를 받는다. 다시 걸지 않으면 함수가 끝날 때 놓이고, 마지막 참조였으면 세션이 사라진다.
        const auto self = std::move(session._recvSelf);

        if (session._disconnecting.load(std::memory_order_acquire))
        {
            session.Finish(DisconnectReason::Requested, 0);
            return;
        }
        if (error != 0)
        {
            session.Finish(DisconnectReason::Error, error);
            return;
        }
        if (bytes == 0)
        {
            session.Finish(DisconnectReason::Closed, 0); // 상대가 정상적으로 닫았다
            return;
        }

        session._recv.Commit(bytes);
        for (;;)
        {
            const auto frame = session._framer.Next(session._recv.Readable());
            if (frame.status == FrameStatus::NeedMore)
            {
                break;
            }
            if (frame.status != FrameStatus::Packet)
            {
                session.Finish(DisconnectReason::BadPacket, 0);
                return;
            }
            session._events.OnPacket(session, frame.header, frame.body);
            session._recv.Consume(frame.header.size);
            if (session._disconnecting.load(std::memory_order_acquire))
            {
                session.Finish(DisconnectReason::Requested, 0); // OnPacket 안에서 Disconnect: 남은 패킷은 버린다
                return;
            }
        }
        session._recv.Compact();
        if (!session.PostRecv())
        {
            session.Finish(DisconnectReason::Error, static_cast<uint32_t>(WSAGetLastError()));
        }
    }

    // 수신 완료에서만 부른다(수신은 한 번에 하나만 걸려 있으므로 한 번만 불린다).
    void Session::Finish(const DisconnectReason reason, const uint32_t osError)
    {
        _disconnecting.store(true, std::memory_order_release);
        // 연결을 끝낸다(상대가 FIN 을 본다). 세션 참조를 누가 쥐고 있어도 끊김이 전해진다. 핸들은 닫지 않는다: 다른
        // 스레드의 Disconnect 가 같은 값으로 CancelIoEx 를 부를 수 있고, 닫으면 그 값이 다른 소켓에 다시 쓰일 수 있다.
        // 핸들은 세션이 사라질 때 닫는다. 정상 종료(보낼 것 다 보내고 닫기, graceful close)는 나중 일이다.
        shutdown(static_cast<SOCKET>(_socket.Native()), SD_BOTH);
        const auto actual = _requested.load(std::memory_order_acquire) ? DisconnectReason::Requested : reason;
        _events.OnDisconnected(*this, actual, actual == DisconnectReason::Requested ? 0 : osError);
    }
} // namespace Network
