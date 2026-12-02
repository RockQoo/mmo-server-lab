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
#include <thread>
#include <vector>

#include "Messaging/LaneGroupKind.h"
#include "Messaging/LaneGroupSet.h"
#include "Network/IoEngine.h"
#include "Network/Listener.h"
#include "Network/PacketHeader.h"
#include "Network/Session.h"
#include "Network/Socket.h"
#include "Network/Tests/TestClient.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <WinSock2.h> // WS2tcpip.h 보다 먼저

#include <WS2tcpip.h>

using Network::DisconnectReason;
using Network::IoEngine;
using Network::Listener;
using Network::PacketHeader;
using Network::Session;
using Network::Socket;

namespace
{
    using namespace std::chrono_literals;

    // cond 가 참이 될 때까지 최대 5초 기다린다(테스트가 영원히 멈추지 않게)
    template <typename Cond>
    bool WaitUntil(Cond cond)
    {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!cond())
        {
            if (std::chrono::steady_clock::now() > deadline)
            {
                return false;
            }
            std::this_thread::sleep_for(1ms);
        }
        return true;
    }

    struct Received
    {
        uint16_t id{};
        std::vector<std::byte> body{};
        bool operator==(const Received&) const = default;
    };

    class TestEvents final : public Network::SessionEvents
    {
    public:
        TestEvents() = default;
        TestEvents(const TestEvents&) = delete;
        TestEvents& operator=(const TestEvents&) = delete;
        TestEvents(TestEvents&&) = delete;
        TestEvents& operator=(TestEvents&&) = delete;
        ~TestEvents() = default;

        void OnPacket(Session& session, const PacketHeader header, const std::span<const std::byte> body) override
        {
            if (onPacket)
            {
                onPacket(session);
            }
            if (network != nullptr && !InNetworkLane())
            {
                outsideLane.store(true, std::memory_order_relaxed);
            }
            {
                const std::scoped_lock lock{mutex};
                packets.push_back({header.id, {body.begin(), body.end()}});
            }
            if (echo)
            {
                auto packet = std::vector<std::byte>(Network::PacketHeaderSize);
                Network::WritePacketHeader(std::span{packet}.first<Network::PacketHeaderSize>(), header);
                packet.insert(packet.end(), body.begin(), body.end());
                EXPECT_TRUE(session.Send(packet));
            }
            if (header.id == disconnectOnId)
            {
                session.Disconnect();
            }
            packetCount.fetch_add(1, std::memory_order_release);
        }

        void OnDisconnected(Session& session, const DisconnectReason reason, const uint32_t osError) override
        {
            EXPECT_FALSE(session.IsConnected());
            {
                const std::scoped_lock lock{mutex};
                reasons.push_back(reason);
                osErrors.push_back(osError);
            }
            disconnectCount.fetch_add(1, std::memory_order_release);
        }

        // Network 그룹의 Lane 중 하나에서 도는가
        bool InNetworkLane() const noexcept
        {
            for (auto i = std::size_t{}; i < network->Count(); ++i)
            {
                if (network->At(i).IsInLane())
                {
                    return true;
                }
            }
            return false;
        }

        std::function<void(Session&)> onPacket; // 시험마다 OnPacket 맨 앞에서 할 일(없으면 안 함)
        Messaging::LaneGroup* network{};        // Server 가 채운다
        std::atomic<bool> outsideLane{};        // OnPacket 이 Network Lane 밖에서 불린 적이 있다
        std::mutex mutex;
        std::vector<Received> packets;
        std::vector<DisconnectReason> reasons;
        std::vector<uint32_t> osErrors; // OnDisconnected 의 osError(reasons 와 같은 순서)
        std::atomic<uint32_t> packetCount{};
        std::atomic<uint32_t> disconnectCount{};
        uint16_t disconnectOnId{}; // 이 ID 패킷을 받으면 OnPacket 안에서 Disconnect(0 = 안 끊음. 테스트 패킷 ID 는
                                   // 0x0100 부터)
        bool echo{};               // 받은 패킷을 그대로 Send 로 돌려준다
    };

    // Network 그룹을 어떤 Lane 으로 만드는가. 서버 기본은 풀 Lane(EchoServer --pool, performance.html 사례 17)이고 풀
    // Lane 은 묶음마다 일꾼 스레드가 바뀌므로, 세션 시험을 두 구성에서 모두 돌린다(리뷰 G28).
    enum class LaneMode : uint8_t
    {
        None,
        Dedicated, // 전용 스레드 Lane(LaneGroupSet::Add)
        Pooled,    // 풀 Lane(LaneGroupSet::AddPooled)
    };

    // 지금 시험의 구성. SessionLanes 고정 장치가 시험마다 정하고, 그 밖의 시험은 전용 스레드다.
    LaneMode& CurrentLaneMode()
    {
        static auto s_mode = LaneMode::Dedicated;
        return s_mode;
    }

    class SessionLanes : public testing::TestWithParam<LaneMode>
    {
    public:
        SessionLanes() = default;
        SessionLanes(const SessionLanes&) = delete;
        SessionLanes& operator=(const SessionLanes&) = delete;
        SessionLanes(SessionLanes&&) = delete;
        SessionLanes& operator=(SessionLanes&&) = delete;
        ~SessionLanes() override = default;

    protected:
        void SetUp() override
        {
            CurrentLaneMode() = GetParam();
        }
        void TearDown() override
        {
            CurrentLaneMode() = LaneMode::Dedicated;
        }
    };

    // 엔진 + Listener. 받은 연결마다 Session 을 시작하고 weak_ptr 만 남긴다(세션은 걸어 둔 수신이 살려 둔다: A안).
    struct Server
    {
        explicit Server(const std::size_t maxPacketSize = Network::MaxPacketSize,
                        const std::size_t maxSendQueueBytes = Network::DefaultMaxSendQueueBytes,
                        std::function<void(const Socket&)> onAccept = {}) // 세션을 시작하기 전에 소켓에 할 일
        {
            auto opened =
                Listener::Open(engine, "127.0.0.1", 0,
                               [this, maxPacketSize, maxSendQueueBytes, onAccept = std::move(onAccept)](Socket socket)
                               {
                                   if (onAccept)
                                   {
                                       onAccept(socket);
                                   }
                                   auto& lane = network.LaneFor(nextKey.fetch_add(1));
                                   auto session = Session::Start(engine, std::move(socket), events, lane, maxPacketSize,
                                                                 maxSendQueueBytes);
                                   EXPECT_TRUE(session.has_value()) << (session ? "" : session.error());
                                   if (session)
                                   {
                                       const std::scoped_lock lock{mutex};
                                       sessions.push_back(*session);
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
            listener->Close(); // 엔진보다 먼저
        }

        bool AllSessionsGone()
        {
            const std::scoped_lock lock{mutex};
            for (const auto& session : sessions)
            {
                if (!session.expired())
                {
                    return false;
                }
            }
            return true;
        }

        std::shared_ptr<Session> SessionAt(const std::size_t index)
        {
            const std::scoped_lock lock{mutex};
            return sessions.at(index).lock();
        }

        std::size_t SessionCount()
        {
            const std::scoped_lock lock{mutex};
            return sessions.size();
        }

        TestEvents events; // 엔진보다 오래(엔진이 멈출 때까지 이벤트가 불릴 수 있다)
        // 엔진보다 오래(멈추는 순서: IoEngine → Lane). 풀 Lane 이면 일꾼 2개를 같이 쓴다
        Messaging::LaneGroupSet groups{CurrentLaneMode() == LaneMode::Pooled ? std::size_t{2} : std::size_t{0}};
        Messaging::LaneGroup& network = CurrentLaneMode() == LaneMode::Pooled
                                            ? groups.AddPooled(Messaging::LaneGroupKind::Network, 2)
                                            : groups.Add(Messaging::LaneGroupKind::Network, 2);
        IoEngine engine = IoEngine("TestIocp", 2); // 중괄호면 C4868
        std::atomic<uint64_t> nextKey{};
        std::mutex mutex;
        std::vector<std::weak_ptr<Session>> sessions;
        std::unique_ptr<Listener> listener;
    };

    Socket Connect(const uint16_t port)
    {
        auto client = Socket{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &remote.sin_addr);
        EXPECT_EQ(
            connect(static_cast<SOCKET>(client.Native()), reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)),
            0);
        const BOOL noDelay = TRUE; // 작은 send 가 합쳐지지 않게
        setsockopt(static_cast<SOCKET>(client.Native()), IPPROTO_TCP, TCP_NODELAY,
                   reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
        // 받기는 5초까지만 기다린다. 서버가 바이트를 빠뜨리거나 끊김을 전하지 않는 회귀에서 테스트가 멈추지 않고
        // 실패하게(리뷰 G22. TestClient.h 와 같다)
        const DWORD timeoutMs = 5000;
        setsockopt(static_cast<SOCKET>(client.Native()), SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
        return client;
    }

    std::vector<std::byte> Packet(const uint16_t id, const std::vector<std::byte>& body)
    {
        auto bytes = std::vector<std::byte>(Network::PacketHeaderSize + body.size());
        Network::WritePacketHeader(std::span{bytes}.first<Network::PacketHeaderSize>(),
                                   {.size = static_cast<uint16_t>(bytes.size()), .id = id});
        std::ranges::copy(body, bytes.begin() + Network::PacketHeaderSize);
        return bytes;
    }

    void Send(const Socket& client, const std::span<const std::byte> bytes)
    {
        ASSERT_EQ(send(static_cast<SOCKET>(client.Native()), reinterpret_cast<const char*>(bytes.data()),
                       static_cast<int32_t>(bytes.size()), 0),
                  static_cast<int32_t>(bytes.size()));
    }

    // 정확히 size 바이트를 받는다(서버가 닫거나 오류이거나 5초 동안 오지 않으면 받은 데까지)
    std::vector<std::byte> RecvExactly(const Socket& client, const std::size_t size)
    {
        auto bytes = std::vector<std::byte>(size);
        auto received = std::size_t{};
        while (received < size)
        {
            const auto got =
                recv(static_cast<SOCKET>(client.Native()), reinterpret_cast<char*>(bytes.data() + received),
                     static_cast<int32_t>(size - received), 0);
            if (got <= 0)
            {
                bytes.resize(received);
                break;
            }
            received += static_cast<std::size_t>(got);
        }
        return bytes;
    }

    // 서버가 연결을 닫았는지(recv 가 0 또는 오류). 5초 안에 닫히지 않으면 false(시간 초과는 닫힘이 아니다)
    bool ServerClosed(const Socket& client)
    {
        char byte{};
        const auto got = recv(static_cast<SOCKET>(client.Native()), &byte, 1, 0);
        return got == 0 || (got < 0 && WSAGetLastError() != WSAETIMEDOUT);
    }

    std::vector<std::byte> Body(const std::initializer_list<uint8_t> values)
    {
        auto bytes = std::vector<std::byte>{};
        for (const auto value : values)
        {
            bytes.push_back(static_cast<std::byte>(value));
        }
        return bytes;
    }
} // namespace

// TEST_P 가 만드는 시험 클래스는 복사·이동이 지워진 고정 장치(testing::Test)를 상속해 /Wall 안내 경고(복사·이동이
// 암묵적으로 지워짐)가 난다. TEST 는 gtest 가 직접 지워 두어 나지 않는다. 시험 클래스는 복사하지 않으므로 이 파일의
// TEST_P 에만 끈다(파일 끝에서 되돌린다).
#pragma warning(push)
#pragma warning(disable : 4625 4626 5026 5027)

INSTANTIATE_TEST_SUITE_P(Lanes, SessionLanes, testing::Values(LaneMode::Dedicated, LaneMode::Pooled),
                         [](const testing::TestParamInfo<LaneMode>& info)
                         { return info.param == LaneMode::Pooled ? "Pooled" : "Dedicated"; });

// 패킷이 쪼개져 오거나 붙어 와도 받은 순서대로 OnPacket 이 불린다.
TEST_P(SessionLanes, ReceivesPacketsInOrderAcrossSends)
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
    std::this_thread::sleep_for(20ms);
    Send(client, std::span{b}.subspan(3));
    Send(client, cd); // 두 패킷이 한 번에

    ASSERT_TRUE(WaitUntil([&] { return server.events.packetCount.load() == 4; }));
    const std::scoped_lock lock{server.events.mutex};
    const auto expected = std::vector<Received>{
        {0x0101, Body({1, 2, 3})}, {0x0102, Body({4, 5, 6, 7, 8})}, {0x0103, {}}, {0x0104, Body({9})}};
    EXPECT_EQ(server.events.packets, expected);
}

// 상대가 닫으면 OnDisconnected(Closed) 한 번, 그리고 세션이 사라진다(마지막 참조였던 수신이 놓았다).
TEST_P(SessionLanes, PeerCloseNotifiesOnceAndFreesSession)
{
    Server server;
    {
        const auto client = Connect(server.listener->Port());
        ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == 1; }));
        EXPECT_TRUE(server.SessionAt(0)->IsConnected());
    } // 클라이언트 닫기
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    EXPECT_TRUE(WaitUntil([&] { return server.AllSessionsGone(); }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::Closed});
}

