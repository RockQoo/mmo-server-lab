#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <thread>
#include <vector>

#include "Network/IoEngine.h"
#include "Network/Listener.h"
#include "Network/SessionPool.h"
#include "Network/Tests/TestAllocation.h"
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
            if (echo)
            {
                auto packet = std::vector<std::byte>(Network::PacketHeaderSize);
                Network::WritePacketHeader(std::span{packet}.first<Network::PacketHeaderSize>(), header);
                packet.insert(packet.end(), body.begin(), body.end());
                EXPECT_TRUE(pool->Send(handle, packet));
            }
            if (header.id == disconnectOnId)
            {
                EXPECT_TRUE(pool->Disconnect(handle));
            }
            packetCount.fetch_add(1, std::memory_order_release);
        }

        void OnDisconnected(const SessionHandle handle, const DisconnectReason reason, const uint32_t osError) override
        {
            EXPECT_FALSE(pool->IsConnected(handle));
            {
                const std::scoped_lock lock{mutex};
                reasons.push_back(reason);
                osErrors.push_back(osError);
            }
            disconnectCount.fetch_add(1, std::memory_order_release);
        }

        SessionPool* pool{};
        bool echo{}; // 받은 패킷을 그대로 Send 로 돌려준다
        std::mutex mutex;
        std::vector<Received> packets;
        std::vector<DisconnectReason> reasons;
        std::vector<uint32_t> osErrors; // OnDisconnected 의 osError(reasons 와 같은 순서)
        std::atomic<uint32_t> packetCount{};
        std::atomic<uint32_t> disconnectCount{};
        uint16_t
            disconnectOnId{}; // 이 ID 패킷을 받으면 OnPacket 안에서 Disconnect(0 = 안 끊음, 테스트 ID 는 0x0100 부터)
    };

    // 엔진 + 풀 + Listener. 받은 연결마다 풀에 넣고 핸들을 남긴다.
    struct Server
    {
        explicit Server(const uint32_t maxSessions = 64, const std::size_t maxPacketSize = Network::MaxPacketSize,
                        const std::size_t maxSendQueueBytes = Network::DefaultMaxSendQueueBytes,
                        std::function<void(const Socket&)> onAccept = {}) // 풀에 넣기 전에 소켓에 할 일
            : pool{engine, events, maxSessions, maxPacketSize, maxSendQueueBytes}
        {
            events.pool = &pool;
            auto opened = Listener::Open(engine, "127.0.0.1", 0,
                                         [this, onAccept = std::move(onAccept)](Socket socket)
                                         {
                                             if (onAccept)
                                             {
                                                 onAccept(socket);
                                             }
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

// 상대가 RST 로 끊으면 OnDisconnected 가 한 번, 이유 Error, OS 오류 번호는 연결 끊김, 자리가 돌아온다(리뷰 G32. A안
// SessionTest 와 같은 입력).
TEST(SessionPool, PeerResetNotifiesErrorOnce)
{
    Server server;
    {
        auto client = Connect(server.listener->Port());
        ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == 1; }));
        const linger abort{.l_onoff = 1, .l_linger = 0}; // 닫을 때 RST
        setsockopt(static_cast<SOCKET>(client.Native()), SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&abort),
                   sizeof(abort));
    }
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds{100}); // 두 번째 알림이 온다면 올 시간
    EXPECT_EQ(server.events.disconnectCount.load(), 1u);
    EXPECT_TRUE(WaitUntil([&] { return server.pool.UsedCount() == 0; }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::Error});
    // IOCP 완료가 주는 Windows 오류 번호(IocpCore.h: 64 연결이 끊김). WSAECONNRESET(10054) 이 아니다. C# 은
    // ConnectionReset
    EXPECT_EQ(server.events.osErrors, std::vector<uint32_t>{ERROR_NETNAME_DELETED});
}

