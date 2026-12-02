#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <thread>
#include <vector>

#include "Messaging/Lane.h"
#include "Messaging/LaneGroup.h"
#include "Messaging/LaneGroupSet.h"
#include "Messaging/WorkerPool.h"

using Messaging::Lane;
using Messaging::LaneGroup;
using Messaging::LaneGroupKind;
using Messaging::LaneGroupSet;
using Messaging::WorkerPool;

// 풀 Lane 에 넣은 일이 일꾼에서 돌고, 그동안 IsInLane 이 true 다(밖에서는 false).
TEST(WorkerPool, RunsJobInLane)
{
    WorkerPool pool("Test", 2);
    {
        Lane lane("Pooled", pool);
        std::promise<bool> inLane;
        ASSERT_TRUE(lane.Post([&] { inLane.set_value(lane.IsInLane()); }));
        auto future = inLane.get_future();
        ASSERT_EQ(future.wait_for(std::chrono::seconds{5}), std::future_status::ready);
        EXPECT_TRUE(future.get());
        EXPECT_FALSE(lane.IsInLane());
    }
}

// 생산자 여럿이 Lane 여럿에 섞어 넣어도, 같은 생산자가 같은 Lane 에 넣은 일은 넣은 순서대로 돌고, 같은 Lane 은 한 번에
// 일꾼 하나에서만 돈다(Lane 마다 "지금 도는 수"가 1 을 넘지 않는다).
TEST(WorkerPool, KeepsOrderAndNeverOverlapsPerLane)
{
    constexpr std::size_t Lanes = 8;
    constexpr std::size_t Producers = 4;
    constexpr int32_t PerProducer = 20000;
    WorkerPool pool("Test", 4);
    std::atomic<bool> overlapped{false};
    std::atomic<bool> outOfOrder{false};
    std::array<std::atomic<int32_t>, Lanes> running{};
    // last[lane][producer]: 그 Lane 에서만 만지므로 원자 변수가 아니어도 된다(겹치지 않는 것을 같이 확인한다)
    std::array<std::array<int32_t, Producers>, Lanes> last{};
    for (auto& row : last)
    {
        row.fill(-1);
    }
    {
        LaneGroup group("Pooled", Lanes, pool);
        std::vector<std::jthread> producers;
        for (auto p = std::size_t{0}; p < Producers; ++p)
        {
            producers.emplace_back(
                [&, p]
                {
                    for (auto i = int32_t{0}; i < PerProducer; ++i)
                    {
                        const auto index = static_cast<std::size_t>(i) % Lanes;
                        ASSERT_TRUE(group.At(index).Post(
                            [&, p, i, index]
                            {
                                if (running[index].fetch_add(1) != 0)
                                {
                                    overlapped = true;
                                }
                                if (last[index][p] >= i)
                                {
                                    outOfOrder = true;
                                }
                                last[index][p] = i;
                                running[index].fetch_sub(1);
                            }));
                    }
                });
        }
        producers.clear(); // 생산자가 다 넣을 때까지 기다린다
        group.Stop();      // 넣은 일을 다 돌린 뒤 돌아온다
    }
    EXPECT_FALSE(overlapped.load());
    EXPECT_FALSE(outOfOrder.load());
    // 모든 일이 돌았다: Lane l 의 마지막 값은 i % Lanes == l 인 가장 큰 i(PerProducer 는 Lanes 의 배수)
    for (auto l = std::size_t{0}; l < Lanes; ++l)
    {
        for (const auto value : last[l])
        {
            EXPECT_EQ(value, PerProducer - static_cast<int32_t>(Lanes) + static_cast<int32_t>(l));
        }
    }
}

// Stop 은 이미 넣은 일을 모두 돌린 뒤 돌아오고, 그 뒤의 Post 는 false 다.
TEST(WorkerPool, LaneStopDrainsPendingJobs)
{
    WorkerPool pool("Test", 2);
    std::atomic<int32_t> done{0};
    Lane lane("Pooled", pool);
    for (auto i = int32_t{0}; i < 100; ++i)
    {
        ASSERT_TRUE(lane.Post(
            [&done]
            {
                std::this_thread::sleep_for(std::chrono::microseconds{100});
                done.fetch_add(1);
            }));
    }
    lane.Stop();
    EXPECT_EQ(done.load(), 100);
    EXPECT_FALSE(lane.Post([] {}));
}

// 일이 자기 Lane 에 다시 넣으면(묶음 도는 중) 그 일도 돈다(묶음이 끝나면 줄 뒤에 다시 선다).
TEST(WorkerPool, JobCanPostToOwnLane)
{
    WorkerPool pool("Test", 1);
    std::promise<void> second;
    Lane lane("Pooled", pool);
    ASSERT_TRUE(lane.Post([&] { ASSERT_TRUE(lane.Post([&] { second.set_value(); })); }));
    EXPECT_EQ(second.get_future().wait_for(std::chrono::seconds{5}), std::future_status::ready);
}

