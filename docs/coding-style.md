# 코딩 규칙 (C++)

클래스·namespace 이름은 C#과 같다(`docs/naming.md`). 변수 이름 규칙도 C#과 같다(C#의 MS 공식 규칙에 C++을 맞췄다, 2026-11-24). C# 고유 규칙은 아래 "코딩 규칙 (C#)".

**검사(2026-11-24)**: 이름과 서식은 사람이 지키는 것이 아니라 도구가 검사한다. C++은 `.clang-format`(서식) + `.clang-tidy`(이름, 버그 검사), C#은 `.editorconfig`(이름, 스타일, 빌드 에러) + `dotnet format`. `qa.json`이 모두 돌린다.

개발하면서 하나씩 정한다. 정한 날짜를 함께 적는다.

## 자동 정리 (2026-11-17)

저장소 최상위 `.clang-format`이 아래 규칙을 맞춘다. VS는 Ctrl+K, Ctrl+D(문서 서식), VS Code는 저장할 때 적용된다. 도구가 원치 않게 바꾸는 부분은 `// clang-format off` ... `// clang-format on`으로 감싼다.

- 공백 4칸(탭 없음), 한 줄 최대 120자
- 포인터·참조는 타입 쪽: `int* p`, `const std::string& s`
- 짧은 if, 반복문, 함수, case도 한 줄로 합치지 않는다
- include는 빈 줄로 나눈 그룹(표준 / 외부 / 프로젝트) 안에서만 정렬
- namespace 끝에 `} // namespace Base` 주석이 자동으로 붙는다

## 언어 버전: C++23 (2026-12-03)

C++23 문법과 표준 라이브러리를 최대한 쓴다(CLAUDE.md "언어 버전"). 같은 일을 하는 옛 방식이 있으면 새 방식을 쓴다. 단 안전 > 성능 > 편의이고, MSVC 에서 컴파일되는 것만 쓴다.

| 쓰는 것 | 옛 방식 | 예 |
|---|---|---|
| `std::expected` + `and_then`·`transform` | 오류 코드, 예외 | `ConfigReader::Read` |
| `std::print`·`std::println`·`std::format` | `printf`, `cout` | Log, 도구 출력 |
| `std::to_underlying` | `static_cast<기반 타입>(enum)` | `LaneGroupKind` 칸 번호 |
| `using enum` | `case Kind::A:` 반복 | `ToString(LaneGroupKind)` |
| ranges 알고리즘·views(`fold_left`, `views::reverse`, `ranges::equal`, `from_range`) | 손으로 쓴 반복문, 반복자 쌍 | `UnitOfWork::Rollback`, `TimerHeap` |
| `std::in_range<T>(값)` | `numeric_limits` 비교 | `ConfigReader` 정수 범위 |
| static `operator()`(상태 없는 함수 객체) | `const` 멤버 `operator()` | `ObjectPool::Deleter`, `std::hash<StrongId>` |
| `std::is_scoped_enum_v` | `std::is_enum_v` | 로그 카테고리, 에러 코드 |
| `string::contains` | `find(...) != npos` | 테스트 |
| `std::jthread` | `std::thread` + `join` | Lane, 테스트 |

**일부러 쓰지 않는 것**(새 방식이지만 이유가 있다):

