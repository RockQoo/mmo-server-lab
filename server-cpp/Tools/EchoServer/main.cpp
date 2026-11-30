// 에코 서버(C++). 받은 패킷을 그대로 Send 로 돌려준다. 세션 수명 R&D(performance.html 계획 I)의 두 안을 실행 인자로
// 고른다. EchoClient(C++·C#)가 부하를 건다. 2초마다 연결 수와 프로세스 메모리(working set)를 찍는다(④).
// C# server-cs/Tools/EchoServer 와 같은 역할. A·C 비교가 끝나 진 쪽을 지울 때 --session 도 없앤다.
//
//     EchoServer --port 7000 --session A|C --threads 8 [--lanes 8] [--mode basic|direct] [--basic 8] [--pool 8]
//
// A안은 Network 그룹 구조(docs/journal/network-group.html)다: IOCP 스레드 --threads 개는 완료만 꺼내 넘기고, 받기·에코·
// 보내기는 세션의 Network Lane(--lanes 개, 키 = 접속 순번)에서 돈다. C안은 아직 IOCP 스레드에서 다 한다.
//   --mode basic(기본): 설계대로. Network Lane 은 전달만 하고 PacketDispatcher 가 Basic 그룹(--basic 개, 키 = 세션
//   Id)에
//                       넘긴다. Basic Lane 이 답을 만들어 Send(송신 버퍼에 적재) → Network Lane 이 모아 WSASend. 끊김
//                       정리도 Basic.
//   --mode direct:      비교용. OnPacket(Network Lane) 안에서 바로 답한다.
//   --pool 8(기본):     Network·Basic Lane 이 일꾼 8개(WorkerPool)를 같이 쓰는 풀 Lane(2026-11-30 검증,
//   performance.html
//                       사례 17: basic +13~25%). --pool 0 은 비교용 이전 방식(Lane 마다 전용 스레드).

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "Messaging/LaneGroupKind.h"
#include "Messaging/LaneGroupSet.h"
#include "Network/IoEngine.h"
#include "Network/Listener.h"
#include "Network/PacketDispatcher.h"
#include "Network/PacketHeader.h"
#include "Network/Session.h"
#include "Network/SessionPool.h"
#include "Network/Socket.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <Psapi.h>

namespace
{
    struct Options
    {
        uint16_t port{7000};
        char session{'A'};
        uint32_t threads{8};
        uint32_t lanes{8};          // A안 Network Lane 수
        uint32_t basic{8};          // A안 basic 모드 Basic Lane 수
        uint32_t pool{8};           // A안 풀 Lane 일꾼 수. 0 이면 Lane 마다 전용 스레드(비교용)
        bool direct{};              // A안 direct 모드(OnPacket 에서 바로 답)
        uint32_t maxSessions{4096}; // C안 슬롯 수
    };

    Options ParseOptions(const int32_t argc, char** argv)
    {
        auto options = Options{};
        for (auto i = int32_t{1}; i + 1 < argc; i += 2)
        {
            const auto name = std::string_view{argv[i]};
            const auto value = std::string_view{argv[i + 1]};
            if (name == "--port")
            {
                options.port = static_cast<uint16_t>(std::stoul(std::string{value}));
            }
            else if (name == "--session")
            {
                options.session = value.empty() ? 'A' : value[0];
            }
            else if (name == "--threads")
            {
                options.threads = static_cast<uint32_t>(std::stoul(std::string{value}));
            }
            else if (name == "--lanes")
            {
                options.lanes = static_cast<uint32_t>(std::stoul(std::string{value}));
            }
            else if (name == "--pool")
            {
                options.pool = static_cast<uint32_t>(std::stoul(std::string{value}));
            }
            else if (name == "--basic")
            {
                options.basic = static_cast<uint32_t>(std::stoul(std::string{value}));
            }
            else if (name == "--mode")
            {
                options.direct = value == "direct";
            }
            else if (name == "--max-sessions")
            {
                options.maxSessions = static_cast<uint32_t>(std::stoul(std::string{value}));
            }
        }
        return options;
    }

