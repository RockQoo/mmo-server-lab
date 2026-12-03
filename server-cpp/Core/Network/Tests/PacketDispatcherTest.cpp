#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "Messaging/LaneGroupKind.h"
#include "Messaging/LaneGroupSet.h"
#include "Network/IoEngine.h"
#include "Network/Listener.h"
#include "Network/PacketDispatcher.h"
#include "Network/Session.h"
#include "Network/Tests/TestClient.h"

using Messaging::LaneGroupKind;
using Network::DisconnectReason;
using Network::IoEngine;
using Network::Listener;
using Network::PacketDispatcher;
using Network::PacketHeader;
using Network::Session;
using Network::Socket;
using namespace TestClient;

namespace
{
    constexpr uint16_t EchoId{0x0101};
    constexpr uint16_t RecordId{0x0102};
    constexpr uint16_t ClosedLaneId{0x0103};

    // Network Lane 의 OnPacket 이 Dispatcher 에 넘기고, 모르는 번호면 끊는다(서버가 할 일).
    class DispatchEvents final : public Network::SessionEvents
    {
    public:
        explicit DispatchEvents(const PacketDispatcher& dispatcherIn) : dispatcher{dispatcherIn}
        {
        }
        DispatchEvents(const DispatchEvents&) = delete;
        DispatchEvents& operator=(const DispatchEvents&) = delete;
        DispatchEvents(DispatchEvents&&) = delete;
        DispatchEvents& operator=(DispatchEvents&&) = delete;
        ~DispatchEvents() = default;

        void OnPacket(Session& session, const PacketHeader header, const std::span<const std::byte> body) override
        {
            if (!dispatcher.Dispatch(session, header, body))
            {
                if (header.id == keepOnRejectId.load())
                {
                    rejectedKept.fetch_add(1, std::memory_order_relaxed); // 끊지 않고 세기만(리뷰 G18 거절 시험)
                    return;
                }
                unknown.fetch_add(1, std::memory_order_relaxed);
                session.Disconnect();
            }
        }

        void OnDisconnected(Session& /*session*/, const DisconnectReason reason, uint32_t /*osError*/) override
        {
            lastReason.store(reason);
            disconnects.fetch_add(1, std::memory_order_relaxed);
        }

        const PacketDispatcher& dispatcher;
        std::atomic<uint32_t> unknown{};
        std::atomic<uint16_t> keepOnRejectId{}; // 0 이 아니면 이 번호의 거절은 끊지 않는다
        std::atomic<uint32_t> rejectedKept{};
        std::atomic<uint32_t> disconnects{};
        std::atomic<DisconnectReason> lastReason{DisconnectReason::None};
    };

    // 그룹을 풀 Lane 으로 만드는가. 서버 기본은 풀 Lane(EchoServer --pool, performance.html 사례 17)이라 전용 스레드와
    // 둘 다 시험한다(리뷰 G28). PacketDispatcherLanes 고정 장치가 시험마다 정하고, 그 밖의 시험은 전용 스레드다.
    bool& PooledLanes()
    {
        static auto s_pooled = false;
        return s_pooled;
    }

    class PacketDispatcherLanes : public testing::TestWithParam<bool>
    {
    public:
        PacketDispatcherLanes() = default;
        PacketDispatcherLanes(const PacketDispatcherLanes&) = delete;
        PacketDispatcherLanes& operator=(const PacketDispatcherLanes&) = delete;
        PacketDispatcherLanes(PacketDispatcherLanes&&) = delete;
        PacketDispatcherLanes& operator=(PacketDispatcherLanes&&) = delete;
        ~PacketDispatcherLanes() override = default;

    protected:
        void SetUp() override
        {
            PooledLanes() = GetParam();
        }
        void TearDown() override
        {
            PooledLanes() = false;
        }
    };

    // 엔진 + Network 그룹(2) + Basic 그룹(3) + Listener. 처리 함수는 시험마다 Register 한 뒤 Open 한다.
    struct Server
    {
        Server() = default;
        Server(const Server&) = delete;
        Server& operator=(const Server&) = delete;
        Server(Server&&) = delete;
        Server& operator=(Server&&) = delete;
        ~Server()
        {
            if (listener)
            {
                listener->Close(); // 엔진보다 먼저
            }
        }

