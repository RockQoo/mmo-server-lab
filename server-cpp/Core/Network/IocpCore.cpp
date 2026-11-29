#include "Network/IocpCore.h"

#include <format>

#include "Base/Assert.h"
#include "Base/ThreadName.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <WinSock2.h> // WSAStartup: 소켓을 쓰기 전에 한 번(엔진이 맡는다)
#include <Windows.h>
#include <winternl.h> // RtlNtStatusToDosError: 완료 칸의 NTSTATUS → Windows 오류 번호

namespace Network
{
    static_assert(sizeof(IoOperation::overlapped) == sizeof(OVERLAPPED), "IoOperation::overlapped 크기 = OVERLAPPED");
    static_assert(alignof(IoOperation) >= alignof(OVERLAPPED));
    static_assert(offsetof(IoOperation, overlapped) == 0, "OVERLAPPED* 를 IoOperation* 로 되찾으려면 첫 멤버여야 한다");

    namespace
    {
        // 스레드를 끝내라는 신호(완료 키). 소켓은 키 0 으로 붙이므로 겹치지 않는다.
        constexpr ULONG_PTR QuitKey{1};
        // GetQueuedCompletionStatusEx 한 번에 꺼낼 최대 완료 수
        constexpr ULONG BatchSize{64};

        HANDLE ToHandle(const std::uintptr_t port)
        {
            return reinterpret_cast<HANDLE>(port); // NOLINT(performance-no-int-to-ptr): HANDLE 을 정수로 들고 있다
        }
    } // namespace

    IocpCore::IocpCore(const std::string_view name, const uint32_t threadCount) : _name{name}
    {
        ASSERT(threadCount > 0, "IOCP 스레드는 1개 이상");
        WSADATA wsa{};
        ASSERT(WSAStartup(MAKEWORD(2, 2), &wsa) == 0, "WSAStartup 실패"); // 횟수를 세므로 엔진마다 불러도 된다
        const auto port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, threadCount);
        ASSERT(port != nullptr, "CreateIoCompletionPort 실패");
        _port = reinterpret_cast<std::uintptr_t>(port);

        // 스레드를 만들다 실패하면(자원 부족) 생성자 실패라 소멸자가 불리지 않는다. 이미 띄운 스레드를 끝내고 포트를
        // 닫은 뒤 다시 던진다(그냥 두면 _threads 소멸자의 join 이 끝 신호 없이 영원히 기다린다).
        try
        {
            _threads.reserve(threadCount);
            for (auto i = std::size_t{}; i < threadCount; ++i)
            {
                _threads.emplace_back([this, i] { Run(i); });
            }
        }
        catch (...)
        {
            _stopped.store(true, std::memory_order_release);
            QuitThreads();
            CloseHandle(port);
            WSACleanup(); // 위 WSAStartup 짝
            throw;
        }
    }

    IocpCore::~IocpCore()
    {
        Stop();
        CloseHandle(ToHandle(_port));
        WSACleanup();
    }

    bool IocpCore::Post(IoOperation& operation, const uint32_t bytes)
    {
        if (_stopped.load(std::memory_order_acquire))
        {
            return false;
        }
        operation.ResetOverlapped();
        auto* const overlapped = reinterpret_cast<OVERLAPPED*>(operation.overlapped.data());
        return PostQueuedCompletionStatus(ToHandle(_port), bytes, 0, overlapped) != FALSE;
    }

    void IocpCore::Stop()
    {
        const std::scoped_lock lock{_stopMutex};
        if (_stopped.exchange(true, std::memory_order_acq_rel))
        {
            return;
        }
        QuitThreads();
    }

    void IocpCore::QuitThreads()
    {
        // 스레드마다 끝 신호 하나. 완료 포트는 넣은 순서대로 꺼내므로 그 전에 넣은 완료가 먼저 처리된다.
        // 신호를 못 넣으면 그 스레드가 끝나지 않아 join 이 멈추므로 멈추는 대신 크래시로 드러낸다.
        for (auto i = std::size_t{}; i < _threads.size(); ++i)
        {
            ASSERT(PostQueuedCompletionStatus(ToHandle(_port), 0, QuitKey, nullptr) != FALSE, "끝 신호를 넣지 못함");
        }
        for (auto& thread : _threads)
        {
            thread.join();
        }
        _finished.store(true, std::memory_order_release);
    }

    void IocpCore::Run(const std::size_t index)
    {
        Base::SetCurrentThreadName(std::format("{}-{}", _name, index));
        std::array<OVERLAPPED_ENTRY, BatchSize> entries{};
        for (;;)
        {
            ULONG count{};
            if (GetQueuedCompletionStatusEx(ToHandle(_port), entries.data(), BatchSize, &count, INFINITE, FALSE) ==
                FALSE)
            {
                continue; // INFINITE 라 시간 초과는 없다. 포트가 닫히는 일은 Stop 뒤라 여기 오지 않는다
            }
            auto quits = ULONG{};
            for (auto i = ULONG{}; i < count; ++i)
            {
                const auto& entry = entries[i];
                if (entry.lpCompletionKey == QuitKey)
                {
                    ++quits; // 같은 묶음의 나머지 완료는 마저 처리하고 끝낸다
                    continue;
                }
                if (entry.lpOverlapped == nullptr)
                {
                    continue;
                }
                auto* const operation = reinterpret_cast<IoOperation*>(entry.lpOverlapped);
                // 실패한 I/O 도 완료로 온다. 결과는 OVERLAPPED::Internal(NTSTATUS)에 있다.
                const auto status = static_cast<NTSTATUS>(entry.lpOverlapped->Internal);
                const auto error = status == 0 ? 0u : static_cast<uint32_t>(RtlNtStatusToDosError(status));
                operation->handler(*operation, entry.dwNumberOfBytesTransferred, error);
            }
            if (quits > 0)
            {
                // 한 묶음에 끝 신호를 여러 개 꺼냈으면 하나만 쓰고 나머지는 돌려놓는다(다른 스레드 몫이다).
                // 돌려놓지 않으면 신호를 못 받은 스레드가 남아 Stop 의 join 이 끝나지 않는다.
                for (auto i = ULONG{1}; i < quits; ++i)
                {
                    ASSERT(PostQueuedCompletionStatus(ToHandle(_port), 0, QuitKey, nullptr) != FALSE,
                           "끝 신호를 돌려놓지 못함");
                }
                return;
            }
        }
    }
} // namespace Network
