#pragma once

// 할당 실패 주입(테스트 실행 파일 전용). TestAllocation.cpp 가 이 실행 파일의 전역 operator new 를 바꾼다. 제품
// 코드에는 주입 지점이 없다.
//
//     EXPECT_THROW({ TestAlloc::FailNextAllocation(); pool.Add(...); }, std::bad_alloc);
//     // 이 스레드의 다음 operator new 하나가 std::bad_alloc 을 던진다. 스위치는 EXPECT_THROW 안에서 켠다(매크로가
//     // 먼저 만드는 std::string 이 Debug 에서 할당해 스위치를 먹는다).
namespace TestAlloc
{
    void FailNextAllocation() noexcept;

    // 스위치가 아직 켜져 있는가(던지기 전에 할당 없이 끝났으면 true). 다음 테스트에 남지 않게 끈다.
    bool ClearFailNextAllocation() noexcept;
} // namespace TestAlloc
