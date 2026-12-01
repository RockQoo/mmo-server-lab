#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <future>
#include <latch>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Messaging/Lane.h"
#include "Messaging/WorkerPool.h"

using Messaging::Lane;

// Stop()이 스레드를 join하므로, Stop() 뒤에는 일이 쓴 값을 락 없이 읽어도 된다.

TEST(Lane, RunsJobsInPostedOrder)
{
    std::vector<int32_t> order;
    Lane lane;
    for (auto i = int32_t{0}; i < 1000; ++i)
    {
        ASSERT_TRUE(lane.Post([&order, i] { order.push_back(i); }));
    }
    lane.Stop();

    ASSERT_EQ(order.size(), 1000U);
    for (auto i = int32_t{0}; i < 1000; ++i)
    {
        EXPECT_EQ(order[static_cast<std::size_t>(i)], i);
    }
}

TEST(Lane, RunsOnItsOwnThread)
{
    auto inLane = false;
    std::thread::id jobThread;
    Lane lane;
    ASSERT_TRUE(lane.Post(
        [&]
        {
            inLane = lane.IsInLane();
            jobThread = std::this_thread::get_id();
        }));
    lane.Stop();

    EXPECT_TRUE(inLane);
    EXPECT_FALSE(lane.IsInLane());
    EXPECT_NE(jobThread, std::this_thread::get_id());
}

// 다른 Lane의 일 안에서는 false. 멈춘 Lane의 스레드 ID를 새 Lane이 다시 받아도 마찬가지다.
TEST(Lane, IsInLaneIsFalseInOtherLane)
{
    Lane first;
    first.Stop();
    for (auto i = int32_t{0}; i < 20; ++i) // ID 재사용이 일어날 기회를 여러 번 준다
    {
        auto inFirst = true;
        Lane other;
        ASSERT_TRUE(other.Post([&] { inFirst = first.IsInLane(); }));
        other.Stop();
        EXPECT_FALSE(inFirst);
    }
}

// 여러 스레드가 동시에 넣어도 하나도 잃지 않고, 같은 생산자가 넣은 일끼리는 순서가 지켜진다.
TEST(Lane, KeepsOrderPerProducer)
{
    constexpr auto Producers = int32_t{4};
    constexpr auto PerProducer = int32_t{10000};
    std::vector<std::pair<int32_t, int32_t>> seen; // (생산자, 순번). Lane 스레드만 쓴다
    {
        Lane lane;
        std::vector<std::jthread> threads;
        for (auto p = int32_t{0}; p < Producers; ++p)
        {
            threads.emplace_back(
                [&lane, &seen, p]
                {
                    for (auto n = int32_t{0}; n < PerProducer; ++n)
                    {
                        // Post는 Stop 전이라 실패하지 않는다. 실패하면 아래 개수 확인에서 드러난다.
                        static_cast<void>(lane.Post([&seen, p, n] { seen.emplace_back(p, n); }));
                    }
                });
        }
        threads.clear(); // 생산자 join
    } // Lane 소멸 = Stop: 남은 일 처리 후 join

    ASSERT_EQ(seen.size(), static_cast<std::size_t>(Producers * PerProducer));
    std::vector<int32_t> next(Producers, 0);
    for (const auto& [p, n] : seen)
    {
        ASSERT_EQ(n, next[static_cast<std::size_t>(p)]) << "producer " << p;
        ++next[static_cast<std::size_t>(p)];
    }
}

// 멈출 때 이미 넣은 일은 버리지 않는다.
TEST(Lane, StopRunsRemainingJobs)
{
    std::atomic<int32_t> done{};
    {
        Lane lane;
        for (auto i = int32_t{0}; i < 100; ++i)
        {
            ASSERT_TRUE(lane.Post([&done] { ++done; }));
        }
    }
    EXPECT_EQ(done.load(), 100);
}

// 일 안에서 자기 Lane에 다음 일을 넣을 수 있다(락을 잡은 채 일을 돌리지 않으므로 막히지 않는다).
TEST(Lane, JobCanPostToItsOwnLane)
{
    std::promise<bool> second;
    Lane lane;
    ASSERT_TRUE(lane.Post(
        [&]
        {
            const auto posted = lane.Post([&second, &lane] { second.set_value(lane.IsInLane()); });
            EXPECT_TRUE(posted);
        }));

    EXPECT_TRUE(second.get_future().get());
}

