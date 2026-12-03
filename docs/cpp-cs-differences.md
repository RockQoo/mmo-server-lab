# C++ ↔ C# 설계가 갈리는 곳

같은 서버 구조를 두 언어로 만들지만, 각 언어다운 방법을 쓰느라 설계가 갈리는 곳이 있다. 두 서버의 성능이나 동작이 다를 때 여기부터 본다.

- 클래스 하나하나의 차이(이름, 메서드, 한쪽에만 있는 클래스)는 [naming.md](naming.md)에 있다. 이 문서는 그보다 위, **설계 방향**이 갈리는 곳만 적는다.
- 상태: **코드 있음** = 구현됨 / **방향** = 정했지만 코드 없음 / **미정** = 아직 안 정함.
- 수치는 측정한 날짜와 함께 적는다. 측정하지 않은 것은 "추측"이라고 적는다.
- 갈리는 곳이 새로 생기면 한 줄 추가한다(2026-12-03 시작).

## 한눈에

| # | 주제 | C++ | C# | 상태 |
|---|---|---|---|---|
| 1 | 같은 프로세스 안 메시지 | 객체를 `unique_ptr`로 넘김(소유권 이동) | 불변 객체를 참조로 넘김 | C++ 코드 있음, C# 방향 |
| 2 | 메시지 객체 메모리 | `ObjectPool` | `new`(GC) | 코드 있음(벤치), 서버 경로는 아직 안 씀 |
| 3 | 바이트 버퍼 메모리 | `BufferPool` | `ArrayPool<byte>` | 코드 있음 |
| 4 | "메시지에는 값만" 강제 | 직렬화 가능 조건(concept) | 코덱 있는 타입만(제약) | 방향 |
| 5 | 직렬화 타입 분기 | `SERIALIZE_FIELDS` + `if constexpr`(컴파일 때) | 코덱 struct(손으로, 나중에 CodeGen) | 코드 있음 |
| 6 | 통째 복사(Blittable) 판별 | 컴파일 때 | 타입마다 처음 한 번 실행해서 | 코드 있음 |
| 7 | 일 처리 줄(Lane) | 직접 만든 큐 + 전용 스레드 / `WorkerPool` | BCL `Channel<Action>` + 스레드 풀 | 코드 있음 |
| 8 | 네트워크 I/O | IOCP 직접 + Network Lane | `Socket` async + `System.IO.Pipelines` | 코드 있음 |
| 9 | 세션 수명 | `shared_ptr`(A안) / 슬롯 핸들(C안) 비교 중 | GC | 코드 있음 |
| 10 | 타이머 | `TimerHeap` + 타이머 스레드 | BCL `TimeProvider` | 코드 있음 |
| 11 | 끝내기(결말) 시점 | 소멸자 | `Dispose` | 코드 있음 |
| 12 | 실패 알리기 | `std::expected` / bool | 예외 / `Try` + bool | 코드 있음 |

## 1. 같은 프로세스 안 메시지: 소유권 이동 vs 불변

**같은 결론**: 같은 프로세스 안에서는 객체로 넘기고, 패킷이나 다른 프로세스로 나갈 때만 직렬화한다([결정 002](decisions/002-message-queue-object-vs-bytes.md)).

**갈리는 것**: 넘긴 뒤 보낸 쪽이 그 객체를 건드리지 못하게 하는 방법.

| | C++ | C# |
|---|---|---|
| 넘기는 것 | `std::unique_ptr<Msg>`를 `std::move` | 참조 |
| 넘긴 뒤 보낸 쪽 | 포인터가 빈다. 건드리면 null 접근으로 바로 드러나고, clang-tidy `bugprone-use-after-move`가 컴파일 전에 잡는다 | 같은 객체를 계속 가리킨다. 컴파일러가 막지 못한다 |
| 안전을 얻는 방법 | 소유권을 넘긴다 | 아무도 못 바꾸게 한다(`record`, `init` 속성, `ImmutableArray<T>`) |

- C#에는 `move`가 없어서 불변으로 막는다. `string`은 원래 불변이라 벤치에서도 참조만 복사했다.
- **측정하지 않은 것**: 2026-12-03 C# 벤치의 "객체"는 바꿀 수 있는 클래스를 복사해 넘긴 것이다. 불변 `record` + `ImmutableArray`(Builder로 채운 뒤 `MoveToImmutable`)로 잰 적은 없다. 비용이 거의 같을 것이라는 건 추측이다.

