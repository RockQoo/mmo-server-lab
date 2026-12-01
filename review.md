This project is a server (no web/mobile UI): skip the web/mobile focus. C# is intentionally NOT a port of C++ (same role, not same feature set). Do not report what CLAUDE.md or docs/decisions/ mark as intentional or deferred. Skip client-ue5/.

Use this priority instead of the generic one:
1. Benchmark validity (category "bench"): dead-code elimination or missing DoNotOptimize, setup or allocation inside the timed region, unfair C++ vs C# comparison (different work, different thread counts, warm-up, GC mode, Release vs Debug), wrong ns/op math, contention scenarios (N:M) that do not actually contend, results in docs that do not follow from the bench code, conclusions drawn from noisy single runs.
2. Missing tests (category "test-gap"): important behaviors, edge cases, failure paths, concurrency/shutdown races, C++/C# asymmetry where one side tests something the other does not.
3. Correctness and concurrency bugs (categories "correctness", "concurrency"): races, lifetime/use-after-free, shutdown ordering, overflow, error paths, IOCP/socket handling, async misuse, exception safety.
4. Code improvements (categories "performance", "code-quality").
5. Docs that contradict the code (category "docs"): docs/decisions/, docs/journal/performance.html, docs/units/.

Every finding will be checked by writing a test (or re-running a benchmark) before anything is fixed, so describe how the problem could be reproduced when you can.