// 보내는 중에 상대가 RST 로 끊어도 알림은 한 번, 이유 Error, 수신·송신 핀이 모두 놓여 자리가 돌아온다(리뷰 G32).
// 송신이 걸린 채인 것은 테스트 쪽에서 보장한다(리뷰 R1-2): 서버 소켓 SO_SNDBUF 0 + 접속 전 작은 수신 창 + 받지 않음.
// 첫 패킷은 수신 창보다 큰 32KB 하나다(리뷰 R2-1). 첫 Send 는 그 패킷 하나만 바로 WSASend 하고, 상대가 받지 않는 한
// 끝나지 않는다. 그 첫 바이트가 도착한 것(MSG_PEEK)으로 WSASend 가 걸렸음을 확인한 뒤 끊는다(첫 패킷이 작으면 그
// 송신은 ACK 로 끝날 수 있어, 다음 WSASend 가 걸리기 전에 RST 가 오면 송신 완료 오류 경로를 타지 않는다).
TEST(SessionPool, PeerResetWhileSendingNotifiesErrorOnce)
{
    Server server(64, Network::MaxPacketSize, Network::DefaultMaxSendQueueBytes, DisableSendBuffering);
    auto client = ConnectWithSmallWindow(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == 1; }));
    const auto handle = *server.HandleAt(0);
    const auto head =
        Packet(0x0101, std::vector<std::byte>(std::size_t{32} * 1024 - Network::PacketHeaderSize)); // > 창
    ASSERT_TRUE(server.pool.Send(handle, head));
    const auto packet = Packet(0x0101, std::vector<std::byte>(1000));
    for (auto i = int32_t{0}; i < 200; ++i) // 32KB + 200KB < 보낼 줄 상한(256KB)
    {
        ASSERT_TRUE(server.pool.Send(handle, packet));
    }
    ASSERT_TRUE(PeekArrived(client)); // WSASend 가 걸렸다
    const linger abort{.l_onoff = 1, .l_linger = 0};
    setsockopt(static_cast<SOCKET>(client.Native()), SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&abort),
               sizeof(abort));
    client.Close();
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    EXPECT_EQ(server.events.disconnectCount.load(), 1u);
    EXPECT_TRUE(WaitUntil([&] { return server.pool.UsedCount() == 0; }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::Error});
    // 오류 번호는 어느 완료가 먼저 이유를 적었는지에 따라 다르다(리뷰 R1-2: 송신을 정말 걸어 두자 드러남). 수신 완료가
    // 먼저면 64(ERROR_NETNAME_DELETED), 송신 완료가 먼저면 10054(WSAECONNRESET). C# 은 두 경로 모두 ConnectionReset
    ASSERT_EQ(server.events.osErrors.size(), 1u);
    const auto osError = server.events.osErrors[0];
    EXPECT_TRUE(osError == ERROR_NETNAME_DELETED || osError == WSAECONNRESET) << osError;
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
    EXPECT_FALSE(server.pool.Disconnect(old));               // 옛 핸들은 거절
    EXPECT_FALSE(server.pool.Send(old, Packet(0x0102, {}))); // 옛 핸들로 새 연결에 보낼 수 없다
    EXPECT_TRUE(server.pool.IsConnected(current));
    Send(second, Packet(0x0101, {}));
    ASSERT_TRUE(WaitUntil([&] { return server.events.packetCount.load() == 1; })); // 새 연결은 그대로 받는다
}

// OnPacket 안에서 Send(에코): 보낸 바이트가 순서대로 그대로 돌아온다.
TEST(SessionPool, EchoesPacketsInOrder)
{
    Server server;
    server.events.echo = true;
    const auto client = Connect(server.listener->Port());
    auto bytes = std::vector<std::byte>{};
    for (auto i = int32_t{0}; i < 50; ++i)
    {
        const auto packet =
            Packet(static_cast<uint16_t>(0x0100 + i), std::vector<std::byte>(static_cast<std::size_t>(i)));
        bytes.insert(bytes.end(), packet.begin(), packet.end());
    }
    Send(client, bytes);
    EXPECT_EQ(RecvExactly(client, bytes.size()), bytes);
}

