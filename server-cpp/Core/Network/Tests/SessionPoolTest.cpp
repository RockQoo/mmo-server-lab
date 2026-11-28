#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "Network/IoEngine.h"
#include "Network/Listener.h"
#include "Network/SessionPool.h"
#include "Network/Tests/TestClient.h"

using Network::DisconnectReason;
using Network::IoEngine;
using Network::Listener;
using Network::PacketHeader;
using Network::SessionHandle;
using Network::SessionPool;
using Network::Socket;
using namespace TestClient;

// A안 SessionTest 와 같은 입력(수신 부분) + C안에만 있는 것(옛 핸들, 꽉 참).
namespace
{
    struct Received
    {
        uint16_t id{};
        std::vector<std::byte> body{};
        bool operator==(const Received&) const = default;
    };

    class TestEvents final : public Network::SessionPoolEvents
    {
    public:
        TestEvents() = default;
        TestEvents(const TestEvents&) = delete;
        TestEvents& operator=(const TestEvents&) = delete;
        TestEvents(TestEvents&&) = delete;
        TestEvents& operator=(TestEvents&&) = delete;
        ~TestEvents() = default;

        void OnPacket(const SessionHandle handle, const PacketHeader header,
                      const std::span<const std::byte> body) override
        {
            {
                const std::scoped_lock lock{mutex};
                packets.push_back({header.id, {body.begin(), body.end()}});
            }
            if (header.id == disconnectOnId)
            {
                EXPECT_TRUE(pool->Disconnect(handle));
            }
            packetCount.fetch_add(1, std::memory_order_release);
        }

        void OnDisconnected(const SessionHandle handle, const DisconnectReason reason, uint32_t /*osError*/) override
        {
            EXPECT_FALSE(pool->IsConnected(handle));
            {
                const std::scoped_lock lock{mutex};
                reasons.push_back(reason);
            }
            disconnectCount.fetch_add(1, std::memory_order_release);
        }

        SessionPool* pool{};
        std::mutex mutex;
        std::vector<Received> packets;
        std::vector<DisconnectReason> reasons;
        std::atomic<uint32_t> packetCount{};
        std::atomic<uint32_t> disconnectCount{};
        uint16_t
            disconnectOnId{}; // 이 ID 패킷을 받으면 OnPacket 안에서 Disconnect(0 = 안 끊음, 테스트 ID 는 0x0100 부터)
    };

    // 엔진 + 풀 + Listener. 받은 연결마다 풀에 넣고 핸들을 남긴다.
    struct Server
    {
        explicit Server(const uint32_t maxSessions = 64, const std::size_t maxPacketSize = Network::MaxPacketSize)
            : pool{engine, events, maxSessions, maxPacketSize}
        {
            events.pool = &pool;
            auto opened = Listener::Open(engine, "127.0.0.1", 0,
                                         [this](Socket socket)
                                         {
                                             auto handle = pool.Add(std::move(socket));
                                             const std::scoped_lock lock{mutex};
                                             if (handle)
                                             {
                                                 handles.push_back(*handle);
                                             }
                                             else
                                             {
                                                 ++rejected;
                                             }
                                         });
            EXPECT_TRUE(opened.has_value()) << (opened ? "" : opened.error());
            listener = std::move(*opened);
        }
        Server(const Server&) = delete;
        Server& operator=(const Server&) = delete;
        Server(Server&&) = delete;
        Server& operator=(Server&&) = delete;
        ~Server()
        {
            listener->Close(); // 풀보다 먼저(받은 연결을 풀에 넣지 않게)
        }

        std::optional<SessionHandle> HandleAt(const std::size_t index)
        {
            const std::scoped_lock lock{mutex};
            return index < handles.size() ? std::optional{handles[index]} : std::nullopt;
        }

        std::size_t HandleCount()
        {
            const std::scoped_lock lock{mutex};
            return handles.size();
        }

        TestEvents events;                         // 풀보다 오래
        IoEngine engine = IoEngine("TestIocp", 4); // 중괄호면 C4868
        SessionPool pool;                          // 엔진보다 먼저 사라진다
        std::mutex mutex;
        std::vector<SessionHandle> handles;
        std::size_t rejected{};
        std::unique_ptr<Network::Listener> listener;
    };

} // namespace

TEST(SessionPool, ReceivesPacketsInOrderAcrossSends)
{
    Server server;
    const auto client = Connect(server.listener->Port());
    const auto a = Packet(0x0101, Body({1, 2, 3}));
    const auto b = Packet(0x0102, Body({4, 5, 6, 7, 8}));
    auto cd = Packet(0x0103, {});
    const auto d = Packet(0x0104, Body({9}));
    cd.insert(cd.end(), d.begin(), d.end());

    Send(client, a);
    Send(client, std::span{b}.first(3)); // 머리도 덜 옴
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    Send(client, std::span{b}.subspan(3));
    Send(client, cd); // 두 패킷이 한 번에

    ASSERT_TRUE(WaitUntil([&] { return server.events.packetCount.load() == 4; }));
    const std::scoped_lock lock{server.events.mutex};
    const auto expected = std::vector<Received>{
        {0x0101, Body({1, 2, 3})}, {0x0102, Body({4, 5, 6, 7, 8})}, {0x0103, {}}, {0x0104, Body({9})}};
    EXPECT_EQ(server.events.packets, expected);
}

