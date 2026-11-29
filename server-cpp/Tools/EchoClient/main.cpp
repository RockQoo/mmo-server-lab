// 에코 부하 클라이언트(C++). 연결 K개마다 패킷 D개를 띄워 두고(파이프라인), 에코가 돌아오면 그 연결이 다음 패킷을
// 보낸다. 본문 앞 8바이트에 보낸 시각(steady_clock, ns)을 넣어 왕복 지연을 잰다. 서버는 바이트를 그대로 돌려주기만 해서
// 어느 언어의 EchoServer 에도 붙는다. 측정 방식은 C# server-cs/Tools/EchoClient 와 같다(performance.html 계획 I ①).
//
//     EchoClient --port 7000 --connections 64 --depth 4 --size 64 --warmup 1 --seconds 3 --threads 4 [--iocp 2]
//
// 지연 분포는 연결마다 자기 칸 배열에 넣고 끝에 합친다(한 연결의 이벤트는 한 번에 하나라 다툼이 없다). 칸 나누기는
// Metrics::LatencyHistogram 과 같다(C# 과 같은 칸).
// 스레드는 서버와 같은 Network 그룹 구조다: IOCP 스레드 --iocp 개는 완료만 넘기고, 연결의 일은 Network Lane(--threads
// 개)에서. 접속은 막히는 connect() 로 한다: Core 에 아직 Connector(ConnectEx)가 없다. 생기면 바꾼다.

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "Messaging/LaneGroupKind.h"
#include "Messaging/LaneGroupSet.h"
#include "Metrics/LatencyHistogram.h"
#include "Network/IoEngine.h"
#include "Network/PacketHeader.h"
#include "Network/Session.h"
#include "Network/Socket.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <WinSock2.h> // WS2tcpip.h 보다 먼저

#include <WS2tcpip.h>

namespace
{
    using Clock = std::chrono::steady_clock;

    enum class Phase : uint8_t
    {
        None, // 0 값(enum 규칙). 쓰지 않는다
        WarmingUp,
        Measuring,
        Stopping,
    };

    std::atomic<Phase> g_phase{Phase::WarmingUp};

    struct Options
    {
        uint16_t port{7000};
        uint32_t connections{64};
        uint32_t depth{4};
        uint32_t size{64};
        uint32_t warmup{1};
        uint32_t seconds{3};
        uint32_t threads{4}; // Network Lane 수
        uint32_t iocp{2};    // IOCP 스레드 수
    };

    Options ParseOptions(const int32_t argc, char** argv)
    {
        auto options = Options{};
        for (auto i = int32_t{1}; i + 1 < argc; i += 2)
        {
            const auto name = std::string_view{argv[i]};
            const auto value = static_cast<uint32_t>(std::stoul(argv[i + 1]));
            if (name == "--port")
            {
                options.port = static_cast<uint16_t>(value);
            }
            else if (name == "--connections")
            {
                options.connections = value;
            }
            else if (name == "--depth")
            {
                options.depth = value;
            }
            else if (name == "--size")
            {
                options.size = value;
            }
            else if (name == "--warmup")
            {
                options.warmup = value;
            }
            else if (name == "--seconds")
            {
                options.seconds = value;
            }
            else if (name == "--threads")
            {
                options.threads = value;
            }
            else if (name == "--iocp")
            {
                options.iocp = value;
            }
        }
        options.size = std::max<uint32_t>(options.size, Network::PacketHeaderSize + sizeof(int64_t));
        if (options.size > Network::MaxPacketSize)
        {
            std::printf("--size must be at most %zu (packet header size is 16 bits)\n", Network::MaxPacketSize);
            std::exit(1);
        }
        return options;
    }