// 상대가 RST 로 끊으면(클라이언트 강제 종료, 실제 서버에서 가장 흔한 끊김) OnDisconnected 가 한 번, 이유 Error, OS 오류
// 번호는 연결 끊김(리뷰 G32). 세션도 사라진다.
TEST_P(SessionLanes, PeerResetNotifiesErrorOnce)
{
    Server server;
    {
        auto client = Connect(server.listener->Port());
        ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == 1; }));
        const linger abort{.l_onoff = 1, .l_linger = 0}; // 닫을 때 RST
        setsockopt(static_cast<SOCKET>(client.Native()), SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&abort),
                   sizeof(abort));
    }
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    std::this_thread::sleep_for(100ms); // 두 번째 알림이 온다면 올 시간
    EXPECT_EQ(server.events.disconnectCount.load(), 1u);
    EXPECT_TRUE(WaitUntil([&] { return server.AllSessionsGone(); }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::Error});
    // IOCP 완료가 주는 Windows 오류 번호(IocpCore.h: 64 연결이 끊김). WSAECONNRESET(10054) 이 아니다. C# 은
    // ConnectionReset
    EXPECT_EQ(server.events.osErrors, std::vector<uint32_t>{ERROR_NETNAME_DELETED});
}

// 보내는 중(상대가 받지 않아 송신이 걸려 있음)에 상대가 RST 로 끊어도 알림은 한 번, 이유 Error. 수신과 송신이 함께
// 실패하고 두 완료가 쥔 참조가 모두 놓여 세션이 사라진다(리뷰 G32).
// 송신이 걸린 채인 것은 테스트 쪽에서 보장한다(리뷰 R1-2): 서버 소켓 SO_SNDBUF 0 + 접속 전 작은 수신 창 + 받지 않음.
// 첫 패킷은 수신 창보다 큰 32KB 하나다(리뷰 R2-1). 첫 WSASend 는 적어도 그 패킷을 통째로 담으므로 상대가 받지 않는
// 한 끝나지 않는다. 그 첫 바이트가 도착한 것(MSG_PEEK)으로 WSASend 가 걸렸음을 확인한 뒤 끊는다(첫 패킷이 작으면
// 그 송신은 ACK 로 끝날 수 있어, 다음 WSASend 가 걸리기 전에 RST 가 오면 송신 완료 오류 경로를 타지 않는다).
TEST_P(SessionLanes, PeerResetWhileSendingNotifiesErrorOnce)
{
    Server server(Network::MaxPacketSize, Network::DefaultMaxSendQueueBytes, TestClient::DisableSendBuffering);
    auto client = TestClient::ConnectWithSmallWindow(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == 1; }));
    {
        const auto session = server.SessionAt(0);
        const auto head =
            Packet(0x0101, std::vector<std::byte>(std::size_t{32} * 1024 - Network::PacketHeaderSize)); // > 창
        ASSERT_TRUE(session->Send(head));
        const auto packet = Packet(0x0101, std::vector<std::byte>(1000));
        for (auto i = int32_t{0}; i < 200; ++i) // 32KB + 200KB < 보낼 줄 상한(256KB)
        {
            ASSERT_TRUE(session->Send(packet));
        }
    }
    ASSERT_TRUE(TestClient::PeekArrived(client)); // WSASend 가 걸렸다
    const linger abort{.l_onoff = 1, .l_linger = 0};
    setsockopt(static_cast<SOCKET>(client.Native()), SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&abort),
               sizeof(abort));
    client.Close();
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(server.events.disconnectCount.load(), 1u);
    EXPECT_TRUE(WaitUntil([&] { return server.AllSessionsGone(); }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::Error});
    // 오류 번호는 어느 완료가 먼저 이유를 적었는지에 따라 다르다(리뷰 R1-2: 송신을 정말 걸어 두자 드러남). 수신 완료가
    // 먼저면 64(ERROR_NETNAME_DELETED), 송신 완료가 먼저면 10054(WSAECONNRESET). C# 은 두 경로 모두 ConnectionReset
    ASSERT_EQ(server.events.osErrors.size(), 1u);
    const auto osError = server.events.osErrors[0];
    EXPECT_TRUE(osError == ERROR_NETNAME_DELETED || osError == WSAECONNRESET) << osError;
}