    double WorkingSetMb()
    {
        PROCESS_MEMORY_COUNTERS counters{};
        counters.cb = sizeof(counters);
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)) == 0)
        {
            return 0.0;
        }
        return static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
    }

    // 받은 패킷을 그대로 다시 만든다(작은 패킷은 스택, 큰 패킷은 힙)
    template <typename SendFn>
    void Echo(const Network::PacketHeader header, const std::span<const std::byte> body, SendFn send)
    {
        constexpr auto StackSize = std::size_t{4096};
        auto stack = std::array<std::byte, StackSize>{};
        auto heap = std::vector<std::byte>{};
        auto packet = std::span<std::byte>{};
        if (header.size <= StackSize)
        {
            packet = std::span{stack}.first(header.size);
        }
        else
        {
            heap.resize(header.size);
            packet = heap;
        }
        Network::WritePacketHeader(packet.first<Network::PacketHeaderSize>(), header);
        std::memcpy(packet.data() + Network::PacketHeaderSize, body.data(), body.size());
        send(std::span<const std::byte>{packet});
    }

    constexpr uint16_t EchoPacketId{0x0101}; // EchoClient(C++·C#)가 보내는 번호

    // basic 모드의 에코 처리 함수(Basic Lane). 답을 만들어 Send 한다(송신 버퍼에 적재, 송신은 Network Lane).
    void EchoOnBasic(Network::Session& session, const Network::PacketHeader header,
                     const std::span<const std::byte> body)
    {
        auto reply = std::vector<std::byte>(header.size);
        Network::WritePacketHeader(std::span{reply}.first<Network::PacketHeaderSize>(), header);
        std::memcpy(reply.data() + Network::PacketHeaderSize, body.data(), body.size());
        (void)session.Send(reply);
    }

    // A안: Session(shared_ptr). 걸어 둔 I/O 가 세션을 살려 두므로 서버는 쥐지 않는다.
    // dispatcher·basic 이 있으면 basic 모드(Network Lane 은 전달만), 없으면 direct 모드.
    class EchoEventsA final : public Network::SessionEvents
    {
    public:
        EchoEventsA(const Network::PacketDispatcher* dispatcherIn, Messaging::LaneGroup* basicIn)
            : dispatcher{dispatcherIn}, basic{basicIn}
        {
        }
        EchoEventsA(const EchoEventsA&) = delete;
        EchoEventsA& operator=(const EchoEventsA&) = delete;
        EchoEventsA(EchoEventsA&&) = delete;
        EchoEventsA& operator=(EchoEventsA&&) = delete;
        ~EchoEventsA() = default;

        void OnPacket(Network::Session& session, const Network::PacketHeader header,
                      const std::span<const std::byte> body) override
        {
            if (dispatcher == nullptr)
            {
                Echo(header, body, [&session](const std::span<const std::byte> packet) { (void)session.Send(packet); });
                return;
            }
            if (!dispatcher->Dispatch(session, header, body))
            {
                session.Disconnect(); // 모르는 번호(또는 받은 패킷 상한 초과)
            }
        }

        void OnDisconnected(Network::Session& session, Network::DisconnectReason /*reason*/,
                            uint32_t /*osError*/) override
        {
            if (basic == nullptr)
            {
                connected.fetch_sub(1, std::memory_order_relaxed);
                return;
            }
            // 규칙: Network Lane 은 전달만. 정리는 처리 함수와 같은 Basic Lane 에 넘겨 앞서 넘긴 패킷 처리 뒤에 돈다.
            (void)basic->LaneFor(session.Id()).Post([this] { connected.fetch_sub(1, std::memory_order_relaxed); });
        }

        const Network::PacketDispatcher* dispatcher;
        Messaging::LaneGroup* basic;
        std::atomic<int32_t> connected{};
    };

    // C안: SessionPool + SessionHandle
    class EchoEventsC final : public Network::SessionPoolEvents
    {
    public:
        EchoEventsC() = default;
        EchoEventsC(const EchoEventsC&) = delete;
        EchoEventsC& operator=(const EchoEventsC&) = delete;
        EchoEventsC(EchoEventsC&&) = delete;
        EchoEventsC& operator=(EchoEventsC&&) = delete;
        ~EchoEventsC() = default;

        void OnPacket(const Network::SessionHandle handle, const Network::PacketHeader header,
                      const std::span<const std::byte> body) override
        {
            Echo(header, body,
                 [this, handle](const std::span<const std::byte> packet) { (void)pool->Send(handle, packet); });
        }

        void OnDisconnected(Network::SessionHandle /*handle*/, Network::DisconnectReason /*reason*/,
                            uint32_t /*osError*/) override
        {
        }

        Network::SessionPool* pool{};
    };

    [[noreturn]] void ReportForever(const char* name, const std::function<std::size_t()>& sessions)
    {
        for (;;)
        {
            std::printf("server=cpp-%s sessions=%zu workingSetMB=%.1f\n", name, sessions(), WorkingSetMb());
            std::fflush(stdout);
            std::this_thread::sleep_for(std::chrono::seconds{2});
        }
    }
} // namespace