// 여러 스레드가 한 연결에 동시에 Send: 빠짐없이 도착하고, 스레드마다 보낸 순서가 지켜진다.
TEST(SessionPool, ConcurrentSendsArriveComplete)
{
    constexpr auto Threads = std::size_t{4};
    constexpr auto PerThread = std::size_t{5000};
    Server server;
    const auto client = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == 1; }));
    const auto handle = *server.HandleAt(0);
    {
        std::vector<std::jthread> senders;
        for (auto t = std::size_t{}; t < Threads; ++t)
        {
            senders.emplace_back(
                [&, t]
                {
                    for (auto i = std::size_t{}; i < PerThread; ++i)
                    {
                        // 본문: [스레드, 순번 아래, 순번 위]
                        const auto packet = Packet(static_cast<uint16_t>(0x0100 + t),
                                                   Body({static_cast<uint8_t>(t), static_cast<uint8_t>(i & 0xFF),
                                                         static_cast<uint8_t>(i >> 8)}));
                        EXPECT_TRUE(server.pool.Send(handle, packet));
                    }
                });
        }
    }
    constexpr auto PacketBytes = Network::PacketHeaderSize + 3;
    const auto bytes = RecvExactly(client, Threads * PerThread * PacketBytes);
    ASSERT_EQ(bytes.size(), Threads * PerThread * PacketBytes);
    auto next = std::vector<std::size_t>(Threads);
    for (auto offset = std::size_t{}; offset < bytes.size(); offset += PacketBytes)
    {
        const auto t = static_cast<std::size_t>(bytes[offset + 4]);
        const auto i = static_cast<std::size_t>(bytes[offset + 5]) | (static_cast<std::size_t>(bytes[offset + 6]) << 8);
        ASSERT_LT(t, Threads);
        ASSERT_EQ(i, next[t]) << "thread " << t;
        ++next[t];
    }
    EXPECT_EQ(next, std::vector<std::size_t>(Threads, PerThread));
}

// 끊긴 뒤 Send 는 false(보내지 않는다).
TEST(SessionPool, SendAfterDisconnectReturnsFalse)
{
    Server server;
    const auto client = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == 1; }));
    const auto handle = *server.HandleAt(0);
    EXPECT_TRUE(server.pool.Disconnect(handle));
    EXPECT_FALSE(server.pool.Send(handle, Packet(0x0101, {})));
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    EXPECT_TRUE(ServerClosed(client));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::Requested});
}

// 상대가 받지 않으면 보낼 줄이 상한을 넘고 SendOverflow 로 끊긴다. 자리도 비어 다시 쓸 수 있다(걸린 송신을 취소한다).
// 보내는 중에 끊긴 자리를 다시 쓴 새 연결도 보낼 수 있다(송신 상태를 비웠다).
TEST(SessionPool, SlowReceiverOverflowDisconnects)
{
    Server server{1, Network::MaxPacketSize, std::size_t{64} * 1024}; // 자리 하나: 새 연결이 같은 자리를 쓴다
    const auto client = Connect(server.listener->Port());             // 받지 않는다
    ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == 1; }));
    const auto handle = *server.HandleAt(0);
    const auto packet = Packet(0x0101, std::vector<std::byte>(1000));
    auto sent = std::size_t{};
    while (sent < 1'000'000 && server.pool.Send(handle, packet)) // 커널 버퍼가 차면 걸린 송신이 끝나지 않아 줄이 쌓인다
    {
        ++sent;
    }
    EXPECT_LT(sent, 1'000'000u);
    EXPECT_FALSE(server.pool.IsConnected(handle));
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    ASSERT_TRUE(WaitUntil([&] { return server.pool.UsedCount() == 0; }));
    {
        const std::scoped_lock lock{server.events.mutex};
        EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::SendOverflow});
    }

    const auto next = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == 2; }));
    const auto reused = *server.HandleAt(1);
    EXPECT_EQ(reused.index, handle.index);
    const auto hello = Packet(0x0102, Body({7}));
    EXPECT_TRUE(server.pool.Send(reused, hello));
    EXPECT_EQ(RecvExactly(next, hello.size()), hello);
}