// 상대가 먼저 닫아 끊기기 시작한 뒤(IsConnected false)에 부른 Disconnect 는 이유를 바꾸지 않는다(리뷰 G48). 다른
// 스레드가 IsConnected 를 계속 보다가 false 가 되는 순간 Disconnect 를 부른다. Finish 가 끊는 중 표시와 이유 읽기
// 사이에 CancelIoEx·shutdown 을 부르므로, 이유를 먼저 적지 않으면 그 사이에 Requested 가 끼어든다.
TEST_P(SessionLanes, DisconnectAfterPeerCloseKeepsClosedReason)
{
    constexpr auto Rounds = int32_t{20};
    Server server;
    for (auto round = int32_t{0}; round < Rounds; ++round)
    {
        auto client = Connect(server.listener->Port());
        ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == static_cast<std::size_t>(round) + 1; }));
        const auto session = server.SessionAt(static_cast<std::size_t>(round));
        ASSERT_NE(session, nullptr);
        auto spinner = std::async(std::launch::async,
                                  [&session]
                                  {
                                      const auto deadline = std::chrono::steady_clock::now() + 5s;
                                      while (session->IsConnected())
                                      {
                                          if (std::chrono::steady_clock::now() > deadline)
                                          {
                                              return false;
                                          }
                                      }
                                      session->Disconnect(); // 이미 끊기는 중: 이유는 Closed 로 남아야 한다
                                      return true;
                                  });
        client.Close(); // 상대가 먼저 닫는다
        ASSERT_EQ(spinner.wait_for(10s), std::future_status::ready);
        ASSERT_TRUE(spinner.get());
        ASSERT_TRUE(
            WaitUntil([&] { return server.events.disconnectCount.load() == static_cast<uint32_t>(round) + 1; }));
    }
    const std::scoped_lock lock{server.events.mutex};
    const auto requested = std::ranges::count(server.events.reasons, DisconnectReason::Requested);
    EXPECT_EQ(requested, 0) << "Requested in " << requested << " of " << Rounds << " rounds (peer closed first)";
}

