#include "Messaging/LaneGroupSet.h"

#include "Base/Assert.h"

namespace Messaging
{
    namespace
    {
        constexpr std::size_t IndexOf(const LaneGroupKind kind) noexcept
        {
            return static_cast<std::size_t>(kind);
        }
    } // namespace

    LaneGroupSet::~LaneGroupSet()
    {
        Stop();
        // 여기서부터 _groups 가 해제된다. 모든 그룹이 멈춰 있어 해제된 그룹을 건드리는 Lane 이 없다.
    }

    LaneGroup& LaneGroupSet::Add(const LaneGroupKind kind, const std::size_t laneCount)
    {
        ASSERT(kind != LaneGroupKind::None && IndexOf(kind) < _groups.size(), "LaneGroupSet::Add needs a real kind");
        ASSERT(!_stopped.load(), "LaneGroupSet::Add after Stop");
        auto& slot = _groups[IndexOf(kind)];
        ASSERT(slot == nullptr, "LaneGroupSet::Add twice for the same kind");
        slot = std::make_unique<LaneGroup>(ToString(kind), laneCount);
        return *slot;
    }

    LaneGroup* LaneGroupSet::Find(const LaneGroupKind kind) noexcept
    {
        return IndexOf(kind) < _groups.size() ? _groups[IndexOf(kind)].get() : nullptr;
    }

    LaneGroup& LaneGroupSet::Get(const LaneGroupKind kind) noexcept
    {
        auto* const group = Find(kind);
        ASSERT(group != nullptr, "LaneGroupSet::Get for a kind the server did not add");
        return *group;
    }

    void LaneGroupSet::Stop()
    {
        _stopped.store(true);
        for (const auto& group : _groups) // 배열 순서 = 선언 순서
        {
            if (group)
            {
                group->Stop();
            }
        }
    }
} // namespace Messaging