        void Open()
        {
            auto opened =
                Listener::Open(engine, "127.0.0.1", 0,
                               [this](Socket socket)
                               {
                                   auto session = Session::Start(
                                       engine, std::move(socket), events, network.LaneFor(nextKey.fetch_add(1)),
                                       Network::MaxPacketSize, Network::DefaultMaxSendQueueBytes, maxPendingRecvBytes);
                                   EXPECT_TRUE(session.has_value()) << (session ? "" : session.error());
                               });
            ASSERT_TRUE(opened.has_value()) << (opened ? "" : opened.error());
            listener = std::move(*opened);
        }

        // Basic 그룹의 Lane 중 하나에서 도는가
        bool InBasicLane() const noexcept
        {
            for (auto i = std::size_t{}; i < basic.Count(); ++i)
            {
                if (basic.At(i).IsInLane())
                {
                    return true;
                }
            }
            return false;
        }

        PacketDispatcher dispatcher;       // 그룹보다 먼저 사라져도 된다(넘긴 일이 처리 함수를 쥔다)
        DispatchEvents events{dispatcher}; // 엔진보다 오래
        // 엔진보다 오래(멈추는 순서: IoEngine → Lane). 풀 Lane 이면 두 그룹이 일꾼 4개를 같이 쓴다(서버와 같다)
        Messaging::LaneGroupSet groups{PooledLanes() ? std::size_t{4} : std::size_t{0}};
        Messaging::LaneGroup& network =
            PooledLanes() ? groups.AddPooled(LaneGroupKind::Network, 2) : groups.Add(LaneGroupKind::Network, 2);
        Messaging::LaneGroup& basic =
            PooledLanes() ? groups.AddPooled(LaneGroupKind::Basic, 3) : groups.Add(LaneGroupKind::Basic, 3);
        IoEngine engine = IoEngine("TestIocp", 2); // 중괄호면 C4868
        std::atomic<uint64_t> nextKey{};
        std::size_t maxPendingRecvBytes{Network::DefaultMaxPendingRecvBytes}; // Open 전에 바꿀 수 있다
        std::unique_ptr<Listener> listener;
    };
} // namespace

// TEST_P 가 만드는 시험 클래스는 복사·이동이 지워진 고정 장치(testing::Test)를 상속해 /Wall 안내 경고(복사·이동이
// 암묵적으로 지워짐)가 난다(SessionTest.cpp 와 같은 이유). 이 파일의 TEST_P 에만 끈다(파일 끝에서 되돌린다).
#pragma warning(push)
#pragma warning(disable : 4625 4626 5026 5027)

INSTANTIATE_TEST_SUITE_P(Lanes, PacketDispatcherLanes, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) { return info.param ? "Pooled" : "Dedicated"; });

TEST(PacketDispatcher, ContainsOnlyRegisteredIds)
{
    Messaging::LaneGroupSet groups;
    auto& basic = groups.Add(LaneGroupKind::Basic, 1);
    PacketDispatcher dispatcher;
    dispatcher.Register(EchoId, basic, [](Session&, PacketHeader, std::span<const std::byte>) {});
    EXPECT_TRUE(dispatcher.Contains(EchoId));
    EXPECT_FALSE(dispatcher.Contains(RecordId));
}

// 리뷰 C1-01: 빈 std::function 처리 함수도 등록할 때 잡는다(실행 중 Lane 에서 bad_function_call 이 나지 않게)
TEST(PacketDispatcherDeathTest, RejectsEmptyStdFunctionHandler)
{
    Messaging::LaneGroupSet groups;
    auto& basic = groups.Add(LaneGroupKind::Basic, 1);
    PacketDispatcher dispatcher;
    EXPECT_DEATH(
        dispatcher.Register(EchoId, basic, std::function<void(Session&, PacketHeader, std::span<const std::byte>)>{}),
        "needs a handler");
}