TEST_P(SessionLanes, BadPacketDisconnects)
{
    Server server;
    const auto client = Connect(server.listener->Port());
    Send(client, Body({0x02, 0x00, 0x01, 0x01})); // 크기 2 < 머리 4
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    EXPECT_TRUE(ServerClosed(client));
    EXPECT_TRUE(WaitUntil([&] { return server.AllSessionsGone(); }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::BadPacket});
}

// 세션마다 상한을 줄 수 있다(클라이언트 연결은 작게).
TEST_P(SessionLanes, PacketOverSessionLimitDisconnects)
{
    Server server{64};
    const auto client = Connect(server.listener->Port());
    Send(client, Packet(0x0101, std::vector<std::byte>(100)));
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::BadPacket});
    EXPECT_TRUE(server.events.packets.empty());
}

// 다른 스레드에서 Disconnect: 걸어 둔 수신이 취소되고 OnDisconnected(Requested), 상대는 끊김을 본다.
TEST_P(SessionLanes, DisconnectFromOtherThread)
{
    Server server;
    const auto client = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == 1; }));
    {
        const auto session = server.SessionAt(0);
        session->Disconnect();
        session->Disconnect(); // 두 번 불러도 된다
        EXPECT_FALSE(session->IsConnected());
    }
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    EXPECT_TRUE(ServerClosed(client));
    EXPECT_TRUE(WaitUntil([&] { return server.AllSessionsGone(); }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::Requested});
}