    int64_t NowNs() noexcept
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
    }

    // 연결 하나. 이벤트는 한 번에 하나씩 오므로(Session 규칙) 측정 칸은 잠금 없이 고친다. 보낼 패킷(_packet)만은
    // 처음 depth 개를 보내는 메인 스레드와 에코를 받은 Network Lane 이 같이 쓰므로 _sendMutex 로 막는다(C# 과 같다).
    class Connection final : public Network::SessionEvents
    {
    public:
        explicit Connection(const uint32_t size) : _packet(size)
        {
            Network::WritePacketHeader(std::span{_packet}.first<Network::PacketHeaderSize>(),
                                       {.size = static_cast<uint16_t>(size), .id = 0x0101});
        }
        Connection(const Connection&) = delete;
        Connection& operator=(const Connection&) = delete;
        Connection(Connection&&) = delete;
        Connection& operator=(Connection&&) = delete;
        ~Connection() = default;

        void Start(Network::IoEngine& engine, Network::Socket socket, Messaging::Lane& lane)
        {
            auto started = Network::Session::Start(engine, std::move(socket), *this, lane);
            if (started)
            {
                _session = std::move(*started);
            }
            else
            {
                std::printf("session start failed: %s\n", started.error().c_str());
            }
        }

        void SendNext(Network::Session& session)
        {
            const std::scoped_lock lock{_sendMutex}; // 시각 쓰기부터 Send 의 복사가 끝날 때까지
            const auto now = NowNs();
            std::memcpy(_packet.data() + Network::PacketHeaderSize, &now, sizeof(now));
            (void)session.Send(_packet);
        }

        void SendFirst()
        {
            if (_session)
            {
                SendNext(*_session);
            }
        }

        void Stop()
        {
            if (_session)
            {
                _session->Disconnect();
            }
        }

        void OnPacket(Network::Session& session, Network::PacketHeader /*header*/,
                      const std::span<const std::byte> body) override
        {
            auto sent = int64_t{};
            std::memcpy(&sent, body.data(), sizeof(sent));
            const auto phase = g_phase.load(std::memory_order_relaxed);
            if (phase == Phase::Measuring)
            {
                const auto elapsed = std::max<int64_t>(0, NowNs() - sent);
                ++buckets[Metrics::LatencyHistogram::BucketOf(static_cast<uint64_t>(elapsed))];
                ++echoes;
            }
            if (phase != Phase::Stopping)
            {
                SendNext(session);
            }
        }

        void OnDisconnected(Network::Session& /*session*/, Network::DisconnectReason /*reason*/,
                            uint32_t /*osError*/) override
        {
            if (g_phase.load(std::memory_order_relaxed) != Phase::Stopping)
            {
                unexpectedDisconnect = true;
            }
            disconnected.store(true, std::memory_order_release);
        }

        std::array<int64_t, Metrics::LatencyHistogram::BucketCount> buckets{};
        int64_t echoes{};
        bool unexpectedDisconnect{};
        std::atomic<bool> disconnected{};

    private:
        std::mutex _sendMutex;
        std::vector<std::byte> _packet;
        std::shared_ptr<Network::Session> _session;
    };

    Network::Socket Connect(const uint16_t port)
    {
        auto client = Network::Socket{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &remote.sin_addr);
        if (connect(static_cast<SOCKET>(client.Native()), reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)) !=
            0)
        {
            std::printf("connect failed (WSA %d)\n", WSAGetLastError());
            return Network::Socket{};
        }
        const BOOL noDelay = TRUE;
        setsockopt(static_cast<SOCKET>(client.Native()), IPPROTO_TCP, TCP_NODELAY,
                   reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
        return client;
    }

    // 칸에서 q 분위의 위쪽 경계(ns)
    int64_t Percentile(const std::array<int64_t, Metrics::LatencyHistogram::BucketCount>& buckets, const int64_t total,
                       const double q)
    {
        const auto target = static_cast<int64_t>(std::ceil(static_cast<double>(total) * q));
        auto seen = int64_t{};
        for (auto bucket = std::size_t{}; bucket < buckets.size(); ++bucket)
        {
            seen += buckets[bucket];
            if (target > 0 && seen >= target)
            {
                return Metrics::LatencyHistogram::UpperBoundOf(bucket);
            }
        }
        return 0;
    }
} // namespace

int main(const int argc, char** argv)
{
    const auto options = ParseOptions(argc, argv);
    auto connections = std::vector<std::unique_ptr<Connection>>{}; // 엔진보다 오래 산다(이벤트를 받는 쪽)
    Messaging::LaneGroupSet groups;                                // 엔진보다 오래(멈추는 순서: IoEngine → Lane)
    auto& network = groups.Add(Messaging::LaneGroupKind::Network, options.threads);
    Network::IoEngine engine("EchoClient", options.iocp); // NOLINT(misc-const-correctness)
    for (auto i = uint32_t{}; i < options.connections; ++i)
    {
        auto socket = Connect(options.port);
        if (!socket.IsValid())
        {
            return 1;
        }
        connections.push_back(std::make_unique<Connection>(options.size));
        connections.back()->Start(engine, std::move(socket), network.LaneFor(uint64_t{i}));
    }
    for (const auto& connection : connections)
    {
        for (auto d = uint32_t{}; d < options.depth; ++d)
        {
            connection->SendFirst();
        }
    }

    std::this_thread::sleep_for(std::chrono::seconds{options.warmup});
    g_phase.store(Phase::Measuring, std::memory_order_relaxed);
    const auto started = Clock::now();
    std::this_thread::sleep_for(std::chrono::seconds{options.seconds});
    g_phase.store(Phase::Stopping, std::memory_order_relaxed);
    const auto elapsed = std::chrono::duration<double>(Clock::now() - started).count();

    auto buckets = std::array<int64_t, Metrics::LatencyHistogram::BucketCount>{};
    auto echoes = int64_t{};
    auto unexpected = uint32_t{};
    for (const auto& connection : connections)
    {
        connection->Stop();
    }
    // 끊김을 기다린 뒤 엔진과 Lane 을 멈추고 읽는다. 둘 다 끝나야 콜백이 칸을 더 고치지 않는다(시간 안에 안 끊긴
    // 연결이 있어도 읽기가 겹치지 않는다).
    const auto deadline = Clock::now() + std::chrono::seconds{5};
    auto timedOut = uint32_t{};
    for (const auto& connection : connections)
    {
        while (!connection->disconnected.load(std::memory_order_acquire) && Clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        timedOut += connection->disconnected.load(std::memory_order_acquire) ? 0 : 1;
    }
    engine.Stop();
    groups.Stop();
    if (timedOut > 0)
    {
        std::printf("warning: %u connection(s) did not disconnect within 5s\n", timedOut);
    }
    for (const auto& connection : connections)
    {
        echoes += connection->echoes;
        unexpected += connection->unexpectedDisconnect ? 1 : 0;
        for (auto bucket = std::size_t{}; bucket < buckets.size(); ++bucket)
        {
            buckets[bucket] += connection->buckets[bucket];
        }
    }
    std::printf("client=cpp connections=%u depth=%u size=%u echoesPerSec=%.0f p50us=%.1f p99us=%.1f disconnected=%u\n",
                options.connections, options.depth, options.size, static_cast<double>(echoes) / elapsed,
                static_cast<double>(Percentile(buckets, echoes, 0.50)) / 1000.0,
                static_cast<double>(Percentile(buckets, echoes, 0.99)) / 1000.0, unexpected);
    return 0;
}
