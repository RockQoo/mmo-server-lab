# 006. UnitOfWork: Zone 이 먼저 적용하고, World 가 거절하면 롤백 (결정 005 트랜잭션 4번을 바꿈)

- 날짜: 2026-11-30 · 종류: 설계 선택
- 관련: 결정 003(Lane 순서 보장), 005(World 중심, DB 관문 하나, UnitOfWork, 작업 번호 원장, Outbox)
- 그림: [journal/unitofwork.html](../journal/unitofwork.html) (구조, 순서 규칙, 흐름 4개를 SVG 로)

## 질문

요청 하나가 여러 데이터(골드, 아이템, 우편 …)를 바꾼다. 일부는 Zone 만으로 검사할 수 있고, 일부는 World 에 있는 데이터(공용
재화, 길드 창고 등)로도 검사해야 한다. 서버가 나뉘어 있을 때 Zone 과 World 의 변경을 어떻게 한 번에 묶고, 실패하면 어떻게
되돌리나. 그리고 콘텐츠 코드를 짜는 사람이 커밋·롤백을 빠뜨리지 않게 하려면 어떻게 하나.

## 결정

### 기본 원칙

1. **메모리가 데이터의 중심이고, DB 는 저장만 한다.** 검사는 메모리로 한다.
2. **플레이어 데이터는 그 플레이어의 Lane 에서만 만진다**(결정 003). 다른 스레드에서 + − 가 섞이면 값이 우연히 맞아도
   의미가 없다. 그래서 "지금 값이 예상과 같은가" 같은 비교는 안전장치로 쓰지 않는다.
3. **Task 는 DB 에 저장할 변경만이다.** 이동·채팅은 Task 가 아니다.
4. **World 검증이 필요한지는 콘텐츠 개발자가 요청마다 정한다**(UnitOfWork 를 만들 때 bool 로 넘긴다).
5. **Zone 만으로 성공한 요청은 DB 도 반드시 성공한다.** DB 가 실패하면 메모리 검사가 잘못된 것(코드 버그)이다.

### 코드 위치

```
server-cpp/
  Core/        엔진(게임을 모른다): Network, Messaging, ... + UnitOfWork·Task 기반 클래스
  Common/      게임 공통(World 와 Zone 이 똑같이 써야 하는 코드): PlayerData, 골드·아이템·우편 Task
  ZoneServer/  Common, Core 를 쓴다
  World/       Common, Core 를 쓴다
```

- 의존은 **서버 → Common → Core** 한 방향만 허용한다. Core 는 Common 을 include 하지 않는다.
- Zone 의 플레이어 메모리와 World 의 캐시가 **같은 `PlayerData` 타입**을 쓴다. 그래서 Task 의 Apply·Rollback 을 종류마다 한
  벌만 쓰면 된다.
- C# 도 같은 모양으로 `Common` 프로젝트를 Core 옆에 둔다.

### Task

Task 는 `TaskKind`, `Prev`(이전 값), `New`(새 값)를 들고, **Apply 와 Rollback 을 순수 가상 함수로 강제한다**(구현을 빠뜨리면
컴파일 에러).

| Task 모양 | 예 | Apply | Rollback |
|---|---|---|---|
| 증감 | 골드 +100 | 현재값 + New | 현재값 − New (Prev 는 쓰지 않는다) |
| 값 바꾸기(Set) | 칭호 없음 → X | New 로 Set | Prev 로 Set |
| 생성 | 아이템 생성 | 넣기 | 지우기 |
| 삭제 | 아이템 삭제 | 지우기 | 되살리기(Prev = 지운 내용 전체) |

C# 은 `abstract class Task` 에 `abstract Apply / Rollback` 을 둔다(같은 역할).

### UnitOfWork

```
[Core]  UnitOfWork (기반)
          RequestId      Task 목록 밖(머리)에 둔다. 실패해 목록이 비어도 클라이언트가 응답을 짝짓게
          Task 목록      push_back
          ErrorCode      SetErrorCode 로 실패 표시
          needWorldCheck World 검증이 필요한가(콘텐츠가 정한다)
          소멸자 = default
[Zone]  ZoneUnitOfWork  final    ← 결말은 파생 소멸자(noexcept)에서
[World] WorldUnitOfWork final
```

- 콘텐츠는 지역 변수로 만들고 **검사 → 메모리 적용 → Task push_back** 을 한다. 실패하면 `SetErrorCode` 만 부른다.
- 결말은 **파생 소멸자**에서 낸다(기반 소멸자에서는 가상 함수가 파생으로 가지 않는다). 파생은 `final` 로 닫고, 소멸자는
  `noexcept` 이며 안에서 예외를 잡는다.
- 결말은 세 가지다. ErrorCode 가 있으면 **역순으로 Rollback**, Task 가 비었으면 아무것도 하지 않음, 성공이면 **한 번 직렬화한
  바이트**를 DB 저장과 응답이 같이 쓴다.
