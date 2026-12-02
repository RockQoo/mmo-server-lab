#include "Network/Connector.h"

#include <format>
#include <utility>

#include "Base/Assert.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <WinSock2.h> // 아래 둘보다 먼저(빈 줄로 나눠 clang-format 이 순서를 바꾸지 않게)

#include <MSWSock.h>
#include <WS2tcpip.h>

namespace Network
{
    namespace
    {
        OVERLAPPED* ToOverlapped(IoOperation& operation)
        {
            return reinterpret_cast<OVERLAPPED*>(operation.overlapped.data());
        }
    } // namespace

    // 걸어 둔 연결 하나. 실패하면 같은 칸으로 다시 건다.
    struct Connector::ConnectContext
    {
        ConnectContext() = default;
        ConnectContext(const ConnectContext&) = delete; // OS 가 주소를 쥐고 있어 움직이면 안 된다
        ConnectContext& operator=(const ConnectContext&) = delete;
        ConnectContext(ConnectContext&&) = delete;
        ConnectContext& operator=(ConnectContext&&) = delete;
        ~ConnectContext() = default;

        IoOperation operation;
        Connector* owner{};
        Socket socket; // 연결할 새 소켓
    };

    // 예약한 다시 시도 하나. Scheduler 가 돌리든(Fire), 취소·멈춤으로 치우든 사라질 때 한 번 끝을 알린다. 그래서
    // Stop 은 "예약이 모두 사라졌다"를 기다리면 되고, 치워진 일이 Connector 를 만지는 일이 없다.
    class Connector::RetryToken
    {
    public:
        explicit RetryToken(Connector& owner) noexcept : _owner{&owner}
        {
        }
        RetryToken(RetryToken&& other) noexcept : _owner{std::exchange(other._owner, nullptr)}
        {
        }
        RetryToken(const RetryToken&) = delete;
        RetryToken& operator=(const RetryToken&) = delete;
        RetryToken& operator=(RetryToken&&) = delete;
        ~RetryToken()
        {
            if (_owner != nullptr)
            {
                _owner->FinishRetry();
            }
        }

        void Fire() const
        {
            _owner->PostConnect();
        }

    private:
        Connector* _owner;
    };

    Connector::Connector(IoEngine& engine, Scheduling::Scheduler& scheduler, Messaging::Lane& retryLane,
                         ConnectHandler onConnected, const Duration retryInterval)
        : _engine{engine}, _scheduler{scheduler}, _retryLane{retryLane}, _onConnected{std::move(onConnected)},
          _retryInterval{retryInterval}
    {
    }

    std::expected<std::unique_ptr<Connector>, std::string> Connector::Start(
        IoEngine& engine, Scheduling::Scheduler& scheduler, Messaging::Lane& retryLane, const std::string_view address,
        const uint16_t port, ConnectHandler onConnected, const Duration retryInterval)
    {
        in_addr remote{};
        if (inet_pton(AF_INET, std::string{address}.c_str(), &remote) != 1)
        {
            return std::unexpected(std::format("invalid IPv4 address '{}'", address));
        }
        if (port == 0)
        {
            return std::unexpected(std::string{"port must not be 0"});
        }
        if (retryInterval <= Duration::zero())
        {
            // 0 이하면 쉬지 않고 다시 시도해 장애 중 CPU 를 태운다(Codex 리뷰 R2)
            return std::unexpected(std::string{"retryInterval must be greater than 0"});
        }
        // 생성자가 private 이라 make_unique 를 쓸 수 없다
        auto connector = std::unique_ptr<Connector>(
            new Connector(engine, scheduler, retryLane, std::move(onConnected), retryInterval));
        connector->_remoteAddress = remote.s_addr;
        connector->_port = port;
        connector->_context = std::make_unique<ConnectContext>();
        connector->_context->operation = IoOperation(&OnConnected, connector->_context.get());
        connector->_context->owner = connector.get();
        connector->PostConnect();
        return connector;
    }

    Connector::~Connector()
    {
        Stop();
    }

    void Connector::PostConnect()
    {
        bool posted{};
        {
            const std::scoped_lock lock{_mutex};
            if (_closing)
            {
                return;
            }
            posted = TryConnectLocked();
        }
        if (!posted)
        {
            // 부른 쪽(Start 또는 다시 시도 하나)이 아직 끝나지 않아 Stop 이 먼저 끝나지 않는다
            _failedAttempts.fetch_add(1, std::memory_order_relaxed);
            ScheduleRetry();
        }
    }

    bool Connector::TryConnectLocked()
    {
        auto& context = *_context;
        context.socket = Socket{WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED)};
        if (!context.socket.IsValid())
        {
            return false;
        }
        const auto native = static_cast<SOCKET>(context.socket.Native());
        // ConnectEx 는 묶인(bind) 소켓만 받는다. 주소·포트는 OS 가 고르게 둔다.
        sockaddr_in local{};
        local.sin_family = AF_INET;
        LPFN_CONNECTEX connectEx{};
        GUID connectExId = WSAID_CONNECTEX;
        DWORD returned{};
        if (bind(native, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0 ||
            CreateIoCompletionPort(reinterpret_cast<HANDLE>(native), reinterpret_cast<HANDLE>(_engine.NativeHandle()),
                                   0, 0) == nullptr ||
            WSAIoctl(native, SIO_GET_EXTENSION_FUNCTION_POINTER, &connectExId, sizeof(connectExId),
                     static_cast<void*>(&connectEx), sizeof(connectEx), &returned, nullptr, nullptr) != 0)
        {
            context.socket.Close();
            return false;
        }

        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_port = htons(_port);
        remote.sin_addr.s_addr = _remoteAddress;
        context.operation.ResetOverlapped();
        ++_pendingIo;
        DWORD sent{};
        // 바로 성공해도 완료는 IOCP 로 온다(보낼 데이터는 없다)
        if (connectEx(native, reinterpret_cast<const sockaddr*>(&remote), sizeof(remote), nullptr, 0, &sent,
                      ToOverlapped(context.operation)) == FALSE &&
            WSAGetLastError() != ERROR_IO_PENDING)
        {
            context.socket.Close();
            --_pendingIo;
            return false;
        }
        return true;
    }

