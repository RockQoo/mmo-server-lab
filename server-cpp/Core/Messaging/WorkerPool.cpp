#include "Messaging/WorkerPool.h"

#include <chrono>
#include <format>
#include <immintrin.h> // _mm_pause: 돌며 기다릴 때 CPU 에 알린다(x86. std 에는 없다)

#include "Base/Assert.h"
#include "Base/ThreadName.h"
#include "Messaging/Lane.h"

namespace Messaging
{
    namespace
    {
        // 잠들기 전에 줄을 보며 도는 시간과 동시에 도는 일꾼 수. 값은 basic 에코 벤치로 정했다(STATUS 2026-11-30).
        constexpr auto SpinTime = std::chrono::microseconds{20};
        constexpr std::size_t MaxSpinners = 2;

        thread_local const WorkerPool* t_currentPool{};
    } // namespace

    WorkerPool::WorkerPool(const std::string_view name, const std::size_t threadCount)
    {
        ASSERT(threadCount > 0, "WorkerPool needs at least one thread");
        _threads.reserve(threadCount);
        try
        {
            for (auto i = std::size_t{0}; i < threadCount; ++i)
            {
                _threads.emplace_back(
                    [this, threadName = std::format("{}-{}", name, i)]
                    {
                        // 실패해도 동작에는 영향이 없다(디버깅 표시용)
                        static_cast<void>(Base::SetCurrentThreadName(threadName));
                        Run();
                    });
            }
        }
        catch (...)
        {
            // 만들다 실패하면 소멸자가 불리지 않는다. 이미 시작한 일꾼을 멈추고 기다린 뒤 다시 던진다(Codex 리뷰 R3).
            Stop();
            throw;
        }
    }

    bool WorkerPool::IsInWorker() const noexcept
    {
        return t_currentPool == this;
    }

    WorkerPool::~WorkerPool()
    {
        Stop();
    }

    void WorkerPool::Stop()
    {
        ASSERT(t_currentPool != this, "WorkerPool::Stop called from its own worker");
        const std::scoped_lock stopLock{_stopMutex};
        {
            const std::scoped_lock lock{_mutex};
            _stopping = true;
        }
        _wake.notify_all();
        for (auto& thread : _threads)
        {
            if (thread.joinable())
            {
                thread.join();
            }
        }
    }

    std::size_t WorkerPool::Count() const noexcept
    {
        return _threads.size();
    }

    void WorkerPool::Schedule(Lane& lane)
    {
        auto wake = false;
        {
            const std::scoped_lock lock{_mutex};
            // 멈춘(멈추는) 풀에 Lane 이 서면 꺼낼 일꾼이 없어 그 Lane 의 Stop 이 영원히 기다린다. 이 풀을 쓰는 Lane 을
            // 먼저 모두 멈춘다는 순서(WorkerPool.h)를 어긴 것이라 그 자리에서 드러낸다(리뷰 G53)
            ASSERT(!_stopping, "Lane scheduled on a stopped WorkerPool (stop its Lanes first)");
            _ready.push_back(&lane);
            _readyCount.fetch_add(1, std::memory_order_release);
            // 돌던 일꾼은 잠들기 전에 잠금 안에서 _spinning 을 줄이고 줄을 다시 본다. 그래서 여기서(같은 잠금 안)
            // 돌던 일꾼이 보이면 그 일꾼이 이 Lane 을 반드시 본다. 안 보이면 잠든 일꾼 하나를 깨운다.
            wake = _sleeping > 0 && _spinning.load(std::memory_order_relaxed) == 0;
        }
        if (wake)
        {
            _wake.notify_one();
        }
    }

    void WorkerPool::Run()
    {
        t_currentPool = this;
        while (true)
        {
            // 잠들기 전에 잠깐 돈다(동시에 MaxSpinners 명까지). 줄을 잠금 없이 본다.
            auto spun = false;
            if (_spinning.fetch_add(1, std::memory_order_relaxed) < MaxSpinners)
            {
                spun = true;
                const auto until = std::chrono::steady_clock::now() + SpinTime;
                while (_readyCount.load(std::memory_order_acquire) == 0)
                {
                    for (auto i = int32_t{0}; i < 32; ++i)
                    {
                        _mm_pause();
                    }
                    if (std::chrono::steady_clock::now() >= until)
                    {
                        break;
                    }
                }
            }
            else
            {
                _spinning.fetch_sub(1, std::memory_order_relaxed);
            }

            Lane* lane{};
            auto wakeMore = false;
            {
                std::unique_lock lock{_mutex};
                if (spun)
                {
                    _spinning.fetch_sub(1, std::memory_order_relaxed); // 잠금 안에서 줄인다(Schedule 주석)
                }
                if (_ready.empty() && !_stopping)
                {
                    ++_sleeping;
                    _wake.wait(lock, [this] { return !_ready.empty() || _stopping; });
                    --_sleeping;
                }
                if (_ready.empty())
                {
                    return; // 멈춤 요청 + 줄이 빔
                }
                lane = _ready.front();
                _ready.pop_front();
                _readyCount.fetch_sub(1, std::memory_order_relaxed);
                // 줄에 Lane 이 더 남았는데 돌며 기다리는 일꾼이 없으면 하나를 더 깨운다(깨어난 일꾼도 같은 규칙으로
                // 이어 깨운다). 없으면 Lane 여러 개가 몰릴 때 일꾼 하나가 차례로 다 돌게 된다(Codex 리뷰 R1).
                wakeMore = !_ready.empty() && _sleeping > 0 && _spinning.load(std::memory_order_relaxed) == 0;
            }
            if (wakeMore)
            {
                _wake.notify_one();
            }
            lane->RunBatch();
        }
    }
} // namespace Messaging