// 세션 참조를 쥔 채로 끊어도 상대는 끊김(FIN)을 본다. 소켓 핸들은 세션이 사라질 때 닫지만, 끊을 때 shutdown 한다.
TEST_P(SessionLanes, DisconnectWhileHoldingSessionClosesConnection)
{
    Server server;
    const auto client = Connect(server.listener->Port());
    const DWORD timeoutMs = 5000; // 고치기 전처럼 FIN 이 안 오면 영원히 기다리지 않게
    setsockopt(static_cast<SOCKET>(client.Native()), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs),
               sizeof(timeoutMs));
    ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == 1; }));
    const auto session = server.SessionAt(0); // 끝까지 쥐고 있는다
    session->Disconnect();
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    char byte{};
    const auto got = recv(static_cast<SOCKET>(client.Native()), &byte, 1, 0);
    const auto error = got < 0 ? WSAGetLastError() : 0;
    EXPECT_TRUE(got == 0 || (got < 0 && error != WSAETIMEDOUT)) << "recv=" << got << " WSA " << error;
}

// OnPacket 안에서 Disconnect: 같은 수신에 붙어 온 뒤 패킷은 버린다.
TEST_P(SessionLanes, DisconnectInsideOnPacketDropsRest)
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

// 여러 클라이언트가 동시에 많이 보내도 빠짐없이 받고, 모두 닫으면 세션이 모두 사라진다.
TEST_P(SessionLanes, ManyClientsConcurrently)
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
                    // 다 받을 때까지 연결을 유지한다
                    EXPECT_TRUE(WaitUntil([&] { return server.events.packetCount.load() == Clients * PerClient; }));
                });
        }
    }
    EXPECT_EQ(server.events.packetCount.load(), Clients * PerClient);
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == Clients; }));
    EXPECT_TRUE(WaitUntil([&] { return server.AllSessionsGone(); }));
}

