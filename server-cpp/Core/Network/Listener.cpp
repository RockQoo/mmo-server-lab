#include "Network/Listener.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <format>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <WinSock2.h> // 아래 둘보다 먼저(빈 줄로 나눠 clang-format 이 순서를 바꾸지 않게)

#include <MSWSock.h>
#include <WS2tcpip.h>

namespace Network
{
    namespace
    {
        // AcceptEx 규칙: 주소 칸마다 (주소 구조체 크기 + 16) 바이트, 로컬·원격 두 칸
        constexpr DWORD AddressBytes{sizeof(sockaddr_in6) + 16};

        std::string Failed(const std::string_view what)
        {
            return std::format("{} failed (WSA {})", what, WSAGetLastError());
        }

        OVERLAPPED* ToOverlapped(IoOperation& operation)
        {
            return reinterpret_cast<OVERLAPPED*>(operation.overlapped.data());
        }

        SOCKET NewSocket()
        {
            return WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED);
        }
    } // namespace

    // 걸어 둔 받기 하나. 완료되면 같은 칸으로 다음 받기를 다시 건다.
    struct Listener::AcceptContext
    {
        AcceptContext() = default;
        AcceptContext(const AcceptContext&) = delete; // OS 가 주소를 쥐고 있어 움직이면 안 된다
        AcceptContext& operator=(const AcceptContext&) = delete;
        AcceptContext(AcceptContext&&) = delete;
        AcceptContext& operator=(AcceptContext&&) = delete;
        ~AcceptContext() = default;

        IoOperation operation;
        Listener* listener{};
        Socket socket; // 접속을 받을 새 소켓
        std::array<std::byte, std::size_t{AddressBytes} * 2> addresses{};
    };

    Listener::Listener(IoEngine& engine, AcceptHandler onAccept)
        : _engine{engine}, _onAccept{std::move(onAccept)}, _listenNative{Socket::InvalidNative}
    {
    }

    std::expected<std::unique_ptr<Listener>, std::string> Listener::Open(IoEngine& engine,
                                                                         const std::string_view address,
                                                                         const uint16_t port, AcceptHandler onAccept,
                                                                         const uint32_t pendingAccepts)
    {
        if (pendingAccepts == 0)
        {
            // 걸어 둔 받기가 없으면 열려도 영영 접속을 못 받는다
            return std::unexpected(std::string{"pendingAccepts must be at least 1"});
        }
        // 생성자가 private 이라 make_unique 를 쓸 수 없다
        auto listener = std::unique_ptr<Listener>(new Listener(engine, std::move(onAccept)));

        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_port = htons(port);
        if (inet_pton(AF_INET, std::string{address}.c_str(), &local.sin_addr) != 1)
        {
            return std::unexpected(std::format("invalid IPv4 address '{}'", address));
        }

        listener->_socket = Socket{NewSocket()};
        if (!listener->_socket.IsValid())
        {
            return std::unexpected(Failed("WSASocket"));
        }
        const auto native = static_cast<SOCKET>(listener->_socket.Native());
        listener->_listenNative = native;
        if (bind(native, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0)
        {
            return std::unexpected(Failed(std::format("bind {}:{}", address, port)));
        }
        if (listen(native, SOMAXCONN) != 0)
        {
            return std::unexpected(Failed("listen"));
        }
        sockaddr_in bound{};
        auto boundSize = static_cast<int32_t>(sizeof(bound));
        if (getsockname(native, reinterpret_cast<sockaddr*>(&bound), &boundSize) != 0)
        {
            return std::unexpected(Failed("getsockname"));
        }
        listener->_port = ntohs(bound.sin_port);

        if (CreateIoCompletionPort(reinterpret_cast<HANDLE>(native), reinterpret_cast<HANDLE>(engine.NativeHandle()), 0,
                                   0) == nullptr)
        {
            return std::unexpected(Failed("CreateIoCompletionPort(listen socket)"));
        }

        GUID acceptExId = WSAID_ACCEPTEX;
        DWORD returned{};
        if (WSAIoctl(native, SIO_GET_EXTENSION_FUNCTION_POINTER, &acceptExId, sizeof(acceptExId),
                     static_cast<void*>(&listener->_acceptEx), sizeof(listener->_acceptEx), &returned, nullptr,
                     nullptr) != 0)
        {
            return std::unexpected(Failed("WSAIoctl(AcceptEx)"));
        }

        // 칸을 먼저 _contexts 에 넣고 받기를 건다. 건 뒤에 넣다가 실패(bad_alloc)하면 OS 가 쥔 칸이 풀린다.
        listener->_contexts.reserve(pendingAccepts);
        for (auto i = uint32_t{}; i < pendingAccepts; ++i)
        {
            auto& context = *listener->_contexts.emplace_back(std::make_unique<AcceptContext>());
            context.operation = IoOperation(&OnAccepted, &context);
            context.listener = listener.get();
            if (const auto error = listener->PostAccept(context); error != 0)
            {
                return std::unexpected(std::format("AcceptEx failed (WSA {})", error));
            }
        }
        return listener;
    }

    Listener::~Listener()
    {
        Close();
    }

    int32_t Listener::PostAccept(AcceptContext& context)
    {
        context.socket = Socket{NewSocket()};
        if (!context.socket.IsValid())
        {
            return WSAGetLastError();
        }
        context.operation.ResetOverlapped();
        // 닫는 중인지 보고 AcceptEx 를 걸기까지를 Close 의 소켓 닫기와 같은 잠금으로 막는다. 따로 하면 확인 뒤
        // Close 가 소켓을 닫고, 닫힌(다른 소켓이 다시 쓸 수 있는) 값에 AcceptEx 를 건다. AcceptEx 는 기다리지
        // 않는다.
        const std::scoped_lock lock{_pendingMutex};
        if (_closing.load(std::memory_order_relaxed))
        {
            context.socket.Close();
            return WSAECANCELLED;
        }
        ++_pending;
        const auto acceptEx = reinterpret_cast<LPFN_ACCEPTEX>(_acceptEx);
        DWORD received{};
        // 받을 데이터 0바이트: 접속만 되면 바로 완료(첫 패킷을 기다리지 않는다). 바로 성공해도 완료는 IOCP 로 온다.
        if (acceptEx(static_cast<SOCKET>(_listenNative), static_cast<SOCKET>(context.socket.Native()),
                     context.addresses.data(), 0, AddressBytes, AddressBytes, &received,
                     ToOverlapped(context.operation)) == FALSE)
        {
            const auto error = WSAGetLastError(); // 아래 closesocket 이 덮기 전에
            if (error != ERROR_IO_PENDING)
            {
                context.socket.Close();
                if (--_pending == 0)
                {
                    _pendingZero.notify_all();
                }
                return error;
            }
        }
        return 0;
    }

    void Listener::OnAccepted(IoOperation& operation, uint32_t /*bytes*/, const uint32_t error)
    {
        auto& context = *static_cast<AcceptContext*>(operation.owner);
        auto& self = *context.listener;
        if (self._closing.load(std::memory_order_acquire))
        {
            context.socket.Close(); // 닫는 중: Close 가 듣는 소켓을 닫아 취소된 받기
        }
        else
        {
            if (error == 0)
            {
                const auto accepted = static_cast<SOCKET>(context.socket.Native());
                // 받은 소켓이 듣는 소켓의 설정을 이어받게 한다(이걸 해야 getpeername, shutdown 이 된다)
                const auto listen = static_cast<SOCKET>(self._listenNative);
                setsockopt(accepted, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, reinterpret_cast<const char*>(&listen),
                           sizeof(listen));
                const BOOL noDelay = TRUE;
                setsockopt(accepted, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay),
                           sizeof(noDelay));
                self._onAccept(std::move(context.socket));
            }
            // 실패한 받기(접속 도중 상대가 끊음 등)도 이 칸에 다시 건다. 다시 걸지 않으면 실패할 때마다 칸이 줄어 결국
            // 접속을 못 받는다. 다음 받기를 먼저 걸고 이번 것을 끝낸다(걸어 둔 수가 잠깐이라도 0 이 되어 Close 가 먼저
            // 끝나지 않게). PostAccept 가 이전 소켓을 닫는다.
            // 실패하면 이 칸은 쉰다(남은 칸이 계속 받는다). 나중에 다시 걸려면 타이머가 필요해 하트비트·Connector 때
            // 본다.
            static_cast<void>(self.PostAccept(context));
        }
        self.FinishOne(); // 이 뒤로 self 를 만지지 않는다(Close 가 기다리다 풀 수 있다)
    }

    void Listener::FinishOne()
    {
        const std::scoped_lock lock{_pendingMutex};
        if (--_pending == 0)
        {
            _pendingZero.notify_all(); // 잠금 안에서 알린다: 깨어난 Close 는 잠금을 놓은 뒤에야 진행한다
        }
    }

    void Listener::Close()
    {
        std::unique_lock lock{_pendingMutex};
        if (!_closing.exchange(true, std::memory_order_acq_rel))
        {
            _socket.Close(); // 걸어 둔 AcceptEx 가 모두 취소되어 오류로 완료된다
        }
        // 취소된 받기의 완료를 모두 처리할 때까지 기다린다. 기다리는 사이 엔진이 멈춰 끝날 수도 있어 가끔 다시 본다.
        while (!_pendingZero.wait_for(lock, std::chrono::milliseconds{10}, [this] { return _pending == 0; }))
        {
            if (_engine.IsStopped())
            {
                // 엔진 스레드가 모두 끝나 남은 완료를 처리할 쪽이 없다(엔진을 먼저 멈춘 경우: 정해진 순서를 어김).
                // OS 가 아직 칸에 쓸 수 있어 칸 메모리는 일부러 풀지 않는다(종료 때만 생기는 작은 누수).
                // 소켓은 닫는다(메모리만 남기면 된다). 두 번째 Close 에서는 이미 놓은 빈 칸이다.
                for (auto& context : _contexts)
                {
                    if (context)
                    {
                        context->socket.Close();
                    }
                    context.release(); // NOLINT(bugprone-unused-return-value): 일부러 풀지 않는다(위)
                }
                return;
            }
        }
    }
} // namespace Network
