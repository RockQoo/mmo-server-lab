namespace Base;

// UnitOfWork 에 쌓이는 변경 하나. C++ Base::Work 와 같은 역할(C# 은 약속만 있어 인터페이스, I 접두사).
// DB 에 저장할 변경만 IWork 로 만든다(이동·채팅은 아니다, 결정 006). Core 는 무엇을 바꾸는지 모르고, 바꿀 대상과 값은
// 구현이 자기 필드로 든다.
//
//     sealed class GoldWork(PlayerData player, long delta) : IWork   // Common 이나 서버 쪽
//     {
//         public void Apply() => player.Gold += delta;
//         public void Rollback() => player.Gold -= delta;
//     }
//
// Apply 는 직접 부르지 않는다. UnitOfWork.Add 가 부르고 바로 목록에 넣는다("적용한 것 = 목록에 있는 것").
// Rollback 은 실패했을 때 UnitOfWork 가 역순으로 부른다.
// Apply 는 던지지 않게 쓴다: 던지면 UnitOfWork.Add 가 프로세스를 끝낸다(Environment.FailFast, 리뷰 G10·결정 006).
// 앞서 적용한 변경이 실패 표시 없이 성공으로 확정되는 것을 막는다.
public interface IWork
{
    // 메모리에 적용한다(검사는 끝난 뒤다)
    void Apply();

    // Apply 를 되돌린다. 순서 규칙(결정 006: 다음 요청은 이전 결과 뒤)이 있어 그사이 다른 변경이 끼지 않는다
    void Rollback();
}