// 송신 상한은 보내는 중인 것(sending)까지 센다(리뷰 G05). 서버 쪽 소켓의 SO_SNDBUF 를 0 으로 두면 WSASend 는 커널
// 버퍼에 복사되지 않아 상대가 받을 때까지 끝나지 않는다. 상대의 수신 창을 작게 두고 받지 않는다.
// 1) 앞부분을 수신 창보다 큰 패킷 하나로 먼저 보낸다. 첫 Send 는 그 패킷 하나만 바로 WSASend 하고, 수신 창이
//    차서 끝나지 않는다. 그래서 뒤에 보내는 뒷부분은 모두 줄에 쌓인다(리뷰 R1-3: 앞부분을 작은 패킷 여럿으로 보내면
//    첫 패킷만 걸리고 그 완료가 줄을 언제 가져가느냐에 따라 묶음이 나뉘어, 수정을 빼도 절반쯤 통과했다).
// 2) 상대가 앞부분만 받는다. 걸린 송신이 끝나 줄에 쌓인 뒷부분이 한 번에 걸리고, 수신 창이 다시 차서 끝나지 않는다.
//    뒷부분의 첫 바이트가 도착한 것(MSG_PEEK, 읽지 않음)으로 걸렸음을 확인한다.
// 3) 끊길 때까지 더 쌓는다. 상대가 받지 않은 총량(뒷부분 + 3)은 상한 + 수신 창을 넘지 않아야 한다. 보내는 중인 것을
//    빼고 세면 3)에서 상한만큼 더 받아 약 2배가 된다.
TEST(SessionPool, SendLimitCountsBytesInFlight)
{
    constexpr auto Limit = std::size_t{256} * 1024;
    constexpr auto Slack = Limit / 2; // 상대 수신 창(4KB)과 커널이 받아 둔 양의 여유. 2배와 구분할 만큼만 크다
    Server server(1, Network::MaxPacketSize, Limit, DisableSendBuffering); // 중괄호면 C4868
    auto client = ConnectWithSmallWindow(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == 1; }));
    const auto handle = *server.HandleAt(0);
    const auto head =
        Packet(0x0101, std::vector<std::byte>(std::size_t{32} * 1024 - Network::PacketHeaderSize)); // > 창
    const auto packet = Packet(0x0101, std::vector<std::byte>(1000));
    const auto tail = (Limit - head.size()) / packet.size() - 2;
    ASSERT_TRUE(server.pool.Send(handle, head));
    for (auto i = std::size_t{}; i < tail; ++i)
    {
        ASSERT_TRUE(server.pool.Send(handle, packet));
    }
    ASSERT_EQ(RecvExactly(client, head.size()).size(), head.size());
    ASSERT_TRUE(PeekArrived(client)); // 줄에 쌓였던 뒷부분이 한 송신으로 걸렸다
    auto more = std::size_t{};
    while (more < 10'000 && server.pool.Send(handle, packet))
    {
        ++more;
    }
    EXPECT_LT(more, 10'000u);
    EXPECT_LE((tail + more) * packet.size(), Limit + Slack) << "unread " << tail << " packets, then " << more;
    EXPECT_FALSE(server.pool.IsConnected(handle));
}

// Add 가 핀을 쥔 뒤 할당(수신 버퍼)이 실패해 던져도 자리를 돌려준다(리뷰 G17). 돌려주지 않으면 자리가 영원히 쓰는
// 중으로 남고, 엔진이 살아 있는 동안 풀 소멸자가 빈 자리를 기다리며 멈춘다. 할당 실패는 테스트 실행 파일의 operator new
// 교체로 만든다(TestAllocation.h). Add 를 이 스레드에서 부르려고 Listener 없이 직접 받는다.
TEST(SessionPool, AddThatThrowsOnAllocReleasesPin)
{
    TestEvents events;
    IoEngine engine("TestIocp", 2);
    auto pool = std::make_unique<SessionPool>(engine, events, 1);
    events.pool = pool.get();

    auto listening = Socket{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    sockaddr_in local{};
    local.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &local.sin_addr);
    ASSERT_EQ(bind(static_cast<SOCKET>(listening.Native()), reinterpret_cast<const sockaddr*>(&local), sizeof(local)),
              0);
    ASSERT_EQ(listen(static_cast<SOCKET>(listening.Native()), 1), 0);
    auto length = static_cast<int32_t>(sizeof(local));
    ASSERT_EQ(getsockname(static_cast<SOCKET>(listening.Native()), reinterpret_cast<sockaddr*>(&local), &length), 0);
    const auto client = Connect(ntohs(local.sin_port));
    auto accepted = Socket{accept(static_cast<SOCKET>(listening.Native()), nullptr, nullptr)};
    ASSERT_TRUE(accepted.IsValid());

    // 스위치는 EXPECT_THROW 안에서 켠다(매크로가 먼저 만드는 std::string 이 Debug 에서 할당해 스위치를 먹는다)
    EXPECT_THROW(
        {
            TestAlloc::FailNextAllocation();
            [[maybe_unused]] const auto added = pool->Add(std::move(accepted)); // 던지므로 돌아오지 않는다
        },
        std::bad_alloc);
    EXPECT_FALSE(TestAlloc::ClearFailNextAllocation()); // Add 안에서 할당이 실제로 실패했다
    EXPECT_EQ(pool->UsedCount(), 0u);

    auto destroyed = std::async(std::launch::async, [&pool] { pool.reset(); });
    if (destroyed.wait_for(std::chrono::seconds{5}) != std::future_status::ready)
    {
        ADD_FAILURE() << "pool destructor waits for a leaked slot";
        engine.Stop(); // 소멸자가 엔진이 멈춘 것을 보고 끝난다(테스트가 멈추지 않게)
        destroyed.wait();
    }
}

// Send 가 핀을 쥔 뒤 보낼 줄 확장(할당)이 실패해 던져도 핀을 놓는다(리뷰 G17). 놓지 않으면 끊은 뒤에도 자리가 다시
// 쓰이지 않는다.
TEST(SessionPool, SendThatThrowsOnAllocReleasesPin)
{
    Server server{1};
    const auto client = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == 1; }));
    const auto handle = *server.HandleAt(0);
    const auto packet = Packet(0x0101, std::vector<std::byte>(100));

    EXPECT_THROW(
        {
            TestAlloc::FailNextAllocation(); // EXPECT_THROW 안에서 켠다(위 테스트와 같은 이유)
            static_cast<void>(server.pool.Send(handle, packet));
        },
        std::bad_alloc);
    EXPECT_FALSE(TestAlloc::ClearFailNextAllocation()); // Send 안에서 할당이 실제로 실패했다

    EXPECT_TRUE(server.pool.Disconnect(handle));
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    const auto freed = WaitUntil([&] { return server.pool.UsedCount() == 0; });
    EXPECT_TRUE(freed) << "slot still used after disconnect";
    if (!freed)
    {
        server.engine.Stop(); // 풀 소멸자가 새어 나간 핀을 기다리며 멈추지 않게
    }
}

