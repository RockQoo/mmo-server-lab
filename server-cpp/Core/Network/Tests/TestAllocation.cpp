#include "Network/Tests/TestAllocation.h"

#include <cstddef>
#include <cstdlib>
#include <new>
#include <utility>

namespace
{
    thread_local bool t_failNextAllocation{}; // 스레드마다 따로: 다른 스레드(IOCP·Lane)의 할당은 실패하지 않는다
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
} // namespace TestAlloc

// 이 실행 파일의 전역 operator new·delete 를 바꾼다(표준이 허락하는 교체). 스위치가 꺼져 있으면 기본과 같이
// malloc·free 를 쓴다. 배열 new·nothrow new 는 MSVC 기본 구현이 이 operator new 를 부른다. 정렬 new 는 바꾸지 않는다.
_Ret_notnull_ _Post_writable_byte_size_(size) void* operator new(std::size_t size) // SAL: 표준 선언과 맞춤(C28251)
{
    if (std::exchange(t_failNextAllocation, false))
    {
        throw std::bad_alloc{};
    }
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
