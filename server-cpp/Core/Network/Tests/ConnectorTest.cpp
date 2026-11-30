#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "Messaging/Lane.h"
#include "Network/Connector.h"
#include "Network/IoEngine.h"
#include "Network/Listener.h"
#include "Network/Socket.h"
#include "Scheduling/Scheduler.h"

using namespace std::chrono_literals;
using Network::Connector;
using Network::IoEngine;
using Network::Listener;
using Network::Socket;

namespace
{
    // 받은(또는 연결된) 소켓을 모아 둔다. 핸들러는 IOCP 스레드에서 불린다.
    struct Sockets
    {
        Sockets() = default;
        Sockets(const Sockets&) = delete;
        Sockets& operator=(const Sockets&) = delete;
        Sockets(Sockets&&) = delete;
        Sockets& operator=(Sockets&&) = delete;
        ~Sockets() = default;

        std::mutex mutex;
        std::vector<Socket> sockets;
        std::atomic<uint32_t> count{};

        std::move_only_function<void(Socket)> Handler()
        {
            return [this](Socket socket)
            {
                {
                    const std::scoped_lock lock{mutex};
                    sockets.push_back(std::move(socket));
                }
                count.fetch_add(1, std::memory_order_release);
            };
        }
    };

    // 조건이 참이 될 때까지 기다린다(최대 timeout). 참이 되면 true.
    bool WaitUntil(const std::function<bool()>& condition, const std::chrono::milliseconds timeout = 10s)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!condition())
        {
            if (std::chrono::steady_clock::now() > deadline)
            {
                return false;
            }
            std::this_thread::sleep_for(5ms);
        }
        return true;
    }

    // 지금 비어 있는 포트 하나(잠깐 열었다 닫는다)
    uint16_t FreePort(IoEngine& engine)
    {
        auto listener = Listener::Open(engine, "127.0.0.1", 0, [](Socket) {});
        EXPECT_TRUE(listener.has_value());
        return listener ? (*listener)->Port() : uint16_t{};
    }
} // namespace

// 선언 순서: 엔진 → Lane → Scheduler → (Listener) → Connector. 소멸은 거꾸로라 Connector 가 먼저 멈춘다(규칙).

TEST(Connector, ConnectsToListener)
{
    IoEngine engine("TestIocp", 2);
    Messaging::Lane lane("Retry");
    Scheduling::Scheduler scheduler("TestScheduler");
    Sockets accepted;
    auto listener = Listener::Open(engine, "127.0.0.1", 0, accepted.Handler());
    ASSERT_TRUE(listener.has_value()) << listener.error();

    Sockets connected;
    auto connector = Connector::Start(engine, scheduler, lane, "127.0.0.1", (*listener)->Port(), connected.Handler());
    ASSERT_TRUE(connector.has_value()) << connector.error();

    EXPECT_TRUE(WaitUntil([&] { return connected.count.load() == 1 && accepted.count.load() == 1; }));
    EXPECT_EQ((*connector)->FailedAttempts(), 0u);
    const std::scoped_lock lock{connected.mutex};
    EXPECT_TRUE(connected.sockets.at(0).IsValid());
}

// 상대가 아직 안 떠 있으면 실패하고 다시 시도하다가, 열리면 붙는다(서버를 띄우는 순서를 신경 쓰지 않게)
TEST(Connector, RetriesUntilListenerOpens)
{
    IoEngine engine("TestIocp", 2);
    Messaging::Lane lane("Retry");
    Scheduling::Scheduler scheduler("TestScheduler");
    const auto port = FreePort(engine);

    Sockets connected;
    auto connector = Connector::Start(engine, scheduler, lane, "127.0.0.1", port, connected.Handler(), 50ms);
    ASSERT_TRUE(connector.has_value()) << connector.error();
    ASSERT_TRUE(WaitUntil([&] { return (*connector)->FailedAttempts() >= 1; }));
    EXPECT_EQ(connected.count.load(), 0u);

    Sockets accepted;
    auto listener = Listener::Open(engine, "127.0.0.1", port, accepted.Handler());
    ASSERT_TRUE(listener.has_value()) << listener.error();
    EXPECT_TRUE(WaitUntil([&] { return connected.count.load() == 1 && accepted.count.load() == 1; }));
}

// 다시 시도하는 중에 멈추면 돌아오고, 그 뒤로 연결하지 않는다
TEST(Connector, StopWhileRetryingReturns)
{
    IoEngine engine("TestIocp", 2);
    Messaging::Lane lane("Retry");
    Scheduling::Scheduler scheduler("TestScheduler");
    const auto port = FreePort(engine);

    Sockets connected;
    auto connector = Connector::Start(engine, scheduler, lane, "127.0.0.1", port, connected.Handler(), 50ms);
    ASSERT_TRUE(connector.has_value()) << connector.error();
    ASSERT_TRUE(WaitUntil([&] { return (*connector)->FailedAttempts() >= 1; }));
    (*connector)->Stop();
    const auto attempts = (*connector)->FailedAttempts();

    Sockets accepted;
    auto listener = Listener::Open(engine, "127.0.0.1", port, accepted.Handler());
    ASSERT_TRUE(listener.has_value()) << listener.error();
    std::this_thread::sleep_for(200ms); // 다시 시도 간격(50ms)의 4배: 멈추지 않았다면 붙었을 시간
    EXPECT_EQ(connected.count.load(), 0u);
    EXPECT_EQ(accepted.count.load(), 0u);
    EXPECT_EQ((*connector)->FailedAttempts(), attempts);
    (*connector)->Stop(); // 두 번 불러도 된다
}

TEST(Connector, RejectsInvalidAddressAndPort)
{
    IoEngine engine("TestIocp", 1);
    Messaging::Lane lane("Retry");
    Scheduling::Scheduler scheduler("TestScheduler");
    EXPECT_FALSE(Connector::Start(engine, scheduler, lane, "not-an-ip", 7000, [](Socket) {}).has_value());
    EXPECT_FALSE(Connector::Start(engine, scheduler, lane, "127.0.0.1", 0, [](Socket) {}).has_value());
    EXPECT_FALSE(Connector::Start(
                     engine, scheduler, lane, "127.0.0.1", 7000, [](Socket) {}, Connector::Duration::zero())
                     .has_value()); // Codex 리뷰 R2
}
