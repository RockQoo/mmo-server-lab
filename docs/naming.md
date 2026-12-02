# C++ ↔ C# 이름 대응표

같은 개념이면 클래스 이름과 namespace를 같게 한다. 한쪽에만 있는 것은 이유를 적는다. 구현이 끝난 것만 "있음"으로 적는다.

앞으로 만들 것까지 포함한 전체 계획 표는 `docs/class-map.html`(제안 이름 포함, 단위마다 갱신). 이 파일은 확정된 이름만 적는다.

## 공통 규칙

| 항목 | C++ (`server-cpp/`) | C# (`server-cs/`) |
|---|---|---|
| namespace | 폴더 이름 = namespace: `Base`, `Messaging` | **C++과 같다**: `namespace Base;` |
| 클래스, 메서드 | Pascal | Pascal |
| 멤버 변수 | `_camel` | `_camel` |
| static / 스레드별 | `s_camel` / `t_camel` | 같음 |
| 파일 | `ByteWriter.h` + `ByteWriter.cpp` | `ByteWriter.cs` |
| 라이브러리 단위 | 정적 라이브러리 `Base` | 프로젝트 `Base.csproj` |
| 테스트 | `Core/Base/Tests/`, gtest, `BaseTests` | `Core/Base/Tests/`, xUnit, `Base.Tests` |

## 클래스