    void Connector::ScheduleRetry()
    {
        {
            const std::scoped_lock lock{_mutex};
            if (_closing)
            {
                return;
            }
            ++_pendingRetries;
        }
        // Scheduler 는 우리 잠금 밖에서 부른다(취소·멈춤으로 일을 치울 때 Scheduler 잠금 안에서 FinishRetry 가 우리
        // 잠금을 잡을 수 있다). 등록에 실패하면(Scheduler 멈춤) 일이 바로 사라져 FinishRetry 가 불린다.
        const auto id = _scheduler.After(_retryInterval, _retryLane, [token = RetryToken{*this}] { token.Fire(); });
        {
            const std::scoped_lock lock{_mutex};
            if (!_closing)
            {
                _retryId = id;
                return;
            }
        }
        static_cast<void>(
            _scheduler.Cancel(id)); // 틈에 Stop 이 왔다: 그 Stop 은 이 번호를 못 봤으니 여기서 취소(리뷰 G52)
    }

    void Connector::OnConnected(IoOperation& operation, uint32_t /*bytes*/, const uint32_t error)
    {
        auto& context = *static_cast<ConnectContext*>(operation.owner);
        auto& self = *context.owner;
        Socket connected;
        bool retry{};
        {
            const std::scoped_lock lock{self._mutex}; // Stop 의 소켓 닫기와 겹치지 않게
            if (error == 0 && !self._closing)
            {
                connected = std::move(context.socket);
            }
            else
            {
                context.socket.Close();
                retry = !self._closing;
            }
        }
        if (connected.IsValid())
        {
            const auto native = static_cast<SOCKET>(connected.Native());
            // 연결한 소켓에 연결 정보를 채운다(이걸 해야 getpeername, shutdown 이 된다)
            setsockopt(native, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, nullptr, 0);
            const BOOL noDelay = TRUE;
            setsockopt(native, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
            self._onConnected(std::move(connected));
        }
        else if (retry)
        {
            self._failedAttempts.fetch_add(1, std::memory_order_relaxed);
            self.ScheduleRetry(); // 이 완료가 아직 끝나지 않아 Stop 이 먼저 끝나지 않는다
        }
        self.FinishIo(); // 이 뒤로 self 를 만지지 않는다(Stop 이 기다리다 풀 수 있다)
    }

    void Connector::FinishIo()
    {
        const std::scoped_lock lock{_mutex};
        if (--_pendingIo == 0 && _pendingRetries == 0)
        {
            _pendingZero.notify_all(); // 잠금 안에서 알린다: 깨어난 Stop 은 잠금을 놓은 뒤에야 진행한다
        }
    }

    void Connector::FinishRetry()
    {
        const std::scoped_lock lock{_mutex};
        if (--_pendingRetries == 0 && _pendingIo == 0)
        {
            _pendingZero.notify_all();
        }
    }

    void Connector::Stop()
    {
        // retryLane 안이나, 풀 Lane 이면 같은 풀의 일꾼에서 부르면 예약한 다시 시도를 돌릴 스레드가 없어 교착한다(Codex
        // 리뷰 R1, Lane::Stop 과 같은 이유)
        ASSERT(_retryLane.CanWaitFromHere(),
               "Connector::Stop 을 retryLane 이나 같은 풀의 일꾼에서 부름(자기를 기다린다)");
        Scheduling::TimerId retryId{};
        {
            const std::scoped_lock lock{_mutex};
            if (!_closing)
            {
                _closing = true;
                if (_context)
                {
                    _context->socket.Close(); // 걸어 둔 ConnectEx 가 취소되어 오류로 완료된다
                }
            }
            retryId = std::exchange(_retryId, Scheduling::TimerId{});
        }
        if (retryId != Scheduling::TimerId{})
        {
            static_cast<void>(_scheduler.Cancel(retryId)); // 잠금 밖에서(ScheduleRetry 주석)
        }

        std::unique_lock lock{_mutex};
        while (!_pendingZero.wait_for(lock, std::chrono::milliseconds{10},
                                      [this] { return _pendingIo == 0 && _pendingRetries == 0; }))
        {
            if (_engine.IsStopped() && _pendingRetries == 0)
            {
                // 엔진 스레드가 모두 끝나 걸어 둔 연결의 완료를 처리할 쪽이 없다(엔진을 먼저 멈춘 경우: 순서를 어김).
                // OS 가 아직 칸에 쓸 수 있어 칸 메모리는 일부러 풀지 않는다(Listener 와 같다).
                if (_context)
                {
                    _context->socket.Close();
                }
                _context.release(); // NOLINT(bugprone-unused-return-value): 일부러 풀지 않는다(위)
                return;
            }
        }
    }
} // namespace Network