// 등록한 번호는 Basic 그룹의 Lane 에서 처리되고, 거기서 Send 한 답이 돌아온다.
TEST_P(PacketDispatcherLanes, RunsHandlerInGroupLaneAndRepliesFromThere)
{
    Server server;
    std::atomic<bool> outsideBasic{};
    server.dispatcher.Register(
        EchoId, server.basic,
        [&server, &outsideBasic](Session& session, const PacketHeader header, const std::span<const std::byte> body)
        {
            if (!server.InBasicLane())
            {
                outsideBasic.store(true);
            }
            auto reply = Packet(header.id, {body.begin(), body.end()});
            EXPECT_TRUE(session.Send(reply));
        });
    server.Open();
    const auto client = Connect(server.listener->Port());
    const auto packet = Packet(EchoId, Body({1, 2, 3, 4}));
    for (auto i = int32_t{0}; i < 20; ++i)
    {
        Send(client, packet);
    }
    for (auto i = int32_t{0}; i < 20; ++i)
    {
        EXPECT_EQ(RecvExactly(client, packet.size()), packet);
    }
    EXPECT_FALSE(outsideBasic.load());
    EXPECT_EQ(server.events.unknown.load(), 0u);
}

// 같은 세션의 패킷은 받은 순서대로 처리된다(같은 Lane). 세션 여러 개가 Basic Lane 3개에 나뉘어도 세션마다 순서가 맞다.
TEST_P(PacketDispatcherLanes, KeepsOrderPerSession)
{
    constexpr auto Clients = std::size_t{4};
    constexpr auto PerClient = std::size_t{500};
    Server server;
    std::mutex mutex;
    std::map<uint64_t, std::vector<uint32_t>> seen; // 세션 Id → 받은 순번
    std::atomic<std::size_t> handled{};
    server.dispatcher.Register(RecordId, server.basic,
                               [&](Session& session, PacketHeader, const std::span<const std::byte> body)
                               {
                                   const auto n =
                                       static_cast<uint32_t>(body[0]) | (static_cast<uint32_t>(body[1]) << 8);
                                   {
                                       const std::scoped_lock lock{mutex};
                                       seen[session.Id()].push_back(n);
                                   }
                                   handled.fetch_add(1);
                               });
    server.Open();
    auto clients = std::vector<Socket>{};
    for (auto c = std::size_t{}; c < Clients; ++c)
    {
        clients.push_back(Connect(server.listener->Port()));
    }
    for (auto i = std::size_t{}; i < PerClient; ++i)
    {
        for (const auto& client : clients)
        {
            Send(client, Packet(RecordId, Body({static_cast<uint8_t>(i & 0xFF), static_cast<uint8_t>(i >> 8)})));
        }
    }
    ASSERT_TRUE(WaitUntil([&] { return handled.load() == Clients * PerClient; }));
    const std::scoped_lock lock{mutex};
    ASSERT_EQ(seen.size(), Clients);
    auto expected = std::vector<uint32_t>(PerClient);
    for (auto i = std::size_t{}; i < PerClient; ++i)
    {
        expected[i] = static_cast<uint32_t>(i);
    }
    for (const auto& [id, order] : seen)
    {
        EXPECT_EQ(order, expected) << "session " << id;
    }
}

// 모르는 번호면 Dispatch 가 false 라 서버가 끊는다.
TEST_P(PacketDispatcherLanes, UnknownIdIsRejected)
{
    Server server;
    server.dispatcher.Register(EchoId, server.basic, [](Session&, PacketHeader, std::span<const std::byte>) {});
    server.Open();
    const auto client = Connect(server.listener->Port());
    Send(client, Packet(0x0999, Body({1})));
    EXPECT_TRUE(ServerClosed(client));
    EXPECT_EQ(server.events.unknown.load(), 1u);
    EXPECT_TRUE(WaitUntil([&] { return server.events.disconnects.load() == 1; }));
}

// 처리 함수가 멈춰 넘긴 패킷이 쌓이면, 쌓인 양이 상한(1KB)을 넘을 때 RecvOverflow 로 끊긴다(Codex 리뷰).
TEST_P(PacketDispatcherLanes, PendingOverLimitDisconnects)
{
    Server server;
    server.maxPendingRecvBytes = 1024;
    std::promise<void> release;
    const auto released = release.get_future().share();
    server.dispatcher.Register(RecordId, server.basic,
                               [released](Session&, PacketHeader, std::span<const std::byte>) { released.wait(); });
    server.Open();
    const auto client = Connect(server.listener->Port());
    const auto packet = Packet(RecordId, std::vector<std::byte>(100)); // 104바이트 x 50 = 5200 > 1024
    for (auto i = int32_t{0}; i < 50; ++i)
    {
        // 서버가 끊은 뒤에는 보내기가 실패한다. 그때 멈춘다(Send 도우미는 실패를 시험 실패로 본다).
        if (send(static_cast<SOCKET>(client.Native()), reinterpret_cast<const char*>(packet.data()),
                 static_cast<int32_t>(packet.size()), 0) == SOCKET_ERROR)
        {
            break;
        }
    }
    EXPECT_TRUE(WaitUntil([&] { return server.events.disconnects.load() == 1; }));
    release.set_value(); // 멈춘 처리 함수를 풀어 준다(그룹이 멈출 때 기다리지 않게)
    EXPECT_EQ(server.events.lastReason.load(), DisconnectReason::RecvOverflow);
    EXPECT_TRUE(ServerClosed(client));
}

