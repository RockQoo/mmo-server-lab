#include <benchmark/benchmark.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "Network/SessionHandle.h"
#include "Network/SessionSlotTable.h"
#include "ThreadTeam.h"

// 세션 수명 R&D(performance.html 계획 I) ③ 브로드캐스트 참조 비용. 소켓 없이 "세션 참조 얻기 → 한 번 만지기 → 놓기"만
// 잰다. 브로드캐스트는 Lane 이 주변 세션마다 이것을 한 번씩 한다.
//
//   A안  weak_ptr::lock() → shared_ptr 소멸(세션마다 제어 블록의 원자 증가·감소)
//   C안  SessionSlotTable::TryPin(handle) → Unpin(index)(슬롯 상태 CAS 한 번 + 원자 감소 한 번)
//
// 모양
//   Shared  스레드 N개가 같은 1000개 세션에 브로드캐스트한다(같은 카운터를 두고 다툰다. Zone 의 여러 Lane 이 겹치는
//           시야에 보낼 때의 최악)
//   Staggered  같은 1000개를 시작 위치만 스레드마다 다르게(실제 Lane 들이 겹치는 시야에 보내는 모양에 가깝다)
//   Split   스레드마다 자기 몫(1000/N 개)만. 다툼이 없다(기준)
// Shared 는 모든 스레드가 0번부터 같은 순서로 돌아 같은 순간 같은 카운터를 두드린다(일부러 만든 최악).
// 전체 일의 양(TotalOps)은 고정하고 스레드 수로 나눈다. TeamNoop 으로 측정 틀이 스레드 수만큼 늘어나는지 본다.
// volatile sink 는 스레드마다 자기 변수(BufferPoolBench.cpp 주석 "DoNotOptimize").
//
// 2026-11-29 추가(결과를 바르게 읽으려고)
//   ReadCheck         세션마다 따로 할당한 객체에서 atomic 읽기 하나로 끊김만 확인. C# Bench/SessionRefBench 와 같은 일
//                     (C++ vs C# 은 이것끼리 비교한다. WeakLock·SlotPin 은 쓰기가 있어 C# 과 하는 일이 다르다)
//   WeakLockSeparate  A안과 같지만 shared_ptr(new): 참조 수(제어 블록)와 세션 데이터를 떨어뜨린다(make_shared 가 둘을
//   붙여
//                     다툼이 커진다는 가설 확인)
//   ZoneWith*Io       존 스레드 1개가 1000명에게 브로드캐스트하는 동안 IOCP 흉내 스레드 N개가 같은 세션들의 참조
//   수(핀)를
//                     계속 +1/-1 한다(우리 구조의 실제 다툼 모양). 존 스레드의 처리량만 잰다. IOCP 흉내는 쉬지 않고
//                     고쳐서 실제(패킷이 올 때만)보다 훨씬 심한 최악이다.

namespace
{
    constexpr int64_t TotalOps = int64_t{1} << 22;
    constexpr uint32_t SessionCount = 1000;

    // A안 세션 흉내: 연결마다 따로 할당되는 객체(크기는 상관없다, 재는 것은 제어 블록)
    struct FakeSession
    {
        std::array<std::byte, 256> data{};
    };

    enum class Mode : uint8_t
    {
        Shared,
        Staggered,
        Split,
    };

    // 스레드 t 가 도는 세션 범위와 시작 위치
    struct Range
    {
        uint32_t begin{};
        uint32_t end{};
        uint32_t start{};
    };

    Range RangeFor(const Mode mode, const int32_t thread, const int32_t threads)
    {
        if (mode == Mode::Split)
        {
            const auto per = SessionCount / static_cast<uint32_t>(threads);
            const auto begin = per * static_cast<uint32_t>(thread);
            return {.begin = begin, .end = begin + per, .start = begin};
        }
        const auto start =
            mode == Mode::Staggered ? SessionCount / static_cast<uint32_t>(threads) * static_cast<uint32_t>(thread) : 0;
        return {.begin = 0, .end = SessionCount, .start = start};
    }