// 상대가 닫으면 OnDisconnected(Closed) 한 번, 그리고 슬롯이 비어 다시 쓸 수 있다.
TEST(SessionPool, PeerCloseNotifiesOnceAndFreesSlot)
{
    Server server;
    {
        const auto client = Connect(server.listener->Port());
        ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == 1; }));
        EXPECT_TRUE(server.pool.IsConnected(*server.HandleAt(0)));
    }
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    EXPECT_TRUE(WaitUntil([&] { return server.pool.UsedCount() == 0; }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::Closed});
}

TEST(SessionPool, BadPacketDisconnects)
{
    Server server;
    const auto client = Connect(server.listener->Port());
    Send(client, Body({0x02, 0x00, 0x01, 0x01})); // 크기 2 < 머리 4
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    EXPECT_TRUE(ServerClosed(client));
    EXPECT_TRUE(WaitUntil([&] { return server.pool.UsedCount() == 0; }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::BadPacket});
}

TEST(SessionPool, PacketOverLimitDisconnects)
{
    Server server{64, 64};
    const auto client = Connect(server.listener->Port());
    Send(client, Packet(0x0101, std::vector<std::byte>(100)));
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::BadPacket});
    EXPECT_TRUE(server.events.packets.empty());
}

// 다른 스레드에서 Disconnect: 걸어 둔 수신이 취소되고 OnDisconnected(Requested), 상대는 끊김을 본다.
TEST(SessionPool, DisconnectFromOtherThread)
{
    Server server;
    const auto client = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == 1; }));
    const auto handle = *server.HandleAt(0);
    EXPECT_TRUE(server.pool.Disconnect(handle));
    EXPECT_FALSE(server.pool.Disconnect(handle)); // 두 번째는 false
    EXPECT_FALSE(server.pool.IsConnected(handle));
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    EXPECT_TRUE(ServerClosed(client));
    EXPECT_TRUE(WaitUntil([&] { return server.pool.UsedCount() == 0; }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::Requested});
}

// OnPacket 안에서 Disconnect: 같은 수신에 붙어 온 뒤 패킷은 버린다.
TEST(SessionPool, DisconnectInsideOnPacketDropsRest)
{
    Server server;
    server.events.disconnectOnId = 0x0102;
    const auto client = Connect(server.listener->Port());
    auto bytes = Packet(0x0101, {});
    for (const auto id : {uint16_t{0x0102}, uint16_t{0x0103}})
    {
        const auto next = Packet(id, {});
        bytes.insert(bytes.end(), next.begin(), next.end());
    }
    Send(client, bytes);
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.packets.size(), 2u);
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::Requested});
}

TEST(SessionPool, ManyClientsConcurrently)
{
    constexpr auto Clients = std::size_t{32};
    constexpr auto PerClient = std::size_t{100};
    Server server;
    {
        std::vector<std::jthread> senders;
        for (auto c = std::size_t{}; c < Clients; ++c)
        {
            senders.emplace_back(
                [&, c]
                {
                    const auto client = Connect(server.listener->Port());
                    for (auto i = std::size_t{}; i < PerClient; ++i)
                    {
                        Send(client, Packet(static_cast<uint16_t>(0x0100 + c), Body({static_cast<uint8_t>(i)})));
                    }
                    EXPECT_TRUE(WaitUntil([&] { return server.events.packetCount.load() == Clients * PerClient; }));
                });
        }
    }
    EXPECT_EQ(server.events.packetCount.load(), Clients * PerClient);
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == Clients; }));
    EXPECT_TRUE(WaitUntil([&] { return server.pool.UsedCount() == 0; }));
}

// C안만: 꽉 차면 Add 가 실패하고 소켓을 닫는다(상대는 끊김을 본다).
TEST(SessionPool, FullPoolRejectsAndClosesSocket)
{
    Server server{1};
    const auto first = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == 1; }));
    const auto second = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil(
        [&]
        {
            const std::scoped_lock lock{server.mutex};
            return server.rejected == 1;
        }));
    EXPECT_TRUE(ServerClosed(second));
    EXPECT_TRUE(server.pool.IsConnected(*server.HandleAt(0))); // 먼저 온 연결은 그대로
}

// C안만: 끊긴 자리에 새 연결이 들어오면 세대가 바뀌어, 옛 핸들로는 새 연결을 끊을 수 없다(ABA).
TEST(SessionPool, StaleHandleCannotTouchReusedSlot)
{
    Server server{1};
    {
        const auto first = Connect(server.listener->Port());
        ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == 1; }));
    }
    ASSERT_TRUE(WaitUntil([&] { return server.pool.UsedCount() == 0; }));
    const auto old = *server.HandleAt(0);

    const auto second = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == 2; }));
    const auto current = *server.HandleAt(1);
    EXPECT_EQ(current.index, old.index); // 같은 자리
    EXPECT_EQ(current.generation, old.generation + 1);
    EXPECT_FALSE(server.pool.IsConnected(old));
    EXPECT_FALSE(server.pool.Disconnect(old)); // 옛 핸들은 거절
    EXPECT_TRUE(server.pool.IsConnected(current));
    Send(second, Packet(0x0101, {}));
    ASSERT_TRUE(WaitUntil([&] { return server.events.packetCount.load() == 1; })); // 새 연결은 그대로 받는다
}
