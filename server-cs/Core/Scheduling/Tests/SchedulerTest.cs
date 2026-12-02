using System.Runtime.CompilerServices;
using Messaging;
using Microsoft.Extensions.Time.Testing;

namespace Scheduling.Tests;

// FakeTimeProvider 로 시간을 직접 넘긴다(Advance). 타이머 콜백은 Advance 안에서 불리고, 일은 Lane 에서 돌므로
// 확인하기 전에 DrainAsync 로 Lane 에 넣은 일이 끝나기를 기다린다. 일이 쓴 값은 그 뒤에 읽는다.
public sealed class SchedulerTest
{
    private static readonly TimeSpan s_patience = TimeSpan.FromSeconds(2);

    // 지금까지 lane 에 넣은 일이 모두 끝날 때까지 기다린다
    private static async Task DrainAsync(Lane lane)
    {
        var done = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        Assert.True(lane.TryPost(done.SetResult));
        await done.Task.WaitAsync(s_patience, TestContext.Current.CancellationToken);
    }

    [Fact]
    public async Task AfterRunsOnceOnGivenLane()
    {
        var time = new FakeTimeProvider();
        await using var lane = new Lane();
        await using var scheduler = new Scheduler(time);
        var count = 0;
        var inLane = false;

        scheduler.After(TimeSpan.FromSeconds(3), lane, () =>
        {
            count++;
            inLane = lane.IsInLane;
        });
        time.Advance(TimeSpan.FromSeconds(2));
        await DrainAsync(lane);
        Assert.Equal(0, count); // 아직 시각 전

        time.Advance(TimeSpan.FromSeconds(1));
        await DrainAsync(lane);
        time.Advance(TimeSpan.FromSeconds(10));
        await DrainAsync(lane);

        Assert.Equal(1, count);
        Assert.True(inLane); // 타이머 콜백이 아니라 Lane 에서
    }

    [Fact]
    public async Task EveryRepeatsUntilCanceled()
    {
        var time = new FakeTimeProvider();
        await using var lane = new Lane();
        await using var scheduler = new Scheduler(time);
        var count = 0;

        var id = scheduler.Every(TimeSpan.FromSeconds(5), lane, () => count++);
        for (var i = 0; i < 3; i++)
        {
            time.Advance(TimeSpan.FromSeconds(5));
            await DrainAsync(lane);
        }
        Assert.Equal(3, count);

        Assert.True(scheduler.Cancel(id));
        Assert.False(scheduler.Cancel(id));
        time.Advance(TimeSpan.FromSeconds(30));
        await DrainAsync(lane);
        Assert.Equal(3, count);
    }

    [Fact]
    public async Task CanceledBeforeDueDoesNotRun()
    {
        var time = new FakeTimeProvider();
        await using var lane = new Lane();
        await using var scheduler = new Scheduler(time);
        var ran = false;

        var id = scheduler.After(TimeSpan.FromSeconds(1), lane, () => ran = true);
        Assert.True(scheduler.Cancel(id));
        time.Advance(TimeSpan.FromSeconds(5));
        await DrainAsync(lane);

        Assert.False(ran);
        Assert.False(scheduler.Cancel(default));
    }

    // 시각이 돼 Lane 에 이미 넣었지만 Lane 이 바빠 아직 안 돈 회차도 Cancel 이 막는다(버프 만료 직전 해제 같은 경우)
    [Fact]
    public async Task CancelStopsRunAlreadyPostedToBusyLane()
    {
        var time = new FakeTimeProvider();
        await using var lane = new Lane();
        await using var scheduler = new Scheduler(time);
        using var gate = new ManualResetEventSlim();
        Assert.True(lane.TryPost(() => gate.Wait(s_patience))); // Lane 을 막아 둔다
        var ran = false;

        var id = scheduler.After(TimeSpan.FromSeconds(1), lane, () => ran = true);
        time.Advance(TimeSpan.FromSeconds(1)); // 콜백이 Lane 에 회차를 넣는다(Advance 안에서)
        Assert.True(scheduler.Cancel(id));
        gate.Set();
        await DrainAsync(lane);

        Assert.False(ran);
    }

