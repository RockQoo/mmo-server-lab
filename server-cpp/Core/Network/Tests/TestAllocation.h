#pragma once

#include <chrono>
#include <thread>

// 할당 장치(테스트 실행 파일 전용). TestAllocation.cpp 가 이 실행 파일의 전역 operator new 를 바꾼다. 제품 코드에는
// 주입 지점이 없다. 장치 두 가지가 같은 operator new 를 쓴다(한 실행 파일에 교체는 하나만 둘 수 있다).
//
// 1) 할당 실패: 이 스레드의 다음 operator new 하나가 std::bad_alloc 을 던진다(리뷰 G17).
//
//     EXPECT_THROW({ TestAlloc::FailNextAllocation(); pool.Add(...); }, std::bad_alloc);
//     // 스위치는 EXPECT_THROW 안에서 켠다(매크로가 먼저 만드는 std::string 이 Debug 에서 할당해 스위치를 먹는다).
//
// 2) 할당 붙잡기: 다른 스레드가 어떤 호출 한가운데(할당하는 곳)에 머무는 틈을 확정적으로 만든다(리뷰 G52).
//
//     TestAlloc::HoldNextAllocationOn(iocpThread); // 그 스레드의 다음 operator new 하나가 Release 까지 멈춘다
//     ...                                          // 그 스레드가 할당하게 만든다
//     ASSERT_TRUE(TestAlloc::WaitUntilHeld(10s));  // 멈췄다
//     ...                                          // 틈에서 할 일
//     TestAlloc::Release();
namespace TestAlloc
{
    void FailNextAllocation() noexcept;

    // 스위치가 아직 켜져 있는가(던지기 전에 할당 없이 끝났으면 true). 다음 테스트에 남지 않게 끈다.
    bool ClearFailNextAllocation() noexcept;

    void HoldNextAllocationOn(std::thread::id thread) noexcept;

    // 붙잡은 스레드가 멈추면 true. timeout 안에 멈추지 않으면 false(그때는 붙잡기를 끈다).
    bool WaitUntilHeld(std::chrono::milliseconds timeout) noexcept;

    // 멈춘 스레드를 보내고 붙잡기를 끈다.
    void Release() noexcept;
} // namespace TestAlloc
