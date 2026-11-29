#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <thread>

#include "Messaging/LaneGroupSet.h"

using Messaging::LaneGroupKind;
using Messaging::LaneGroupSet;

// 만든 그룹만 찾을 수 있고, 같은 종류는 늘 같은 그룹이다.
TEST(LaneGroupSet, FindsOnlyAddedKinds)
{
    LaneGroupSet groups;
    auto& basic = groups.Add(LaneGroupKind::Basic, 2);
    EXPECT_EQ(basic.Count(), 2u);
    EXPECT_EQ(groups.Find(LaneGroupKind::Basic), &basic);
    EXPECT_EQ(&groups.Get(LaneGroupKind::Basic), &basic);
    EXPECT_EQ(groups.Find(LaneGroupKind::Db), nullptr);
    EXPECT_EQ(groups.Find(LaneGroupKind::None), nullptr);
}

// 그룹의 Lane 에 넣은 일이 돈다.
TEST(LaneGroupSet, RunsPostedJobs)
{
    LaneGroupSet groups;
    groups.Add(LaneGroupKind::Basic, 2);
    std::promise<void> ran;
    ASSERT_TRUE(groups.Get(LaneGroupKind::Basic).LaneFor(uint64_t{7}).Post([&ran] { ran.set_value(); }));
    EXPECT_EQ(ran.get_future().wait_for(std::chrono::seconds{5}), std::future_status::ready);
}

// 선언 순서(Network 다음 Basic)로 멈춘다. Basic 의 일이 Network 에 계속 넣다가 Network 가 먼저 멈춰 거절되는 것을
// 본 뒤에야 끝난다. 순서가 반대면(Basic 먼저) Basic 의 Stop 이 그 일을 기다리는 동안 Network 는 멈추지 않아
// 거절을 끝내 못 보고 시간 초과로 실패한다.
TEST(LaneGroupSet, StopsInDeclarationOrder)
{
    std::atomic<bool> sawNetworkStopped{false};
    {
        LaneGroupSet groups;
        auto& network = groups.Add(LaneGroupKind::Network, 1);
        auto& basic = groups.Add(LaneGroupKind::Basic, 1);
        std::promise<void> started;
        ASSERT_TRUE(basic.At(0).Post(
            [&]
            {
                started.set_value();
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
                while (std::chrono::steady_clock::now() < deadline)
                {
                    if (!network.At(0).Post([] {}))
                    {
                        sawNetworkStopped.store(true);
                        return;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds{1});
                }
            }));
        started.get_future().wait();
        groups.Stop();
        groups.Stop(); // 두 번 불러도 된다(소멸자도 한 번 더 부른다)
    }
    EXPECT_TRUE(sawNetworkStopped.load());
}

// 멈춘 뒤에도 그룹 객체는 남아 있어 Post 가 false 를 돌려준다(해제는 소멸자에서).
TEST(LaneGroupSet, PostAfterStopReturnsFalse)
{
    LaneGroupSet groups;
    auto& basic = groups.Add(LaneGroupKind::Basic, 1);
    groups.Stop();
    EXPECT_FALSE(basic.At(0).Post([] {}));
}