**바이트로 넘길 때와 비교(2026-12-03, 처리량 ns/메시지, 바이트 ÷ 객체)**

| | Inventory 970B | Chat 106B | Move 24B |
|---|---|---|---|
| C++ (객체 = 풀) | 0.82~2.96배 | 0.78~2.70배 | 0.92~1.16배 |
| C# (객체 = `new`, Channel) | 1.24~2.33배 | 1.41~4.49배 | 1.01~2.53배 |

- C++은 스레드가 많으면 바이트가 조금 빠르다(Inventory는 4:4·8:4, Chat은 2:2부터, Move는 2:2부터 비슷하다). 4:4·8:4 구간은 모든 방식이 "큐만"(57~60ns) 근처로 모여 큐가 속도를 정한다. 바이트가 풀을 쓰지 않는 "큐만"보다도 빠르다(Inventory 4:4 49.7 / 60.0ns). 그래서 생산자가 직렬화하느라 바빠 큐 경합이 줄었을 가능성이 있다(추측, 확인 안 함. 결정 002에는 풀 반납 비용이라는 추측도 같이 적혀 있다).
- C#은 모든 조합에서 객체가 빠르다. C++과 다른 이유는 큐 구현이 달라서(7번)로 보지만 확인하지 않았다.
- CPU 비용(큐 없이, C++)은 Inventory 바이트 160ns, 풀 객체 27ns다. 바이트 비용 대부분은 받는 쪽이 새 객체에 읽을 때의 `vector` 할당이다(새 객체에 읽기 108ns, 재사용 객체에 읽기 21ns).
- 원본: 로컬 `.qa/bench-2026-12-03/`. 자세한 표는 결정 002 "후속: 직렬화 최적화 뒤 다시 잼".

**차이가 나면 볼 곳**: C#에서 메시지 내용이 가끔 깨지면 넘긴 뒤 보낸 쪽이 고친 것(불변이 아닌 필드)을 먼저 의심한다. C++에서는 메시지 안에 포인터·참조가 들어갔는지 본다(4번).

## 2. 메시지 객체 메모리: 풀 vs GC

| | C++ | C# |
|---|---|---|
| 쓰는 것 | `ObjectPool<T>`(스레드 캐시 + 전역 묶음) | `new`. 풀(`DefaultObjectPool`)은 만들기 비싼 객체에만 |
| 이유 | 힙 할당·해제가 비싸다 | GC 할당은 포인터를 앞으로 미는 것뿐이고 해제는 GC가 몰아서 한다 |

- C# `DefaultObjectPool`은 `new`보다 5.9~84배 느리다(2026-12-03, 리뷰 G55, [performance.html](journal/performance.html) 계획 A). 풀은 꺼내서 고친 뒤 돌려주는 방식이라 1번의 불변과도 맞지 않는다.
- C++ 풀은 1:1·1:N·N:1에서 `new`/`delete`보다 크게 빠르다(WithList 1:1 약 13배). 하지만 고르게 많은 스레드(8:8·10:10)에서는 약 10ns에 멈추고 `new`/`delete`에 조금 진다(Plain 8:8 10.2 / 9.39ns). 원인은 확인하지 않았다(추측: 전역 묶음 mutex).
- 지금 서버 경로(PacketDispatcher 등)는 아직 두 풀 모두 쓰지 않는다. 벤치와 테스트에만 있다.

**차이가 나면 볼 곳**: C++이 스레드를 많이 쓸 때 느려지면 풀의 전역 묶음(위 8:8). C#이 GC 멈춤으로 튀면 큰 메시지(`vector`·배열이 든 것)의 할당량.

## 3. 바이트 버퍼 메모리: BufferPool vs ArrayPool

| | C++ | C# |
|---|---|---|
| 쓰는 것 | `BufferPool` + `PooledBuffer`(소멸 때 반납, 이동만) | BCL `ArrayPool<byte>.Shared`, `Rent` + `try/finally Return` |
| 실수했을 때 | 정의되지 않은 동작 → 핸들로 막는다 | GC 덕에 메모리는 안전 → 핸들을 안 만든다([naming.md](naming.md) "BufferPool") |

- C# `ArrayPool`은 1KB 이하에서 모든 조합이 `new byte[]`보다 느렸다. 4KB는 고르게 많은 스레드와 N:1에서 이기고 1:1·1:N에서 진다(2026-12-03, G55).
- C++ `BufferPool` 1KB는 1:1에서 `new`/`delete`보다 3.6배 빠르지만, 8:8에서는 10.0 / 8.02ns로 진다(2번과 같은 현상).