- 기본 `operator<=>` + `std::greater<>`(`TimerHeap::Slot`): 손으로 쓴 `operator<` 보다 TimerBench RunDue·Mixed 가 10~50% 느렸다(2026-12-03, 새→옛→새로 재서 같은 방향). 힙 비교는 push·pop 마다 불리는 성능 경로라 손으로 쓴 비교를 둔다.
- `0uz`: `std::size_t` 에만 있는 접미사라 `int32_t{0}` 과 모양이 갈린다. 정수는 모두 `auto i = 타입{0};` 하나로 쓴다(아래 "정수 타입").
- `condition_variable_any` + `stop_token`(Lane, Scheduler): 직접 `_stopping` 을 두는 것보다 느리다(performance.html 사례 8).
- 크래시 경로의 `std::print`: 서식 버퍼를 할당할 수 있다. CrashDump 는 할당 없는 `std::fputs` 를 쓴다(Assert 는 메시지 서식이 필요해 `std::format`·`std::print` 를 쓰되 예외를 밖으로 내보내지 않는다).
- `std::move_only_function`(`RuidGenerator::Clock`, `PacketDispatcher::Handler`): 빈 `std::function` 을 넘기면 비지 않은 값이 되어 만들 때의 빈 함수 `ASSERT` 를 지나고, 부를 때 `bad_function_call` 이 난다. 시작할 때 잡던 실수가 실행 중 예외로 늦어지므로 `std::function` 을 쓴다(안전 > 편의). Lane 의 일(`Post`)은 `unique_ptr` 을 잡아 옮겨야 해서 `move_only_function` 이다.
- `std::stacktrace`: 크래시 때 느리고, 덤프(CrashDump)가 같은 일을 한다.
- `[[assume]]`: 틀리면 정의되지 않은 동작이다. 그 자리는 Release 에서도 `ASSERT` 로 검사한다(안전 > 성능).
- `std::byteswap`·`std::bit_cast`(패킷 머리): 형식이 리틀 엔디안 고정이고, 정렬 안 된 버퍼는 `memcpy` 가 맞다.
- `std::from_chars`(도구 인자): 잘못된 입력 처리를 새로 짜야 해서 도구에서는 보류했다.
- `atomic::wait`(SessionPool 끊기 대기): 쓰는 쪽에 `notify` 를 넣어야 하고 기다림이 짧아 이득이 작다.

**측정한 뒤에 바꿀 것**(성능 경로라 벤치 없이 바꾸지 않는다): 풀 캐시 정리의 `std::shift_left`(BufferPool, ObjectPool), `BufferPool::ClassIndex` 의 `std::countr_zero`, 송신 줄·`ByteWriter` 의 `append_range`, `ByteReader` 의 `resize_and_overwrite`.

## 확정

### 중괄호와 들여쓰기 (2026-11-17)

- 여는 중괄호는 **항상 다음 줄**에 둔다(Allman). namespace, class, 함수, if, for, while, switch 모두 같다.
- namespace 안도 **한 단계 들여쓴다.**

```cpp
namespace Base
{
    class RecvBuffer
    {
    public:
        void Clean();

    private:
        std::size_t _readPos{};
        std::size_t _writePos{};
    };

    void RecvBuffer::Clean()
    {
        if (_readPos == _writePos)
        {
            _readPos = _writePos = 0;
        }
    }
}
```

### switch (2026-11-17)

case는 switch보다 한 단계 들여쓴다.

```cpp
switch (state)
{
    case SessionState::Connected:
        OnConnected();
        break;
    default:
        break;
}
```

### 변수 이름: 범위를 접두사로 (2026-11-17 멤버 `_camel`, 2026-11-24 `s_`·`t_`·`g_` 추가)

변수가 어디에 사는지를 "글자 하나 + `_`"로 이름 앞에 적는다. 서버에서는 이름만 보고 **여러 스레드가 같이 보는 변수인지** 알 수 있어야 한다.

| 범위 | 접두사 | 예 | 스레드 |
|---|---|---|---|
| 멤버 변수(private·protected) | `_` + camel | `_readPos` | 객체 하나에 속한다. Lane처럼 한 스레드만 만지게 설계하는 단위 |
| static(클래스 static, 파일 안 static, 함수 안 static) | `s_` + camel | `s_instanceCount` | 프로세스에 하나. 모든 스레드가 같이 본다(락 필요) |
| 스레드별(`thread_local`) | `t_` + camel | `t_currentLane` | 스레드마다 따로. 락 필요 없음 |
| 전역 | `g_` + camel, 되도록 쓰지 않는다 | `g_config` | 모든 스레드가 같이 본다 |
| 지역 변수, 매개변수 | camel(접두사 없음) | `bytesTransferred` | |
| 상수(`constexpr`, 전역·static `const`) | Pascal(static이어도 접두사 없음). 지역 `const auto x` 는 지역 변수라 camel | `MaxCount` | 바뀌지 않아 같이 봐도 안전 |

