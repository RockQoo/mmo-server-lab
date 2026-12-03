#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <latch>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "Base/RwLocked.h"

using namespace std::chrono_literals;
using Base::RwLocked;

namespace
{
    struct Counter
    {
        int32_t value{};
        std::string name;
    };
} // namespace

// 읽기 락으로는 const T 로만 보인다(컴파일 검사)
static_assert(std::is_same_v<decltype(*std::declval<const RwLocked<Counter>&>().Read()), const Counter&>);
static_assert(std::is_same_v<decltype(*std::declval<RwLocked<Counter>&>().Write()), Counter&>);

TEST(RwLocked, ForwardsConstructorArguments)
{
    const RwLocked<std::vector<int32_t>> numbers(size_t{3}, 7);
    EXPECT_EQ(numbers.Read()->size(), 3u);
    EXPECT_EQ((*numbers.Read())[2], 7);
}

TEST(RwLocked, WriteThenRead)
{
    RwLocked<Counter> counter;
    counter.Write()->value = 5;
    counter.Write()->name = "five";
    EXPECT_EQ(counter->value, 5); // operator-> 는 읽기
    EXPECT_EQ(counter.Read()->name, "five");
}

// 임시 락 객체는 그 줄이 끝나면 풀린다: 다른 스레드가 바로 쓰기 락을 잡을 수 있다
TEST(RwLocked, TemporaryLockReleasesAtEndOfStatement)
{
    RwLocked<Counter> counter;
    counter.Write()->value = 1;
    std::jthread other([&] { counter.Write()->value = 2; });
    other.join();
    EXPECT_EQ(counter->value, 2);
}

// 읽기는 여러 스레드가 같이 쥔다
TEST(RwLocked, ReadersShareTheLock)
{
    RwLocked<Counter> counter;
    std::latch bothReading{2};
    auto reader = [&]
    {
        const auto view = counter.Read();
        bothReading.arrive_and_wait(); // 둘 다 읽기를 쥐어야 지나간다(공유가 안 되면 여기서 멈춘다)
    };
    std::jthread first(reader);
    std::jthread second(reader);
    first.join();
    second.join();
    SUCCEED();
}

// 쓰기를 쥔 동안 다른 스레드의 읽기는 기다린다
TEST(RwLocked, WriterBlocksReaders)
{
    RwLocked<Counter> counter;
    std::atomic<bool> read{};
    std::jthread reader;
    {
        auto writer = counter.Write();
        reader = std::jthread(
            [&]
            {
                EXPECT_EQ(counter->value, 9); // 쓰기가 끝난 뒤의 값을 본다
                read.store(true);
            });
        std::this_thread::sleep_for(50ms);
        EXPECT_FALSE(read.load());
        writer->value = 9;
    }
    reader.join();
    EXPECT_TRUE(read.load());
}

// 읽기를 쥔 동안 다른 스레드의 쓰기는 기다린다
TEST(RwLocked, ReaderBlocksWriter)
{
    RwLocked<Counter> counter;
    std::atomic<bool> written{};
    std::jthread writer;
    {
        const auto view = counter.Read();
        writer = std::jthread(
            [&]
            {
                counter.Write()->value = 7;
                written.store(true);
            });
        std::this_thread::sleep_for(50ms);
        EXPECT_FALSE(written.load());
        EXPECT_EQ(view->value, 0); // 읽는 동안 값이 바뀌지 않는다
    }
    writer.join();
    EXPECT_EQ(counter->value, 7);
}

// 락을 쥔 채 예외가 나도 풀린다(RAII). 다른 스레드가 다시 잡을 수 있고, 이 스레드의 기록도 비워져 다시 잡을 수 있다
TEST(RwLocked, ReleasesWhenExceptionThrown)
{
    RwLocked<Counter> counter;
    EXPECT_THROW(
        {
            auto writer = counter.Write();
            writer->value = 1;
            throw std::runtime_error("content failed");
        },
        std::runtime_error);
    std::jthread other([&] { counter.Write()->value = 2; });
    other.join();

    // 기록이 남았다면 아래 Read 가 "이미 잡음"으로 보고 실제로 잡지 않아 쓰기가 기다리지 않는다
    std::atomic<bool> written{};
    std::jthread writer;
    {
        const auto view = counter.Read();
        writer = std::jthread(
            [&]
            {
                counter.Write()->value = 3;
                written.store(true);
            });
        std::this_thread::sleep_for(50ms);
        EXPECT_FALSE(written.load());
    }
    writer.join();
    EXPECT_EQ(counter->value, 3);
}