int main(const int32_t argc, char** argv)
{
    const auto options = ParseOptions(argc, argv);
    std::printf("C++ EchoServer session=%c mode=%s threads=%u lanes=%u basic=%u pool=%u port=%u\n", options.session,
                options.direct ? "direct" : "basic", options.threads, options.lanes, options.basic, options.pool,
                options.port);

    if (options.session == 'C')
    {
        EchoEventsC events;                                             // 풀보다 오래
        Network::IoEngine engine("EchoServer", options.threads);        // NOLINT(misc-const-correctness)
        Network::SessionPool pool(engine, events, options.maxSessions); // 엔진보다 먼저 사라진다
        events.pool = &pool;
        auto listener = Network::Listener::Open(engine, "127.0.0.1", options.port,
                                                [&pool](Network::Socket socket)
                                                {
                                                    if (const auto added = pool.Add(std::move(socket)); !added)
                                                    {
                                                        std::printf("add failed: %s\n", added.error().c_str());
                                                    }
                                                });
        if (!listener)
        {
            std::printf("listen failed: %s\n", listener.error().c_str());
            return 1;
        }
        ReportForever("C", [&pool] { return pool.UsedCount(); });
    }

    Messaging::LaneGroupSet groups(options.pool); // 엔진보다 오래(멈추는 순서: IoEngine → Lane)
    const auto addGroup = [&groups, &options](const Messaging::LaneGroupKind kind,
                                              const std::size_t count) -> Messaging::LaneGroup&
    { return options.pool > 0 ? groups.AddPooled(kind, count) : groups.Add(kind, count); };
    auto& network = addGroup(Messaging::LaneGroupKind::Network, options.lanes);
    Network::PacketDispatcher dispatcher;
    Messaging::LaneGroup* basic{};
    if (!options.direct)
    {
        basic = &addGroup(Messaging::LaneGroupKind::Basic, options.basic);
        dispatcher.Register(EchoPacketId, *basic, &EchoOnBasic);
    }
    EchoEventsA events{options.direct ? nullptr : &dispatcher, basic}; // 세션보다 오래
    Network::IoEngine engine("EchoServer", options.threads);           // NOLINT(misc-const-correctness)
    std::atomic<uint64_t> nextKey{};                                   // onAccept 는 여러 IOCP 스레드에서 동시에 불린다
    auto listener = Network::Listener::Open(engine, "127.0.0.1", options.port,
                                            [&engine, &events, &network, &nextKey](Network::Socket socket)
                                            {
                                                auto& lane =
                                                    network.LaneFor(nextKey.fetch_add(1, std::memory_order_relaxed));
                                                if (Network::Session::Start(engine, std::move(socket), events, lane))
                                                {
                                                    events.connected.fetch_add(1, std::memory_order_relaxed);
                                                }
                                            });
    if (!listener)
    {
        std::printf("listen failed: %s\n", listener.error().c_str());
        return 1;
    }
    ReportForever("A", [&events] { return static_cast<std::size_t>(events.connected.load()); });
}
