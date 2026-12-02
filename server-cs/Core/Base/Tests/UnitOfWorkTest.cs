namespace Base.Tests;

// C++ UnitOfWorkTest 와 같은 내용. 실패 표시 뒤 Add·성공(0) 표시·같은 인스턴스 두 번 Add(리뷰 G41)의 Trace.Assert 와 Apply 예외의
// FailFast(리뷰 G10)는 프로세스를 끝내 xUnit 으로 확인할 수 없다(AssertTest 주석과 같은 이유).
public class UnitOfWorkTest
{
    private static readonly Ruid s_requestId = new(12345);

    [Fact]
    public void AddAppliesAndRecords()
    {
        var player = new FakePlayer();
        using var uow = new TestUnitOfWork(s_requestId);
        Assert.True(uow.IsEmpty);

        uow.Add(new GoldWork(player, -300));
        uow.Add(new AddItemWork(player, 2, "shield"));

        Assert.Equal(700, player.Gold);
        Assert.Equal(2, player.Items.Count);
        Assert.Equal(2, uow.Count);
        Assert.False(uow.HasError);
        Assert.Equal(s_requestId, uow.RequestId);
    }

    [Fact]
    public void SuccessKeepsChanges()
    {
        var player = new FakePlayer();
        using (var uow = new TestUnitOfWork(s_requestId))
        {
            uow.Add(new GoldWork(player, 500));
            uow.Add(new TitleWork(player, "hero"));
            uow.Add(new RemoveItemWork(player, 1));
        }

        Assert.Equal(1500, player.Gold);
        Assert.Equal("hero", player.Title);
        Assert.Empty(player.Items);
        Assert.Empty(player.RollbackLog);
    }

    [Fact]
    public void ErrorRollsBackEverythingInReverseOrder()
    {
        var before = new FakePlayer();
        var player = new FakePlayer();
        using (var uow = new TestUnitOfWork(s_requestId))
        {
            uow.Add(new GoldWork(player, -300));
            uow.Add(new TitleWork(player, "hero"));
            uow.Add(new AddItemWork(player, 2, "shield"));
            uow.Add(new RemoveItemWork(player, 1));
            uow.SetErrorCode(TestError.InventoryFull);
        }

        Assert.Equal(before.Gold, player.Gold);
        Assert.Equal(before.Title, player.Title);
        Assert.Equal(before.Items, player.Items);
        Assert.Equal(["remove", "add", "title:none", "gold"], player.RollbackLog);
    }

    // 같은 값을 두 번 Set 하면 역순이어야 처음 값으로 돌아온다(앞에서부터 되돌리면 중간 값 "a" 가 남는다)
    [Fact]
    public void ReverseOrderRestoresFirstValueOfRepeatedSet()
    {
        var player = new FakePlayer();
        using (var uow = new TestUnitOfWork(s_requestId))
        {
            uow.Add(new TitleWork(player, "a"));
            uow.Add(new TitleWork(player, "b"));
            Assert.Equal("b", player.Title);
            uow.SetErrorCode(TestError.NotEnoughGold);
        }

        Assert.Equal("none", player.Title);
    }

    [Fact]
    public void KeepsFirstErrorCode()
    {
        using var uow = new TestUnitOfWork(s_requestId);
        uow.SetErrorCode(TestError.NotEnoughGold);
        uow.SetErrorCode(TestError.InventoryFull);
        Assert.True(uow.HasError);
        Assert.Equal((int)TestError.NotEnoughGold, uow.Error);
    }

    [Fact]
    public void ErrorWithoutWorkDoesNothing()
    {
        var before = new FakePlayer();
        var player = new FakePlayer();
        using (var uow = new TestUnitOfWork(s_requestId))
        {
            uow.SetErrorCode(TestError.NotEnoughGold);
        }

        Assert.Equal(before.Gold, player.Gold);
        Assert.Empty(player.RollbackLog);
    }

    // Dispose 를 두 번 불러도 결말은 한 번(using 과 직접 Dispose 가 겹쳐도 두 번 되돌리지 않는다)
    [Fact]
    public void DisposeTwiceFinishesOnce()
    {
        var player = new FakePlayer();
        var uow = new TestUnitOfWork(s_requestId);
        uow.Add(new GoldWork(player, -300));
        uow.SetErrorCode(TestError.NotEnoughGold);
        uow.Dispose();
        uow.Dispose();
        Assert.Equal(1000, player.Gold);
        Assert.Equal(1, uow.FinishCount);
    }

    // 결말 뒤의 변경은 Apply 전에 거절한다(결말이 다시 오지 않아 메모리만 바뀌는 것을 막는다, Codex 리뷰 R2)
    [Fact]
    public void AddAfterDisposeThrowsBeforeApply()
    {
        var player = new FakePlayer();
        var uow = new TestUnitOfWork(s_requestId);
        uow.Dispose();
        Assert.Throws<ObjectDisposedException>(() => uow.Add(new GoldWork(player, -300)));
        Assert.Throws<ObjectDisposedException>(() => uow.SetErrorCode(TestError.NotEnoughGold));
        Assert.Equal(1000, player.Gold);
    }

    private enum TestError
    {
        Success = 0,
        NotEnoughGold = 1,
        InventoryFull = 2,
    }

    // 시험용 플레이어 데이터(실제는 Common 의 PlayerData)
    private sealed class FakePlayer
    {
        public long Gold { get; set; } = 1000;
        public string Title { get; set; } = "none";
        public Dictionary<long, string> Items { get; } = new() { [1] = "sword" };
        public List<string> RollbackLog { get; } = []; // Rollback 이 불린 순서
    }

    // 증감: 되돌리기는 빼기
    private sealed class GoldWork(FakePlayer player, long delta) : IWork
    {
        public void Apply() => player.Gold += delta;

        public void Rollback()
        {
            player.Gold -= delta;
            player.RollbackLog.Add("gold");
        }
    }

    // 값 바꾸기: Prev 를 들고 있다가 되돌린다
    private sealed class TitleWork(FakePlayer player, string newTitle) : IWork
    {
        private string _prev = string.Empty;

        public void Apply()
        {
            _prev = player.Title;
            player.Title = newTitle;
        }

        public void Rollback()
        {
            player.Title = _prev;
            player.RollbackLog.Add("title:" + _prev);
        }
    }

    // 생성: 되돌리기는 지우기
    private sealed class AddItemWork(FakePlayer player, long id, string name) : IWork
    {
        public void Apply() => player.Items.Add(id, name);

        public void Rollback()
        {
            player.Items.Remove(id);
            player.RollbackLog.Add("add");
        }
    }

    // 삭제: 지운 내용 전체(Prev)를 들고 있다가 되살린다
    private sealed class RemoveItemWork(FakePlayer player, long id) : IWork
    {
        private string _prev = string.Empty;

        public void Apply()
        {
            _prev = player.Items[id];
            player.Items.Remove(id);
        }

        public void Rollback()
        {
            player.Items.Add(id, _prev);
            player.RollbackLog.Add("remove");
        }
    }

    // 서버별 파생(ZoneUnitOfWork 등)과 같은 모양: 결말은 Finish 에서. 시험에서는 실패면 Rollback 만 한다.
    private sealed class TestUnitOfWork(Ruid requestId) : UnitOfWork(requestId)
    {
        public int FinishCount { get; private set; }

        protected override void Finish()
        {
            ++FinishCount;
            if (HasError)
            {
                Rollback();
            }
        }
    }
}
