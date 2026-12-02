#pragma once

#include <array>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace Messaging
{
    class WorkerPool;

    // 일(함수)을 받아 넣은 순서대로 하나씩 처리한다. 한 Lane에 묶인 데이터(존 하나 등)는 그 Lane 의 일만 만지므로
    // 락 없이 쓴다(Lane 어피니티: 같은 Lane 의 일은 겹치지 않고, 앞 일이 쓴 값을 다음 일이 본다).
    //
    // 스레드 두 가지(만들 때 고른다):
    //   Lane(name)        전용 스레드 하나. 스레드 = Lane 이라 스레드 이름으로 Lane 을 안다(존 틱 등)
    //   Lane(name, pool)  풀 Lane. 스레드 없이 WorkerPool 의 일꾼이 돌린다. 묶음마다 다른 일꾼일 수 있다
    //                     (그룹 사이로 넘길 때 깨우기가 줄어 basic 에코 +13~25%, performance.html 사례 17)
    //
    // 규칙(풀 Lane): Lane 상태를 thread_local 에 두지 않는다. 다음 묶음은 다른 스레드에서 돌아 그 값을 못 본다.
    // thread_local 은 일 하나 안에서 쓰고 끝나는 임시값(버퍼 캐시 등)에만 쓴다. Lane 상태는 Lane·존 객체에 둔다.
    // 묶음을 넘어 스레드 소유 자원(잡은 mutex, 스레드에 묶인 OS 핸들)을 들고 있지 않는다.
    //
    // 큐: mutex + 두 버퍼 교체. 넣는 쪽은 _pending에 넣고, Lane 스레드는 _pending을 통째로 바꿔 와서 락 밖에서
    // 처리한다. 락은 "넣기"와 "바꾸기" 동안만 잡는다. 두 vector가 용량을 주고받으므로 일정량이 넘으면 더 할당하지
    // 않는다. (lock-free 큐 등과의 성능 비교는 PROGRESS.md "나중에 비교 실험할 것")
    //
    // 일이 예외를 던지면 잡지 않는다. 스레드 밖으로 나가 std::terminate(크래시)가 된다.
    // 반쯤 바뀐 상태로 계속 도는 것보다 죽고 덤프를 남기는 편이 안전하다(ASSERT와 같은 생각).
    class Lane
    {
    public:
        using Job = std::move_only_function<void()>;

        Lane();
        // 스레드 이름을 붙인다(Base::SetCurrentThreadName, UTF-8). VS 스레드 창, 프로파일러, 크래시 덤프에 이 이름으로
        // 보인다. 생성할 때 한 번만 정하고 바꾸지 않는다. 빈 이름이면 붙이지 않는다.
        explicit Lane(const std::string_view name);
        // 풀 Lane: 자기 스레드 없이 WorkerPool 의 일꾼 스레드가 돌린다(한가한 일꾼이 아무 Lane 이나 집어 감).
        // 넣은 순서대로 하나씩은 같다(한 번에 일꾼 하나만 이 Lane 을 돌린다). 이름은 스레드에 붙지 않는다.
        // pool 은 이 Lane 보다 오래 살아야 한다(LaneGroupSet 이 그룹보다 먼저 만들고 나중에 멈춘다).
        Lane(const std::string_view name, WorkerPool& pool);
        // Stop()과 같다. 이미 넣은 일은 모두 처리한 뒤 스레드를 끝낸다.
        ~Lane();

        Lane(const Lane&) = delete;
        Lane& operator=(const Lane&) = delete;
        Lane(Lane&&) = delete;
        Lane& operator=(Lane&&) = delete;

        // 일을 넣는다. 어느 스레드에서 불러도 된다(Lane 안의 일에서 자기 Lane에 넣어도 된다).
        // 멈추는 중(Lane 안의 일에서 넣는 것도 포함)이거나 빈 함수면 넣지 않고 false. 버려지는 일을 놓치지 않게 결과를
        // 확인하게 한다.
        // Lane 밖 스레드의 Post 는 Lane 이 지워지기 전에 끝나야 한다(넣는 쪽을 먼저 멈춘다). Post 는 잠금을 놓은 뒤
        // 깨우기를 하므로, 그사이 Lane 이 지워지면 지운 메모리를 건드린다(리뷰 G24).
        [[nodiscard]] bool Post(Job job);

        // 새 일을 막고, 이미 넣은 일을 모두 처리한 뒤 스레드가 끝날 때까지 기다린다. 두 번 불러도 된다.
        // 다른 스레드 여럿이 동시에 불러도 된다(크래시 때 덤프 스레드의 로그 flush와 메인 종료가 겹치는 경우 등).
        // Lane 자기 스레드에서 부르면 자기를 기다리게 되어 ASSERT로 멈춘다.
        void Stop();

        // 지금 이 코드가 이 Lane 스레드에서 도는가. "이 데이터는 이 Lane에서만" 확인(ASSERT)에 쓴다.
        [[nodiscard]] bool IsInLane() const noexcept;

        // 지금 이 코드에서 이 Lane 의 일이 끝나기를 기다려도 되는가. 이 Lane 안이거나, 풀 Lane 인데 같은 풀의 일꾼
        // 안이면 false(기다리는 동안 그 일을 돌릴 스레드가 없어 교착할 수 있다: 일꾼이 하나면 반드시). 이 Lane 에 넣은
        // 일을 기다리는 함수(Connector::Stop 등)가 ASSERT 에 쓴다.
        [[nodiscard]] bool CanWaitFromHere() const noexcept;

    private:
        friend class WorkerPool;

        void Run();
        // 풀 Lane: 일꾼이 부른다. 쌓인 일을 한 묶음 처리하고, 그사이 더 들어왔으면 풀 줄 뒤에 다시 선다.
        void RunBatch();

        // 메모리 배치(Lane 개선 2단계 A): Post 와 Lane 스레드가 매번 만지는 필드를 한데 모으고 앞뒤를 64B 띄운다.
        // Lane 은 LaneGroup 이 하나씩 힙에 만들므로 띄우지 않으면 이웃 객체와 같은 캐시 줄에 놓일 수 있다.
        // (alignas 는 C4324 경고라 패딩으로)
        std::array<std::byte, 64> _paddingBefore{};
        std::mutex _mutex{};
        std::vector<Job> _pending{};     // _mutex가 지킨다
        bool _stopping{};                // _mutex가 지킨다. Stop이 켠다(Post가 보고 넣지 않는다)
        bool _scheduled{};               // _mutex가 지킨다. 풀 Lane: 풀 줄에 서 있거나 일꾼이 돌리는 중
        std::condition_variable _wake{}; // 일이 들어오거나 _stopping이 켜지면 깨운다(풀 Lane: 다 비면 Stop 을 깨운다)
        std::array<std::byte, 64> _paddingAfter{};
        WorkerPool* _pool{};         // 풀 Lane 이면 그 풀, 아니면 nullptr(자기 스레드)
        std::vector<Job> _running{}; // 풀 Lane: 지금 처리 중인 묶음(한 번에 일꾼 하나만 만진다)
        // Stop 을 한 번에 하나만(같은 스레드를 두 번 join 하지 않게). 자주 도는 길(위 패딩 사이)과 떨어뜨린다
        std::mutex _stopMutex{};
        std::string _name{};    // 스레드 이름(UTF-8). 스레드 시작 전에 정해진다
        std::jthread _thread{}; // 생성자 본문에서 시작, Stop()에서 join
    };
} // namespace Messaging