**차이가 나면 볼 곳**: 버퍼 크기별로 C#이 풀을 쓰는 게 맞는지. 작은 버퍼는 C#에서 `new`가 빠를 수 있다.

## 4. "메시지에는 값만" 강제

메시지 안에 다른 스레드 것을 가리키는 포인터·참조(`Player*`, `shared_ptr`, 바꿀 수 있는 `List`)가 들어가면 1번의 안전이 깨진다. 바이트 방식은 포인터를 직렬화할 수 없어 이 문제가 원천 차단되지만, 객체 방식은 막을 장치가 따로 필요하다.

| | C++ | C# |
|---|---|---|
| 방법 | 큐에 넣는 타입에 `ByteWritable<Msg> && ByteReadable<Msg>` 조건. 직렬화할 수 없는 필드(포인터 등)를 목록에 넣으면 컴파일 에러 | `where TCodec : IByteCodec<T>` 조건. 코덱이 없는 타입은 컴파일 에러 |
| 남는 구멍 | `SERIALIZE_FIELDS` 목록에서 뺀 필드. 값만 있는 구조체는 "크기 합 = `sizeof`" 확인으로 잡히지만, `string`·`vector`가 든 구조체는 안 잡힌다 | 코덱을 손으로 써서 필드를 빠뜨려도 모른다(C++보다 구멍이 크다) |
| 구멍을 막는 것 | CodeGen(스키마에 포인터 타입이 없다). C++26 리플렉션은 MSVC에서 아직 안 된다 | CodeGen(`record`와 코덱을 같이 생성) |

- 상태: 방향만 정했다. 아직 큐에 이 조건을 넣지 않았다.

## 5. 직렬화 타입 분기: 매크로 vs 코덱

- 바이트는 두 언어가 같다(`testdata/bytes/*.hex`로 양쪽 테스트가 확인한다). 갈리는 것은 "이 타입을 어떻게 쓰나"를 정하는 방법이다.
- C++은 `operator<<` 안의 `if constexpr`로 컴파일 때 가르고, 클래스는 `SERIALIZE_FIELDS(a, b)`에 필드 이름을 적는다.
- C#에는 컴파일 시간 타입 분기가 없다. 그래서 타입마다 코덱 struct를 두고 static abstract 인터페이스로 묶는다. JIT가 struct마다 코드를 따로 만들어 인라인한다.
- 자세한 대응: [naming.md](naming.md) "코덱", [units/002](units/002-csharp-serialization.html).

**차이가 나면 볼 곳**: 같은 메시지인데 한쪽만 바이트가 다르면, C# 코덱의 필드 순서와 빠진 필드부터 본다.

## 6. 통째 복사(Blittable) 판별

- C++은 컴파일 때 판별한다. 필드 선언 순서와 "크기 합 = `sizeof`"를 확인한다.
- C#은 코덱이 필드를 쓰는 순서를 컴파일 때 알 수 없다. 그래서 타입마다 처음 한 번 메모리를 무늬로 채워서 써 보고 비교하고, 결과는 `static readonly`로 남긴다. 코덱이 `IsPlainCopy`로 밝힌 경우만 판별 후보다.
- 맞으면 두 언어 모두 배열을 `memcpy` 한 번으로 쓰고 읽는다([performance.html](journal/performance.html) 사례 10, [units/012](units/012-serialization-optimization.html)).