    void SessionRefNoop(benchmark::State& state)
    {
        const auto threads = static_cast<int32_t>(state.range(0));
        const auto ops = TotalOps / threads;
        Bench::ThreadTeam team(threads);
        for (auto iteration : state)
        {
            team.Run(
                [ops](int32_t)
                {
                    volatile int64_t sink{};
                    for (auto i = int64_t{0}; i < ops; ++i)
                    {
                        sink = i;
                    }
                });
        }
        state.SetItemsProcessed(state.iterations() * TotalOps);
    }

    template <Mode M>
    void WeakLock(benchmark::State& state)
    {
        const auto threads = static_cast<int32_t>(state.range(0));
        const auto ops = TotalOps / threads;
        auto owners = std::vector<std::shared_ptr<FakeSession>>{};
        auto sessions = std::vector<std::weak_ptr<FakeSession>>{};
        for (auto i = uint32_t{}; i < SessionCount; ++i)
        {
            owners.push_back(std::make_shared<FakeSession>()); // 걸어 둔 I/O 가 쥔 참조 역할
            sessions.push_back(owners.back());
        }
        Bench::ThreadTeam team(threads);
        for (auto iteration : state)
        {
            team.Run(
                [&, ops](const int32_t t)
                {
                    const auto range = RangeFor(M, t, threads);
                    volatile std::byte sink{};
                    auto index = range.start;
                    for (auto i = int64_t{0}; i < ops; ++i)
                    {
                        if (const auto session = sessions[index].lock())
                        {
                            sink = session->data[0];
                        }
                        index = index + 1 == range.end ? range.begin : index + 1;
                    }
                });
        }
        state.SetItemsProcessed(state.iterations() * TotalOps);
    }

    template <Mode M>
    void SlotPin(benchmark::State& state)
    {
        const auto threads = static_cast<int32_t>(state.range(0));
        const auto ops = TotalOps / threads;
        Network::SessionSlotTable table{SessionCount};
        auto handles = std::vector<Network::SessionHandle>{};
        auto data = std::vector<FakeSession>(SessionCount); // C안은 슬롯 내용이 배열에 붙어 있다
        for (auto i = uint32_t{}; i < SessionCount; ++i)
        {
            handles.push_back(*table.Acquire()); // 시작 핀 = 걸어 둔 I/O 가 쥔 핀 역할
        }
        Bench::ThreadTeam team(threads);
        for (auto iteration : state)
        {
            team.Run(
                [&, ops](const int32_t t)
                {
                    const auto range = RangeFor(M, t, threads);
                    volatile std::byte sink{};
                    auto index = range.start;
                    for (auto i = int64_t{0}; i < ops; ++i)
                    {
                        const auto handle = handles[index];
                        if (table.TryPin(handle))
                        {
                            sink = data[handle.index].data[0];
                            (void)table.Unpin(handle.index); // 시작 핀이 남아 있어 마지막이 아니다
                        }
                        index = index + 1 == range.end ? range.begin : index + 1;
                    }
                });
        }
        state.SetItemsProcessed(state.iterations() * TotalOps);
    }
    // C# FakeSession 과 같은 일: 따로 할당한 객체, 끊김 확인은 읽기 하나
    struct ReadSession
    {
        ReadSession() = default;
        ~ReadSession() = default;
        ReadSession(const ReadSession&) = delete;
        ReadSession& operator=(const ReadSession&) = delete;
        ReadSession(ReadSession&&) = delete;
        ReadSession& operator=(ReadSession&&) = delete;

        std::atomic<int32_t> disconnecting{};
        FakeSession session{};
    };