// 처리가 끝난 패킷의 몫은 상한에서 돌려받는다(리뷰 G18, C# 과 같은 시험): 상한 1KB 에서 104바이트 패킷을 5개씩 보내고
// 처리되기를 기다리기를 50번(합 26,000바이트 = 상한의 25배) 해도 끊기지 않는다. 처리 뒤 ReleaseRecv 가 빠지면 10번째
// 패킷에서 RecvOverflow 로 끊긴다.
TEST_P(PacketDispatcherLanes, ProcessedPacketsReturnPendingBudget)
{
    constexpr auto Batches = uint32_t{50};
    constexpr auto PerBatch = uint32_t{5}; // 처리 직후 아직 돌려받기 전인 1개를 더해도 6 x 104 = 624 < 1024
    Server server;
    server.maxPendingRecvBytes = 1024;
    std::atomic<uint32_t> handled{};
    server.dispatcher.Register(RecordId, server.basic, [&handled](Session&, PacketHeader, std::span<const std::byte>)
                               { handled.fetch_add(1, std::memory_order_relaxed); });
    server.Open();
    const auto client = Connect(server.listener->Port());
    const auto packet = Packet(RecordId, std::vector<std::byte>(100));
    for (auto batch = uint32_t{1}; batch <= Batches; ++batch)
    {
        for (auto i = uint32_t{0}; i < PerBatch; ++i)
        {
            Send(client, packet);
        }
        const auto expected = batch * PerBatch;
        ASSERT_TRUE(WaitUntil([&] { return handled.load() == expected || server.events.disconnects.load() != 0; }))
            << "batch " << batch << ": handled " << handled.load();
        ASSERT_EQ(server.events.disconnects.load(), 0u) << "batch " << batch;
    }
    EXPECT_EQ(handled.load(), Batches * PerBatch);
}

// Lane 이 멈춰 넘기지 못한 패킷의 몫도 돌려받는다(리뷰 G18, C# 과 같은 시험): 멈춘 그룹에 등록한 번호를
// 50번(5,200바이트 > 상한 1KB) 보내도 RecvOverflow 로 끊기지 않고, 그 뒤 정상 번호가 처리된다. 거절 뒤 ReleaseRecv 가
// 빠지면 10번째에서 끊긴다.
TEST_P(PacketDispatcherLanes, LaneRejectReturnsPendingBudget)
{
    Messaging::LaneGroup closed("Closed", 1); // 서버보다 오래(표가 가리킨다)
    closed.Stop();                            // 멈춘 그룹: Post 가 false
    Server server;
    server.maxPendingRecvBytes = 1024;
    server.events.keepOnRejectId = ClosedLaneId;
    std::atomic<uint32_t> handled{};
    server.dispatcher.Register(ClosedLaneId, closed, [](Session&, PacketHeader, std::span<const std::byte>) {});
    server.dispatcher.Register(RecordId, server.basic, [&handled](Session&, PacketHeader, std::span<const std::byte>)
                               { handled.fetch_add(1, std::memory_order_relaxed); });
    server.Open();
    const auto client = Connect(server.listener->Port());
    const auto rejected = Packet(ClosedLaneId, std::vector<std::byte>(100));
    for (auto i = int32_t{0}; i < 50; ++i)
    {
        Send(client, rejected);
    }
    ASSERT_TRUE(
        WaitUntil([&] { return server.events.rejectedKept.load() == 50u || server.events.disconnects.load() != 0; }))
        << "rejected " << server.events.rejectedKept.load();
    EXPECT_EQ(server.events.disconnects.load(), 0u);
    Send(client, Packet(RecordId, std::vector<std::byte>(100)));
    EXPECT_TRUE(WaitUntil([&] { return handled.load() == 1u; }));
    EXPECT_EQ(server.events.disconnects.load(), 0u);
}

#pragma warning(pop)
