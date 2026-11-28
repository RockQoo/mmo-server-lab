using BenchmarkDotNet.Attributes;

namespace Bench;

// 브로드캐스트 참조 비용의 C# 기준선(C++ Bench/SessionRefBench.cpp 와 같은 모양). C# 은 GC 가 세션 수명을 맡아 참조
// 수(+1/-1)가 없다. 세션마다 하는 일은 "배열에서 참조를 꺼내 IsConnected(Volatile.Read) 확인 → 데이터 한 번 읽기"다.
// 진짜 Session 은 연결된 소켓이 있어야 만들어져서, Session 의 확인 코드(Volatile.Read(ref _disconnecting) == 0)와 같은
// FakeSession 을 쓴다.
//
// 모양(C++ 과 같다)
//   Shared     스레드 N개가 같은 1000개를 0번부터 같은 순서로
//   Staggered  같은 1000개를 시작 위치만 스레드마다 다르게
//   Split      스레드마다 자기 몫(1000/N 개)만
// 전체 일의 양(TotalOps)은 고정하고 스레드 수로 나눈다. 측정 틀이 스레드 수만큼 늘어나는지는 NoopBench.Team 으로 본다.
public class SessionRefBench
{
    private const int TotalOps = 1 << 22; // C++ 과 같은 횟수
    private const int SessionCount = 1000;

    private readonly FakeSession[] _sessions = new FakeSession[SessionCount];
    private ThreadTeam? _team;

    public enum Mode
    {
        Shared,
        Staggered,
        Split,
    }

    [Params(1, 2, 4, 8)]
    public int Threads { get; set; }

    [Params(Mode.Shared, Mode.Staggered, Mode.Split)]
    public Mode Shape { get; set; }

    [GlobalSetup]
    public void Setup()
    {
        for (var i = 0; i < SessionCount; ++i)
        {
            _sessions[i] = new FakeSession();
        }
        _team = new ThreadTeam(Threads);
    }

    [GlobalCleanup]
    public void Cleanup() => _team?.Dispose();

    [Benchmark(OperationsPerInvoke = TotalOps)]
    public void CheckConnected() => _team!.RunEach(t =>
    {
        var (begin, end, start) = RangeFor(Shape, t, Threads);
        var ops = TotalOps / Threads;
        var sink = 0;
        var index = start;
        for (var i = 0; i < ops; ++i)
        {
            var session = _sessions[index];
            if (session.IsConnected)
            {
                sink += session.Data;
            }
            index = index + 1 == end ? begin : index + 1;
        }
        GC.KeepAlive(sink);
    });

    private static (int Begin, int End, int Start) RangeFor(Mode mode, int thread, int threads)
    {
        if (mode == Mode.Split)
        {
            var per = SessionCount / threads;
            return (per * thread, per * (thread + 1), per * thread);
        }
        return (0, SessionCount, mode == Mode.Staggered ? SessionCount / threads * thread : 0);
    }

    // Session 의 연결 확인과 같은 코드(Volatile.Read), 데이터 한 칸
    private sealed class FakeSession
    {
        private int _disconnecting;

        public int Data { get; } = 1;

        public bool IsConnected => Volatile.Read(ref _disconnecting) == 0;

        public void Disconnect() => Interlocked.Exchange(ref _disconnecting, 1); // Session 과 같은 모양(측정에선 안 씀)
    }
}