// 엔진을 먼저 멈춰도(정해진 순서를 어김) 연결이 남은 풀의 소멸자는 멈추지 않는다. 남은 I/O 를 처리할 스레드가 없어
// 슬롯 메모리는 일부러 남기고(OS 가 아직 쓸 수 있다) 소켓은 닫는다. 상대는 끊김을 본다.
TEST(SessionPool, DestroyAfterEngineStoppedDoesNotHang)
{
    TestEvents events;
    IoEngine engine("TestIocp", 2);
    auto pool = std::make_unique<SessionPool>(engine, events, 4);
    events.pool = pool.get();
    auto listener = Listener::Open(engine, "127.0.0.1", 0,
                                   [&pool](Socket socket) { EXPECT_TRUE(pool->Add(std::move(socket)).has_value()); });
    ASSERT_TRUE(listener.has_value()) << listener.error();
    const auto client = Connect((*listener)->Port());
    ASSERT_TRUE(WaitUntil([&pool] { return pool->UsedCount() == 1; }));
    (*listener)->Close();
    engine.Stop();
    pool.reset();
    EXPECT_TRUE(ServerClosed(client));
}

// 여러 스레드의 Send, 다른 스레드의 Disconnect, 상대 닫기(짝수 회차 FIN, 홀수 회차 RST)가 한꺼번에 겹쳐도
// OnDisconnected 는 연결마다 정확히 한 번, 이유는 이 경합에서 나올 수 있는 것 중 하나, 끝난 뒤 Send 는 false, 자리는
// 돌아온다(리뷰 G07. A안 SessionTest 와 같은 입력).
TEST(SessionPool, SendDisconnectAndPeerCloseRaceNotifiesOnce)
{
    constexpr auto Rounds = int32_t{200};
    constexpr auto Senders = int32_t{3};
    Server server;
    const auto packet = Packet(0x0101, std::vector<std::byte>(100));
    for (auto round = int32_t{0}; round < Rounds; ++round)
    {
        auto client = Connect(server.listener->Port());
        ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == static_cast<std::size_t>(round) + 1; }));
        const auto handle = *server.HandleAt(static_cast<std::size_t>(round));
        if (round % 2 == 1)
        {
            const linger abort{.l_onoff = 1, .l_linger = 0}; // 닫을 때 RST
            setsockopt(static_cast<SOCKET>(client.Native()), SOL_SOCKET, SO_LINGER,
                       reinterpret_cast<const char*>(&abort), sizeof(abort));
        }
        std::atomic<bool> go{};
        std::vector<std::future<void>> workers;
        for (auto i = int32_t{0}; i < Senders; ++i)
        {
            workers.push_back(
                std::async(std::launch::async,
                           [&]
                           {
                               while (!go.load(std::memory_order_acquire))
                               {
                               }
                               const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
                               while (server.pool.Send(handle, packet) && std::chrono::steady_clock::now() < deadline)
                               {
                               }
                           }));
        }
        workers.push_back(std::async(std::launch::async,
                                     [&]
                                     {
                                         while (!go.load(std::memory_order_acquire))
                                         {
                                         }
                                         static_cast<void>(server.pool.Disconnect(handle)); // 이미 끊겼으면 false
                                     }));
        go.store(true, std::memory_order_release);
        client.Close();
        for (auto& worker : workers)
        {
            ASSERT_EQ(worker.wait_for(std::chrono::seconds{10}), std::future_status::ready) << "round " << round;
        }
        EXPECT_FALSE(server.pool.IsConnected(handle));
        EXPECT_FALSE(server.pool.Send(handle, packet)) << "round " << round;
        ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() >= static_cast<uint32_t>(round) + 1; }))
            << "round " << round;
        ASSERT_TRUE(WaitUntil([&] { return server.pool.UsedCount() == 0; })) << "round " << round;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{100}); // 두 번째 알림이 온다면 올 시간
    EXPECT_EQ(server.events.disconnectCount.load(), static_cast<uint32_t>(Rounds));
    const std::scoped_lock lock{server.events.mutex};
    for (const auto reason : server.events.reasons)
    {
        EXPECT_TRUE(reason == DisconnectReason::Requested || reason == DisconnectReason::Closed ||
                    reason == DisconnectReason::Error || reason == DisconnectReason::SendOverflow)
            << "reason " << static_cast<int32_t>(reason);
    }
}