TEST(Lane, RejectsAfterStop)
{
    Lane lane;
    lane.Stop();
    lane.Stop(); // 두 번 불러도 된다

    EXPECT_FALSE(lane.Post([] {}));
}

// 여러 스레드가 동시에 Stop 해도 같은 스레드를 두 번 join 하지 않고, 넣은 일은 모두 처리된다
TEST(Lane, ConcurrentStopIsSafe)
{
    constexpr auto Rounds = int32_t{50};
    constexpr auto Stoppers = int32_t{4};
    for (auto round = int32_t{0}; round < Rounds; ++round)
    {
        Lane lane;
        auto ran = int32_t{0}; // Lane 스레드만 쓴다. Stop(join) 뒤에 읽는다
        for (auto i = int32_t{0}; i < 100; ++i)
        {
            ASSERT_TRUE(lane.Post([&ran] { ++ran; }));
        }
        std::latch start{Stoppers};
        std::vector<std::jthread> stoppers;
        stoppers.reserve(Stoppers);
        for (auto i = int32_t{0}; i < Stoppers; ++i)
        {
            stoppers.emplace_back(
                [&]
                {
                    start.arrive_and_wait();
                    lane.Stop();
                });
        }
        stoppers.clear(); // 모두 join

        EXPECT_EQ(ran, 100);
        EXPECT_FALSE(lane.Post([] {}));
    }
}

TEST(Lane, RejectsEmptyJob)
{
    Lane lane;
    EXPECT_FALSE(lane.Post(Lane::Job{}));
}

TEST(LaneDeathTest, StopFromOwnThreadCrashes)
{
    EXPECT_DEATH(
        {
            Lane lane;
            static_cast<void>(lane.Post([&lane] { lane.Stop(); }));
            lane.Stop();
        },
        "own thread");
}

namespace
{
    // 리뷰 G19: 두 스레드가 번갈아 넣는다. 앞 Post 가 돌아온 것을 신호로 다음 스레드가 넣으므로, Lane 이 Post 가 끝난
    // 순서대로 돌리면 0, 1, 2 ... 순서로 돈다(결정 003: 넣은 스레드가 달라도 그 순서). 첫 일이 Lane 을 막아 두어 일이
    // 줄에 쌓인 상태에서 섞인다. 돈 순서를 돌려준다.
    std::vector<int32_t> PostAlternatelyFromTwoThreads(Lane& lane, const int32_t total)
    {
        std::vector<int32_t> seen; // Lane 의 일만 쓴다. Stop 뒤에 읽는다
        seen.reserve(static_cast<std::size_t>(total));
        std::promise<void> gate;
        auto opened = gate.get_future().share();
        EXPECT_TRUE(lane.Post([opened] { opened.wait(); }));
        std::atomic<int32_t> turn{0}; // 다음에 넣을 순번. 짝수는 생산자 0, 홀수는 생산자 1
        std::atomic<bool> allPosted{true};
        {
            std::vector<std::jthread> producers;
            for (auto p = int32_t{0}; p < 2; ++p)
            {
                producers.emplace_back(
                    [&, p]
                    {
                        for (auto n = p; n < total; n += 2)
                        {
                            while (turn.load(std::memory_order_acquire) != n)
                            {
                                std::this_thread::yield();
                            }
                            if (!lane.Post([&seen, n] { seen.push_back(n); }))
                            {
                                allPosted = false;
                            }
                            turn.store(n + 1, std::memory_order_release); // Post 가 돌아온 뒤에 다른 생산자 차례
                        }
                    });
            }
        } // 생산자 join
        gate.set_value();
        lane.Stop();
        EXPECT_TRUE(allPosted.load());
        return seen;
    }
} // namespace

// 리뷰 G19: 한 생산자의 Post 가 돌아온 뒤 다른 생산자가 넣은 일은 그 뒤에 돈다(전용 스레드 Lane)
TEST(Lane, KeepsOrderAcrossProducers)
{
    constexpr auto Total = int32_t{2000};
    Lane lane;
    const auto seen = PostAlternatelyFromTwoThreads(lane, Total);

    ASSERT_EQ(seen.size(), static_cast<std::size_t>(Total));
    for (auto i = int32_t{0}; i < Total; ++i)
    {
        ASSERT_EQ(seen[static_cast<std::size_t>(i)], i);
    }
}