    [Fact]
    public async Task OneShotCancelAfterRunReturnsFalse()
    {
        var time = new FakeTimeProvider();
        await using var lane = new Lane();
        await using var scheduler = new Scheduler(time);
        var ran = false;

        var id = scheduler.After(TimeSpan.FromSeconds(1), lane, () => ran = true);
        time.Advance(TimeSpan.FromSeconds(1));
        await DrainAsync(lane);

        Assert.True(ran);
        Assert.False(scheduler.Cancel(id));
    }

    // 주기 일이 자기 Lane 안에서 자기 자신을 지우면 그 뒤로 돌지 않는다(독 데미지가 HP 0 에서 멈춤)
    [Fact]
    public async Task PeriodicJobCanCancelItselfInLane()
    {
        var time = new FakeTimeProvider();
        await using var lane = new Lane();
        await using var scheduler = new Scheduler(time);
        var count = 0;
        var canceled = false;
        TimerId id = default;

        id = scheduler.Every(TimeSpan.FromSeconds(1), lane, () =>
        {
            if (++count == 3)
            {
                canceled = scheduler.Cancel(id);
            }
        });
        for (var i = 0; i < 10; i++)
        {
            time.Advance(TimeSpan.FromSeconds(1));
            await DrainAsync(lane);
        }

        Assert.Equal(3, count);
        Assert.True(canceled);
    }

    [Fact]
    public async Task DisposeDropsPendingAndRejectsNew()
    {
        var time = new FakeTimeProvider();
        await using var lane = new Lane();
        var scheduler = new Scheduler(time);
        var ran = false;

        scheduler.After(TimeSpan.FromSeconds(1), lane, () => ran = true);
        await scheduler.DisposeAsync();
        await scheduler.DisposeAsync(); // 두 번 불러도 된다

        Assert.Equal(default, scheduler.After(TimeSpan.FromSeconds(1), lane, () => ran = true));
        time.Advance(TimeSpan.FromSeconds(5));
        await DrainAsync(lane);
        Assert.False(ran);
    }

    // 리뷰 G27(C++ ConcurrentStopIsSafe 자리): 여러 스레드가 동시에 Dispose 해도 모두 돌아오고, 그 뒤에는 남은 타이머가 돌지
    // 않고 새 등록을 받지 않는다. 같이 출발시켜 여러 번 한다.
    [Fact]
    public async Task ConcurrentDisposeIsSafe()
    {
        const int Rounds = 50;
        const int Disposers = 4;
        var patience = TimeSpan.FromSeconds(5);
        var ct = TestContext.Current.CancellationToken;
        for (var round = 0; round < Rounds; round++)
        {
            var time = new FakeTimeProvider();
            await using var lane = new Lane();
            await using var scheduler = new Scheduler(time); // 끝에 한 번 더 Dispose 하는 것도 된다
            var ran = 0; // Lane 의 일만 쓴다
            for (var i = 0; i < 10; i++)
            {
                scheduler.After(TimeSpan.FromSeconds(1), lane, () => ran++);
                scheduler.Every(TimeSpan.FromSeconds(1), lane, () => ran++);
            }
            using var start = new Barrier(Disposers);
            var disposers = Enumerable.Range(0, Disposers).Select(_ => Task.Run(async () =>
            {
                Assert.True(start.SignalAndWait(patience, ct));
                await scheduler.DisposeAsync();
            }, ct)).ToArray();
            await Task.WhenAll(disposers).WaitAsync(patience, ct);

            Assert.Equal(default, scheduler.After(TimeSpan.FromSeconds(1), lane, () => ran++));
            time.Advance(TimeSpan.FromSeconds(5));
            await DrainAsync(lane);
            Assert.Equal(0, ran);
        }
    }

    // 실제 시계(TimeProvider.System)로도 돈다: 짧은 시간 하나만 확인한다
    [Fact]
    public async Task RunsWithSystemClock()
    {
        await using var lane = new Lane();
        await using var scheduler = new Scheduler();
        var done = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);