// 같은 스레드에서 다시 잡아도 교착하지 않는다(읽기 안 읽기, 쓰기 안 쓰기, 쓰기 안 읽기)
TEST(RwLocked, NestedLocksOnSameThreadDoNotDeadlock)
{
    RwLocked<Counter> counter;
    {
        const auto outer = counter.Read();
        const auto inner = counter.Read();
        EXPECT_EQ(inner->value, 0);
    }
    {
        auto outer = counter.Write();
        auto inner = counter.Write();
        inner->value = 3;
        EXPECT_EQ(counter->value, 3); // 쓰기 안의 읽기
        EXPECT_EQ(outer->value, 3);
    }
    // 바깥이 풀린 뒤 다른 스레드가 잡을 수 있다(안쪽이 실제로 잡지 않았으므로 한 번만 풀렸다)
    std::jthread other([&] { counter.Write()->value = 4; });
    other.join();
    EXPECT_EQ(counter->value, 4);
}

// 서로 다른 RwLocked 를 겹쳐 잡을 수 있다
TEST(RwLocked, DifferentObjectsNest)
{
    RwLocked<Counter> first;
    RwLocked<Counter> second;
    {
        auto a = first.Write();
        const auto b = second.Read();
        a->value = b->value + 1;
    }
    EXPECT_EQ(first->value, 1);
}

// 여러 스레드가 같이 써도 값이 맞다
TEST(RwLocked, ConcurrentWritesAreExact)
{
    constexpr int32_t Threads{8};
    constexpr int32_t PerThread{10'000};
    RwLocked<Counter> counter;
    std::vector<std::jthread> threads;
    threads.reserve(Threads);
    for (int32_t t = 0; t < Threads; ++t)
    {
        threads.emplace_back(
            [&]
            {
                for (int32_t i = 0; i < PerThread; ++i)
                {
                    ++counter.Write()->value;
                }
            });
    }
    for (auto& thread : threads)
    {
        thread.join();
    }
    EXPECT_EQ(counter->value, Threads * PerThread);
}

// 읽기를 쥔 채 쓰기로 올리면 죽는다(교착을 조용히 넘기지 않는다)
TEST(RwLockedDeathTest, UpgradeFromReadToWriteCrashes)
{
    RwLocked<Counter> counter;
    EXPECT_DEATH(
        {
            const auto view = counter.Read();
            counter.Write()->value = 1;
        },
        "held->uniqueLocked"); // 깨진 조건 글자(ASSERT 가 stderr 에 적는다)
}

namespace
{
    // locks[index..] 를 차례로 겹쳐 읽기 락으로 잡는다
    void NestReads(std::array<RwLocked<int32_t>, Base::Detail::MaxLockDepth + 1>& locks, const size_t index)
    {
        if (index == locks.size())
        {
            return;
        }
        const auto view = locks.at(index).Read();
        NestReads(locks, index + 1);
    }
} // namespace

// 한 스레드에서 MaxLockDepth 보다 깊게 겹쳐 잡으면 죽는다(기록 칸을 넘지 않는다)
TEST(RwLockedDeathTest, TooDeepNestingCrashes)
{
    std::array<RwLocked<int32_t>, Base::Detail::MaxLockDepth + 1> locks;
    EXPECT_DEATH(NestReads(locks, 0), "MaxLockDepth");
}

// 잡은 순서의 거꾸로 풀지 않으면 죽는다(기록이 조용히 틀어지지 않는다)
TEST(RwLockedDeathTest, OutOfOrderReleaseCrashes)
{
    RwLocked<Counter> first;
    RwLocked<Counter> second;
    EXPECT_DEATH(
        {
            // 락 객체는 이동이 안 되지만 new auto(임시) 는 그 자리에 바로 만든다(보장된 복사 생략)
            std::unique_ptr<RwLocked<Counter>::ReadLock> a{new auto(first.Read())};
            std::unique_ptr<RwLocked<Counter>::ReadLock> b{new auto(second.Read())};
            a.reset(); // b 보다 먼저 푼다
        },
        "slot == _top");
}

// 같은 RwLocked 를 겹쳐 쥔 채 바깥을 먼저 풀어도 죽는다. 그대로 두면 mutex 가 실제로 풀려, 아직 남은 안쪽 락이 다른
// 스레드와 경쟁하며 값을 만진다(Codex 리뷰 R1)
TEST(RwLockedDeathTest, ReleasingOuterBeforeReentrantInnerCrashes)
{
    RwLocked<Counter> counter;
    EXPECT_DEATH(
        {
            std::unique_ptr<RwLocked<Counter>::WriteLock> outer{new auto(counter.Write())};
            auto inner = counter.Write();
            outer.reset();
        },
        "slot == _top");
    EXPECT_DEATH(
        {
            std::unique_ptr<RwLocked<Counter>::ReadLock> outer{new auto(counter.Read())};
            const auto inner = counter.Read();
            outer.reset();
        },
        "slot == _top");
}
