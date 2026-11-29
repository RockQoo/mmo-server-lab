#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// IOCP(I/O 완료 포트) 하나와 그 완료를 꺼내 처리하는 스레드 N개. C++ 에만 있다(C# 은 런타임 스레드 풀이 같은 일을
// 한다).
//
// I/O 하나는 IoOperation 하나다. I/O 를 걸 때 IoOperation 의 OVERLAPPED 자리를 넘기고, 완료되면 IOCP 스레드가 그
// IoOperation 의 handler 를 부른다. IocpCore 는 세션·소켓 종류를 모른다(세션 수명 R&D: performance.html 계획 I).
// Windows 타입은 이 헤더에 넣지 않는다. OVERLAPPED 는 같은 크기의 자리만 두고 .cpp 에서 크기를 확인한다.
//
//     IocpCore iocp("Iocp", 4);   // 중괄호로 만들면 MSVC 가 C4868(평가 순서) 경고를 낸다
//     IoOperation op(&OnDone, this);
//     iocp.Post(op, 0);   // 시험·깨우기용. 소켓 I/O 는 Listener·Session 이 OVERLAPPED 자리를 넘겨 건다
//
// 규칙
//   - handler 는 IOCP 스레드에서 돈다. 오래 걸리는 일(게임 로직)은 Lane 에 넘긴다(결정 004).
//   - IoOperation 은 완료될 때까지 살아 있고 움직이지 않아야 한다(OS 가 주소를 쥐고 있다).
//   - 완료는 한 번에 여러 개(GetQueuedCompletionStatusEx)를 꺼낸다.
namespace Network
{
    struct IoOperation
    {
        // 완료된 I/O. bytes: 옮긴 바이트 수. error: 0 이면 성공, 아니면 Windows 오류 번호(예: 64 연결이 끊김).
        using Handler = void (*)(IoOperation& operation, uint32_t bytes, uint32_t error);

        IoOperation() noexcept = default;
        IoOperation(const Handler handlerIn, void* const ownerIn) noexcept : handler{handlerIn}, owner{ownerIn}
        {
        }

        // OS 의 OVERLAPPED 자리(x64 에서 32바이트). 반드시 첫 멤버: OS 가 돌려준 OVERLAPPED* 를 IoOperation* 로
        // 되찾는다.
        alignas(8) std::array<std::byte, 32> overlapped{};
        Handler handler{};
        void* owner{}; // handler 가 쓰는 주인(세션 등)

        // 같은 IoOperation 으로 I/O 를 다시 걸기 전에 부른다(OS 가 쓰는 칸을 0 으로).
        void ResetOverlapped() noexcept
        {
            overlapped = {};
        }
    };

    class IocpCore
    {
    public:
        // 완료 포트를 만들고 스레드 threadCount 개를 띄운다. 스레드 이름은 "name-0", "name-1" ...
        IocpCore(std::string_view name, uint32_t threadCount);
        // Stop()과 같다
        ~IocpCore();

        IocpCore(const IocpCore&) = delete;
        IocpCore& operator=(const IocpCore&) = delete;
        IocpCore(IocpCore&&) = delete;
        IocpCore& operator=(IocpCore&&) = delete;

        // 소켓 I/O 없이 완료를 직접 넣는다(시험, 다른 스레드에서 IOCP 스레드로 일 넘기기). 멈춘 뒤면 false.
        // Stop 과 동시에 부른 Post 는 true 여도 처리되지 않을 수 있다(멈춘 뒤 들어간 완료는 버려진다).
        bool Post(IoOperation& operation, uint32_t bytes);

        // 스레드를 끝낸다. 그 전에 넣은 완료는 모두 처리하고 끝난다. 두 번, 동시에 불러도 된다.
        // handler 안(IOCP 스레드)에서 부르면 안 된다(자기 스레드를 기다리게 된다). 완료 포트는 소멸자에서 닫는다.
        void Stop();

        // Stop 이 끝났는가(스레드가 모두 끝나 더는 완료를 처리하지 않는다). Stop 을 부른 순간이 아니라 join 뒤에 true:
        // 멈추는 중에는 스레드가 아직 handler 를 부를 수 있다. Listener·Session 이 닫을 때 완료를 더 기다릴지 정한다.
        [[nodiscard]] bool IsStopped() const noexcept
        {
            return _finished.load(std::memory_order_acquire);
        }

        [[nodiscard]] std::size_t ThreadCount() const noexcept
        {
            return _threads.size();
        }

        // 완료 포트 핸들(Listener·Session 이 소켓을 붙일 때 쓴다). Windows HANDLE 을 정수로.
        [[nodiscard]] std::uintptr_t NativeHandle() const noexcept
        {
            return _port;
        }

    private:
        void Run(std::size_t index);
        // 띄운 스레드마다 끝 신호를 넣고 모두 join 한다(Stop, 생성 실패 정리)
        void QuitThreads();

        std::string _name;
        std::uintptr_t _port{};
        std::vector<std::jthread> _threads;
        std::mutex _stopMutex;             // Stop 끼리만(Post 는 잡지 않는다: handler 가 Post 해도 Stop 과 엉키지 않게)
        std::atomic<bool> _stopped{false}; // Stop 을 불렀다. Post 가 읽는다
        std::atomic<bool> _finished{false}; // 스레드를 모두 join 했다. IsStopped 가 읽는다
    };
} // namespace Network