// OnPacket 은 세션의 Network Lane 에서 돈다(IOCP 스레드가 아니다). 여러 세션이 두 Lane 에 나뉜다.
TEST_P(SessionLanes, OnPacketRunsInNetworkLane)
{
    Server server;
    server.events.network = &server.network;
    server.events.echo = true;
    constexpr auto Clients = std::size_t{4};
    auto clients = std::vector<Socket>{};
    for (auto c = std::size_t{}; c < Clients; ++c)
    {
        clients.push_back(Connect(server.listener->Port()));
    }
    const auto packet = Packet(0x0101, Body({1, 2, 3}));
    for (const auto& client : clients)
    {
        Send(client, packet);
    }
    for (const auto& client : clients)
    {
        EXPECT_EQ(RecvExactly(client, packet.size()), packet);
    }
    EXPECT_EQ(server.events.packetCount.load(), Clients);
    EXPECT_FALSE(server.events.outsideLane.load());
}

// OnPacket 안에서 Send(에코): 보낸 바이트가 순서대로 그대로 돌아온다.
TEST_P(SessionLanes, EchoesPacketsInOrder)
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

// 여러 스레드가 한 세션에 동시에 Send: 빠짐없이 도착하고, 스레드마다 보낸 순서가 지켜진다.
TEST_P(SessionLanes, ConcurrentSendsArriveComplete)
{
    constexpr auto Threads = std::size_t{4};
    constexpr auto PerThread = std::size_t{5000};
    Server server;
    const auto client = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == 1; }));
    const auto session = server.SessionAt(0);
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
                        EXPECT_TRUE(session->Send(packet));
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
TEST_P(SessionLanes, SendAfterDisconnectReturnsFalse)
{
    Server server;
    const auto client = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == 1; }));
    {
        const auto session = server.SessionAt(0);
        session->Disconnect();
        EXPECT_FALSE(session->Send(Packet(0x0101, {})));
    }
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    EXPECT_TRUE(ServerClosed(client));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::Requested});
}

// 상대가 받지 않으면 보낼 줄이 쌓이다 상한을 넘고 SendOverflow 로 끊긴다. 세션도 사라진다(걸린 송신을 취소한다).
TEST_P(SessionLanes, SlowReceiverOverflowDisconnects)
{
    Server server{Network::MaxPacketSize, std::size_t{64} * 1024};
    const auto client = Connect(server.listener->Port()); // 받지 않는다
    ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == 1; }));
    {
        const auto session = server.SessionAt(0);
        const auto packet = Packet(0x0101, std::vector<std::byte>(1000));
        auto sent = std::size_t{};
        while (sent < 1'000'000 && session->Send(packet)) // 커널 버퍼가 차면 걸린 송신이 끝나지 않아 줄이 쌓인다
        {
            ++sent;
        }
        EXPECT_LT(sent, 1'000'000u);
        EXPECT_FALSE(session->IsConnected());
    }
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    EXPECT_TRUE(WaitUntil([&] { return server.AllSessionsGone(); }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::SendOverflow});
}

// Lane 이 바빠 Flush 가 돌지 못해도, Lane 밖의 Send 는 송신 버퍼에 쌓이다 상한에서 SendOverflow 로 끊긴다(Codex 리뷰
// R1). 두 Lane 을 모두 막아 두고 보낸다. 막지 않은 것처럼 계속 true 면 끝없이 쌓인다.
TEST_P(SessionLanes, SendFromOutsideLaneIsBoundedWhileLaneBusy)
{
    constexpr auto Limit = std::size_t{64} * 1024;
    Server server{Network::MaxPacketSize, Limit};
    const auto client = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == 1; }));
    std::promise<void> release;
    const auto released = release.get_future().share();
    for (auto i = std::size_t{}; i < server.network.Count(); ++i)
    {
        ASSERT_TRUE(server.network.At(i).Post([released] { released.wait(); }));
    }
    {
        const auto session = server.SessionAt(0);
        const auto packet = Packet(0x0101, std::vector<std::byte>(1000));
        auto sent = std::size_t{};
        while (sent < 10'000 && session->Send(packet))
        {
            ++sent;
        }
        EXPECT_LE(sent * packet.size(), Limit); // 상한을 넘기 전에 false
        EXPECT_FALSE(session->IsConnected());
    }
    release.set_value();
    ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() == 1; }));
    const std::scoped_lock lock{server.events.mutex};
    EXPECT_EQ(server.events.reasons, std::vector{DisconnectReason::SendOverflow});
}

