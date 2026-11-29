#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "Network/IoEngine.h"
#include "Network/Socket.h"

// TCP 접속을 받는다. 접속이 오면 IOCP 스레드에서 onAccept(Socket) 를 부른다. 서버는 받은 Socket 을 Session 에 넘긴다.
// 받기는 미리 여러 개(pendingAccepts) 걸어 둔다: 한꺼번에 몰려오는 접속을 기다리지 않고 받는다(Windows AcceptEx).
// 받은 소켓은 Nagle 을 끈다(TCP_NODELAY, 게임은 지연이 중요하다).
//
//     auto listener = Network::Listener::Open(engine, "0.0.0.0", 7000, [](Network::Socket socket) { ... });
//     if (!listener) { /* listener.error() 를 로그에 남기고 종료 */ }
//
// 규칙
//   - onAccept 는 여러 IOCP 스레드에서 동시에 불릴 수 있다. 오래 걸리는 일은 Lane 에 넘긴다.
//   - Close(소멸자)는 걸어 둔 받기가 모두 끝났다는 통지를 받을 때까지 기다린 뒤 돌아온다(그 전에 메모리를 풀면
//     늦게 온 완료 통지가 지워진 메모리를 가리킨다). 그래서 IoEngine 보다 먼저 닫는다. 엔진이 먼저 멈춰 끝났으면
//     기다리지 않고, OS 가 아직 쓸 수 있는 받기 칸 메모리를 일부러 풀지 않는다(순서를 어긴 종료 때만 생기는 누수).
//   - Close 는 onAccept 안(IOCP 스레드)에서 부르면 안 된다(자기 완료를 기다리게 된다).
namespace Network
{
    class Listener
    {
    public:
        using AcceptHandler = std::move_only_function<void(Socket)>;

        // address: IPv4 문자열("0.0.0.0" 모든 주소, "127.0.0.1" 이 PC 만). port 0 이면 OS 가 빈 포트를 고른다(Port()).
        // 실패하면 무엇이 실패했는지와 오류 번호를 적은 글. pendingAccepts 는 1 이상.
        static std::expected<std::unique_ptr<Listener>, std::string> Open(IoEngine& engine, std::string_view address,
                                                                          uint16_t port, AcceptHandler onAccept,
                                                                          uint32_t pendingAccepts = 16);
        // Close()와 같다
        ~Listener();

        Listener(const Listener&) = delete;
        Listener& operator=(const Listener&) = delete;
        Listener(Listener&&) = delete;
        Listener& operator=(Listener&&) = delete;

        // 받기를 멈춘다. 두 번, 동시에 불러도 된다.
        void Close();

        [[nodiscard]] uint16_t Port() const noexcept
        {
            return _port;
        }

    private:
        struct AcceptContext;

        Listener(IoEngine& engine, AcceptHandler onAccept);
        // 0 이면 걸었다. 아니면 WSA 오류 번호(닫는 중이면 WSAECANCELLED)
        [[nodiscard]] int32_t PostAccept(AcceptContext& context);
        static void OnAccepted(IoOperation& operation, uint32_t bytes, uint32_t error);
        void FinishOne();

        IoEngine& _engine;
        AcceptHandler _onAccept;
        Socket _socket;               // 듣는 소켓. Close 가 닫는다
        std::uintptr_t _listenNative; // 듣는 소켓 값(완료 처리에서 읽는다. _socket 은 Close 가 바꾼다)
        void* _acceptEx{};            // AcceptEx 함수(WSAIoctl 로 얻는다)
        uint16_t _port{};
        std::vector<std::unique_ptr<AcceptContext>> _contexts;
        std::atomic<bool> _closing{false};

        std::mutex _pendingMutex;
        std::condition_variable _pendingZero;
        uint32_t _pending{}; // 걸어 두고 아직 완료를 처리하지 않은 받기 수(_pendingMutex 안에서만)
    };
} // namespace Network
