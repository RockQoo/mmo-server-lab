# mmo-server-lab

MMORPG 서버를 기능 하나씩 만들면서, **설계 결정마다 벤치마크로 근거를 남기는** 포트폴리오다. 서버 구조는 하나(분산 존, `docs/decisions/001-server-architecture.md`)이고, **C++(주력)과 C#으로 같은 서버를 같이 만들어 비교한다.** 저장소 하나에 폴더로 나눈다. public 저장소로 공개한다(2026-11-23 결정).

## 기술 선택 (2026-11-23 개편)

| 항목 | 선택 |
|---|---|
| 서버 구조 | **World 중심(2026-11-29, 결정 005)**: Client → Gateway → World → Zone + BotServer. World 가 경로표·로그인·공용 데이터·DB 관문. 결정 001(분산 존, Gateway → Zone 직접)은 비교할 대안으로 남김 |
| C++ 서버 (주력) | C++23(MSVC `/std:c++latest`. C++26 기능은 MSVC에서 실제로 컴파일되는 것만 쓴다. 2026-11-27 확인 때는 하나도 안 됐다), Windows IOCP 직접 사용, CMake + vcpkg, GoogleTest. 메시지 큐 + 스레드 어피니티 |
| C# 서버 (비교) | .NET 10 (LTS), **C# 14**. async/await, `Channel<T>`, GC 할당 최소화. xUnit, BenchmarkDotNet |
| 프로토콜 | `proto/` 스키마 하나 → `tools/CodeGen`(C# 콘솔)이 C++·C# 코드를 생성 |
| 클라이언트 | **UE5 5.8 하나**(C++만, 블루프린트 금지). 이동·액션 동기화 확인용 뷰어(UI, 이펙트, 지형 없음). 같은 프로토콜이라 두 서버에 다 붙는다 |
| 봇 | **C++ BotServer 하나**. 두 서버를 같은 봇·같은 시나리오로 잰다. Behavior Tree |
| DB | MSSQL Developer Edition (C++은 ODBC) |

이유는 `docs/decisions/`에 있다.

## 두 언어로 같이 만드는 규칙

- **C#은 C++의 포팅이 아니다(2026-11-23).** 같은 서버 구조를 C++은 C++다운 서버로, C#은 C#다운 서버로 각자 작성한다. C++ 코드를 C#으로 옮겨 적지 않는다.
- **같은 주제는 C++ 먼저, 바로 이어서 C#.** 단위 하나 = 같은 주제의 C++판 + C#판.
- **기능 목록을 1:1로 맞추지 않는다.** 같은 역할을 하면 충분하다. C#에 없는 C++ 타입(variant, tuple, chrono 등)은 C#에 만들지 않고, 필요해지면 C#다운 형식을 쓴다.
- **같은 개념이면 클래스 이름과 namespace가 같다**(`Base::ByteWriter` ↔ `Base.ByteWriter`). 대응표는 `docs/naming.md`. 이름이 표준 라이브러리·BCL과 충돌하면 C++ 쪽 이름을 바꿔 둘 다 겹치지 않게 한다.
- **한쪽 언어에만 필요한 것은 그쪽에만 둔다.** 예: C++ `RwLocked<T>`는 C#에 대응 클래스가 없다(이유는 `docs/naming.md`). 빠진 이유는 단위 보고서 비교표에 적는다.
- 파일 이름, 메서드 표기 같은 세부는 각 언어 관례를 따른다.

## 언어 버전: C++23 · C# 14를 최대한 쓴다 (2026-12-03)

- **C++23, C# 14 문법과 표준 라이브러리 기능을 최대한 쓴다.** 두 버전 모두 정식으로 나와 검증된 버전이다. 같은 일을 하는 옛 방식과 새 방식이 있으면 새 방식을 쓴다(예: C++ `std::expected`, `std::ranges::to`, `std::print`·`std::format`, deducing this, `std::to_underlying` / C# `field` 키워드, `extension` 블록, `?.` 대입, 컬렉션 식).
- 단, 우선순위 **안전 > 성능 > 편의**는 그대로다. 새 문법이 더 느리거나(측정) 덜 안전하면 쓰지 않고 이유를 주석에 적는다. 쓸 자리가 없는 기능을 억지로 넣지 않는다.
- C++은 **MSVC에서 실제로 컴파일되는 것만** 쓴다(C++23 중에도 MSVC가 아직 안 되는 것이 있다). C++26 기능도 같은 조건이다.
- C#은 `LangVersion` 을 `14` 로 고정한다(`server-cs/Directory.Build.props`). 새 버전으로 올릴 때는 이 절과 함께 바꾼다.
- 기존 코드도 이 규칙에 맞춘다. 버전별로 쓰는 기능 목록은 `docs/coding-style.md` "언어 버전".

## 가져다 쓸 것과 직접 만들 것 (2026-11-24 갱신)

우선순위: **안전 > 성능 > 편의.** 서버는 성능을 우선하되, 안전(검사·실패 표시)은 빼지 않는다.

- **가져다 쓰는 후보는 두 종류뿐이다.** ① MS·표준 공식 제공: BCL(Base Class Library: .NET 기본 제공, `System.*`)의 `IBufferWriter<T>`, `BinaryPrimitives`, `Channel<T>`, `System.IO.Pipelines`, `ArrayPool<T>` 등과 C++ 표준 라이브러리. 문서와 답변에서 용어는 "원래 용어(풀이)" 형식으로 적는다. ② 아주 대중적인 외부 라이브러리(예: C# Dapper, C++ Boost, JSON nlohmann/json, enum 리플렉션 magic_enum).
- **"아주 대중적"의 기준(2026-11-27)**: 아래를 모두 넘어야 한다. 추가할 때 수치를 조회해 `docs/libraries.md`에 날짜와 함께 적는다.
  0. 표준(std)·MS 공식에 같은 역할이 없거나 성능이 부족할 때만 외부를 본다.
  1. 사용량: C++은 GitHub 스타 1만 이상(공개 다운로드 수가 없어서), C#은 NuGet 누적 다운로드 1억 이상.
  2. 역사 5년 이상. 3. 최근 6개월 안에 커밋·릴리스. 4. 라이선스 MIT·BSD·Apache 계열(GPL 계열 금지, LICENSE 파일을 직접 확인). 5. vcpkg·NuGet 공식 등록.
  - 예외는 사유와 함께 `docs/libraries.md`에 적는다(예: magic_enum, 헤더 하나라 복사해서 쓰는 경우가 많아 스타가 적게 보임).
- **후보가 있어도 성능이 나쁘면 직접 만든다.** 성능이 갈리는 자리(패킷 경로, 틱, 메모리)는 벤치마크로 비교하고 결과를 `docs/decisions/`에 남긴다.
- **외부 라이브러리를 새로 설치(vcpkg, NuGet)할 때는 먼저 사용자에게 알린다.** 무엇을, 왜, 대안은 무엇인지 말하고 확인받는다. 설치한 것은 `docs/libraries.md`에 적는다.
- 예: 직렬화는 직접 만든 형식(C++ `ByteWriter`)을 유지한다. MS 공식에는 C++과 같은 바이트를 내는 고성능 바이너리 직렬화가 없고(`BinaryFormatter`는 제거, JSON은 느림), 가장 빠른 MemoryPack은 C++ 구현이 없으며, Protobuf는 가변 길이 정수와 C++ 할당 비용이 있다. 나중에 직접 만든 형식 vs MemoryPack vs Protobuf 벤치마크로 근거를 남긴다.

## 프로토콜과 CodeGen

- **CodeGen은 보류(2026-11-28).** Core를 먼저 만들고 패킷은 손으로 쓴다(C++·C# 같은 바이트는 `testdata/` 정답 파일로 검사). 손으로 쓴 패킷이 쌓이면 `docs/journal/codegen.html`의 후보로 다시 검토한다. 아래 규칙은 CodeGen을 만든 뒤에 적용한다.
- **데이터 형식은 JSON 하나로 통일한다(2026-11-28).** Config, 프로토콜 스키마, 기획 데이터 모두. 두 언어에서 라이브러리 기준을 넘는 형식이 JSON뿐이다(C++ nlohmann/json, C# BCL `System.Text.Json`). 주석 허용, 끝 쉼표 금지.
- CodeGen을 만들면 그 뒤로는 **생성된 코드 위에서 개발한다.**
- 생성 파일은 **손으로 고치지 않는다.** 버그가 나면 CodeGen을 고치고 다시 생성한 뒤 이어서 개발한다. 생성 파일 맨 위에 "자동 생성, 직접 수정 금지"를 넣는다.
- 생성 파일은 커밋한다(리뷰에서 보이고, UE 빌드가 CodeGen 실행에 기대지 않는다). QA에서 다시 생성해 커밋본과 같은지 확인한다.
- 출력 위치는 세 곳이다: `server-cpp/Protocol/Gen/`(Base 직렬화 사용), `server-cs/Protocol/Gen/`(C# 직렬화), `client-ue5`(직렬화까지 포함한 독립 코드, C++20에서 컴파일되게. UE가 `server-cpp/Core`를 직접 참조하지 않는다).
- **Protocol 위치와 생성 파일 이름(2026-11-29 결정)**: 패킷 코드는 Core 가 아니라 `server-cpp/Protocol/`·`server-cs/Protocol/`(서버와 같은 높이, 서버·BotServer 가 같이 쓴다. Core 는 게임을 모른다). 생성 파일은 `Protocol/Gen/` 폴더에 모으고 이름 끝에 각 언어 관례 표시를 붙인다: C++ `PacketId.gen.h`, C# `PacketId.g.cs`(소스 생성기 표준 표기). 손으로 쓴 파일은 `Gen/` 밖에 둔다. lint·서식 검사 제외는 `Gen/` 폴더 하나로 한다.

## 폴더 (계획, 필요할 때 만든다)

| 경로 | 내용 |
|---|---|
| `proto/` | 프로토콜 스키마 원본 (하나) |
| `tools/CodeGen/` | C# 콘솔. proto → C++·C# 코드 생성 |
| `server-cpp/Core/` | C++ 서버 코어. 기술마다 정적 라이브러리 하나(`Base/`, `Messaging/`, `Network/`...), 폴더 이름 = namespace. .h와 .cpp를 같은 폴더에 둔다. include는 `Core/` 기준(`#include "Base/ByteWriter.h"`). 게임을 모른다. 목록은 `PROGRESS.md` |
| `server-cpp/Core/<Lib>/Tests/` | 라이브러리별 단위 테스트(gtest), 실행 파일 `<Lib>Tests` (예: `BaseTests`) |
| `server-cpp/Protocol/` | 패킷 코드(손으로 쓴 것 + `Gen/` 생성 파일). 서버·BotServer 가 같이 쓴다. Core 에 두지 않는다(게임 내용) |
| `server-cpp/Gateway/` | 클라 소켓을 받아 World 로 넘김(게임 로직 없음, 결정 005), 세션별 묶음 전송 |
| `server-cpp/ZoneServer/` | 전투·이동. 프로세스 하나에 존 여러 개, 존마다 전용 스레드와 틱 |
| `server-cpp/ZoneServer/Tests/` | 순수 계산 함수(이동 검증, AOI 셀, 범위 판정, 데미지, 확률)만 테스트. 계산 함수와 상태를 바꾸는 코드를 나눠 둔다. 난수는 인자로 받는다 |
| `server-cpp/World/` | World: 세션별 경로표, 로그인, 존 배정·이동, 공용 데이터, DB 관문(결정 005. 결정 001 의 Coordinator·ServiceServer·DbWriter 를 모음) |
| `server-cpp/BotServer/` | C++ 봇 서버. Core를 공유하고 Gateway에 붙는다 |
| `server-cpp/Bench/` | C++ 마이크로 벤치마크 (Google Benchmark, Core 링크) |
| `server-cpp/Tools/` | 확인용 도구 (EchoClient 등) |
| `server-cs/` | C# 서버(.slnx). 안은 `server-cpp/`와 같은 모양: `Core/<Lib>/`(+`Tests/`), `Protocol/`(+`Gen/`), `Gateway/`, `World/`, `ZoneServer/`, `Bench/` |
| `client-ue5/` | UE5 5.8 클라이언트(뷰어). Starter Content 없이. 바이너리 에셋은 Git LFS(첫 에셋 때 설정) |
| `bench/` | 봇 부하 시나리오와 결과 원본(C++/C# 서버 공통) |
| `testdata/` | 두 언어 테스트가 같이 쓰는 정답 파일(`bytes/*.hex`: 같은 값 → 같은 바이트) |
| `docs/README.md` | docs 한글 목차(파일 이름이 영어라 무엇인지 한글로 적는다. 파일을 추가하면 한 줄 추가) |
| `docs/decisions/` | 설계 결정 기록 `NNN-topic.md`: 측정 수치와 결론 |
| `docs/units/` | 단위별 보고서 HTML `NNN-topic.html`: 흐름도, 클래스 설명, C++/C# 비교표 (공개) |
| `docs/journal/` | 개발일지 `topic.html`: 만들기 전·중의 고민 과정(질문, 헷갈린 점, 대안, 그림). 주제마다 파일 하나에 날짜를 표시하며 이어 쓴다 |
| `docs/naming.md` | C++ ↔ C# 이름 대응표(확정된 이름) |
| `docs/class-map.html` | 클래스 지도(앞으로 만들 것까지 포함한 전체 계획) |

**docs 파일 이름 규칙(2026-11-26)**: 폴더·파일 모두 영어 소문자, 단어는 `-` 하나로 잇는다(`_`, 띄어쓰기, 한글 쓰지 않음). 클래스 이름은 소문자로 붙여 한 단어로 쓴다(`bufferpool`, `lanegroup`: 클래스 이름으로 검색하면 바로 나온다). 차례가 있으면 `NNN-` 접두사. 예: `007-bufferpool.html`, `003-assert-and-warnings.html`. 내용은 한국어로 쓰고 `docs/README.md` 목차에 한글 설명을 단다.

**Network 공개 API(2026-11-28)**: 서버·게임 코드는 `Network::IoEngine`, `Listener`, `Session`(보내기, 끊기, 받은 패킷 콜백)만 쓴다. `IocpCore`, `IoOperation`, AcceptEx·WSARecv·WSASend, `SOCKET` 같은 내부 구현은 `Core/Network` 안에서만 쓴다. Linux로 옮길 때 `Core/Network`만 바꾸기 위해서다. 구현은 컴파일할 때 고른다(`IoEngine` = Windows에서 `IocpCore` 별칭, 가상 함수 없음). `lint.ps1`이 `Core/Network` 밖의 `IocpCore`·`IoOperation` 사용을 막는다.

의존 방향은 `서버 → Core`만 있다. 서버 실행 파일끼리 서로 링크하지 않는다(통신만 한다).

이름, 중괄호, 폴더 규칙은 `docs/coding-style.md`. 최상위는 소문자, `server-cpp/`·`server-cs/` 안은 전부 Pascal. 진행 목록은 `PROGRESS.md`.

## 빌드와 테스트

```powershell
powershell -File server-cpp/build.ps1 -Config debug          # 빌드 (release도 가능)
powershell -File server-cpp/build.ps1 -Config release -Test  # 빌드 + 단위 테스트 (qa.json이 쓴다)
powershell -File server-cpp/build.ps1 -Config asan -Test     # debug + AddressSanitizer(지운 뒤 사용·버퍼 넘침 검사)
```

- **asan**(2026-11-29): `/fsanitize=address`, `/RTC1`·증분 링크는 끈다. 크래시 처리 시험(DeathTest)은 뺀다(ASan 이 크래시 처리기를 먼저 건다). 실행 파일을 직접 돌릴 때는 ASan 런타임 DLL 이 있는 **빌드한 컴파일러와 같은 버전**의 `VC/Tools/MSVC/<버전>/bin/Hostx64/x64` 폴더를 PATH 에 넣는다(없으면 출력 없이 끝나 통과처럼 보이고, 다른 버전 DLL 이면 ASan 이 오류를 낸다). ASan 은 지운 메모리 사용은 잡지만, 다시 쓰는 메모리(세션 풀 슬롯)를 옛 참조로 건드리는 것은 못 잡는다.

- VS 개발자 환경을 켜고 Ninja 프리셋(`server-cpp/CMakePresets.json`)으로 빌드한다. 결과는 `server-cpp/build/<config>/`.
- 외부 라이브러리는 `server-cpp/vcpkg.json`(manifest, VS 포함 vcpkg)에 추가한다.
- `build.ps1`은 UTF-8 **BOM**으로 저장한다(Windows PowerShell 5.1이 BOM 없는 한글을 깨뜨림).
- **Visual Studio**: 루트의 `OpenVS.bat`(= `build.ps1 -Sln`)이 `server-cpp/build/vs/mmo_server_lab.slnx`를 만들고 연다. 시작 프로젝트는 ZoneServer. 대상마다 헤더도 소스 목록에 적는다.
  - **솔루션 폴더 = 디스크 폴더(2026-11-26).** C++은 대상마다 `FOLDER`를 디스크 경로로(`Core/Base`, `Core/Base/Tests`, `Gateway`), C#은 `.slnx`의 `Folder`를 같게. CMake 기본 대상만 `_CMake`.
  - **솔루션 필터(`.slnf`)** 세 개: `Core`(Core 라이브러리만), `Servers`(Core + 서버), `Tests`(모든 테스트 + Core + 테스트가 시험하는 폴더). `tools/Make-SolutionFilters.ps1`이 폴더 이름으로 나눠 자동으로 만든다. C#은 `server-cs/`에 커밋하고, C++은 `build/vs/`에 만들어져 커밋하지 않는다(`build/`는 `.gitignore`. CMake 가 만든 `.slnx`·`.vcxproj` 와 같이 생성물이고 PC 절대 경로가 들어간다). `OpenVS.bat`은 어느 것을 열지 묻는다(`OpenVS.bat Core`처럼 바로 열 수도 있다). 명령줄 빌드와 QA는 Ninja 프리셋 그대로. VS 솔루션을 한 번 만든 뒤에는 `build.ps1`이 빌드할 때마다 같이 갱신한다(바뀐 파일만 다시 써서 VS 다시 로드 창도 그때만 뜬다).
- **C#**: `powershell -File server-cs/build.ps1 -Config debug|release [-Test]` (`dotnet build/test`, 솔루션 `server-cs/mmo_server_lab.slnx`, VS에서 바로 열린다). 공통 설정은 `server-cs/Directory.Build.props`(net10.0, nullable 경고는 에러). 테스트는 xUnit v3 + Microsoft.Testing.Platform(`global.json`). 출력 언어는 영어로 고정(qa.json 정규식).
- **경고는 가장 높게, 경고 = 빌드 에러(2026-11-24).** 끄는 것은 해당 없는 규칙만, 가장 좁은 범위로, 이유를 적어서.
  - C++: `/Wall` + `/analyze`(정적 분석) + 컴파일·링크 `/WX`(`CMAKE_COMPILE/LINK_WARNING_AS_ERROR`). 꺼진 것: 안내성 경고 C4514·C4710·C4711·C4820·C5045, 테스트만 C6326(gtest 매크로 오탐). `<...>` 헤더(표준, vcpkg)는 `/external:W0`. 에디터 clangd 는 `.clangd`에서 `/Wall` 대신 clang 기준 경고.
  - C#: `WarningLevel 9999` + `AnalysisLevel latest-all`(CA 규칙 전부) + `Features strict` + `TreatWarningsAsErrors`. 꺼진 것은 `server-cs/.editorconfig`(코덱 파일의 CA1815·CA1000, 테스트의 CA2007: xUnit 은 테스트에서 `ConfigureAwait(false)`를 쓰지 말라고 함).
- **코딩 규칙은 도구가 검사한다(2026-11-24).** 이름·서식 규칙은 `docs/coding-style.md`, 검사 설정은 `.clang-format`, `.clang-tidy`(이름 + bugprone), `server-cs/.editorconfig`(이름 규칙 IDE1006, 서식 IDE0055 → 빌드 에러).
  - C++: `powershell -File server-cpp/lint.ps1 [-Config debug|release] [-Fix]` (같은 Config 를 먼저 빌드. LLVM의 clang-format·clang-tidy 사용)
  - C#: 이름 규칙은 빌드가 검사한다. 서식 확인은 `powershell -File server-cs/build.ps1 -Lint`, 고칠 때는 `server-cs`에서 `dotnet format mmo_server_lab.slnx`
  - 코드를 쓴 뒤 커밋 전에 lint 를 돌린다. 규칙 문서를 기억에 기대지 않는다.
- `qa.json`은 C++과 C# 빌드·테스트와 lint 를 모두 돌린다. 코어 기본 QA는 두 언어 모두 기능으로 만들어 둔다.

## 진행 방식 (가장 중요)

- **코드를 조금씩만 쓴다.** 한 번에 클래스나 함수 하나 정도(대략 100~150줄, 파일 1~3개). 목표는 사용자가 코드를 이해하면서 같이 설계하는 것이다.
- 만들기 전에 무엇을 왜 만드는지, 선택지가 무엇인지 말하고, 고르는 건 가능하면 사용자에게 묻는다. 클래스 이름은 대중적인 후보를 먼저 제안한다.
- **모듈마다 리뷰하고 push한다(2026-11-29).** 단위(Network 등)는 모듈 여러 개(IocpCore, Listener, Session…)로 만든다. **모듈 하나가 끝나면 그 모듈만 리뷰(아래 "리뷰 파이프라인") → 지적을 TC로 사실 확인 → 사실이고 고치기로 한 것 수정 → 다시 리뷰 → 기본 QA → 결과를 보여 주고 사용자 승인 → `origin/master` push.** 단위가 다 끝날 때까지 리뷰를 미루지 않는다(2026-11-29: Network 21커밋을 리뷰 없이 쌓아 사용자가 정정). "push"는 `origin/master`에 올리는 것이고, 올리기 전에 반드시 리뷰를 받는다. push 승인은 여전히 매번 받는다. 단위 보고서(`docs/units/`)는 단위가 끝날 때 쓴다.
- 단위 하나의 순서: **C++ 구현 → C# 구현 → 로컬 커밋 → 리뷰 → TC로 사실 확인 → 수정(커밋) → 수정 커밋을 다시 리뷰 → … 지적이 0건이 되거나 남은 지적이 모두 사실 아님·안 고침(`code-review/`에 근거)일 때까지 반복 → `docs/units/` HTML 보고서 → 사용자 확인 → 보고서 커밋 → 다음 단위.** HTML 확인이 멈추는 지점이다.
  - 리뷰 스크립트는 커밋된 변경만 보므로 리뷰 전에 커밋한다(`--base <이전 커밋>`으로 그 단위만).
  - 리뷰마다 C++·C# 변경이 모두 범위에 들어갔는지 파일 목록으로 확인하고, 보고서에 차수별 범위(커밋, 파일 수)와 결과를 적는다.
- **단위 보고서(`docs/units/NNN-topic.html`)는 커밋해서 개발 기록으로 남긴다.** 나중에 설계 이유를 찾아볼 자료다. 고치지 않고 쌓는다(틀린 내용은 다음 보고서에서 바로잡는다).
- 코드 흐름은 review-tool(Projects/review-tool)로 본다. HTML 보고서는 코드 탐색을 다시 그리지 않고 설계 흐름, 클래스 설명, C++/C# 비교에 집중한다.
- "시작하자"는 한꺼번에 만들라는 뜻이 아니다.

## 공개 저장소 주의

- 이전 회사나 다른 게임의 이름, 내부 클래스 이름, 코드를 쓰지 않는다. 구조를 비교할 때는 일반 이름(홈 서버형, 동기 커밋 채널형 등)만 쓴다.
- 참고한 사람·프로젝트 이름을 적지 않는다(라이브러리 LICENSE는 유지).
- 비밀값, 내 PC 경로를 커밋하지 않는다.

## 결정 기록 형식

벤치마크나 설계 선택마다 `docs/decisions/NNN-topic.md` 하나.

- 질문 / 가설 / 조건(부하, 하드웨어) / 결과(표, 그래프) / 결론 / Trade-off(얻은 것, 잃은 것, 결론이 깨지는 조건)
- 측정 도구: 함수 단위는 Google Benchmark·BenchmarkDotNet, 전체 부하는 봇으로 실제 소켓을 붙여 잰다.
- **여러 스레드 벤치마크 규칙(2026-11-26)**: 같은 측정 틀로 Noop(아무 일도 하지 않는 반복)을 스레드 1·2·4·8개로 같이 재고, 스레드 수만큼 늘지 않으면 그 결과를 믿지 않는다. 스레드 안 반복에서 `benchmark::DoNotOptimize`를 쓰지 않는다(MSVC 구현이 전역 변수 하나에 써서 true sharing). 스레드마다 자기 `volatile` 변수에 쓴다. 스레드는 측정 반복 밖에서 미리 만들고 barrier로 같이 출발시킨다(`Bench/ThreadTeam.h`, `Bench/ThreadTeam.cs`. 측정마다 만들면 생성 비용·출발 시차가 섞인다). **1:1·N:1만으로 결론 내지 않고 N:M(생산자 N → 소비자 M, 키로 섞어 보내기)을 꼭 같이 잰다**(2026-11-27: 실무 경합. N:M을 넣자 C++ Lane이 병목으로 드러났다, decisions/002). 측정 틀이 경합을 만들지 않게 카운터는 쓰는 스레드가 하나인 쌍별로 둔다. 자세한 과정과 확인 목록은 `docs/journal/benchmark.html`.

## 최적화·결정 노트 (2026-11-27, 공부·면접용)

- **개발하면서 한 최적화와 결정은 모두 `docs/journal/performance.html`에 사례 하나로 남긴다.** 형식: 증상 → 원인(분석 과정) → 해결 → 결과(수치) 네 칸 + 그림 하나 이상 + 면접용 "30초 답변". 아직 안 한 것은 "앞으로 할 것"에 가설·합격선·방법과 그림으로 적고, 끝나면 사례로 옮겨 결과를 채운다.
- **글만 쓰지 않는다.** 구조는 SVG 그림, 수치는 막대·선 차트로 보인다(사용자가 글만으로는 읽기 어렵다). 주제의 자세한 과정은 `docs/journal/<topic>.html`, 결론은 `docs/decisions/`.
- **C++과 C#이 같은 기능인데 성능이 다르면 원인을 끝까지 분석해 적는다**(무엇이 문제였고, 어떻게 고쳐 얼마가 됐는지).
- **추측은 소스나 측정으로 확인한 뒤 적는다.** 틀린 설명을 적었으면 지우지 않고 "바로잡음"으로 남긴다(예: "C# `Channel`은 lock-free"를 .NET 소스로 확인해 바로잡음, 사례 8).

## 리뷰 파이프라인 (2026-12-02)

다중 세션 리뷰(Claude 5 + Codex 5)로 확인한 것: Codex 1회 리뷰는 전체 지적의 약 17%만 찾았고, 세션 수보다 두 모델을 섞는 것이 더 많이 찾았다. 교차 투표(지적하지 않은 세션에게 동의 묻기)는 모두 읽기 추론이었고 약 80%가 동의 쪽으로 쏠렸다(`code-review/2026-12-02-multi-review.html`). 그래서 아래처럼 한다.

**모든 리뷰는 새 Claude 1 + Codex 1이다**(2026-12-02 사용자 결정: "이 정도면 충분하다"). 모듈 끝 리뷰(`--base <그 모듈 앞 커밋>`)도, 수정한 뒤 다시 하는 리뷰(수정 커밋만)도 같다. 단위 끝에 따로 늘려서 하는 리뷰는 없다.

- **새 Claude** = 개발 세션이 아닌, 코드를 쓴 맥락이 없는 별도 세션. Codex 와 같은 프롬프트로 독립적으로 리뷰한다. 개발 세션은 리뷰어가 아니다(지적을 받아 확인·수정하는 쪽).
- 순서: ① 찾기(리뷰어들, 읽기 전용, 서로 결과를 안 봄) → ② 묶기(같은 지적끼리, 종류 A 버그 / B 빠진 TC / C 벤치 / D 문서) → ③ **사실 확인** → ④ 고칠 가치 판단(사실이지만 고칠지 갈리는 것은 사용자가 정한다) → ⑤ 수정 → ⑥ 다시 리뷰 → 기본 QA → 사용자 승인 후 push.
- **③ 사실 확인은 TC 로 한다. 읽기 추론이나 동의한 리뷰어 수로 사실을 정하지 않는다**(벤치에서 예상과 다른 결과가 많았다). A·B: 테스트를 써서 수정 전에 실패하면 사실(통과하면 사실 아님, B 는 그 테스트를 남긴다). C: 틀을 고쳐 다시 재서 결론이 바뀌면 사실(PC 가 쉴 때). D: 코드·측정 결과와 대조. 한 건씩 결과를 보여 주고 멈춘다.
- **push 를 막는 것은 A·B 뿐이다.** A·B 는 사실 확인(과 사실이고 고치기로 한 것의 수정)이 끝나야 push 한다. C·D 는 `STATUS.md` TODO 로 넘기고 push 를 막지 않는다(재측정은 PC 가 쉴 때만 할 수 있어 push 를 오래 묶는다).
- 교차 투표는 하지 않는다(비용이 크고 사실을 정하지 못한다).
- 기록: `code-review/<날짜>.html` 에 지적마다 낸 리뷰어, 종류, 사실 확인 결과(TC 이름·실패 여부, 재측정 수치), 판단, 커밋.

## push 순서

모듈 하나 끝 → 리뷰(위 "리뷰 파이프라인", `review` 스킬 `--base <그 모듈 앞 커밋>`) → TC 로 사실 확인 → 사실이고 고치기로 한 것 수정, 사실 아님·안 고침은 `code-review/<날짜>.html` 에 근거 → 다시 리뷰 → 기본 QA(`qa` 스킬, `qa.json`) → 사용자 승인 후 `origin/master` push. 커밋이 순서대로 쌓여 있으면 그 모듈의 마지막 커밋까지 올린다(`git push origin <커밋>:master`).

- `STATUS.md`, `QA-LOG.md`, `PERF-LOG.md`, `.qa/`, `.review/`, `code-review/`는 로컬 전용(`.gitignore`).
- 커밋은 단위마다 로컬까지만. GitHub 원격 저장소 설정과 push는 매번 확인받는다.
