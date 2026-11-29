#include "Network/SessionSlotTable.h"

#include "Base/Assert.h"

namespace Network
{
    namespace
    {
        constexpr uint64_t InUse{1};
        constexpr uint64_t Closing{2};
        constexpr uint64_t PinOne{4};
        constexpr uint64_t PinMask{0xFFFF'FFFCull};

        constexpr uint32_t GenerationOf(const uint64_t state) noexcept
        {
            return static_cast<uint32_t>(state >> 32);
        }

        constexpr uint64_t PinsOf(const uint64_t state) noexcept
        {
            return (state & PinMask) / PinOne;
        }

        // 이 핸들이 가리키는 연결이 아직 열려 있나(세대가 맞고, 쓰는 중이고, 끊는 중이 아님)
        constexpr bool Matches(const uint64_t state, const SessionHandle handle) noexcept
        {
            return GenerationOf(state) == handle.generation && (state & InUse) != 0 && (state & Closing) == 0;
        }
    } // namespace

    SessionSlotTable::SessionSlotTable(const uint32_t capacity)
        : _capacity{capacity}, _slots{std::make_unique<Slot[]>(capacity)}
    {
        _free.reserve(capacity);
        for (auto index = capacity; index > 0; --index)
        {
            _slots[index - 1].state.store(uint64_t{1} << 32, std::memory_order_relaxed); // 세대 1부터
            _free.push_back(index - 1); // 뒤에서 꺼내므로 0번부터 나간다
        }
    }

    std::optional<SessionHandle> SessionSlotTable::Acquire()
    {
        auto index = uint32_t{};
        {
            const std::scoped_lock lock{_freeMutex};
            if (_free.empty())
            {
                return std::nullopt;
            }
            index = _free.back();
            _free.pop_back();
        }
        auto& state = _slots[index].state;
        const auto generation = GenerationOf(state.load(std::memory_order_relaxed));
        state.store((uint64_t{generation} << 32) | InUse | PinOne, std::memory_order_release);
        return SessionHandle{.index = index, .generation = generation};
    }

    bool SessionSlotTable::TryPin(const SessionHandle handle) noexcept
    {
        if (handle.index >= _capacity)
        {
            return false;
        }
        auto& state = _slots[handle.index].state;
        auto current = state.load(std::memory_order_acquire);
        while (Matches(current, handle))
        {
            if (state.compare_exchange_weak(current, current + PinOne, std::memory_order_acq_rel))
            {
                return true;
            }
        }
        return false;
    }

    bool SessionSlotTable::Close(const SessionHandle handle) noexcept
    {
        if (handle.index >= _capacity)
        {
            return false;
        }
        auto& state = _slots[handle.index].state;
        auto current = state.load(std::memory_order_acquire);
        while (Matches(current, handle))
        {
            // 끊는 중 표시와 핀 하나를 한 번에: 표시한 뒤 핀이 0 이 되는 순간을 놓치지 않게 끊는 쪽도 핀을 쥔다
            if (state.compare_exchange_weak(current, (current | Closing) + PinOne, std::memory_order_acq_rel))
            {
                return true;
            }
        }
        return false;
    }

    void SessionSlotTable::AddPin(const uint32_t index) noexcept
    {
        DEBUG_ASSERT(index < _capacity, "슬롯 번호가 범위를 벗어났다");
        const auto previous = _slots[index].state.fetch_add(PinOne, std::memory_order_acq_rel);
        DEBUG_ASSERT(PinsOf(previous) > 0, "핀을 쥐지 않은 쪽이 AddPin 을 불렀다");
    }

    bool SessionSlotTable::Unpin(const uint32_t index) noexcept
    {
        DEBUG_ASSERT(index < _capacity, "슬롯 번호가 범위를 벗어났다");
        const auto previous = _slots[index].state.fetch_sub(PinOne, std::memory_order_acq_rel);
        DEBUG_ASSERT(PinsOf(previous) > 0, "쥐지 않은 핀을 놓았다");
        return PinsOf(previous) == 1 && (previous & Closing) != 0;
    }

    void SessionSlotTable::Recycle(const uint32_t index)
    {
        auto& state = _slots[index].state;
        const auto current = state.load(std::memory_order_acquire);
        ASSERT((current & Closing) != 0 && PinsOf(current) == 0, "끊기고 핀이 모두 풀린 슬롯만 다시 쓴다");
        auto generation = GenerationOf(current) + 1;
        if (generation == 0)
        {
            generation = 1; // 한 바퀴 돌면 0(빈 핸들)은 건너뛴다
        }
        state.store(uint64_t{generation} << 32, std::memory_order_release);
        const std::scoped_lock lock{_freeMutex};
        _free.push_back(index);
    }

    bool SessionSlotTable::IsOpen(const SessionHandle handle) const noexcept
    {
        return handle.index < _capacity && Matches(_slots[handle.index].state.load(std::memory_order_acquire), handle);
    }

    SessionHandle SessionSlotTable::OpenHandleAt(const uint32_t index) const noexcept
    {
        if (index >= _capacity)
        {
            return {};
        }
        const auto state = _slots[index].state.load(std::memory_order_acquire);
        const auto handle = SessionHandle{.index = index, .generation = GenerationOf(state)};
        return Matches(state, handle) ? handle : SessionHandle{};
    }

    std::size_t SessionSlotTable::FreeCount()
    {
        const std::scoped_lock lock{_freeMutex};
        return _free.size();
    }
} // namespace Network
