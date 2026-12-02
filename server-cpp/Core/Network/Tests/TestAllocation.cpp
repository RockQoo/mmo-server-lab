#include "Network/Tests/TestAllocation.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <new>
#include <thread>
#include <utility>

namespace
{
    thread_local bool t_failNextAllocation{}; // 스레드마다 따로: 다른 스레드(IOCP·Lane)의 할당은 실패하지 않는다

    // 붙잡기는 모든 스레드의 할당이 보는 값이라 원자 변수. 켜져 있지 않으면 할당마다 한 번 읽기만 한다.
    std::atomic<bool> g_sArmed{};
    std::atomic<std::thread::id> g_sTarget{};
    std::atomic<bool> g_sHeld{};
    std::atomic<bool> g_sReleased{};

    void HoldIfTarget() noexcept
    {
        if (!g_sArmed.load(std::memory_order_acquire) ||
            std::this_thread::get_id() != g_sTarget.load(std::memory_order_relaxed))
        {
            return;
        }
        if (!g_sArmed.exchange(false, std::memory_order_acq_rel))
        {
            return; // 한 번만 붙잡는다
        }
        g_sHeld.store(true, std::memory_order_release);
        while (!g_sReleased.load(std::memory_order_acquire))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{1}); // 할당하지 않는다
        }
    }
} // namespace

namespace TestAlloc
{
    void FailNextAllocation() noexcept
    {
        t_failNextAllocation = true;
    }

    bool ClearFailNextAllocation() noexcept
    {
        return std::exchange(t_failNextAllocation, false);
    }

    void HoldNextAllocationOn(const std::thread::id thread) noexcept
    {
        g_sHeld.store(false);
        g_sReleased.store(false);
        g_sTarget.store(thread, std::memory_order_relaxed);
        g_sArmed.store(true, std::memory_order_release);
    }

    bool WaitUntilHeld(const std::chrono::milliseconds timeout) noexcept
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!g_sHeld.load(std::memory_order_acquire))
        {
            if (std::chrono::steady_clock::now() > deadline)
            {
                g_sArmed.store(false);
                return g_sHeld.load(std::memory_order_acquire); // 끄는 사이에 붙잡혔을 수 있다
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        return true;
    }

    void Release() noexcept
    {
        g_sArmed.store(false);
        g_sReleased.store(true, std::memory_order_release);
    }
} // namespace TestAlloc

// 이 실행 파일의 전역 operator new·delete 를 바꾼다(표준이 허락하는 교체). 장치가 꺼져 있으면 기본과 같이 malloc·free
// 를 쓴다. 배열 new·nothrow new 는 MSVC 기본 구현이 이 operator new 를 부른다. 정렬 new 는 바꾸지 않는다.
_Ret_notnull_ _Post_writable_byte_size_(size) void* operator new(std::size_t size) // SAL: 표준 선언과 맞춤(C28251)
{
    if (std::exchange(t_failNextAllocation, false))
    {
        throw std::bad_alloc{};
    }
    HoldIfTarget();
    if (void* p = std::malloc(size == 0 ? 1 : size))
    {
        return p;
    }
    throw std::bad_alloc{};
}

void operator delete(void* p) noexcept
{
    std::free(p);
}

void operator delete(void* p, std::size_t /*size*/) noexcept
{
    std::free(p);
}
