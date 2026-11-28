#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <set>
#include <thread>
#include <type_traits>
#include <vector>

#include "Network/IoEngine.h"
#include "Network/IocpCore.h"

// 서버가 쓰는 이름은 컴파일할 때 고른 구현의 별칭이다(Windows = IocpCore, 비용 0).
static_assert(std::is_same_v<Network::IoEngine, Network::IocpCore>);

using Network::IocpCore;
using Network::IoOperation;

namespace
{
    // 완료를 센다. owner 로 이 구조체를 넘긴다.
    struct Counter
    {
        Counter() = default;
        Counter(const Counter&) = delete;
        Counter& operator=(const Counter&) = delete;
        Counter(Counter&&) = delete;
        Counter& operator=(Counter&&) = delete;
        ~Counter() = default;
        std::atomic<uint64_t> calls{};
        std::atomic<uint64_t> bytes{};
        std::mutex mutex;
        std::set<std::thread::id> threads; // 처리한 스레드
    };

    void Count(IoOperation& operation, const uint32_t bytes, const uint32_t error)
    {
        auto& counter = *static_cast<Counter*>(operation.owner);
        EXPECT_EQ(error, 0u);
        counter.bytes.fetch_add(bytes, std::memory_order_relaxed);
        {
            const std::scoped_lock lock{counter.mutex};
            counter.threads.insert(std::this_thread::get_id());
        }
        counter.calls.fetch_add(1, std::memory_order_release);
    }
} // namespace

TEST(IocpCore, CallsHandlerOnIocpThreadWithBytes)
{
    Counter counter;
    {
        IocpCore iocp("TestIocp", 2);
        EXPECT_EQ(iocp.ThreadCount(), 2u);
        IoOperation operation(&Count, &counter);
        ASSERT_TRUE(iocp.Post(operation, 123));
        iocp.Stop(); // 그 전에 넣은 완료는 처리하고 끝난다
    }
    EXPECT_EQ(counter.calls.load(), 1u);
    EXPECT_EQ(counter.bytes.load(), 123u);
    EXPECT_FALSE(counter.threads.contains(std::this_thread::get_id()));
}

// 여러 스레드가 많이 넣어도 하나도 빠지거나 두 번 불리지 않는다. Stop 전에 넣은 것은 다 처리된다.
TEST(IocpCore, ProcessesEveryPostBeforeStop)
{
    constexpr auto Producers = std::size_t{4};
    constexpr auto PerProducer = std::size_t{5'000};
    Counter counter;
    std::vector<IoOperation> operations(Producers * PerProducer, IoOperation(&Count, &counter));
    {
        IocpCore iocp("TestIocp", 4);
        std::vector<std::jthread> producers;
        for (auto p = std::size_t{}; p < Producers; ++p)
        {
            producers.emplace_back(
                [&, p]
                {
                    for (auto i = std::size_t{}; i < PerProducer; ++i)
                    {
                        EXPECT_TRUE(iocp.Post(operations[(p * PerProducer) + i], 1));
                    }
                });
        }
        producers.clear(); // 모두 넣을 때까지 기다린다
        iocp.Stop();
        EXPECT_LE(counter.threads.size(), 4u);
    }
    EXPECT_EQ(counter.calls.load(), Producers * PerProducer);
    EXPECT_EQ(counter.bytes.load(), Producers * PerProducer);
}

// 스레드 하나가 끝 신호를 여러 개 꺼내도(한 번에 최대 64개) 모든 스레드가 끝난다. 스레드가 많을수록 잘 일어난다.
TEST(IocpCore, StopFinishesManyThreads)
{
    for (auto round = int32_t{}; round < 20; ++round)
    {
        IocpCore iocp("TestIocp", 16);
        iocp.Stop();
    }
}

TEST(IocpCore, StopTwiceAndConcurrentlyIsSafe)
{
    IocpCore iocp("TestIocp", 4);
    {
        std::jthread a{[&] { iocp.Stop(); }};
        std::jthread b{[&] { iocp.Stop(); }};
    }
    iocp.Stop();
    Counter counter;
    IoOperation operation(&Count, &counter);
    EXPECT_FALSE(iocp.Post(operation, 1)); // 멈춘 뒤에는 넣지 않는다
    EXPECT_EQ(counter.calls.load(), 0u);
}

// handler 안에서 다시 Post 해도 된다(IOCP 스레드에서 다음 일 넘기기).
TEST(IocpCore, HandlerCanPostAgain)
{
    struct Chain
    {
        Chain() = default;
        Chain(const Chain&) = delete;
        Chain& operator=(const Chain&) = delete;
        Chain(Chain&&) = delete;
        Chain& operator=(Chain&&) = delete;
        ~Chain() = default;
        IocpCore* iocp{};
        std::atomic<int32_t> left{10};
        std::atomic<bool> done{};
    };
    Chain chain;
    {
        IocpCore iocp("TestIocp", 2);
        chain.iocp = &iocp;
        constexpr IoOperation::Handler Again = [](IoOperation& op, uint32_t, uint32_t)
        {
            auto& c = *static_cast<Chain*>(op.owner);
            if (c.left.fetch_sub(1) > 1)
            {
                c.iocp->Post(op, 0);
            }
            else
            {
                c.done.store(true);
                c.done.notify_one();
            }
        };
        IoOperation operation(Again, &chain);
        ASSERT_TRUE(iocp.Post(operation, 0));
        chain.done.wait(false);
    }
    EXPECT_EQ(chain.left.load(), 0);
}