- C# 에는 정해진 시점에 부르는 소멸자가 없어 `using var uow = ...`(`IDisposable.Dispose`)에서 결말을 낸다. `using` 을
  빼먹는 실수는 분석기 경고(CA2000)로 막는다.

### 플레이어 순서 규칙

한 플레이어의 요청은 **이전 요청의 결과가 끝난 뒤에 시작한다.**

```
A 적용 → A 결과(성공 / 거절이면 A 롤백) → B 적용 → B 결과(성공 / 거절이면 B 롤백) → ...
```

- `A 적용 → B 적용 → A 롤백` 처럼 섞이면 A 의 Set 롤백이 B 가 바꾼 값을 덮어쓰고, A 가 만든 아이템을 B 가 팔았으면 A 의
  롤백(삭제)이 실패한다. 스레드가 하나여도 생기는 **순서 문제**다.
- 그래서 World 검증 요청을 보낸 플레이어는 **"기다리는 중"** 으로 표시하고, 결과가 올 때까지 그 플레이어의 다음 요청은
  **대기 줄**에 넣는다. 표시와 대기 줄은 그 플레이어의 Lane 에서만 만지므로 락이 없다.
- 막히는 것은 **Task 를 만드는 요청과 존 떠나기·로그아웃**이다. 이동·채팅은 그대로 처리한다. World 검증이 없는 요청만
  이어지면 기다림이 없다.
- 기다리는 시간은 World 왕복 한 번 정도다(추측, 아직 재지 않았다).

### World 캐시와 존 이동

World 는 로그인할 때 DB 에서 플레이어 데이터를 읽어 캐싱하고, 존에 들어갈 때마다 그 캐시를 Zone 에 넘긴다. Zone 에 있는
동안은 Zone 메모리가 가장 최신이고, World 캐시는 성공한 Task 로 뒤따라간다.

1. World 는 **성공한 Task 만** 자기 캐시에 Apply 하고 DB 에 저장한다. 거절된 변경은 World 캐시에 처음부터 없다.
2. Zone 은 존 떠나기 알림을 Task 와 **같은 연결로, Task 뒤에** 보낸다. 연결 하나 안에서는 순서가 지켜지므로, World 가 떠나기를
   받을 때는 그 Zone 의 Task 를 모두 반영한 뒤다.
3. 존 떠나기는 위 순서 규칙으로 **기다리는 결과가 끝난 뒤에만** 일어난다. 그래서 결과(롤백)가 옛 Zone 에 왔는데 플레이어가
   없는 경우가 생기지 않는다.

### 흐름 그림

**(1) Zone 만으로 끝나는 요청** (needWorldCheck = false)

```
Client          Zone (플레이어 Lane)                 World                DB
  │── 요청 ──────▶│
  │               │ 검사 → 메모리 적용 → Task push_back
  │               │ ~ZoneUnitOfWork: ErrorCode 없음
  │               │   한 번 직렬화
  │◀── 성공 ──────│── Task(RequestId) ─────────────────▶│
  │               │                                      │ 캐시에 Apply
  │               │                                      │── 저장 ───────────▶│
  │               │                                      │  (Zone 에 응답 없음)
```

검사에서 실패하면 `SetErrorCode` → 소멸자가 역순 Rollback → 클라이언트에 실패. World 에는 아무것도 보내지 않는다.

**(2) World 검증이 필요하고 성공**

```
Client          Zone (플레이어 Lane)                 World                DB
  │── 요청 ──────▶│
  │               │ 검사 → 메모리 적용 → Task push_back
  │               │ ~ZoneUnitOfWork: ErrorCode 없음
  │               │   "기다리는 중" 표시, RequestId → Task 목록 보관
  │               │── Zone Task(RequestId) ─────────────▶│
  │── 요청 B ────▶│ 대기 줄에 넣음                        │ World 검사 → World 메모리 적용
  │               │                                      │ ~WorldUnitOfWork: ErrorCode 없음
  │               │                                      │   Zone Task + World Task 를 캐시에 Apply
  │               │                                      │── 저장(트랜잭션 하나) ─▶│
  │               │◀── 성공(RequestId) ──────────────────│
  │◀── 성공 ──────│ 보관한 Task 버림, "기다리는 중" 해제
  │               │ 대기 줄의 B 처리
```

**(3) World 검증이 필요하고 거절**

```
Client          Zone (플레이어 Lane)                 World                DB
  │── 요청 ──────▶│
  │               │ 검사 → 메모리 적용 → Task push_back
  │               │ "기다리는 중", Task 목록 보관
  │               │── Zone Task(RequestId) ─────────────▶│
  │               │                                      │ World 검사 실패 → SetErrorCode
  │               │                                      │ ~WorldUnitOfWork: World Task 역순 Rollback
  │               │                                      │   캐시·DB 에는 아무것도 반영 안 함
  │               │◀── 거절(RequestId, ErrorCode) ───────│
  │               │ 보관한 Zone Task 역순 Rollback
  │◀── 실패 ──────│ "기다리는 중" 해제, 대기 줄 처리
```