**차이가 나면 볼 곳**: 배열이 든 메시지가 한쪽만 느리면 그쪽에서 Blittable 판별이 false로 나왔는지 본다(C# bool 필드, 빈틈, 코덱의 `IsPlainCopy`).

## 7. 일 처리 줄(Lane): 직접 만든 큐 vs Channel

| | C++ | C# |
|---|---|---|
| 큐 | mutex + 두 버퍼 교체 | BCL `Channel<Action>` |
| 스레드 | 전용 `std::jthread`, 또는 `WorkerPool`의 일꾼이 묶음으로 처리(풀 Lane) | 스레드 풀 async 루프. 쉬는 동안 스레드를 잡지 않는다 |
| 일 하나의 비용 | 일 객체 | 클로저(`Action`) 할당 |

- 보장은 같다. 넣은 순서대로 한 번에 하나씩 처리하고, 같은 키는 같은 Lane으로 간다(splitmix64, 두 언어가 같은 번호. [결정 003](decisions/003-lane-ordering-guarantee.md)).
- N:M에서 C++ Lane이 병목으로 드러났고, C# `Channel`이 목표선이다([결정 002](decisions/002-message-queue-object-vs-bytes.md), [messagequeue.html](journal/messagequeue.html)).
- C++ Lane을 스레드에서 뗀 이유(`WorkerPool`)는 그룹 사이로 넘길 때의 깨우기 비용이다([naming.md](naming.md) "WorkerPool").

**차이가 나면 볼 곳**: 생산자·소비자가 많을 때 처리량이 다르면 여기가 1순위다. 1번에서 C++만 바이트가 앞선 것도 큐 경합 모양 차이일 수 있다.

## 8. 네트워크 I/O

- C++: IOCP를 직접 쓴다. 완료는 세션의 Network Lane으로 넘기고, 받기·패킷 자르기·PacketDispatcher·보내기 모으기를 그 Lane에서 한다([network-group.html](journal/network-group.html)).
- C#: `Socket` async와 `System.IO.Pipelines`를 쓴다. Network Lane이 없고 받기 루프·보내기 루프가 그 자리다. 같은 코드가 Linux에서도 돈다.
- 패킷 본문은 두 언어 모두 처리할 Lane으로 넘길 때 복사한다(C++ `std::vector`, C# `byte[]`. [결정 004](decisions/004-packet-flow-and-message-router.md)).

**차이가 나면 볼 곳**: 에코·송신 성능 차이는 [iocp.html](journal/iocp.html). 원인이 WSASend를 묶지 않은 것이었던 사례가 있다.

## 9. 세션 수명

- C++: A안(걸어 둔 I/O가 `shared_ptr`을 쥔다)과 C안(`SessionPool` 슬롯 + `{index, generation}` 핸들)을 비교 중이다. 비교가 끝나면 진 쪽을 지운다.
- C#: GC가 수명을 맡는다. C안을 만들지 않는다.

**차이가 나면 볼 곳**: 접속이 많을 때 C++ 세션 할당·해제 비용([performance.html](journal/performance.html) 계획 I).

## 10. 타이머

- C++: 표준에 타이머가 없다. 그래서 `TimerHeap`(시각 순서 목록)과 타이머 스레드 하나를 두고, 시각이 되면 담당 Lane에 넣는다.
- C#: BCL `TimeProvider.CreateTimer`가 순서 관리와 깨우기를 맡는다.
- 주기 일이 크게 늦을 때 규칙이 다르다. C++은 다음 칸으로 건너뛰고, C#은 런타임 규칙대로 1ms 뒤 한 번 실행한 뒤 거기서 다시 센다([performance.html](journal/performance.html) 사례 15).

**차이가 나면 볼 곳**: 부하 때 주기 일 실행 횟수가 두 서버에서 다르면 이 규칙 차이다.

## 11. 끝내기(결말) 시점: 소멸자 vs Dispose

- C++은 소멸자가 정해진 시점에 불린다. `UnitOfWork`의 결말은 파생 클래스 소멸자에서 하고, 풀 반납도 핸들 소멸 때 한다.
- C#은 소멸 시점이 정해지지 않는다. 그래서 `IDisposable` + `using var`로 하고, 빠뜨리면 CA2000 경고가 난다.

**차이가 나면 볼 곳**: C#에서 결말(롤백, 반납)이 안 일어나면 `using`이 빠진 곳.

## 12. 실패 알리기

- C++은 `std::expected<T, std::string>`(ConfigReader, Listener 등)이나 bool(`Post`, `Send`)로 알린다.
- C#은 시작할 때 한 번 하는 일(설정 읽기, 열기)은 예외로 알린다. 자주 부르는 일은 `Try` 접두사 + bool(`TryPost`, `TryDispatch`)로 알린다.

## 갈리지 않는 것(두 언어가 꼭 같아야 하는 것)

- 바이트 형식: 직렬화, 패킷 머리 `[u16 크기][u16 ID]`(`testdata/bytes/`).
- 키 → Lane 번호 계산(splitmix64).
- Lane 순서 보장(결정 003).
- `Ruid` 칸 나누기, `LatencyHistogram` 칸 번호(같은 값 → 같은 칸, 두 언어의 p99를 그대로 비교).
- 설정 JSON 읽기 규칙(빠진 키·모르는 키·범위 밖 값은 실패).