        scheduler.After(TimeSpan.FromMilliseconds(10), lane, done.SetResult);

        await done.Task.WaitAsync(s_patience, TestContext.Current.CancellationToken);
    }

    // 닫힌 Lane 이 회차를 거절하면 한 번짜리는 목록에서도 지운다(리뷰 R3): 남아 있으면 Cancel 이 true 를 돌려준다
    [Fact]
    public async Task OneShotRejectedByClosedLaneIsForgotten()
    {
        var time = new FakeTimeProvider();
        var lane = new Lane();
        await lane.DisposeAsync();
        await using var scheduler = new Scheduler(time);
        var ran = false;

        var id = scheduler.After(TimeSpan.FromSeconds(1), lane, () => ran = true);
        time.Advance(TimeSpan.FromSeconds(1)); // 콜백의 TryPost 가 false

        Assert.False(scheduler.Cancel(id));
        Assert.False(ran);
    }

    // 타이머를 못 만들면(범위 밖 시간) 예외를 그대로 던지고 등록을 남기지 않는다(리뷰 R4): 일이 붙잡은 객체가 풀린다
    [Fact]
    public async Task FailedTimerCreationLeavesNoEntry()
    {
        await using var lane = new Lane();
        await using var scheduler = new Scheduler(); // 실제 시계: 약 49.7일(0xFFFFFFFE ms)보다 긴 시간은 거절한다

        var captured = AddTooLongTimer(scheduler, lane);
        GC.Collect();
        GC.WaitForPendingFinalizers();
        GC.Collect();

        Assert.False(captured.IsAlive);
    }

    // 일이 붙잡을 객체를 이 함수 안에서만 만든다(테스트 함수의 지역 변수가 객체를 살려 두지 않게)
    [MethodImpl(MethodImplOptions.NoInlining)]
    private static WeakReference AddTooLongTimer(Scheduler scheduler, Lane lane)
    {
        var payload = new object();
        Assert.Throws<ArgumentOutOfRangeException>(() =>
            scheduler.After(TimeSpan.FromDays(100), lane, () => GC.KeepAlive(payload)));
        return new WeakReference(payload);
    }

    // 리뷰 G40: Dispose 전에 시작해 TryPost 직전에 있던 타이머 콜백이 있으면, DisposeAsync 는 그 콜백이 끝날 때까지 돌아오지
    // 않는다(돌아온 뒤 Lane 에 새 회차가 들어가지 않는다. C++ Stop 이 타이머 스레드를 join 하는 것과 같은 뜻). 그 콜백이 넣은
    // 회차는 Lane 이 처리한다. 시험용 타이머의 DisposeAsync 는 System 타이머처럼 도는 콜백이 끝난 뒤 끝난다.
    // 수정 전(Dispose 가 ITimer.Dispose 만 부름)에는 콜백이 Dispose 뒤에 회차를 넣어 일이 돌았다.
    [Fact]
    public async Task DisposeWaitsForTimerCallbackInFlight()
    {
        var time = new InFlightTimeProvider();
        await using var lane = new Lane();
        var scheduler = new Scheduler(time);
        var ran = 0; // Lane 의 일만 쓴다
        scheduler.After(TimeSpan.FromSeconds(1), lane, () => ran++);
        var release = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        time.Timers.Single().StartCallback(release.Task); // 콜백이 시작해 TryPost 직전에서 멈춰 있다

        var disposing = scheduler.DisposeAsync().AsTask();
        await Task.Delay(100, TestContext.Current.CancellationToken);
        Assert.False(disposing.IsCompleted, "DisposeAsync returned while a timer callback was still running");

        release.SetResult();
        await disposing.WaitAsync(s_patience, TestContext.Current.CancellationToken);
        Assert.True(time.Timers.Single().CallbackFinished); // 돌아왔을 때 콜백은 이미 끝났다(더 넣을 것이 없다)
        await DrainAsync(lane);
        Assert.Equal(1, ran); // DisposeAsync 가 돌아오기 전에 넣은 회차는 Lane 이 처리한다
    }

    // 리뷰 G40 다시 리뷰 R1: Cancel 로 이미 목록에서 지운 타이머의 콜백이 돌고 있어도 DisposeAsync 는 그 콜백이 끝날 때까지
    // 돌아오지 않는다(돌아온 뒤 그 콜백이 Lane 에 넣지 않게). 취소 표시 때문에 일은 돌지 않는다.
    [Fact]
    public async Task DisposeWaitsForCanceledTimerCallbackInFlight()
    {
        var time = new InFlightTimeProvider();
        await using var lane = new Lane();
        var scheduler = new Scheduler(time);
        var ran = 0; // Lane 의 일만 쓴다
        var id = scheduler.After(TimeSpan.FromSeconds(1), lane, () => ran++);
        var release = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        time.Timers.Single().StartCallback(release.Task);
        Assert.True(scheduler.Cancel(id));

        var disposing = scheduler.DisposeAsync().AsTask();
        await Task.Delay(100, TestContext.Current.CancellationToken);
        Assert.False(disposing.IsCompleted, "DisposeAsync returned while a canceled timer callback was still running");

        release.SetResult();
        await disposing.WaitAsync(s_patience, TestContext.Current.CancellationToken);
        Assert.True(time.Timers.Single().CallbackFinished);
        await DrainAsync(lane);
        Assert.Equal(0, ran);
    }

    // 리뷰 G40 다시 리뷰 R2: 타이머 해제가 예외를 던져도(넣어 준 TimeProvider 의 잘못) Cancel 은 그 예외를 그대로 알리고,
    // DisposeAsync 는 그 타이머를 영원히 기다리지 않는다.
    [Fact]
    public async Task TimerDisposeThatThrowsDoesNotHangDispose()
    {
        await using var lane = new Lane();
        var scheduler = new Scheduler(new ThrowingDisposeTimeProvider());
        var id = scheduler.After(TimeSpan.FromSeconds(1), lane, () => { });
        Assert.Throws<InvalidOperationException>(() => scheduler.Cancel(id));
        await scheduler.DisposeAsync().AsTask().WaitAsync(s_patience, TestContext.Current.CancellationToken);
    }

    private sealed class ThrowingDisposeTimeProvider : TimeProvider
    {
        public override ITimer CreateTimer(TimerCallback callback, object? state, TimeSpan dueTime, TimeSpan period) =>
            new ThrowingDisposeTimer();

        private sealed class ThrowingDisposeTimer : ITimer
        {
            public bool Change(TimeSpan dueTime, TimeSpan period) => true;

            public void Dispose() => throw new InvalidOperationException("timer dispose failed");

            public ValueTask DisposeAsync() => throw new InvalidOperationException("timer dispose failed");
        }
    }

    // 콜백을 시간이 아니라 시험이 시작시키는 시계. DisposeAsync 는 도는 콜백이 끝난 뒤 끝난다(System 타이머와 같다)
    private sealed class InFlightTimeProvider : TimeProvider
    {
        public List<InFlightTimer> Timers { get; } = [];

        public override ITimer CreateTimer(TimerCallback callback, object? state, TimeSpan dueTime, TimeSpan period)
        {
            var timer = new InFlightTimer(callback, state);
            Timers.Add(timer);
            return timer;
        }
    }

    private sealed class InFlightTimer(TimerCallback callback, object? state) : ITimer
    {
        private Task _running = Task.CompletedTask;

        public bool CallbackFinished => _running.IsCompletedSuccessfully;

        // 콜백을 다른 스레드에서 시작하고 release 가 끝날 때까지 콜백 안(Lane 에 넣기 전)에서 기다리게 한다
        public void StartCallback(Task release) => _running = Task.Run(async () =>
        {
            await release.ConfigureAwait(false);
            callback(state);
        });

        public bool Change(TimeSpan dueTime, TimeSpan period) => true;

        public void Dispose()
        {
        }

        public ValueTask DisposeAsync() => new(_running);
    }
}