// 용량 1인 풀에서 옛 핸들로 Send·Disconnect 를 계속 부르는 동안 그 자리가 새 연결로 다시 쓰여도, 옛 핸들의 일은 새
// 연결을 건드리지 못한다(리뷰 G38): 자리를 다시 쓴 것을 본 뒤 시작한 옛 핸들 Send 는 false, 새 연결은 자기 패킷만
// 받는다, 끝나면 자리가 돌아온다. 회차마다 옛 연결을 끊는 쪽(Disconnect·상대 FIN·상대 RST)을 바꾼다.
TEST(SessionPool, StaleSendsDuringSlotReuseDoNotReachNewConnection)
{
    constexpr auto Rounds = int32_t{100};
    constexpr auto Senders = int32_t{3};
    constexpr auto NewPackets = std::size_t{10};
    Server server{1};
    auto accepted = std::size_t{0};
    for (auto round = int32_t{0}; round < Rounds; ++round)
    {
        // 옛 연결: 끊김이 겹칠 틈을 넓히려고 받지 않는다
        auto oldClient = Connect(server.listener->Port());
        ASSERT_TRUE(WaitUntil([&] { return server.HandleCount() == accepted + 1; })) << "round " << round;
        ++accepted;
        const auto oldHandle = *server.HandleAt(accepted - 1);
        const auto oldPacket = Packet(0x0101, Body({0xAA, static_cast<uint8_t>(round)}));

        std::atomic<bool> stop{};
        // 시험이 중간에 실패해 stop 을 켜지 못해도 일꾼이 끝나게(future 소멸자가 기다린다)
        const auto workerDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        const auto keepGoing = [&]
        { return !stop.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < workerDeadline; };
        std::atomic<bool> reused{};           // 새 연결이 같은 자리를 받은 것을 본 뒤 켠다
        std::atomic<uint32_t> lateAccepted{}; // reused 를 본 뒤 시작한 옛 핸들 Send 가 true 를 돌려준 수
        std::vector<std::future<void>> workers;
        for (auto i = int32_t{0}; i < Senders; ++i)
        {
            workers.push_back(std::async(std::launch::async,
                                         [&]
                                         {
                                             while (keepGoing())
                                             {
                                                 const auto afterReuse = reused.load(std::memory_order_acquire);
                                                 if (server.pool.Send(oldHandle, oldPacket) && afterReuse)
                                                 {
                                                     lateAccepted.fetch_add(1, std::memory_order_relaxed);
                                                 }
                                             }
                                         }));
        }
        workers.push_back(std::async(std::launch::async,
                                     [&]
                                     {
                                         while (keepGoing())
                                         {
                                             static_cast<void>(server.pool.Disconnect(oldHandle));
                                         }
                                     }));
        switch (round % 3)
        {
            case 0:
                static_cast<void>(server.pool.Disconnect(oldHandle));
                break;
            case 1:
                oldClient.Close(); // FIN
                break;
            default:
            {
                const linger abort{.l_onoff = 1, .l_linger = 0}; // RST
                setsockopt(static_cast<SOCKET>(oldClient.Native()), SOL_SOCKET, SO_LINGER,
                           reinterpret_cast<const char*>(&abort), sizeof(abort));
                oldClient.Close();
                break;
            }
        }

        // 새 연결: 자리가 빌 때까지는 꽉 차서 거절되므로 받힐 때까지 다시 붙는다
        Socket newClient;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (true)
        {
            auto rejectedBefore = std::size_t{};
            {
                const std::scoped_lock lock{server.mutex};
                rejectedBefore = server.rejected;
            }
            newClient = Connect(server.listener->Port());
            ASSERT_TRUE(WaitUntil(
                [&]
                {
                    const std::scoped_lock lock{server.mutex};
                    return server.handles.size() == accepted + 1 || server.rejected != rejectedBefore;
                }));
            if (server.HandleCount() == accepted + 1)
            {
                break;
            }
            ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "slot never freed, round " << round;
        }
        ++accepted;
        const auto newHandle = *server.HandleAt(accepted - 1);
        ASSERT_EQ(newHandle.index, oldHandle.index);
        reused.store(true, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds{20}); // 옛 핸들 호출이 새 연결과 겹치는 시간
        stop.store(true, std::memory_order_release);
        for (auto& worker : workers)
        {
            ASSERT_EQ(worker.wait_for(std::chrono::seconds{10}), std::future_status::ready);
        }
        EXPECT_EQ(lateAccepted.load(), 0u) << "round " << round;
        EXPECT_TRUE(server.pool.IsConnected(newHandle)) << "round " << round; // 옛 핸들 Disconnect 가 끊지 않았다

        const auto newPacket = Packet(0x0102, Body({0xBB, static_cast<uint8_t>(round)}));
        for (auto i = std::size_t{}; i < NewPackets; ++i)
        {
            ASSERT_TRUE(server.pool.Send(newHandle, newPacket));
        }
        const auto bytes = RecvExactly(newClient, NewPackets * newPacket.size());
        ASSERT_EQ(bytes.size(), NewPackets * newPacket.size()) << "round " << round;
        for (auto offset = std::size_t{}; offset < bytes.size(); offset += newPacket.size())
        {
            ASSERT_TRUE(
                std::equal(newPacket.begin(), newPacket.end(), bytes.begin() + static_cast<std::ptrdiff_t>(offset)))
                << "new connection got another packet at " << offset << ", round " << round;
        }
        EXPECT_TRUE(server.pool.Disconnect(newHandle));
        ASSERT_TRUE(WaitUntil([&] { return server.pool.UsedCount() == 0; })) << "round " << round;
    }
}