// 리뷰 G19: 풀 Lane 도 같다(묶음마다 다른 일꾼에서 돌아도 Post 가 끝난 순서대로)
TEST(Lane, PooledKeepsOrderAcrossProducers)
{
    constexpr auto Total = int32_t{2000};
    Messaging::WorkerPool pool("Test", 2);
    Lane lane("Pooled", pool);
    const auto seen = PostAlternatelyFromTwoThreads(lane, Total);

    ASSERT_EQ(seen.size(), static_cast<std::size_t>(Total));
    for (auto i = int32_t{0}; i < Total; ++i)
    {
        ASSERT_EQ(seen[static_cast<std::size_t>(i)], i);
    }
}

// 리뷰 G54: 풀 Lane 의 Stop 경로. 생산자 둘이 계속 넣고(일 일부는 자기 Lane 에 다시 넣어
// 묶음 사이 다시 줄에 서는 경로를 탄다) 그동안 여러 스레드가 동시에 Stop 하고, Stop 이 돌아오면
// 바로 Lane 을 지운다. 받아 준 일(Post 가 true)은 모두 돌아야 하고, 멈추거나 지운 Lane 을 건드리면
// 안 된다. 멈추면 실패로 끝나게 본문을 따로 돌려 시간 제한을 둔다(멈추면 풀을 지울 수 없으므로
// 일부러 지우지 않는다).
TEST(Lane, PooledConcurrentStopWhileRunningAndDestroy)
{
    constexpr auto Rounds = int32_t{200};
    constexpr auto Producers = int32_t{2};
    constexpr auto Stoppers = int32_t{3};
    auto* pool = new Messaging::WorkerPool("Test", 2);
    auto result = std::make_shared<std::promise<std::string>>();
    auto future = result->get_future();
    std::thread{[pool, result]
                {
                    for (auto round = int32_t{0}; round < Rounds; ++round)
                    {
                        std::atomic<int32_t> accepted{0};
                        std::atomic<int32_t> ran{0};
                        auto lane = std::make_unique<Lane>("Pooled", *pool);
                        std::latch start{Producers + Stoppers};
                        {
                            std::vector<std::jthread> threads;
                            for (auto p = int32_t{0}; p < Producers; ++p)
                            {
                                threads.emplace_back(
                                    [&]
                                    {
                                        start.arrive_and_wait();
                                        for (auto n = int32_t{0};; ++n)
                                        {
                                            auto* const target = lane.get();
                                            const auto posted = target->Post(
                                                [&, target, n]
                                                {
                                                    ran.fetch_add(1);
                                                    if (n % 4 == 0 && target->Post([&ran] { ran.fetch_add(1); }))
                                                    {
                                                        accepted.fetch_add(1);
                                                    }
                                                });
                                            if (!posted)
                                            {
                                                break;
                                            }
                                            accepted.fetch_add(1);
                                        }
                                    });
                            }
                            for (auto s = int32_t{0}; s < Stoppers; ++s)
                            {
                                threads.emplace_back(
                                    [&]
                                    {
                                        start.arrive_and_wait();
                                        std::this_thread::sleep_for(std::chrono::microseconds{200});
                                        lane->Stop();
                                    });
                            }
                        } // 모두 join: 모든 Stop 이 돌아왔고 생산자는 false 를 받고 끝남
                        if (ran.load() != accepted.load())
                        {
                            result->set_value(
                                std::format("round {}: ran {} != accepted {}", round, ran.load(), accepted.load()));
                            return;
                        }
                        lane.reset(); // Stop 직후 바로 지운다
                    }
                    result->set_value("");
                }}
        .detach();
    const auto finished = future.wait_for(std::chrono::seconds{30}) == std::future_status::ready;

    ASSERT_TRUE(finished) << "30초 안에 끝나지 않음(Stop 이 멈춤)";
    EXPECT_EQ(future.get(), "");
    delete pool;
}
