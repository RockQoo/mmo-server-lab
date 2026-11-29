#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#include "Network/IoEngine.h"
#include "Network/Listener.h"
#include "Network/Socket.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <WinSock2.h> // WS2tcpip.h 보다 먼저

#include <WS2tcpip.h>

using Network::IoEngine;
using Network::Listener;
using Network::Socket;

namespace
{
    // 받은 소켓을 모아 둔다(onAccept 는 여러 IOCP 스레드에서 불린다)
    struct Accepted
    {
        Accepted() = default;
        Accepted(const Accepted&) = delete;
        Accepted& operator=(const Accepted&) = delete;
        Accepted(Accepted&&) = delete;
        Accepted& operator=(Accepted&&) = delete;
        ~Accepted() = default;

        std::mutex mutex;
        std::vector<Socket> sockets;
        std::atomic<uint32_t> count{};

        Listener::AcceptHandler Handler()
        {
            return [this](Socket socket)
            {
                {
                    const std::scoped_lock lock{mutex};
                    sockets.push_back(std::move(socket));
                }
                count.fetch_add(1, std::memory_order_release);
                count.notify_all();
            };
        }

        void WaitFor(const uint32_t expected)
        {
            for (auto now = count.load(std::memory_order_acquire); now < expected;
                 now = count.load(std::memory_order_acquire))
            {
                count.wait(now);
            }
        }
    };

    // 테스트 쪽 클라이언트: 막히는(blocking) 소켓으로 127.0.0.1:port 에 접속한다
    Socket Connect(const uint16_t port)
    {
        auto client = Socket{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &remote.sin_addr);
        EXPECT_EQ(
            connect(static_cast<SOCKET>(client.Native()), reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)),
            0)
            << WSAGetLastError();
        return client;
    }
} // namespace

TEST(Listener, OpensOnFreePort)
{
    IoEngine engine("TestIocp", 2);
    Accepted accepted;
    auto listener = Listener::Open(engine, "127.0.0.1", 0, accepted.Handler());
    ASSERT_TRUE(listener.has_value()) << listener.error();
    EXPECT_NE((*listener)->Port(), 0);
}

// 받은 소켓은 진짜로 연결된 소켓이다(클라이언트가 보낸 바이트를 받는다). Nagle 은 꺼져 있다.
TEST(Listener, AcceptsConnectedSocketWithNoDelay)
{
    IoEngine engine("TestIocp", 2);
    Accepted accepted;
    auto listener = Listener::Open(engine, "127.0.0.1", 0, accepted.Handler());
    ASSERT_TRUE(listener.has_value()) << listener.error();

    auto client = Connect((*listener)->Port());
    accepted.WaitFor(1);
    const char hello[] = "hi";
    ASSERT_EQ(send(static_cast<SOCKET>(client.Native()), hello, 2, 0), 2);

    const std::scoped_lock lock{accepted.mutex};
    const auto server = static_cast<SOCKET>(accepted.sockets.at(0).Native());
    char received[2]{};
    EXPECT_EQ(recv(server, received, 2, MSG_WAITALL), 2);
    EXPECT_EQ(received[0], 'h');
    EXPECT_EQ(received[1], 'i');

    BOOL noDelay{};
    auto size = static_cast<int32_t>(sizeof(noDelay));
    ASSERT_EQ(getsockopt(server, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&noDelay), &size), 0);
    EXPECT_TRUE(noDelay);
}

// 걸어 둔 받기(4개)보다 많은 접속이 몰려와도 다 받는다(받을 때마다 다시 건다).
TEST(Listener, AcceptsMoreThanPendingCount)
{
    constexpr auto Clients = uint32_t{64};
    IoEngine engine("TestIocp", 4);
    Accepted accepted;
    auto listener = Listener::Open(engine, "127.0.0.1", 0, accepted.Handler(), 4);
    ASSERT_TRUE(listener.has_value()) << listener.error();

    std::vector<Socket> clients;
    for (auto i = uint32_t{}; i < Clients; ++i)
    {
        clients.push_back(Connect((*listener)->Port()));
    }
    accepted.WaitFor(Clients);
    EXPECT_EQ(accepted.count.load(), Clients);
}

TEST(Listener, FailsOnPortInUseAndBadAddress)
{
    IoEngine engine("TestIocp", 1);
    Accepted accepted;
    auto first = Listener::Open(engine, "127.0.0.1", 0, accepted.Handler());
    ASSERT_TRUE(first.has_value()) << first.error();

    const auto second = Listener::Open(engine, "127.0.0.1", (*first)->Port(), accepted.Handler());
    ASSERT_FALSE(second.has_value());
    EXPECT_NE(second.error().find("bind"), std::string::npos) << second.error();

    const auto bad = Listener::Open(engine, "not-an-address", 0, accepted.Handler());
    ASSERT_FALSE(bad.has_value());
    EXPECT_NE(bad.error().find("invalid IPv4"), std::string::npos) << bad.error();
}

// 걸어 둔 받기가 0개면 열려도 영영 접속을 못 받으므로 여는 데서 거절한다(C# 은 ArgumentOutOfRangeException)
TEST(Listener, FailsOnZeroPendingAccepts)
{
    IoEngine engine("TestIocp", 1);
    Accepted accepted;
    const auto listener = Listener::Open(engine, "127.0.0.1", 0, accepted.Handler(), 0);
    ASSERT_FALSE(listener.has_value());
    EXPECT_NE(listener.error().find("pendingAccepts"), std::string::npos) << listener.error();
}

// 걸어 둔 받기가 있는 채로 닫아도 멈추지 않고(취소된 완료를 다 받은 뒤 돌아온다), 포트가 풀린다. 엔진보다 먼저 닫는
// 순서. (닫힌 포트에 connect 해 보는 확인은 Windows 가 거절당해도 약 2초 다시 시도해서 쓰지 않는다)
TEST(Listener, CloseWaitsForCancelledAcceptsThenStops)
{
    for (auto round = int32_t{}; round < 20; ++round)
    {
        IoEngine engine("TestIocp", 4);
        Accepted accepted;
        auto listener = Listener::Open(engine, "127.0.0.1", 0, accepted.Handler(), 16);
        ASSERT_TRUE(listener.has_value()) << listener.error();
        const auto port = (*listener)->Port();
        (*listener)->Close();
        (*listener)->Close(); // 두 번 불러도 된다
        EXPECT_EQ(accepted.count.load(), 0u);

        const auto again = Listener::Open(engine, "127.0.0.1", port, accepted.Handler(), 1);
        EXPECT_TRUE(again.has_value()) << (again ? "" : again.error()); // 같은 포트를 다시 열 수 있다
    }
}

// 엔진이 먼저 멈췄으면 Close 는 기다리지 않는다(처리할 스레드가 없어 기다리면 영원히 멈춘다).
TEST(Listener, CloseAfterEngineStoppedDoesNotHang)
{
    IoEngine engine("TestIocp", 2);
    Accepted accepted;
    auto listener = Listener::Open(engine, "127.0.0.1", 0, accepted.Handler());
    ASSERT_TRUE(listener.has_value()) << listener.error();
    engine.Stop();
    (*listener)->Close();
}
