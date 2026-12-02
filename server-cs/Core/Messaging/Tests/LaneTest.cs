namespace Messaging.Tests;

// DisposeAsync 가 루프 끝을 기다리므로, 그 뒤에는 일이 쓴 값을 락 없이 읽어도 된다.
public class LaneTest
{
    [Fact]
    public async Task RunsJobsInPostedOrder()
    {
        var order = new List<int>();
        var lane = new Lane();
        for (var i = 0; i < 1000; i++)
        {
            var n = i;
            Assert.True(lane.TryPost(() => order.Add(n)));
        }
        await lane.DisposeAsync();

        Assert.Equal(Enumerable.Range(0, 1000), order);
    }

    [Fact]
    public async Task IsInLaneOnlyInsideJobs()
    {
        var inLane = false;
        var lane = new Lane();
        Assert.True(lane.TryPost(() => inLane = lane.IsInLane));
        await lane.DisposeAsync();

        Assert.True(inLane);
        Assert.False(lane.IsInLane);
    }

    // 다른 Lane의 일 안에서는 false(스레드 풀 스레드를 같이 써도 Lane 끼리 구분된다).
    [Fact]
    public async Task IsInLaneIsFalseInOtherLane()
    {
        var first = new Lane();
        await first.DisposeAsync();
        for (var i = 0; i < 20; i++)
        {
            var inFirst = true;
            var other = new Lane();
            Assert.True(other.TryPost(() => inFirst = first.IsInLane));
            await other.DisposeAsync();
            Assert.False(inFirst);
        }
    }

    // 여러 스레드가 동시에 넣어도 하나도 잃지 않고, 같은 생산자가 넣은 일끼리는 순서가 지켜진다.
    [Fact]
    public async Task KeepsOrderPerProducer()
    {
        const int Producers = 4;
        const int PerProducer = 10000;
        var seen = new List<(int Producer, int Seq)>(); // Lane 의 일만 쓴다
        var lane = new Lane();
        var running = 0; // 일이 동시에 두 개 돌면 1보다 커진다
        var overlapped = false;

        await Task.WhenAll(Enumerable.Range(0, Producers).Select(p => Task.Run(() =>
        {
            for (var n = 0; n < PerProducer; n++)
            {
                var seq = n;
                Assert.True(lane.TryPost(() =>
                {
                    // 일 안에서 Assert 가 던지면 FailFast 로 테스트 러너가 죽는다. 기록만 하고 밖에서 확인한다.
                    overlapped |= Interlocked.Increment(ref running) != 1;
                    seen.Add((p, seq));
                    Interlocked.Decrement(ref running);
                }));
            }
        }, TestContext.Current.CancellationToken)));
        await lane.DisposeAsync();

        Assert.False(overlapped);
        Assert.Equal(Producers * PerProducer, seen.Count);
        var next = new int[Producers];
        foreach (var (p, seq) in seen)
        {
            Assert.Equal(next[p]++, seq);
        }
    }

    // 리뷰 G19: 한 생산자의 TryPost 가 돌아온 뒤 다른 생산자가 넣은 일은 그 뒤에 돈다(넣은 스레드가 달라도
    // TryPost 가 끝난 순서대로, 결정 003). 두 스레드가 번갈아 넣고, 앞 TryPost 가 돌아온 것을 신호로 다음 스레드가 넣는다.
    // 첫 일이 Lane 을 막아 두어 일이 줄에 쌓인 상태에서 섞인다.
    [Fact]
    public async Task KeepsOrderAcrossProducers()
    {
        const int Total = 2000;
        var seen = new List<int>(Total); // Lane 의 일만 쓴다
        var lane = new Lane();
        using var gate = new ManualResetEventSlim(false);
        Assert.True(lane.TryPost(gate.Wait));
        var turn = 0; // 다음에 넣을 순번. 짝수는 생산자 0, 홀수는 생산자 1
        var posted = true;

        await Task.WhenAll(Enumerable.Range(0, 2).Select(p => Task.Run(() =>
        {
            for (var n = p; n < Total; n += 2)
            {
                var spin = new SpinWait();
                while (Volatile.Read(ref turn) != n)
                {
                    spin.SpinOnce();
                }
                var seq = n;
                posted &= lane.TryPost(() => seen.Add(seq));
                Volatile.Write(ref turn, n + 1); // TryPost 가 돌아온 뒤에 다른 생산자 차례
            }
        }, TestContext.Current.CancellationToken)));
        gate.Set();
        await lane.DisposeAsync();

        Assert.True(posted);
        Assert.Equal(Enumerable.Range(0, Total), seen);
    }

