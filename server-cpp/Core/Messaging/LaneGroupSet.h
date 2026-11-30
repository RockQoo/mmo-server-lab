#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>

#include "Messaging/LaneGroup.h"
#include "Messaging/LaneGroupKind.h"
#include "Messaging/WorkerPool.h"

namespace Messaging
{
    // 프로세스의 그룹(LaneGroup)을 종류(LaneGroupKind)마다 하나씩 들고 있는다. 서버 앱이 하나 만들어 참조로
    // 넘긴다(전역 하나로 두지 않는다: 시험에서 서버 여러 개를 한 프로세스에 띄울 수 있게).
    //
    //     LaneGroupSet groups(8);                      // 일꾼 8개(풀 Lane 이 같이 쓴다)
    //     groups.AddPooled(LaneGroupKind::Network, 8); // 서버 기본: 풀 Lane
    //     groups.AddPooled(LaneGroupKind::Basic, 8);
    //     groups.Add(LaneGroupKind::Tick, 4);          // 스레드 = Lane 이어야 하는 그룹만 전용 스레드
    //     (void)groups.Get(LaneGroupKind::Basic).LaneFor(playerId).Post([] { ... });
    //     ...
    //     groups.Stop(); // 선언 순서대로 멈춘다(소멸자도 부른다)
    //
    // 서버 기본이 풀 Lane 인 이유: 그룹 사이로 넘길 때 자는 스레드를 깨우지 않아 basic 에코 +13~25%(2026-11-30 검증,
    // performance.html 사례 17).
    //
    // 스레드 규칙: Add 는 시작할 때 한 스레드에서만(다른 스레드가 Find·Get 하기 전에). 그 뒤 Find·Get 은 어느
    // 스레드에서든(읽기만 한다). Stop 은 Lane 스레드 밖에서. 여러 스레드가 동시에 불러도 되고, 각자 모두 멈출
    // 때까지 기다린다.
    class LaneGroupSet
    {
    public:
        LaneGroupSet() = default;
        // 풀 Lane 그룹(AddPooled)이 같이 쓰는 일꾼 묶음을 poolThreads 개로 만든다. 그룹끼리 넘길 때 깨어 있는 일꾼이
        // 이어받게 하려면 그룹마다 따로가 아니라 하나를 같이 써야 한다. 0 이면 만들지 않는다(AddPooled 는 ASSERT).
        explicit LaneGroupSet(std::size_t poolThreads);
        // Stop() 한 뒤 그룹을 해제한다(모두 멈춘 다음에 해제: 멈추는 중 다른 그룹이 이미 해제된 그룹에 넣지 않게)
        ~LaneGroupSet();

        LaneGroupSet(const LaneGroupSet&) = delete;
        LaneGroupSet& operator=(const LaneGroupSet&) = delete;
        LaneGroupSet(LaneGroupSet&&) = delete;
        LaneGroupSet& operator=(LaneGroupSet&&) = delete;

        // kind 그룹을 Lane laneCount 개로 만든다. 스레드 이름은 "Basic-0" ... None·이미 있는 kind·Stop 뒤면 ASSERT.
        LaneGroup& Add(LaneGroupKind kind, std::size_t laneCount);
        // kind 그룹을 풀 Lane laneCount 개로 만든다(자기 스레드 없음, 일꾼 스레드 이름은 "Worker-0" ...).
        LaneGroup& AddPooled(LaneGroupKind kind, std::size_t laneCount);

        // 없으면 nullptr
        [[nodiscard]] LaneGroup* Find(LaneGroupKind kind) noexcept;
        // 없으면 ASSERT(서버가 만들지 않은 그룹에 보내는 것은 코드 실수다)
        [[nodiscard]] LaneGroup& Get(LaneGroupKind kind) noexcept;

        // 선언 순서(Network → Basic → Db → Broadcast → Tick → Timer)로 그룹을 멈추고, 그다음 일꾼 묶음을 멈춘다. 각
        // 그룹은 이미 받은 일을 처리하고 끝난다. 먼저 멈춘 그룹에 넣는 Post 는 false 가 된다(그 일은 버려진다). 두 번
        // 불러도 된다.
        void Stop();

    private:
        std::unique_ptr<WorkerPool> _pool{}; // 그룹보다 먼저 선언: 그룹(풀 Lane)이 먼저 해제된다
        std::array<std::unique_ptr<LaneGroup>, LaneGroupKindCount> _groups{}; // None 칸은 늘 비어 있다
        std::atomic<bool> _stopped{}; // Stop 을 여러 스레드가 동시에 불러도 된다(Codex 리뷰 R1)
    };
} // namespace Messaging
