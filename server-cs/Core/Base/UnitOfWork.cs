using System.Diagnostics;
using System.Globalization;

namespace Base;

// 요청 하나가 만든 변경(IWork)을 모아 두는 기반 클래스(Unit of Work 패턴, 결정 006). C++ Base::UnitOfWork 와 같은 역할.
//
// 콘텐츠는 서버별 파생(ZoneUnitOfWork 등)을 using 으로 만들고 "검사 → Add" 만 한다. 실패하면 SetErrorCode.
//
//     using var uow = new ZoneUnitOfWork(requestId, ...);
//     if (player.Gold < price) { uow.SetErrorCode(ErrorCode.NotEnoughGold); return; }
//     uow.Add(new GoldWork(player, -price));      // Apply 하고 목록에 넣는다
//     // 스코프 끝: Dispose → 파생의 Finish 가 결말을 낸다(실패면 Rollback, 성공이면 World 로 보내기 등)
//
// C# 에는 정해진 시점에 불리는 소멸자가 없어 Dispose 에서 결말을 낸다(C++ 은 파생 소멸자). Finish 를 abstract 로 둬서
// 파생이 결말을 빠뜨릴 수 없게 하고, using 을 빼먹는 실수는 분석기 경고 CA2000(빌드 에러)이 잡는다.
//
// 스레드: 한 UnitOfWork 는 그 플레이어의 Lane 하나에서만 쓴다(락 없음).
public abstract class UnitOfWork : IDisposable
{
    private readonly List<IWork> _works = [];
    private int _errorCode; // 0 = 성공
    private bool _disposed;

    // requestId 는 이 요청을 가리킨다. Work 목록 밖에 둬서 실패로 목록이 비어도 응답을 짝지을 수 있다.
    protected UnitOfWork(Ruid requestId)
    {
        RequestId = requestId;
    }

    public Ruid RequestId { get; }
    public bool HasError => _errorCode != 0;
    public int Error => _errorCode;
    public bool IsEmpty => _works.Count == 0;
    public int Count => _works.Count;

    // 검사가 끝난 뒤에 부른다. Apply 한 뒤 목록에 넣는다(적용과 기록이 한 곳). 실패 표시 뒤·같은 인스턴스를 두 번 부르면 Trace.Assert.
    // Dispose(결말) 뒤에 부르면 Apply 전에 ObjectDisposedException: 결말이 다시 오지 않아 메모리만 바뀐다(Codex 리뷰 R2).
    public T Add<T>(T work)
        where T : IWork
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        ArgumentNullException.ThrowIfNull(work);
        Trace.Assert(!HasError, "UnitOfWork.Add after SetErrorCode");
        // 같은 인스턴스를 두 번 넣으면 두 번째 Apply 가 되돌릴 값을 덮어 처음 값을 잃는다(리뷰 G41). C++ 은 Add 가 매번
        // 새로 만들어 생길 수 없다. 요청 하나의 Work 는 몇 개라 참조 비교 비용은 작다(안전 > 성능)
        Trace.Assert(!ContainsInstance(work), "UnitOfWork.Add of the same IWork instance twice");
        try
        {
            // 자리를 먼저 잡는다: Apply 뒤 Add 가 할당에 실패하면 적용만 되고 기록이 빠진다
            _works.EnsureCapacity(_works.Count + 1);
            work.Apply();
            _works.Add(work);
        }
#pragma warning disable CA1031 // 모든 예외를 잡지 마라: 잡아서 계속하려는 것이 아니라 프로세스를 끝내려는 것이다
        catch (Exception ex)
#pragma warning restore CA1031
        {
            // 예외를 그대로 두면 using 의 Dispose → Finish 가 실패 표시 없이 돌아, 앞서 적용한 변경이 성공으로 확정된다
            // (리뷰 G10). 던진 Work 가 반쯤 바꾼 값도 되돌릴 수 없다. C++ Add 의 noexcept 와 같다(결정 006)
            Environment.FailFast("UnitOfWork.Add: IWork.Apply threw an exception", ex);
        }
        return work;
    }

    // 실패를 표시한다. 콘텐츠의 에러 enum 을 받고 Core 는 0 이 아니면 실패로만 본다. 처음 실패만 남긴다.
    // 0(성공)을 넘기면 Trace.Assert. (실패 길에서만 불려 enum 변환의 박싱은 신경 쓰지 않는다)
    public void SetErrorCode<TError>(TError errorCode)
        where TError : struct, Enum
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        var value = Convert.ToInt32(errorCode, CultureInfo.InvariantCulture);
        Trace.Assert(value != 0, "UnitOfWork.SetErrorCode with success(0)");
        if (_errorCode == 0)
        {
            _errorCode = value;
        }
    }

    public void Dispose()
    {
        Dispose(true);
        GC.SuppressFinalize(this);
    }

    // 결말. 파생이 반드시 쓴다(C++ 파생 소멸자 자리). 실패면 Rollback, 비었으면 아무것도, 성공이면 보내기.
    protected abstract void Finish();

    // 파생이 기록 순서대로 훑는다(직렬화 등)
    protected IReadOnlyList<IWork> Works => _works;

    // 나중에 적용한 것부터 되돌리고 목록을 비운다(두 번 되돌리지 않게). 파생의 Finish 가 실패일 때 부른다.
    protected void Rollback()
    {
        for (var i = _works.Count - 1; i >= 0; --i)
        {
            _works[i].Rollback();
        }

        _works.Clear();
    }

    // Equals 를 바꾼 IWork(record 등)도 값이 아니라 인스턴스로 본다
    private bool ContainsInstance(IWork work)
    {
        foreach (var added in _works)
        {
            if (ReferenceEquals(added, work))
            {
                return true;
            }
        }
        return false;
    }

    protected virtual void Dispose(bool disposing)
    {
        if (_disposed)
        {
            return;
        }

        _disposed = true;
        if (disposing)
        {
            Finish();
        }
    }
}