World 도 검사를 먼저 하고 적용하므로 World 롤백은 드물다(구조는 Zone 과 같다).

**(4) 결과를 기다리는 중에 존 이동**

```
Client          옛 Zone                              World                새 Zone
  │               │── Zone Task(RequestId) ─────────────▶│
  │── 존 이동 ───▶│ "기다리는 중" → 대기 줄에 넣음          │
  │               │◀── 결과(성공 / 거절) ────────────────│
  │               │ (거절이면 Rollback) "기다리는 중" 해제
  │               │ 대기 줄의 존 이동 처리
  │               │── 떠나기(Task 뒤, 같은 연결) ─────────▶│
  │               │ 플레이어 메모리 버림                   │ 경로표 변경
  │               │                                      │── 캐시 넘김 ──────────▶│
  │◀────────────────────────────────── 새 존 입장 ───────────────────────────────────│
```

### DB 저장 실패 (아직 정하지 않음)

- DB 는 Zone 에 응답하지 않는다(보내고 잊기, RequestId 를 실어 로그에 남긴다).
- 실패하면 Disconnect 하고 DB 에서 다시 Load 하는 안을 검토 중이다. 그때는 **그 플레이어의 World 캐시도 같이 버려야** 한다
  (캐시가 남으면 DB 보다 앞선 캐시로 다시 들어간다).

## 결정 005 와 바뀐 점

| 005 | 006 |
|---|---|
| 트랜잭션 4: Zone 은 World 성공 응답을 받은 뒤 메모리에 반영하고, 기다리는 동안 그 일을 "진행 중"으로 막는다 | Zone 이 **먼저 적용**하고, World 가 거절하면 Task 별 Rollback. "진행 중" 막기는 **플레이어 순서 규칙**으로 이어 간다 |
| 캐릭터 상태의 주인은 그 캐릭터가 있는 Zone | Zone 에 있는 동안은 Zone 메모리가 최신, World 캐시는 성공한 Task 로 뒤따라가고 존 이동·로그인 때 넘긴다 |

DB 관문 하나, 작업 번호 원장(RequestId), 2PC 를 쓰지 않는다는 점은 그대로다.

## 이유

- Zone 만으로 끝나는 요청(대부분)은 World 왕복 없이 바로 응답한다.
- 커밋·롤백이 소멸자에 있어 콘텐츠 코드가 커밋을 빠뜨릴 수 없다. 콘텐츠는 검사·적용·`push_back`·`SetErrorCode` 만 쓴다.
- Task 종류마다 Apply·Rollback 을 강제하므로 우편·재화·아이템 등 종류가 늘어도 같은 틀로 처리한다.
- 순서 규칙이 롤백을 "바로 앞 요청 하나 되돌리기"로 만들어 준다. 롤백 사이에 다른 변경이 끼지 않는다.

## 검토하고 쓰지 않은 것

| 안 | 쓰지 않은 이유 |
|---|---|
| 자원 잡아두기(예약) | 재화는 되지만 우편 읽기·쓰기, 아이템 생성·삭제 등 Task 종류마다 예약 방식이 달라 일반화할 수 없다 |
| World 성공 뒤에 Zone 이 적용(005 방식) | 모든 검증 요청이 적용 전에 World 왕복을 기다린다. 기다리는 사이 Zone 의 다른 요청이 검사 결과를 바꿀 수 있다 |
| Set 롤백 전에 "지금 값 == New" 비교 | 값이 우연히 같을 수 있어 아무것도 보장하지 않는다. 같은 Lane + 순서 규칙으로 막는다 |
| 두 단계 커밋(2PC) | 서버끼리 서로 기다리며 막히는 시간이 길다(005 와 같은 이유) |

## Trade-off

| 얻은 것 | 잃은 것 |
|---|---|
| Zone 만으로 끝나는 요청은 바로 응답 | Task 종류마다 Rollback 을 써야 한다(틀리면 메모리가 어긋난다) |
| 커밋·롤백을 빠뜨릴 수 없다(소멸자) | World 검증 요청을 보낸 플레이어는 결과까지 다음 Task 요청·존 이동을 기다린다 |
| 롤백 사이에 다른 변경이 끼지 않는다 | Zone 이 결과를 기다리는 동안 RequestId → Task 목록을 보관해야 한다(메모리) |

## 다시 볼 조건

1. 롤백 실패 로그가 나온다 → 순서 규칙을 빠뜨린 길이 있는지 찾는다.
2. 대기 줄 기다림 p99 가 커진다(World 왕복이 길어지거나 World 검증 요청이 잦음) → World 검증이 필요한 콘텐츠를 다시 본다.
3. DB 저장 실패가 나온다 → 메모리 검사 버그를 찾고, 실패 정책(Disconnect 등)을 정한다.