// LaneGroupSet: 풀 그룹 둘이 일꾼 묶음 하나를 같이 쓰고, 그룹 사이로 넘긴 일도 돈다. 멈출 때 그룹 → 풀 순서.
TEST(WorkerPool, LaneGroupSetPooledGroupsShareWorkers)
{
    LaneGroupSet groups(2);
    auto& network = groups.AddPooled(LaneGroupKind::Network, 4);
    auto& basic = groups.AddPooled(LaneGroupKind::Basic, 4);
    std::atomic<int32_t> back{0};
    constexpr int32_t Count = 10000;
    for (auto i = int32_t{0}; i < Count; ++i)
    {
        const auto key = static_cast<uint64_t>(i);
        ASSERT_TRUE(network.LaneFor(key).Post(
            [&, key]
            {
                static_cast<void>(basic.LaneFor(key).Post(
                    [&, key] { static_cast<void>(network.LaneFor(key).Post([&] { back.fetch_add(1); })); }));
            }));
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (back.load() < Count && std::chrono::steady_clock::now() < until)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    EXPECT_EQ(back.load(), Count);
    groups.Stop();
}

// 쉬던 풀에 Lane 여러 개의 일을 한꺼번에 넣으면 일꾼 여럿이 동시에 돌린다: 일 4개가 서로를 기다려야 끝나므로, 일꾼
// 하나가 차례로 돌면 시간 안에 만나지 못한다(Codex 리뷰 R1: 돌며 기다리는 일꾼이 있어도 남은 Lane 은 더 깨운다).
TEST(WorkerPool, IdlePoolRunsBurstOfLanesInParallel)
{
    constexpr int32_t Lanes = 4;
    WorkerPool pool("Test", Lanes);
    std::this_thread::sleep_for(std::chrono::milliseconds{50}); // 일꾼들이 잠들 때까지
    std::atomic<int32_t> arrived{0};
    std::atomic<int32_t> met{0};
    {
        LaneGroup group("Pooled", Lanes, pool);
        for (auto i = std::size_t{0}; i < static_cast<std::size_t>(Lanes); ++i)
        {
            ASSERT_TRUE(group.At(i).Post(
                [&]
                {
                    arrived.fetch_add(1);
                    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{2};
                    while (arrived.load() < Lanes && std::chrono::steady_clock::now() < until)
                    {
                        std::this_thread::yield();
                    }
                    if (arrived.load() == Lanes)
                    {
                        met.fetch_add(1);
                    }
                }));
        }
        group.Stop();
    }
    EXPECT_EQ(met.load(), Lanes);
}

// 기다려도 되는 곳: 같은 풀의 다른 Lane 안에서는 false(그 Lane 을 기다리면 교착할 수 있다), 다른 풀·전용 Lane·바깥은
// true
TEST(WorkerPool, CanWaitFromHereIsFalseInSamePool)
{
    WorkerPool pool("Test", 1);
    WorkerPool otherPool("Other", 1);
    {
        Lane target("Target", pool);
        Lane samePool("Same", pool);
        Lane otherPooled("OtherPooled", otherPool);
        Lane dedicated("Dedicated");
        EXPECT_TRUE(target.CanWaitFromHere());

        const auto askFrom = [&target](Lane& from)
        {
            std::promise<bool> answer;
            auto future = answer.get_future();
            EXPECT_TRUE(from.Post([&] { answer.set_value(target.CanWaitFromHere()); }));
            EXPECT_EQ(future.wait_for(std::chrono::seconds{5}), std::future_status::ready);
            return future.get();
        };
        EXPECT_FALSE(askFrom(target));
        EXPECT_FALSE(askFrom(samePool));
        EXPECT_TRUE(askFrom(otherPooled));
        EXPECT_TRUE(askFrom(dedicated));
    }
}

// 리뷰 G53: 풀을 먼저 멈춘 뒤 그 풀 Lane 에 넣으면(멈추는 순서를 어김) 그 자리에서 ASSERT 로 끝난다. 전에는 Post 가
// true 를 돌려주고 꺼낼 일꾼이 없어 그 Lane 의 Stop 이 영원히 기다렸다.
TEST(WorkerPoolDeathTest, PostToLaneOfStoppedPoolCrashes)
{
    EXPECT_DEATH(
        {
            WorkerPool pool("Test", 1);
            Lane lane("Pooled", pool);
            pool.Stop();
            static_cast<void>(lane.Post([] {}));
        },
        "stopped WorkerPool");
}
