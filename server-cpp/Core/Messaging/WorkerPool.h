#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

namespace Messaging
{
    class Lane;

    // 일꾼 스레드 묶음. 풀 Lane(Lane(name, pool))들이 여기서 돈다. Lane 은 스레드를 갖지 않고, 일이 생기면 "할 일 있는
    // Lane" 줄에 선다. 한가한 일꾼이 줄에서 Lane 하나를 꺼내 쌓인 일을 한 묶음 처리한다(Lane::RunBatch).
    // 한 Lane 은 줄에 한 번만 서므로 일꾼 둘이 같은 Lane 을 동시에 돌리지 않는다(넣은 순서대로 하나씩은 그대로).
    //
    // 왜(2026-11-30 측정): Lane 마다 전용 스레드면 Network → Basic → Network 로 넘길 때 받는 스레드가 자주 자고 있어
    // 깨워야 한다(basic 에코에서 문맥 전환 2.3배, 손실의 약 90%). 일꾼을 코어 수 정도로 두고 Lane 을 스레드에서 떼면
    // 이미 깨어 있는 일꾼이 이어받는다(C# 스레드 풀 + Channel 과 같은 모양).
    //
    // 깨우는 정책(가장 중요): Lane 을 줄에 세울 때 "돌며 기다리는 일꾼이 없고, 잠든 일꾼이 있을 때만" 하나를 깨운다.
    // 일을 끝낸 일꾼은 잠들기 전에 잠깐(SpinTime) 줄을 보며 돈다(한 번에 MaxSpinners 명까지). 돌던 일꾼이 줄을 보고
    // 바로 집어 가므로 깨우기가 줄어든다. 돌기를 묶음 전체로 늘리면 코어를 다툰다(2026-11-30 측정: 전용 스레드 18개를
    // 계속 돌리면 basic -30%).
    //
    // 멈추는 순서: 이 풀을 쓰는 Lane 을 먼저 모두 멈춘 뒤 Stop(LaneGroupSet 이 지킨다). Stop 은 줄에 남은 Lane 을 다
    // 돌린 뒤 일꾼을 끝낸다.
    class WorkerPool
    {
    public:
        // 일꾼 threadCount 개. 스레드 이름은 "name-0" ~. threadCount 가 0 이면 ASSERT.
        WorkerPool(const std::string_view name, const std::size_t threadCount);
        ~WorkerPool();

        WorkerPool(const WorkerPool&) = delete;
        WorkerPool& operator=(const WorkerPool&) = delete;
        WorkerPool(WorkerPool&&) = delete;
        WorkerPool& operator=(WorkerPool&&) = delete;

        // 줄에 남은 Lane 을 다 돌린 뒤 일꾼을 끝낸다. 두 번, 여러 스레드에서 불러도 된다. 일꾼 안에서 부르면 ASSERT.
        void Stop();

        [[nodiscard]] std::size_t Count() const noexcept;

        // 지금 이 코드가 이 풀의 일꾼에서 도는가. 일꾼 안에서 기다리면 안 되는 일(풀 Lane 의 Stop)을 막는 데 쓴다.
        [[nodiscard]] bool IsInWorker() const noexcept;

    private:
        friend class Lane;

        // Lane 이 부른다(Post 에서 처음 일이 생길 때, RunBatch 가 끝났는데 일이 남았을 때).
        void Schedule(Lane& lane);
        void Run();

        std::mutex _mutex{};
        std::deque<Lane*> _ready{};             // _mutex 가 지킨다. 할 일 있는 Lane 줄
        std::condition_variable _wake{};        // 줄에 Lane 이 서거나 _stopping
        std::size_t _sleeping{};                // _mutex 가 지킨다. 잠든 일꾼 수
        bool _stopping{};                       // _mutex 가 지킨다
        std::atomic<std::size_t> _readyCount{}; // 돌며 기다리는 일꾼이 잠금 없이 보는 줄 길이
        std::atomic<std::size_t> _spinning{};   // 돌며 기다리는 일꾼 수(줄이기는 _mutex 안에서)
        std::mutex _stopMutex{};
        std::vector<std::jthread> _threads{};
    };
} // namespace Messaging
