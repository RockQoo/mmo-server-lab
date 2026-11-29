namespace Messaging;

// 그룹(LaneGroup)의 역할. 서버는 필요한 그룹만 LaneGroupSet 에 만든다(예: World 는 Network·Basic·Db·Timer).
// 게임 내용이 아니라 서버의 일반 역할이라 Core 에 둔다. C++ Messaging::LaneGroupKind 와 같은 값·같은 순서다.
//
// **선언 순서 = 흐름 순서 = 멈추는 순서.** LaneGroupSet.DisposeAsync 가 이 순서로 멈춘다. 앞 단계가 먼저 멈춰야 뒤
// 단계로 새 일이 들어가지 않고, 뒤 단계는 이미 받은 일을 마저 처리한다.
//
// C++ 과 다른 점: 이름 문자열 함수가 없다(C# enum 은 ToString() 이 이름을 준다). 기본 형식은 int(C# 관례, CA1028).
public enum LaneGroupKind
{
    None,      // 0 값(enum 규칙). 그룹으로 쓰지 않는다
    Network,   // 세션 하나의 소켓 일. C# 은 지금 런타임(Socket·Pipe)이 맡아 만들지 않는다. 키 = 세션
    Basic,     // 게임 로직 본체(Processor 들이 같이 쓴다). 키 = 주인(플레이어 등)
    Db,        // DB 일. 블로킹을 허용하는 유일한 그룹
    Broadcast, // 한 패킷을 여러 세션에(팬아웃)만. 한 세션 보내기는 Network
    Tick,      // 존 틱 같은 박자
    Timer,     // 만기 판정만. 실제 일은 등록한 그룹으로 되돌린다
}