| namespace | 이름 | C++ | C# | 메모 |
|---|---|---|---|---|
| Base | `ByteWriter` / `ByteReader` | 있음(`<<`, `>>`, 버퍼 소유) | 있음(정수·enum·bool·실수·string, 코덱으로 배열·List·nullable·Dictionary·클래스) | C#은 `IBufferWriter<byte>`에 쓰는 ref struct 커서(버퍼는 .NET이 소유: `ArrayBufferWriter`, 나중에 `PipeWriter`). 같은 바이트는 `testdata/bytes/*.hex`로 양쪽 테스트가 확인. .NET `System.IO.BinaryWriter`와 겹쳐 C++ 이름을 Binary→Byte로 바꿈 |
| Base | `Blittable` | 있음(concept `Base::Blittable<T>`: bool 뺀 기본형, 또는 필드가 모두 blittable·선언 순서·크기 합 = sizeof 인 `SERIALIZE_FIELDS` 클래스. 컴파일할 때 검사) | 있음(`Blittable<T, TCodec>.IsBlittable`: 코덱이 `IsPlainCopy => true`로 밝혔을 때만, 타입마다 처음 한 번 메모리를 무늬로 채워 코덱으로 쓴 것·읽은 것과 비교, `static readonly`) | 같은 역할: 메모리를 그대로 복사해도 필드마다 쓴 것과 같은 바이트인 타입. 맞으면 배열(C++ `vector`·`array`·`T[N]`, C# 배열·`List`)을 `memcpy` 한 번으로. 쓰는 코드·바이트 형식은 그대로. 이름은 .NET 용어 blittable(메모리 그대로 복사해도 되는 타입). C# 은 코덱 필드 순서를 컴파일할 때 알 수 없어 방법이 다르다(performance.html 사례 10) |
| Base | `BuildInfo` | 있음(함수 `BuildInfo()`) | 있음(`BuildInfo.Describe()`) | C#은 자유 함수가 없어 정적 클래스. C++은 컴파일러·`__cplusplus`, C#은 런타임·GC 모드(Server/Workstation)를 남긴다 |
| Base | `ASSERT` / `DEBUG_ASSERT` | 있음(매크로, 직접 만듦) | BCL `Trace.Assert` / `Debug.Assert`(만들지 않음) | 같은 역할: 항상 검사 / Debug만 검사, 실패하면 기록 → 디버거면 멈춤 → 잡을 수 없는 종료. C++은 RaiseException(0xE000A55E), C#은 FailFast(0x80131623). 덤프는 C# 은 런타임 설정(`DOTNET_DbgEnableMiniDump=1`), C++ 은 나중에 CrashDump |
| Messaging | `Lane` | 있음(mutex + 두 버퍼 교체 큐, 전용 `std::jthread`, `Post`→bool, `Stop`) | 있음(BCL `Channel<Action>` + 스레드 풀 async 루프, `TryPost`→bool, `DisposeAsync`) | 같은 역할: 넣은 순서대로 한 번에 하나씩, 멈출 때 남은 일 처리, 멈춘 뒤 넣기 거부, 일이 던지면 프로세스 종료(C++ terminate / C# FailFast). C#은 스레드가 고정되지 않는다(쉬는 동안 스레드를 잡지 않음). bool 반환이라 C#은 관례대로 Try 접두사 |
| Messaging | `LaneGroup` | 있음(`LaneGroup(name, count)`, `LaneFor(key)`·StrongId, `At(i)`, 스레드 이름 `"name-i"`, `Stop`(모두 멈추고 객체는 남김), 소멸자는 멈춘 뒤 해제) | 있음(`new LaneGroup(count)`, `LaneFor(long)`, 인덱서 `[i]`, `DisposeAsync`) | 같은 역할: 같은 키 → 같은 Lane. 키는 splitmix64 마무리로 섞은 뒤 Lane 수로 나눔(두 언어가 같은 번호). C#은 스레드 풀이라 이름이 없다 |
| Messaging | `LaneGroupKind` | 있음(`enum class : uint8_t` None·Network·Basic·Db·Broadcast·Tick·Timer, `ToString`) | 있음(`enum` 같은 값·같은 순서, 이름은 enum `ToString()`) | 같은 역할: 그룹의 역할. 선언 순서 = 흐름 순서 = 멈추는 순서. C#은 CA1028 관례로 기본 형식 int |
| Messaging | `LaneGroupSet` | 있음(`Add(kind, count)`, `LaneGroupSet(poolThreads)` + `AddPooled(kind, count)`(풀 Lane 그룹, 일꾼 묶음 하나를 그룹끼리 같이 씀, 그룹 다음에 멈춤), `Find`→포인터·없으면 nullptr, `Get`→ASSERT, `Stop` 선언 순서, 소멸자는 멈춘 뒤 해제) | 있음(`Add`, `Find`→null, `Get`→KeyNotFoundException, `DisposeAsync` 선언 순서) | 같은 역할: 서버 하나의 그룹을 종류별로 담는다. 싱글턴이 아니다(서버·테스트가 만들어 넘긴다). Add 는 시작할 때 한 스레드에서만. 멈춘 뒤에도 그룹은 남아 Post 가 거절된다 |
| Messaging | `WorkerPool` | 있음(`WorkerPool(name, threadCount)`, 일꾼 스레드 이름 `"name-i"`, `Stop`. 풀 Lane = `Lane(name, pool)`: 스레드 없이 "할 일 있는 Lane" 줄에 서고 한가한 일꾼이 묶음으로 처리. 깨우기는 돌며 기다리는 일꾼이 없을 때만) | 없음(BCL `ThreadPool` + `Channel` 읽기 루프가 같은 모양) | C++ 에만: Lane 마다 전용 스레드면 그룹 사이로 넘길 때 깨우기 비용이 커서(2026-11-30 측정) Lane 을 스레드에서 뗐다. 전용 스레드 Lane 도 남긴다(존 틱처럼 스레드 = Lane 이어야 하는 곳). `ThreadPool` 이라 하지 않은 것은 C# `System.Threading.ThreadPool` 과 겹쳐서다 |
| Base | `Ruid` | 있음(`class Ruid : public StrongId<RuidTag>`, `Ruid::Init`/`Ruid::Create`, 칸은 멤버 `id.Realm()`) | 있음(`readonly record struct Ruid`, `Ruid.Init`/`Ruid.Create`, 칸은 멤버 `id.Realm`, `RuidCodec`) | 모든 서버에서 유일한 64비트 ID: Sign 0, Timestamp 41(2026-01-01 기준 ms), Realm 7, Node 6, Sequence 9. 같은 칸이면 두 언어가 같은 정수. 0 = 없음(Realm 0 예약) |
| Base | `Work` / `IWork` | 있음(추상 클래스, `Apply`·`Rollback` 순수 가상, 복사·이동 금지) | 있음(인터페이스, C# 관례대로 I 접두사) | UnitOfWork 에 쌓이는 변경 하나(DB 에 저장할 것만, 결정 006). Core 는 대상을 모르고 구현이 자기 필드로 든다 |
| Base | `UnitOfWork` | 있음(`Add<T>(args...)` = 만들어 Apply 후 기록, `SetErrorCode(enum)` 처음 실패만, protected `Rollback` 역순, 소멸자 protected·비어 있음: 결말은 파생 소멸자) | 있음(`abstract class : IDisposable`, `Add(work)`, 결말은 `abstract Finish()` 를 `Dispose` 가 부름, `using var`, 빠뜨리면 CA2000) | 요청 하나의 변경을 모았다가 끝에서 결말(실패면 역순 Rollback). RequestId 는 목록 밖. C# 은 소멸 시점이 정해지지 않아 Dispose |
| Base | `RuidGenerator` | 있음(`std::atomic` CAS, `Clock` 함수 주입, `alignas`) | 있음(`Interlocked.CompareExchange`, BCL `TimeProvider`, 패딩 구조체) | 같은 역할: (시각, 순번)을 원자 변수 하나에 담아 CAS, 단조 시계, 512개 소진 시 다음 ms까지 양보, `InitializeGlobal`/`Global` |
| Log | 로그 함수·`Logger` | 있음(namespace `Log`: `Log::Initialize(options, sinks)`, `Log::Info(카테고리 enum, "문장").KV(키, 값)`, `Shutdown`/`Flush`. `LogSink`·`ConsoleSink`·`FileSink`, 로그 전용 Lane) | 있음(`Log.Logger`: `Initialize(LogOptions, sinks)`, `For(카테고리 enum)` → Serilog `ILogger`, `Shutdown`) | 같은 역할: 레벨 6개(VRB~FTL), 카테고리 `[Battle]`, 키·값, 날짜별 파일(`zone-.log` → `zone-20261127.log`), 같은 줄 모양. C#은 Serilog(메시지 템플릿 `attacker={Attacker}`), 파일:줄 없음. C# 은 namespace `Log` 와 같은 이름의 클래스를 둘 수 없어(CA1724) `Logger`. `Serilog.Core` 를 쓰는 파일(sink 구현)에서는 `Serilog.Core.Logger` 와 겹쳐 `using Logger = Log.Logger;` 로 고른다 |
| Base | `CrashDump`, `DumpKind` | 있음(`CrashDump::Install(options)`: 덤프 전용 스레드 + 처리기, `CrashDump::Write(Mini/Full, 이유)`) | 있음(`CrashDump.Write(kind, reason, dir)`만) | 같은 역할: 파일 이름 `<프로세스>_<날짜>_<시각>_pid<번호>_<이유>.dmp`. C# 자동 덤프는 코드가 아니라 런타임 환경 변수(`DOTNET_DbgEnableMiniDump` 등, 시작 때만 읽음)라 `Install` 이 없다. 수동은 MS 공식 `DiagnosticsClient.WriteDump` |
| Base | `ConfigReader`, `CONFIG_FIELDS` | 있음(`Read<T>(path)` / `Parse<T>(text, sourceName)` → `std::expected<T, std::string>`, nlohmann/json 은 파싱만. `CONFIG_FIELDS(port, laneCount)` 가 필드마다 JSON 값의 종류·범위를 **넣기 전에** 검사한다(리뷰 R1~R3: 넣은 뒤 비교는 64비트 부호 섞인 비교·실수 → 정수 UB·float 무한대를 못 막았다)) | 있음(정적 클래스 `Read<T>` / `Parse<T>`, BCL `System.Text.Json` 옵션만: `UnmappedMemberHandling.Disallow`, 모든 속성 필수(타입 정보 수정자), `RespectNullableAnnotations`, 속성 setter 를 감싸 컬렉션 원소 null(리뷰 R4)·무한대를 거절. 실패는 `InvalidDataException`) | 같은 역할: 같은 JSON 파일(키 camelCase)을 같은 규칙으로 읽는다. 주석 허용, 끝 쉼표 금지, 빠진 키·알 수 없는 키·범위 밖 값·타입 다름은 실패. C# 은 시작 때 한 번이라 예외가 자연스럽고, `CONFIG_FIELDS` 는 C# 에 필요 없다(속성이 곧 키) |
| Base | `SetCurrentThreadName` | 있음(함수 `Base::SetCurrentThreadName(name)`, UTF-8 → `SetThreadDescription`, OS 코드는 `ThreadName.cpp` 한 곳. Lane·Scheduler·CrashDump 가 쓴다) | **없음** | 아래 참고 |
| Base | `StrongId<Tag>` | 있음(템플릿, `std::hash`·`std::formatter`·ByteWriter 지원) | **없음**(ID마다 `record struct`) | 아래 참고 |
| Base | `RwLocked<T>` | 있음(헤더만, `std::shared_mutex` + 값. `x->Foo()` 읽기, `Read()`·`Write()` 락 객체(복사·이동 금지). 스레드별 잡은 목록(`thread_local`, 32단계)으로 같은 스레드 재진입은 다시 잡지 않고 넘어감, 읽기→쓰기 올리기·너무 깊음·순서 어긋난 풀기는 ASSERT) | **없음** | 아래 참고 |
| Memory | `BufferPool` / `PooledBuffer` | 있음(2판: 전역 하나 `Shared()`, 스레드 캐시 + 전역 묶음 이동, 크기 등급 5개 256B~64KB, RAII 반납 핸들) | **없음**(BCL `ArrayPool<byte>.Shared`) | 아래 참고 |
| Memory | `ObjectPool<T>` / `PooledPtr<T>` | 있음(템플릿, 타입마다 전역 하나 `Shared()`, 스레드 캐시 64 + 전역 묶음 32, 반납 때 `Reset()`, 핸들은 `unique_ptr` 별칭 8B) | **없음**(MS NuGet `Microsoft.Extensions.ObjectPool`의 `DefaultObjectPool<T>` + 정책 `Return`) | 같은 역할: 객체를 소멸시키지 않고 비워서 다시 쓴다. 아래 참고 |
| Scheduling | `Scheduler` | 있음(타이머 스레드 하나(`std::jthread`) + `TimerHeap` + 시각이 되면 담당 Lane 에 `Post`. `After`/`Every`/`Cancel`/`Stop`) | 있음(BCL `TimeProvider.CreateTimer`(런타임 타이머) + 콜백은 `Lane.TryPost` 만. `After`/`Every`/`Cancel`/`DisposeAsync`(도는 타이머 콜백까지 기다림, 리뷰 G40), 테스트는 `FakeTimeProvider`) | 같은 역할: "몇 초 뒤", "몇 초마다" 일을 등록할 때 넘긴 Lane 에서 실행, 어느 스레드에서 불러도 됨, `Cancel` 이 true 면 Lane 에 이미 넣은 회차까지 막음. 주기 일이 크게 늦을 때 규칙만 다르다(C++ 다음 칸으로 건너뜀, C# 런타임 규칙: 1ms 뒤 한 번 실행 후 거기서 다시 셈. `docs/journal/performance.html` 사례 15). namespace 를 `Timer` 로 하지 않은 것은 C# `System.Threading.Timer` 와 겹쳐서다 |
| Scheduling | `TimerHeap` | 있음(`priority_queue` + `unordered_map`, 같은 시각은 넣은 순서, 주기는 고정 간격, `Cancel` 은 표시만, 스레드 안전하지 않음) | **없음** | 아래 참고 |
| Scheduling | `TimerId` | 있음(`using TimerId = Base::StrongId<struct TimerTag, uint64_t>`, 0 = 없음) | 있음(`readonly record struct TimerId(ulong Value)`, `default` = 없음) | `Scheduler`(C++ 은 `TimerHeap` 도)가 발급하는 번호. 1부터 |
| Metrics | `MetricCounter` | 있음(늘기만 하는 횟수. 캐시 줄마다 띄운 칸 16개, 스레드마다 정한 칸(`thread_local`)에 `fetch_add`, `Value()`는 칸 합) | **없음**(BCL `System.Diagnostics.Metrics.Counter<long>` 에 기록, 합은 `MetricsCollector` 가 CPU 번호로 고른 칸 16개에 모음) | 같은 역할: 여러 스레드가 같이 올리는 횟수. C++ 이름은 BCL `Counter<T>` 와 겹치지 않게 `MetricCounter`. 칸 나누기 효과는 `docs/journal/performance.html` 사례 16 |
| Metrics | `LatencyHistogram`, `HistogramSnapshot` | 있음(16 미만은 정확, 그 위는 2의 거듭제곱 구간마다 16칸, 528칸, 오차 6.25% 이하. `Record`, `Snapshot`, `SnapshotAndReset`) | 있음(같은 칸 나누기, `Interlocked`. `HistogramSnapshot` 은 `readonly record struct`. 기록은 BCL `Histogram<long>`(ns) → `MetricsCollector` 가 이 칸에 넣음) | 같은 값 → 같은 칸 번호(두 언어 테스트로 확인, 100만 ns → 270번)라 두 언어의 p99 를 그대로 비교한다. BCL `Histogram<T>` 은 분위수를 계산하지 않아 C#도 직접 만듦 |
| Metrics | `ScopedTimer` | 있음(`steady_clock`, 소멸자에서 `LatencyHistogram::Record`) | 있음(`readonly struct`, `IDisposable`, `Stopwatch.GetTimestamp` 차이를 ns 로, `Histogram<long>.Record`) | 블록 하나의 시간을 잰다(스코프/`using`). C#은 `TimeSpan`(100ns 단위)을 거치지 않는다 |
| Metrics | `MetricsReporter` | 있음(`Add(name, MetricCounter&)`, `Add(name, LatencyHistogram&)`, `Report(now)`) | 있음(`AddCounter(name)`, `AddHistogram(name)`, `Report()`, 시계는 `TimeProvider`) | 같은 역할, 같은 줄: `tick.latency=[n=600 p50=812.0us p99=3.10ms max=12.00ms] packets.received=1200/s`. 글만 만들고 로거는 모른다(서버가 `Scheduler.Every(10s)` 로 불러 자기 카테고리로 남긴다). C#은 이름으로 모으므로 종류별 `Add` 로 나눴다 |
| Network | `PacketHeader` | 있음(구조체 `{size, id}` + `ReadPacketHeader`/`WritePacketHeader`, `memcpy`) | 있음(`readonly record struct` + `Read`/`Write`, BCL `BinaryPrimitives`) | 같은 바이트: `[u16 크기(머리 포함)][u16 ID]` 리틀 엔디안 4바이트(`testdata/bytes/packets.hex`) |
| Network | `PacketFramer`, `FrameStatus`, `Frame` | 있음(`Next(span)` → `Frame{status, header, body span}`, 헤더 인라인) | 있음(`Next(ReadOnlySequence<byte>)` → `Frame`, PipeReader 가 넘기는 여러 조각 그대로, 머리가 조각 경계에 걸치면 스택에 모아 읽음) | 같은 역할: 상태 없이 맨 앞 패킷 하나. NeedMore / TooSmall / TooLarge(본문을 기다리지 않고 거절), 연결마다 상한. 남은 바이트는 C++ 은 수신 버퍼, C# 은 PipeReader 가 든다 |
| Network | `IocpCore`, `IoOperation` | 있음(완료 포트 1 + 스레드 N, `GetQueuedCompletionStatusEx` 64개씩, I/O 하나 = `IoOperation`(OVERLAPPED 자리 + 처리 함수 + 주인)) | **없음** | 아래 참고 |
| Network | `Listener` | 있음(`Open(engine, address, port, onAccept, pendingAccepts=16)` → `std::expected<unique_ptr>`, AcceptEx 여러 개, `Close` 는 취소 완료를 다 받을 때까지 기다림(엔진 스레드가 먼저 끝났으면 안 기다리고 받기 칸 메모리를 일부러 남김)) | 있음(`Open(address, port, onAccept, pendingAccepts=16)`, `Socket.AcceptAsync` 루프 여러 개, 실패는 예외, `await using`) | 같은 역할: 받은 소켓은 Nagle 끔, onAccept 는 여러 스레드에서 동시에, 접속 도중 실패한 받기는 다시 건다. C# 은 엔진이 없고 같은 코드가 Linux 에서도 돈다 |
| Network | `Connector` | 있음(`Start(engine, scheduler, retryLane, address, port, onConnected, retryInterval=2s)` → `std::expected<unique_ptr>`, ConnectEx, 실패하면 Scheduler 로 다시 시도 예약, `Stop` 은 걸어 둔 연결·예약이 끝날 때까지 기다림) | 있음(`Start(address, port, onConnected, retryInterval)`, `ConnectAsync` 루프 + `Task.Delay`, `DisposeAsync`) | 같은 역할: 처음 연결될 때까지 다시 시도, 연결되면 onConnected(Socket) 한 번(Nagle 끔), 연결 뒤 끊기면 다시 붙지 않음(게임 쪽이 다시 Start). IPv4 만. C# 은 await 가 쉬는 동안 스레드를 잡지 않아 Scheduler 가 필요 없다 |
| Network | `Socket` | 있음(이동만 되는 소켓 래퍼, 사라질 때 닫음, 헤더에 Windows 타입 없음) | BCL `System.Net.Sockets.Socket`(만들지 않음) | 같은 역할: Listener 가 받은 연결을 Session 에 넘기는 값 |
| Network | `Session`, `DisconnectReason` | 있음(`Start(engine, socket, events, lane, maxPacketSize)` → `expected<shared_ptr>`, 세션 수명 A안: 걸어 둔 WSARecv 가 shared_ptr 을 쥠. **Network Lane 구조**: IOCP 완료는 세션의 Network Lane 에 넘기고, 받기·OnPacket·보내기 버퍼(잠금 없음)·WSASend 는 그 Lane 에서. `Send` 는 어느 그룹에서든 잠금 걸고 송신 버퍼에 적재만, 걸린 송신·Flush 가 없을 때만 Network Lane 에 Flush 하나(묶음 끝 WSASend 하나. C# Pipe + 송신 루프와 같은 모양). `Id()` 세션 번호(1 부터 차례로), `Disconnect` = CancelIoEx) | 있음(`Start(socket, events, maxPacketSize)`, PipeReader 수신 루프, `Disconnect` = CancelPendingRead, `Send(ReadOnlySpan)` = 송신 Pipe 에 복사 + 송신 루프가 Socket.SendAsync, `Id` 세션 번호(long), 수명은 GC. Network Lane 이 없다: 받기·보내기 루프가 그 자리) | 같은 역할: 받은 순서대로 OnPacket, 끊기면 OnDisconnected 한 번(None = 기본값, Closed, Requested, BadPacket, Error, SendOverflow, RecvOverflow), OnPacket 안 Disconnect 면 남은 패킷 버림. Send 는 완성 패킷을 복사, 끊긴 뒤 false, 보낼 줄 상한(기본 256KB) 넘으면 SendOverflow. PacketDispatcher 가 넘겼지만 처리되지 않은 받은 패킷 상한(maxPendingRecvBytes, 기본 256KB) 넘으면 RecvOverflow. Id 는 Lane 고르기 키·로그용 |
| Network | `SessionEvents` / `ISessionEvents` | 있음(추상 클래스, 모든 세션이 같은 객체) | 있음(인터페이스, C# 관례대로 I 접두사) | 같은 역할: OnPacket(세션, 머리, body), OnDisconnected(세션, 이유, OS 오류) |
| Network | `PacketDispatcher` | 있음(`Register(id, LaneGroup&, Handler)` 시작할 때, `Dispatch(session, header, body)` → bool: 본문을 `std::vector` 로 복사해 `group.LaneFor(session.Id())` 에 Post, 처리 함수는 `std::function`(넘긴 일이 shared_ptr 로 쥠)) | 있음(`Register(ushort, LaneGroup, PacketHandler)`, `TryDispatch(session, header, body)` → bool, 본문 `byte[]` 복사, 처리 함수는 Span 을 받는 대리자 `PacketHandler`) | 같은 역할: 패킷 번호 → (그룹, 처리 함수) 표(결정 004). 세션의 Network Lane(C# 은 받기 루프)에서 찾고, 같은 세션은 같은 Lane 이라 순서 유지. 모르는 번호면 false(서버가 끊는다). C# 은 bool 반환이라 Try 접두사 |
| Network | `SessionHandle` | 있음(세션 수명 R&D C안. `{index, generation}` 8바이트 값, 세대 1부터, 0 = 빈 핸들) | 없음(C# 은 GC 가 수명을 맡아 C안을 만들지 않는다) | Id 가 아니라 Handle: 다시 쓰는 슬롯을 가리키고 옛것이면 거절(docs/coding-style.md "역할별 이름") |
| Network | `SessionSlotTable` | 있음(Core/Network 내부 전용. 슬롯마다 원자 값 하나 [세대, 핀 수, 끊는 중, 사용 중], CAS 로 세대 확인과 변경을 한 번에, 마지막 핀이 풀리면 Recycle) | 없음(같은 이유) | SessionPool 이 쓰는 슬롯 관리. 소켓·세션 내용은 모른다 |
| Network | `SessionPool`, `SessionPoolEvents` | 있음(C안. `SessionPool(engine, events, maxSessions, maxPacketSize)`, `Add(socket)` → `expected<SessionHandle>`(꽉 차면 소켓 닫힘), `Disconnect(handle)`(옛 핸들이면 false), `Send(handle, packet)`(A안과 같은 보낼 줄, 부르는 동안·걸린 송신이 핀을 쥠, 옛 핸들이면 false), 이벤트는 핸들로 받음. 수신 버퍼는 슬롯을 처음 쓸 때 만들고 재사용. 소멸자가 모두 끊고 기다림) | 없음(C안은 C++만) | A안 Session 과 같은 일. 비교가 끝나면 진 쪽을 지우고 이긴 쪽 이벤트가 SessionEvents 이름을 가져간다 |
| Network | `RecvBuffer` | 있음(고정 크기 = 그 연결의 최대 패킷, Writable/Commit/Readable/Consume/Compact) | **없음**(PipeReader 가 버퍼를 관리) | - |

## 한쪽에만 있는 것

### `StrongId<Tag>` (C++만)

종류가 다른 ID끼리 섞이지 않게 하는 정수 ID 템플릿(`using PlayerId = StrongId<struct PlayerTag>`). 생성자는 explicit, 같은 Tag끼리만 비교한다. 비용은 정수와 같다.

C#에 만들지 않는 이유: C#의 `using` 별칭은 진짜 타입이 아니라 프로젝트 안의 약칭이라 디버거·에러·로그에 `StrongId<RuidTag>`로 보이고, ID 전용 멤버(`id.Realm`)를 둘 수 없다. 그래서 C#은 ID마다 `readonly record struct`(같음 비교·해시가 박싱 없이 자동)를 두고, 콘텐츠 ID는 CodeGen이 같은 모양으로 만든다(2026-11-26 결정).

### `IocpCore`, `IoOperation` (C++만)

완료 포트 하나와 그 완료를 꺼내 처리하는 스레드 N개. I/O 하나는 `IoOperation`(OS 의 OVERLAPPED 자리 + 처리 함수 포인터 + 주인 포인터)이고, 완료되면 IOCP 스레드가 그 처리 함수를 부른다. `IocpCore` 는 세션 종류를 몰라서 세션 수명 방식(performance.html 계획 I)과 상관없이 쓴다. Windows 타입은 헤더에 넣지 않는다.

C# 에 만들지 않는 이유: .NET 런타임이 소켓 비동기 I/O 의 완료를 스레드 풀(Windows 에서는 IOCP)로 이미 처리한다. C# 은 `Socket` 의 async 메서드와 System.IO.Pipelines 를 쓴다.

### `RwLocked<T>` (C++만)

데이터와 읽기/쓰기 락을 묶어, 락 없이는 값에 접근할 수 없게 하는 래퍼(`Read()`, `Write()`). 스레드 어피니티로 막지 못하는 자리에서만 쓴다.

C#에 만들지 않는 이유:

- C# 서버는 공유 상태를 존마다 `Channel<T>` 하나와 소비자 하나로 처리해 락이 필요 없게 설계한다.
- `lock`, `ReaderWriterLockSlim`은 스레드에 묶여 있어 `await`를 사이에 두고 쥘 수 없다(`await` 뒤 다른 스레드에서 이어질 수 있다).
- 재진입·승급 검사는 `ReaderWriterLockSlim(LockRecursionPolicy.SupportsRecursion)`이 이미 제공한다. 꼭 필요한 동기 락은 `System.Threading.Lock`, 비동기 구간은 `SemaphoreSlim`.

### `BufferPool` / `PooledBuffer` (C++만)

송수신·직렬화 버퍼를 다시 쓰는 풀과, 빌린 버퍼를 소멸할 때 자동으로 돌려주는 핸들(이동만, 복사 금지). 핸들은 반납 빠뜨림, 두 번 반납, 크기 틀린 반납을 막는다.

C#에 만들지 않는 이유(2026-11-26 결정):

- 풀은 BCL `ArrayPool<byte>.Shared`(스레드별 캐시 포함)가 이미 있다. 쓰는 법은 `Rent` + `try/finally Return`.
- 핸들이 실수를 막는 힘은 소멸자와 "이동만"에서 나오는데 C#에는 둘 다 없다. `struct`로 감싸면 대입이 복사라 두 번 반납이 그대로 남고, `class`로 감싸면 빌릴 때마다 할당이 생긴다.
- 실수의 결과도 가볍다(C++은 정의되지 않은 동작, C#은 GC 덕에 메모리는 안전). 네트워크 버퍼는 나중에 `System.IO.Pipelines`가 풀링한다.

### `ObjectPool<T>` / `PooledPtr<T>` (C++만)

객체를 소멸시키지 않고 반납할 때 `Reset()`(noexcept, concept `Poolable`로 강제)만 해서 다시 쓰는 풀. 내부 `vector` 등의 용량까지 재사용한다. 핸들 `PooledPtr<T>`는 `std::unique_ptr<T, ObjectPool<T>::Deleter>` 별칭(상태 없는 deleter라 8B). 구조는 BufferPool 2판과 같다(스레드 캐시 64개 + 전역 묶음 32개, 타입마다 `ObjectPoolTraits<T>`로 바꿀 수 있다).

C#에 만들지 않는 이유(2026-11-26):

- MS 공식 `Microsoft.Extensions.ObjectPool`(`DefaultObjectPool<T>` + `PooledObjectPolicy<T>.Return`이 C++ `Reset()` 자리)이 같은 역할이다. 쓰는 법은 `Get` + `try/finally Return`.
- 다만 측정해 보니 `DefaultObjectPool`은 스레드 캐시가 없어(공유 배열 + Interlocked. 바로잡음 2026-12-03: 11.0.0은 배열이 아니라 공유 칸 하나 + `ConcurrentQueue` + `Interlocked` 개수 카운터, 결론은 같다) 스레드가 늘수록 느려지고, 작은 객체는 그냥 `new`(GC 할당)가 더 빠르다(스레드 1개: 풀 약 10ns, `new` 약 1.4~2.1ns, 8개에서는 풀이 약 130배 느림). 그래서 C#은 **만들기 비싼 객체(큰 버퍼, StringBuilder 등)만 풀에 넣고, 작은 객체는 `new`** 한다. 측정은 `docs/journal/objectpool.html`.

### `TimerHeap` (C++만)

시각 순서로 정리된 약속 목록(`Add(due, job, period)`, `Cancel(id)`, `RunDue(now)`, `NextDue()`). 시계도 스레드도 없다: 부르는 쪽이 "지금"을 넘긴다. 존 틱이 틱 시각으로 직접 부르고(버프 만료, 리스폰), `Scheduler` 의 타이머 스레드가 안에 하나 둔다. 같은 시각은 넣은 순서대로라 결과가 늘 같다. 타이머 휠과 비교해 이 구조를 둔 이유는 `docs/journal/performance.html` 사례 15(2026-11-28).

C#에 만들지 않는 이유(2026-11-28):

- C# `Scheduler` 는 BCL `TimeProvider.CreateTimer`(안은 런타임 `TimerQueue`)가 시각 순서 관리와 깨우기를 맡는다. 같은 일을 하는 목록을 다시 만들 이유가 없다.
- C++ 은 표준에 타이머가 없어(`std::chrono` 는 시계뿐) 직접 만든다.
- 존 틱 안 타이머(C++ 은 존이 `TimerHeap` 을 직접 가짐)의 C# 자리는 ZoneServer 단위 때 정한다(후보: BCL `PriorityQueue<TElement, TPriority>`, 아직 정하지 않음).

### `SetCurrentThreadName` (C++만)

지금 스레드에 이름을 붙이는 함수(UTF-8). 표준에 없어 OS 함수(`SetThreadDescription`)를 쓰고, 그 코드는 `Base/ThreadName.cpp` 한 곳에 둔다. 이름은 크래시 덤프(WinDbg `~`), VS 스레드 창, 프로파일러에 보인다(2026-11-28: Mini 덤프에 이름이 남는 것을 확인). `Lane`(`"Zone-3"`), `Scheduler`, `CrashDump` 의 전용 스레드가 쓴다.

C#에 만들지 않는 이유: C# `Lane` 과 `Scheduler` 는 전용 스레드 없이 스레드 풀에서 돈다(`LaneGroup` 처럼 이름이 없다). 풀 스레드는 일마다 바뀌어 이름을 붙여도 뜻이 없다. 전용 스레드가 필요하면 BCL `Thread.Name` 이 있다.

## C# 에만 있는 것

### `MetricsCollector` (C#만)

BCL `System.Diagnostics.Metrics`(`Meter`, `Counter<long>`, `Histogram<long>`)로 기록한 값을 `MeterListener` 로 받아 서버 안에서 모은다(`CounterValue(name)`, `Snapshot(name)`, `SnapshotAndReset(name)`). BCL 로 기록하는 이유는 MS 도구(`dotnet-counters`)로 밖에서 바로 볼 수 있어서다. 다만 BCL 은 값을 받기만 하고 합이나 p99 를 내 주지 않는다. 콜백은 기록한 스레드에서 바로 불린다(큐 없음). 카운터 합은 C++ `MetricCounter` 처럼 칸 16개에 나눠 더한다(`Thread.GetCurrentProcessorId`, 2026-11-28 사례 16).

C++에 없는 이유: C++ 은 `MetricCounter`·`LatencyHistogram` 에 직접 넣으므로 중간에 모으는 곳이 필요 없다.

### 코덱(`IByteCodec<T>`, `ByteCodecs.cs`)

C++ 은 `operator<<` 하나 안의 `if constexpr` 로 타입을 가른다. C# 에는 컴파일 시간 타입 분기가 없어서, 타입마다 "쓰기·읽기" 묶음(코덱, codec: 인코더 + 디코더)을 `struct` 로 두고 static abstract 인터페이스로 묶는다. JIT(Just-In-Time 컴파일러)가 struct 코덱마다 코드를 따로 만들어 호출이 인라인된다(성능 우선). 코덱끼리 조합해 중첩 컨테이너도 쓴다.

| C++ | C# 코덱 |
|---|---|
| 정수, enum, bool, float/double, string | `IntegerCodec<T>`, `EnumCodec<T>`, `BoolCodec`, `SingleCodec`, `DoubleCodec`, `StringCodec` |
| `std::optional<T>` | `NullableCodec<T, C>`(값 형식 `int?`), `NullableRefCodec<T, C>`(참조 형식 `string?`) |
| `std::vector<T>` | `ArrayCodec<T, C>`(`T[]`), `ListCodec<T, C>`(`List<T>`), 정수 배열은 `IntegerArrayCodec<T>`(통째 복사) |
| `std::map<K, V>` | `DictionaryCodec<K, V, KC, VC>`(`Dictionary<K, V>`). 쓰는 순서는 Dictionary 순서(C++ map 은 키 순). 읽을 때 같은 키는 먼저 온 값 유지 |
| 클래스 `SERIALIZE_FIELDS(a, b)` | 클래스 + 코덱 struct 쌍(`Player` + `PlayerCodec`). 코덱을 struct 로 따로 두는 이유는 성능(참조 형식 코덱은 JIT 가 공유 코드로 만들어 인라인 안 됨). CodeGen 이 이 모양을 만든다 |