// 송신 상한은 보내는 중인 것(_sending)까지 센다(리뷰 G05). 걸린 송신이 끝나지 않은 동안 새로 쌓을 수 있는 양은
// 상한에서 보내는 중인 양을 뺀 만큼이다. Lane 을 두 번 막아 Flush 만 돌게 하고 송신 완료는 처리되지 않게 한다:
// [막기1, Flush, 막기2] 순서로 넣고 막기1 을 풀면 Flush 가 쌓인 것을 _sending 으로 옮겨 WSASend 를 건 뒤 막기2 에
// 걸린다. 송신 완료(HandleSend)는 막기2 뒤에 줄을 서므로 _sending 은 그대로 남는다.
TEST_P(SessionLanes, SendLimitCountsBytesInFlight)
{
    constexpr auto Limit = std::size_t{64} * 1024;
    Server server{Network::MaxPacketSize, Limit};
    const auto client = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == 1; }));
    const auto session = server.SessionAt(0);
    const auto packet = Packet(0x0101, std::vector<std::byte>(1000));
    const auto laneCount = server.network.Count();

    // 막기를 푸는 스위치. server 뒤에 만들어 먼저 사라지므로, 중간에 ASSERT 로 나가도 promise 가 사라지며 기다리던
    // 일이 깨어난다(broken_promise). Lane 이 멈춘 채로 끝나지 않는다.
    std::promise<void> gate1;
    std::promise<void> gate2;
    const auto released1 = gate1.get_future().share();
    const auto released2 = gate2.get_future().share();
    for (auto i = std::size_t{}; i < laneCount; ++i)
    {
        ASSERT_TRUE(server.network.At(i).Post([released1] { released1.wait(); }));
    }
    auto sent = std::size_t{};
    while ((sent + 1) * packet.size() <= Limit - packet.size()) // 상한 바로 아래까지(Flush 는 막기1 뒤에 줄을 선다)
    {
        ASSERT_TRUE(session->Send(packet));
        ++sent;
    }
    auto entered = std::vector<std::future<void>>{};
    for (auto i = std::size_t{}; i < laneCount; ++i)
    {
        auto promise = std::make_shared<std::promise<void>>(); // 테스트가 먼저 끝나도 일이 쓸 수 있게
        entered.push_back(promise->get_future());
        ASSERT_TRUE(server.network.At(i).Post(
            [released2, promise]
            {
                promise->set_value();
                released2.wait();
            }));
    }
    gate1.set_value();
    for (const auto& future : entered) // 막기2 에 들어왔다 = 같은 Lane 의 Flush 가 이미 돌았다
    {
        ASSERT_EQ(future.wait_for(5s), std::future_status::ready);
    }

    auto more = std::size_t{};
    while (more < 1000 && session->Send(packet))
    {
        ++more;
    }
    gate2.set_value();
    EXPECT_LE((sent + more) * packet.size(), Limit) << "in flight " << sent << " packets, then queued " << more;
    EXPECT_FALSE(session->IsConnected());
}

// Lane 밖의 Send(A)가 돌아온 뒤 Lane 안에서 부른 Send(B)는 A 뒤에 나간다(Codex 리뷰 R2). 지금은 둘 다 잠금 안에서
// 적재해 부른 순서대로다(예전에는 A 를 Lane 에 넘겨, 바로 쌓은 B 가 앞지를 수 있었다).
TEST_P(SessionLanes, SendInsideLaneDoesNotOvertakeEarlierOutsideSend)
{
    Server server;
    const auto a = Packet(0x0201, Body({1}));
    const auto b = Packet(0x0202, Body({2}));
    std::promise<void> entered;
    std::promise<void> go;
    const auto goFuture = go.get_future().share();
    server.events.onPacket = [&entered, goFuture, &b](Session& session)
    {
        entered.set_value();
        goFuture.wait();
        EXPECT_TRUE(session.Send(b));
    };
    const auto client = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == 1; }));
    Send(client, Packet(0x0101, {}));
    entered.get_future().wait();
    {
        const auto session = server.SessionAt(0);
        EXPECT_TRUE(session->Send(a)); // 테스트 스레드(Lane 밖). Lane 은 OnPacket 에 잡혀 있다
    }
    go.set_value();
    auto expected = a;
    expected.insert(expected.end(), b.begin(), b.end());
    EXPECT_EQ(RecvExactly(client, expected.size()), expected);
}

// Lane 밖(다른 그룹)에서 부른 Send 는 송신 버퍼에 바로 적재되고, 부른 순서대로 도착한다.
TEST_P(SessionLanes, SendsFromOutsideLaneKeepOrder)
{
    Server server;
    const auto client = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == 1; }));
    auto expected = std::vector<std::byte>{};
    {
        const auto session = server.SessionAt(0);
        for (auto i = int32_t{0}; i < 100; ++i)
        {
            auto packet = Packet(static_cast<uint16_t>(0x0100 + i), Body({static_cast<uint8_t>(i)}));
            expected.insert(expected.end(), packet.begin(), packet.end());
            EXPECT_TRUE(session->Send(packet));
        }
    }
    EXPECT_EQ(RecvExactly(client, expected.size()), expected);
}