    // 멈출 때 이미 넣은 일은 버리지 않는다.
    [Fact]
    public async Task DisposeRunsRemainingJobs()
    {
        var done = 0;
        await using (var lane = new Lane())
        {
            for (var i = 0; i < 100; i++)
            {
                Assert.True(lane.TryPost(() => done++));
            }
        }
        Assert.Equal(100, done);
    }

    // 일 안에서 자기 Lane에 다음 일을 넣을 수 있다.
    [Fact]
    public async Task JobCanPostToItsOwnLane()
    {
        var second = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
        await using var lane = new Lane();
        var posted = false;
        Assert.True(lane.TryPost(() => posted = lane.TryPost(() => second.SetResult(lane.IsInLane))));

        Assert.True(await second.Task.WaitAsync(TestContext.Current.CancellationToken));
        Assert.True(posted); // 첫 일이 끝난 뒤에 둘째 일이 돌므로 여기서는 이미 쓰여 있다
    }

    // 리뷰 G27(C++ ConcurrentStopIsSafe 자리): 여러 스레드가 동시에 DisposeAsync 해도 모두 돌아오고, 돌아왔을 때는 넣은 일이
    // 모두 끝나 있다. 첫 일이 Lane 을 막아 두어 멈추는 쪽들이 남은 일을 같이 기다리는 중에 겹치게 한다.
    [Fact]
    public async Task ConcurrentDisposeIsSafe()
    {
        const int Rounds = 50;
        const int Disposers = 4;
        const int Jobs = 100;
        var patience = TimeSpan.FromSeconds(5);
        var ct = TestContext.Current.CancellationToken;
        for (var round = 0; round < Rounds; round++)
        {
            using var gate = new ManualResetEventSlim(false); // Lane 보다 먼저 만들어 Lane 이 멈춘 뒤에 Dispose 된다
            await using var lane = new Lane(); // 끝에 한 번 더 멈추는 것도 된다
            var ran = 0;
            Assert.True(lane.TryPost(gate.Wait));
            for (var i = 0; i < Jobs; i++)
            {
                Assert.True(lane.TryPost(() => Interlocked.Increment(ref ran)));
            }
            using var start = new Barrier(Disposers + 1); // 이 테스트 스레드도 같이 출발해 막은 일을 푼다
            var seen = new int[Disposers];
            var disposers = Enumerable.Range(0, Disposers).Select(d => Task.Run(async () =>
            {
                Assert.True(start.SignalAndWait(patience, ct));
                await lane.DisposeAsync();
                seen[d] = Volatile.Read(ref ran);
            }, ct)).ToArray();
            try
            {
                Assert.True(start.SignalAndWait(patience, ct));
            }
            finally
            {
                gate.Set(); // 장벽이 실패해도 막은 일을 푼다. 안 풀면 await using 의 DisposeAsync 가 영원히 기다린다
            }
            await Task.WhenAll(disposers).WaitAsync(patience, ct);

            Assert.All(seen, n => Assert.Equal(Jobs, n));
            Assert.False(lane.TryPost(() => { }));
        }
    }

    [Fact]
    public async Task RejectsAfterDispose()
    {
        var lane = new Lane();
        await lane.DisposeAsync();
        await lane.DisposeAsync(); // 두 번 불러도 된다

        Assert.False(lane.TryPost(() => { }));
    }

    [Fact]
    public async Task NullJobThrows()
    {
        await using var lane = new Lane();
        Assert.Throws<ArgumentNullException>(() => lane.TryPost(null!));
    }
}