- 데이터 구조체의 public 필드(패킷·저장 구조체)는 접두사 없이 camel: `id`, `name`.
- C# 의 MS 공식 규칙(`_camel`, `s_`, `t_`)과 같다. C++ 에서는 `m_`(MFC·Win32, 국내 게임 서버)가 더 흔하지만, 두 서버가 같은 모양이도록 C# 쪽에 맞췄다.
- `_` 다음은 **항상 소문자**. `_` + 대문자와 `__`는 C++ 표준이 예약한 이름이다(`_` + 소문자는 전역 범위에서만 예약이라 멤버에는 문제없다). 그래서 `_`로 시작하는 이름은 멤버에만 쓴다.

### 풀 Lane 에서 `thread_local` (2026-11-30)

풀 Lane(`Lane(name, pool)`, `LaneGroupSet::AddPooled`)은 같은 Lane 이 묶음마다 다른 일꾼 스레드에서 돈다(겹치지는 않는다). 그래서 "스레드 = Lane" 을 믿는 코드가 틀려진다. C# Lane 도 스레드 풀에서 돌아 같은 규칙이다.

| 해도 된다 | 하면 안 된다 |
|---|---|
| 일 하나 안에서 쓰고 끝나는 임시값(`t_` 임시 버퍼, `BufferPool`·`ObjectPool` 스레드 캐시, `MetricCounter` 칸 번호) | Lane·플레이어·존 상태를 `t_` 에 두기(다음 묶음은 다른 스레드라 못 본다, 다른 Lane 값과 섞인다) |
| Lane 상태는 Lane 이 다루는 객체(존, 플레이어 객체)의 멤버로 | 일이 끝난 뒤에도 스레드 소유 자원을 들고 있기(잡은 `std::mutex`, 스레드에 묶인 OS 핸들) |
| 풀 Lane `Stop` 은 일꾼 밖(서버 종료)에서 | 풀 Lane 의 일 안에서 같은 풀 Lane 을 `Stop`(일꾼이 모자라 교착, ASSERT 로 막음) |

스레드가 곧 그 Lane 이어야 하는 곳(스레드 이름으로 존을 찾는 틱 등)은 전용 스레드 Lane(`Lane(name)`, `LaneGroupSet::Add`)을 쓴다. 2026-11-30 Core 의 `thread_local` 5곳을 확인했고 모두 위 "해도 된다" 쪽이다.

### 이름 (2026-11-17)

게임 서버 관습(Win32, Unreal, 국내 게임 서버)을 따른다.

| 대상 | 규칙 | 예 |
|---|---|---|
| namespace | Pascal | `Base`, `Messaging`, `ZoneServer` |
| 클래스, 구조체, enum | Pascal | `RecvBuffer`, `SessionState` |
| enum 값 | Pascal, `enum class`만 사용 | `SessionState::Connected` |
| 함수, 멤버 함수 | Pascal | `BuildInfo()`, `OnRecv()` |
| 변수 | 위 "변수 이름" 표 | `_readPos`, `s_count`, `t_currentLane`, `size` |
| 상수, constexpr | Pascal | `MaxPacketSize` |
| 매크로 | 대문자 + `_`, 되도록 쓰지 않음 | `ASSERT_CRASH` |
| 파일 | 클래스 이름과 같게, .h와 .cpp는 같은 폴더 | `Base/ByteWriter.h`, `Base/ByteWriter.cpp` |

### 역할별 이름 (2026-11-29)

같은 역할이면 같은 모양으로 짓는다. 새 클래스 이름 후보를 낼 때 이 표부터 맞춰 본다. 표에 없는 역할이 생기면 한 줄 추가한다. C++·C# 이름은 같다(C# 인터페이스만 `I` 접두사).

