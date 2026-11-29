namespace Messaging;

// 서버 하나가 쓰는 그룹(LaneGroup)을 종류(LaneGroupKind)별로 담는다. C++ Messaging::LaneGroupSet 과 같은 역할이다.
// 싱글턴이 아니다. 서버(또는 테스트)가 하나 만들어 들고, 필요한 곳에 넘긴다.
//
// 쓰는 순서: 시작할 때 Add 로 필요한 그룹을 모두 만든다 → 돌면서 Get/Find 로 꺼낸다 → DisposeAsync.
// Add 는 시작할 때 한 스레드에서만 부른다(락이 없다). 다 만든 뒤의 Get/Find 는 읽기만 해서 어느 스레드에서 불러도 된다.
//
// C++ 과 다른 점(C#다운 방식):
//   멈추기와 해제가 DisposeAsync 하나다(C# LaneGroup 과 같다). 멈춘 뒤에도 그룹 객체는 남아 TryPost 가 false 를 준다.
//   잘못 쓰면 예외(C# 관례. C++ 은 ASSERT).
public sealed class LaneGroupSet : IAsyncDisposable
{
    private readonly LaneGroup?[] _groups = new LaneGroup?[(int)LaneGroupKind.Timer + 1]; // None 칸은 비워 둔다
    private bool _disposed;

    // 종류 하나에 Lane laneCount 개짜리 그룹을 만든다. None, 같은 종류 두 번, DisposeAsync 뒤는 예외.
    public LaneGroup Add(LaneGroupKind kind, int laneCount)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        if (kind == LaneGroupKind.None || !IsInRange(kind))
        {
            throw new ArgumentOutOfRangeException(nameof(kind), kind, "LaneGroupSet.Add needs a real kind");
        }
        if (_groups[(int)kind] is not null)
        {
            throw new ArgumentException($"LaneGroupSet.Add twice for {kind}", nameof(kind));
        }
        var group = new LaneGroup(laneCount);
        _groups[(int)kind] = group;
        return group;
    }

    // 만든 그룹. 없으면 null(만들지 않은 종류를 쓰는 서버도 있다).
    public LaneGroup? Find(LaneGroupKind kind) => IsInRange(kind) ? _groups[(int)kind] : null;

    // 만든 그룹. 없으면 KeyNotFoundException(서버가 만든다고 정한 종류를 꺼낼 때).
    public LaneGroup Get(LaneGroupKind kind) =>
        Find(kind) ?? throw new KeyNotFoundException($"LaneGroupSet has no {kind} group");

    // 선언 순서(배열 순서)로 그룹을 하나씩 멈춘다. 각 그룹은 이미 받은 일을 모두 처리한 뒤 끝난다. 두 번 불러도 된다.
    public async ValueTask DisposeAsync()
    {
        _disposed = true;
        foreach (var group in _groups)
        {
            if (group is not null)
            {
                await group.DisposeAsync().ConfigureAwait(false);
            }
        }
    }

    // 정의되지 않은 값((LaneGroupKind)(-1) 같은)도 막는다. uint 로 바꾸면 음수는 아주 큰 수가 되어 한 번에 걸러진다.
    private bool IsInRange(LaneGroupKind kind) => (uint)kind < (uint)_groups.Length;
}