// 이 파일의 수신 도우미는 서버가 아무것도 보내지 않거나 닫지 않아도 멈추지 않는다(리뷰 G22). 회귀로 바이트가 빠지거나
// 끊김이 전해지지 않으면 테스트가 실패해야지 멈추면 안 된다. RecvExactly 는 받은 데까지, ServerClosed 는 false 를
// 돌려줘야 한다(시간 초과를 닫힘으로 보지 않는다).
TEST(Session, RecvHelpersDoNotBlockForeverWhenServerSilent)
{
    Server server;
    auto silentForRecv = Connect(server.listener->Port());
    auto silentForClose = Connect(server.listener->Port());
    ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == 2; }));
    auto received = std::async(std::launch::async, [&silentForRecv] { return RecvExactly(silentForRecv, 1).size(); });
    auto closed = std::async(std::launch::async, [&silentForClose] { return ServerClosed(silentForClose); });
    const auto receivedReady = received.wait_for(10s) == std::future_status::ready;
    const auto closedReady = closed.wait_for(10s) == std::future_status::ready;
    EXPECT_TRUE(receivedReady) << "RecvExactly blocks forever";
    EXPECT_TRUE(closedReady) << "ServerClosed blocks forever";
    if (!receivedReady || !closedReady)
    {
        silentForRecv.Close(); // 막힌 recv 를 깨워 테스트가 멈추지 않게 한다
        silentForClose.Close();
    }
    if (receivedReady)
    {
        EXPECT_EQ(received.get(), 0u);
    }
    if (closedReady)
    {
        EXPECT_FALSE(closed.get()) << "timeout is not a close";
    }
}

// 여러 스레드의 Send, 다른 스레드의 Disconnect, 상대 닫기(짝수 회차 FIN, 홀수 회차 RST)가 한꺼번에 겹쳐도
// OnDisconnected 는 세션마다 정확히 한 번, 이유는 이 경합에서 나올 수 있는 것 중 하나, 끝난 뒤 Send 는 false, 세션은
// 사라진다(리뷰 G07).
TEST_P(SessionLanes, SendDisconnectAndPeerCloseRaceNotifiesOnce)
{
    constexpr auto Rounds = int32_t{200};
    constexpr auto Senders = int32_t{3};
    Server server;
    const auto packet = Packet(0x0101, std::vector<std::byte>(100));
    for (auto round = int32_t{0}; round < Rounds; ++round)
    {
        auto client = Connect(server.listener->Port());
        ASSERT_TRUE(WaitUntil([&] { return server.SessionCount() == static_cast<std::size_t>(round) + 1; }));
        auto session = server.SessionAt(static_cast<std::size_t>(round));
        ASSERT_NE(session, nullptr);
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
            workers.push_back(std::async(std::launch::async,
                                         [&]
                                         {
                                             while (!go.load(std::memory_order_acquire))
                                             {
                                             }
                                             const auto deadline = std::chrono::steady_clock::now() + 5s;
                                             while (session->Send(packet) &&
                                                    std::chrono::steady_clock::now() < deadline)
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
                                         session->Disconnect();
                                     }));
        go.store(true, std::memory_order_release);
        client.Close();
        for (auto& worker : workers)
        {
            ASSERT_EQ(worker.wait_for(10s), std::future_status::ready) << "round " << round;
        }
        EXPECT_FALSE(session->IsConnected());
        EXPECT_FALSE(session->Send(packet)) << "round " << round;
        session.reset();
        ASSERT_TRUE(WaitUntil([&] { return server.events.disconnectCount.load() >= static_cast<uint32_t>(round) + 1; }))
            << "round " << round;
    }
    std::this_thread::sleep_for(100ms); // 두 번째 알림이 온다면 올 시간
    EXPECT_EQ(server.events.disconnectCount.load(), static_cast<uint32_t>(Rounds));
    EXPECT_TRUE(WaitUntil([&] { return server.AllSessionsGone(); }));
    const std::scoped_lock lock{server.events.mutex};
    for (const auto reason : server.events.reasons)
    {
        EXPECT_TRUE(reason == DisconnectReason::Requested || reason == DisconnectReason::Closed ||
                    reason == DisconnectReason::Error || reason == DisconnectReason::SendOverflow)
            << "reason " << static_cast<int32_t>(reason);
    }
}

#pragma warning(pop)