| 역할 | 규칙 | 예 |
|---|---|---|
| 다시 쓰는 저장소 | `XxxPool` | `BufferPool`, `ObjectPool<T>`, `SessionPool` |
| 풀에서 빌린 것(RAII, 자동 반납) | `PooledXxx` | `PooledBuffer`, `PooledPtr<T>` |
| 식별자: 그 대상이 **누구인가**. 다시 쓰지 않고 옛것이 되지 않는다(로그, DB, 다른 서버에 알릴 때) | `XxxId` | `TimerId`, `Ruid` |
| 핸들: 다시 쓰는 자리를 **가리키는** 값. (번호, 세대)이고 옛것이면 거절한다(같은 프로세스 안에서 접근할 때) | `XxxHandle` | `SessionHandle` |
| 서버가 구현하는 콜백 묶음 | `XxxEvents`(C# `IXxxEvents`) | `SessionEvents` / `ISessionEvents`, `SessionPoolEvents` |
| 여러 개를 묶어 관리 | `XxxGroup` | `LaneGroup` |
| 만들어 내는 것 | `XxxGenerator` | `RuidGenerator` |

- 단수·복수는 뜻을 따른다: 지표 하나는 `MetricCounter`, 여러 지표를 내보내면 `MetricsReporter`.

### enum (2026-11-24)

- `enum class`에는 **0 값을 둔다**(보통 `None = 0`). `Job job{}`처럼 기본값으로 만든 값이 없는 값(0)이 되지 않게 한다. clang-tidy `bugprone-invalid-enum-default-initialization`과 C# CA1008이 같은 규칙이고, 두 언어 모두 검사한다.

### 폴더 (2026-11-17)

- 저장소 최상위는 소문자(GitHub 관습): `server-cpp/`, `server-cs/`, `client-ue5/`, `docs/`
- `server-cpp/`·`server-cs/` 안은 **전부 Pascal**(게임 서버 관습): `Core/Network/`, `World/`, `Core/Base/Tests/`, `Bench/`, `Tools/`
- 생성 파일(2026-11-29): `Protocol/Gen/` 폴더에 두고 이름 끝에 언어 관례 표시를 붙인다. C++ `PacketId.gen.h`, C# `PacketId.g.cs`. 손으로 고치지 않고, lint·서식 검사에서 `Gen/` 폴더를 뺀다.
- include는 `server-cpp/Core/` 기준 경로로 쓴다: `#include "Base/ByteWriter.h"` → `Base::ByteWriter` (경로 = namespace)
- include/src 분리는 하지 않는다. 그래서 Game이 Core의 어떤 헤더든 include할 수 있다. **Game은 Core 내부 구현에 기대지 않는다**는 것은 규칙으로 지킨다(빌드로 강제하지 않음).

### const, constexpr (2026-11-18)

쓸 수 있는 곳에는 **항상** 쓴다.

- 지역 변수, 값으로 받는 매개변수: `const auto size = ...`, `void Resize(const std::size_t size)`. 매개변수의 const는 선언(.h)과 정의(.cpp) 모두에 쓴다.
- 상태를 바꾸지 않는 멤버 함수: `std::size_t Size() const;`
- 컴파일 시간에 정해지는 값: `constexpr std::size_t MaxPacketSize{4096};`

붙이지 않는 곳:

| 자리 | 이유 |
|---|---|
| 멤버 변수 | const 멤버가 있으면 클래스가 대입·이동을 못 한다(컨테이너, 풀링에서 막힘) |
| 값으로 반환하는 타입 | `const std::string Get()`은 받는 쪽에서 move 대신 복사가 된다 |
| 나중에 move할 지역 변수 | const에서 `std::move`하면 에러 없이 복사된다 |

### 초기화 (2026-11-18)

- 기본은 **중괄호 초기화**: `bool _valid{true};`, `std::size_t _readPos{};`(값 초기화 = 0). 축소 변환(`int a{3.7}`, `uint8_t b{300}`)을 컴파일 에러로 막는다.
- `= 값` 형식(`bool _valid = true;`)은 대입이 아니라 복사 초기화다. 성능은 같지만 축소 변환을 막지 못하므로 쓰지 않는다.
- 멤버 변수는 **모두** 초기화를 붙인다: `std::vector<std::byte> _buffer{};`
- 예외: `std::initializer_list` 생성자가 있는 타입(컨테이너)에 크기나 개수를 줄 때는 `()`를 쓴다. `std::vector<int> v(3)`은 원소 3개, `v{3}`은 원소 1개(3)다.

### 정수 타입 (2026-11-26, 2026-11-28 모든 정수로 넓힘)

- **정수는 모두 고정 폭 정수**를 쓴다: `int8_t`~`int64_t`, `uint8_t`~`uint64_t`. 카운터·인덱스·테스트 값도 `int` 대신 `int32_t`(크기가 눈에 보이고, "크기가 중요한가"를 매번 판단하지 않는다). `int`·`unsigned`·`long`·`short`는 쓰지 않는다(`long`은 Windows 32비트, Linux 64비트). 바이트는 `unsigned char` 대신 `uint8_t`.
- 정수 리터럴은 `int`라서 `auto i = 0;`은 `int`가 된다. `auto i = int32_t{0};`처럼 오른쪽에 타입을 적는다(`for (auto i = int32_t{0}; ...)`).
- 예외: 바깥이 모양을 정한 함수. `int main()`, signal 처리기 `void(int)`, CRT 처리기 등. 바로 윗줄 주석에 "바깥 API 모양"을 적는다. MSVC·GCC·Clang(x64)에서 `int32_t`는 `int`와 같은 타입이라 값과 성능은 같다.
- `lint.ps1`이 검사한다(주석·문자열 안은 보지 않는다).
- 고정 폭 정수는 **`std::` 없이** 쓴다: `int32_t`(`std::int32_t` 아님). 표준은 `<cstdint>`가 전역 이름을 넣는다고 보장하지 않지만 MSVC·GCC·Clang 모두 넣는다. 짧게 쓰려는 결정이다.
- 다른 표준 타입은 그대로 `std::`를 붙인다: `std::size_t`, `std::byte`, `std::ptrdiff_t`.

### auto (2026-11-18)

쓸 수 있는 곳에는 **항상** 쓴다(AAA, Almost Always Auto).

```cpp
const auto size = _buffer.size();   // 타입 추론
auto raw = uint8_t{};          // 타입이 중요하면 오른쪽에 적는다
auto count = std::size_t{0};        // auto count = 0; 은 int가 된다
```

- `std::vector<bool>`처럼 프록시를 돌려주는 경우는 auto로 받으면 프록시가 남는다. 이럴 때만 타입을 적는다.

### std::move (2026-11-18)

적극적으로 쓴다. 특히 "받아서 보관하는" 매개변수는 값으로 받아 move한다.

```cpp
void Push(Message msg)
{
    _queue.push_back(std::move(msg));
}
```

- move한 변수는 다시 쓰지 않는다.
- `return std::move(local);`은 쓰지 않는다. 반환값 최적화(NRVO)를 막는다. `return local;`
- const 변수에는 쓰지 않는다(복사가 된다). 그래서 move할 지역 변수는 const를 붙이지 않는다.
- 기본형(int, 포인터)은 move가 곧 복사라 쓰지 않는다.

# 코딩 규칙 (C#)

클래스·namespace 이름은 C++과 같다(`docs/naming.md`). 나머지는 C# 관례(MS 공식 이름 규칙)를 따른다.

### 언어 버전: C# 14 (2026-12-03)

C# 14 문법과 BCL 을 최대한 쓴다(CLAUDE.md "언어 버전", `LangVersion 14`). 같은 일을 하는 옛 방식이 있으면 새 방식을 쓴다. 단 안전 > 성능 > 편의다.

| 쓰는 것 | 버전 | 옛 방식 | 예 |
|---|---|---|---|
| `field` 키워드 | 14 | 속성 뒤의 private 필드 | EchoClient `Phase` |
| Span 암시 변환(배열 → `ReadOnlySpan`) | 14 | `.AsSpan()` | `ByteCodecs` 쓰기 |
| `System.Threading.Lock` | 13 | `object` 락 | Session, Scheduler |
| `params ReadOnlySpan<T>`·params 컬렉션 | 13 | `params T[]`(호출마다 배열) | 테스트 `Packet`, Logger |
| 기본 생성자(매개변수를 초기화식에서만 쓸 때) | 12 | 생성자에서 필드 대입 | `UnitOfWork`, `Scheduler` |
| 컬렉션 식 `[]`, `..` | 12 | `new List<T>()` | 곳곳 |
| `file` 타입 | 11 | `internal` | `BlittableBytes` |
| static abstract 인터페이스, `u8`, 원시 문자열 | 11 | - | 코덱, 테스트 |
| `ThrowIfNull`·`ThrowIfNegativeOrZero` 등 | BCL | `if (...) throw` | 곳곳 |
| `Stopwatch.GetTimestamp`·`GetElapsedTime`(기한) | BCL | `DateTime.UtcNow` | 테스트 대기 |
| `TimeProvider` | BCL | 직접 만든 시계 | RuidGenerator, Scheduler |

**일부러 쓰지 않는 것**:

- 기본 생성자에서 매개변수를 메서드 안에서 직접 쓰기: 컴파일러가 readonly 가 아닌 숨은 필드를 만든다. 초기화식에서만 쓰고, 생성자에 검사(`ThrowIf`, `Trace.Assert`)나 시작 동작(`Task.Run`)이 있으면 일반 생성자로 둔다(`Session`, `Lane`, `ByteReader` 등).
- `ByteCodecs` 읽기 경로의 `.AsSpan()` 빼기: C# 14 는 배열에서 `ReadOnlySpan` 쪽을 골라 `Span` 이 필요한 자리에서 컴파일 에러다.
- `Ruid` 를 위치 기반 `record struct` 로: `with`·`init` 이 생겨 "정수에서는 `new Ruid(값)` 으로만" 의도가 약해진다.
- `extension` 블록: 맞는 자리(`BlittableBytes.Of`)가 호출 3곳뿐이라 아직 이득이 작다. 확장 메서드가 필요해지면 이 문법으로 쓴다.
- `FrozenDictionary`(PacketDispatcher 표): "얼리는" 단계가 API 에 필요하고 빨라지는지 재지 않았다.

### 변수 이름 (2026-11-24)

| 범위 | 규칙 | 예 | C++ |
|---|---|---|---|
| private·internal 필드 | `_` + camel | `_pending` | 같음 |
| static 필드 | `s_` + camel | `s_instanceCount` | 같음 |
| 스레드별(`[ThreadStatic]`) | `t_` + camel | `t_currentLane` | 같음 |
| 지역 변수, 매개변수 | camel | `running` | 같음 |
| 상수(`const`), public 멤버, 메서드, 속성 | Pascal | `MaxCount` | 같음 |

`.editorconfig`의 이름 규칙이 검사하고, 어기면 빌드 에러다(IDE1006).

### 검사(Assert) (2026-11-24)

C++ `ASSERT` / `DEBUG_ASSERT`를 따로 만들지 않고 BCL(Base Class Library: .NET 기본 제공)을 쓴다.

| 쓸 때 | C# | C++ |
|---|---|---|
| 기본. Debug·Release 모두 검사 | `Trace.Assert(조건, "메시지")` | `ASSERT(조건, "메시지")` |
| 비싼 검사만. Debug에서만 | `Debug.Assert(조건, "메시지")` | `DEBUG_ASSERT(조건, "메시지")` |

- 실패하면 메시지와 호출 스택(파일·줄)을 남기고 `Environment.FailFast`로 끝난다. try/catch로 잡을 수 없다(종료 코드 `0x80131623`).
- `Trace.Assert`는 `TRACE` 기호가 있어야 남는다. `server-cs/Directory.Build.props`에 명시했고, 빠지면 `AssertTest`가 깨진다.
- 받은 데이터 검사(패킷 길이 등)에는 쓰지 않는다. 그건 실패 표시(`IsValid`)로 처리한다. Assert는 "코드가 틀렸다"는 뜻이다.
