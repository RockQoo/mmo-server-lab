using System.Diagnostics;
namespace Messaging.Tests;

// C++ LaneGroupSetTest 와 같은 내용(잘못 쓰기는 C# 이 예외라 테스트가 하나 더 있다).
public class LaneGroupSetTest
{
    // 만든 그룹만 찾을 수 있고, 같은 종류는 늘 같은 그룹이다.
    [Fact]
    public async Task FindsOnlyAddedKinds()
    {
        await using var groups = new LaneGroupSet();
        var basic = groups.Add(LaneGroupKind.Basic, 2);
        Assert.Equal(2, basic.Count);
        Assert.Same(basic, groups.Find(LaneGroupKind.Basic));
        Assert.Same(basic, groups.Get(LaneGroupKind.Basic));
        Assert.Null(groups.Find(LaneGroupKind.Db));
        Assert.Null(groups.Find(LaneGroupKind.None));
        Assert.Throws<KeyNotFoundException>(() => groups.Get(LaneGroupKind.Db));
    }

    // 그룹의 Lane 에 넣은 일이 돈다.
    [Fact]
    public async Task RunsPostedJobs()
    {
        await using var groups = new LaneGroupSet();
        groups.Add(LaneGroupKind.Basic, 2);
        var ran = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        Assert.True(groups.Get(LaneGroupKind.Basic).LaneFor(7).TryPost(ran.SetResult));
        await ran.Task.WaitAsync(TimeSpan.FromSeconds(5), TestContext.Current.CancellationToken);
    }

    // 선언 순서(Network 다음 Basic)로 멈춘다. Basic 의 일이 Network 에 계속 넣다가 Network 가 먼저 멈춰 거절되는 것을
    // 본 뒤에야 끝난다. 순서가 반대면(Basic 먼저) Basic 의 DisposeAsync 가 그 일을 기다리는 동안 Network 는 멈추지 않아
    // 거절을 끝내 못 보고 시간 초과로 실패한다.
    [Fact]
    public async Task DisposesInDeclarationOrder()
    {
        var sawNetworkStopped = false;
        var groups = new LaneGroupSet();
        var network = groups.Add(LaneGroupKind.Network, 1);
        var basic = groups.Add(LaneGroupKind.Basic, 1);
        var started = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        Assert.True(basic[0].TryPost(() =>
        {
            started.SetResult();
            var start = Stopwatch.GetTimestamp();
            while (Stopwatch.GetElapsedTime(start) < TimeSpan.FromSeconds(2))
            {
                if (!network[0].TryPost(() => { }))
                {
                    sawNetworkStopped = true;
                    return;
                }
                Thread.Sleep(1);
            }
        }));
        await started.Task;
        await groups.DisposeAsync();
        await groups.DisposeAsync(); // 두 번 불러도 된다

        Assert.True(sawNetworkStopped); // DisposeAsync 가 Basic 의 일이 끝나기를 기다렸으므로 락 없이 읽어도 된다
    }

    // 멈춘 뒤에도 그룹 객체는 남아 TryPost 가 false 를 준다.
    [Fact]
    public async Task PostAfterDisposeReturnsFalse()
    {
        var groups = new LaneGroupSet();
        var basic = groups.Add(LaneGroupKind.Basic, 1);
        await groups.DisposeAsync();
        Assert.False(basic[0].TryPost(() => { }));
    }

    // 잘못 쓰기: None, 정의되지 않은 값(Codex 리뷰 R1), 같은 종류 두 번, 멈춘 뒤 Add.
    [Fact]
    public async Task AddRejectsMisuse()
    {
        var groups = new LaneGroupSet();
        Assert.Throws<ArgumentOutOfRangeException>(() => groups.Add(LaneGroupKind.None, 1));
        Assert.Throws<ArgumentOutOfRangeException>(() => groups.Add((LaneGroupKind)(-1), 1));
        Assert.Throws<ArgumentOutOfRangeException>(() => groups.Add((LaneGroupKind)99, 1));
        Assert.Null(groups.Find((LaneGroupKind)(-1)));
        Assert.Throws<KeyNotFoundException>(() => groups.Get((LaneGroupKind)(-1)));
        groups.Add(LaneGroupKind.Db, 1);
        Assert.Throws<ArgumentException>(() => groups.Add(LaneGroupKind.Db, 1));
        await groups.DisposeAsync();
        Assert.Throws<ObjectDisposedException>(() => groups.Add(LaneGroupKind.Tick, 1));
    }
}