    template <Mode M>
    void ReadCheck(benchmark::State& state)
    {
        const auto threads = static_cast<int32_t>(state.range(0));
        const auto ops = TotalOps / threads;
        auto sessions = std::vector<std::unique_ptr<ReadSession>>{};
        for (auto i = uint32_t{}; i < SessionCount; ++i)
        {
            sessions.push_back(std::make_unique<ReadSession>());
        }
        Bench::ThreadTeam team(threads);
        for (auto iteration : state)
        {
            team.Run(
                [&, ops](const int32_t t)
                {
                    const auto range = RangeFor(M, t, threads);
                    // C# 과 같게: 지역 합계에 더하고 끝에 한 번만 volatile 에 쓴다(반복마다 쓰면 C# 보다 일이 많다)
                    volatile int32_t sink{};
                    auto sum = int32_t{};
                    auto index = range.start;
                    for (auto i = int64_t{0}; i < ops; ++i)
                    {
                        const auto& session = *sessions[index];
                        if (session.disconnecting.load(std::memory_order_acquire) == 0)
                        {
                            sum += static_cast<int32_t>(session.session.data[0]) + 1;
                        }
                        index = index + 1 == range.end ? range.begin : index + 1;
                    }
                    sink = sum;
                });
        }
        state.SetItemsProcessed(state.iterations() * TotalOps);
    }

    template <Mode M>
    void WeakLockSeparate(benchmark::State& state)
    {
        const auto threads = static_cast<int32_t>(state.range(0));
        const auto ops = TotalOps / threads;
        auto owners = std::vector<std::shared_ptr<FakeSession>>{};
        auto sessions = std::vector<std::weak_ptr<FakeSession>>{};
        for (auto i = uint32_t{}; i < SessionCount; ++i)
        {
            owners.push_back(std::shared_ptr<FakeSession>(new FakeSession{})); // 제어 블록을 따로 할당한다
            sessions.push_back(owners.back());
        }
        Bench::ThreadTeam team(threads);
        for (auto iteration : state)
        {
            team.Run(
                [&, ops](const int32_t t)
                {
                    const auto range = RangeFor(M, t, threads);
                    volatile std::byte sink{};
                    auto index = range.start;
                    for (auto i = int64_t{0}; i < ops; ++i)
                    {
                        if (const auto session = sessions[index].lock())
                        {
                            sink = session->data[0];
                        }
                        index = index + 1 == range.end ? range.begin : index + 1;
                    }
                });
        }
        state.SetItemsProcessed(state.iterations() * TotalOps);
    }

    // 존 스레드(0번)는 1000명에게 브로드캐스트를 ZoneOps 번, 나머지(IOCP 흉내)는 존이 끝날 때까지 같은 세션들의 참조를
    // 쥐었다 놓는다. 처리량은 존 스레드 것만 센다.
    constexpr int64_t ZoneOps = int64_t{1} << 20;

    void ZoneWithWeakIo(benchmark::State& state)
    {
        const auto io = static_cast<int32_t>(state.range(0));
        auto owners = std::vector<std::shared_ptr<FakeSession>>{};
        auto sessions = std::vector<std::weak_ptr<FakeSession>>{};
        for (auto i = uint32_t{}; i < SessionCount; ++i)
        {
            owners.push_back(std::make_shared<FakeSession>());
            sessions.push_back(owners.back());
        }
        std::atomic<bool> done{};
        Bench::ThreadTeam team(io + 1);
        for (auto iteration : state)
        {
            done.store(false, std::memory_order_relaxed);
            team.Run(
                [&](const int32_t t)
                {
                    volatile std::byte sink{};
                    if (t == 0)
                    {
                        auto index = uint32_t{};
                        for (auto i = int64_t{0}; i < ZoneOps; ++i)
                        {
                            if (const auto session = sessions[index].lock())
                            {
                                sink = session->data[0];
                            }
                            index = index + 1 == SessionCount ? 0 : index + 1;
                        }
                        done.store(true, std::memory_order_release);
                        return;
                    }
                    // 걸어 둔 수신·송신이 참조를 쥐고 놓는 흉내(A안 _recvSelf·_sendSelf)
                    auto index = SessionCount / static_cast<uint32_t>(io + 1) * static_cast<uint32_t>(t);
                    while (!done.load(std::memory_order_acquire))
                    {
                        const auto copy = owners[index];
                        sink = copy->data[1];
                        index = index + 1 == SessionCount ? 0 : index + 1;
                    }
                });
        }
        state.SetItemsProcessed(state.iterations() * ZoneOps);
    }

    void ZoneWithSlotIo(benchmark::State& state)
    {
        const auto io = static_cast<int32_t>(state.range(0));
        Network::SessionSlotTable table{SessionCount};
        auto handles = std::vector<Network::SessionHandle>{};
        auto data = std::vector<FakeSession>(SessionCount);
        for (auto i = uint32_t{}; i < SessionCount; ++i)
        {
            handles.push_back(*table.Acquire());
        }
        std::atomic<bool> done{};
        Bench::ThreadTeam team(io + 1);
        for (auto iteration : state)
        {
            done.store(false, std::memory_order_relaxed);
            team.Run(
                [&](const int32_t t)
                {
                    volatile std::byte sink{};
                    if (t == 0)
                    {
                        auto index = uint32_t{};
                        for (auto i = int64_t{0}; i < ZoneOps; ++i)
                        {
                            const auto handle = handles[index];
                            if (table.TryPin(handle))
                            {
                                sink = data[handle.index].data[0];
                                (void)table.Unpin(handle.index);
                            }
                            index = index + 1 == SessionCount ? 0 : index + 1;
                        }
                        done.store(true, std::memory_order_release);
                        return;
                    }
                    // 걸어 둔 수신·송신이 핀을 쥐고 놓는 흉내
                    auto index = SessionCount / static_cast<uint32_t>(io + 1) * static_cast<uint32_t>(t);
                    while (!done.load(std::memory_order_acquire))
                    {
                        const auto handle = handles[index];
                        if (table.TryPin(handle))
                        {
                            sink = data[handle.index].data[1];
                            (void)table.Unpin(handle.index);
                        }
                        index = index + 1 == SessionCount ? 0 : index + 1;
                    }
                });
        }
        state.SetItemsProcessed(state.iterations() * ZoneOps);
    }
} // namespace

#define SESSION_REF_BENCH(func)                                                                                        \
    BENCHMARK(func)->Arg(1)->Arg(2)->Arg(4)->Arg(8)->UseRealTime()->Unit(benchmark::kMillisecond)

SESSION_REF_BENCH(SessionRefNoop);
SESSION_REF_BENCH(WeakLock<Mode::Shared>)->Name("WeakLock/Shared");
SESSION_REF_BENCH(SlotPin<Mode::Shared>)->Name("SlotPin/Shared");
SESSION_REF_BENCH(WeakLock<Mode::Staggered>)->Name("WeakLock/Staggered");
SESSION_REF_BENCH(SlotPin<Mode::Staggered>)->Name("SlotPin/Staggered");
SESSION_REF_BENCH(WeakLock<Mode::Split>)->Name("WeakLock/Split");
SESSION_REF_BENCH(SlotPin<Mode::Split>)->Name("SlotPin/Split");
SESSION_REF_BENCH(ReadCheck<Mode::Shared>)->Name("ReadCheck/Shared");
SESSION_REF_BENCH(ReadCheck<Mode::Split>)->Name("ReadCheck/Split");
SESSION_REF_BENCH(WeakLockSeparate<Mode::Shared>)->Name("WeakLockSeparate/Shared");
SESSION_REF_BENCH(WeakLockSeparate<Mode::Split>)->Name("WeakLockSeparate/Split");
BENCHMARK(ZoneWithWeakIo)->Arg(0)->Arg(1)->Arg(2)->Arg(4)->Arg(7)->UseRealTime()->Unit(benchmark::kMillisecond);
BENCHMARK(ZoneWithSlotIo)->Arg(0)->Arg(1)->Arg(2)->Arg(4)->Arg(7)->UseRealTime()->Unit(benchmark::kMillisecond);
