#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include "Network/SessionSlotTable.h"

using Network::SessionHandle;
using Network::SessionSlotTable;

namespace
{
    // 빈 슬롯이 있어야 하는 곳에서 쓴다. 없으면 시험 실패 + 빈 핸들
    SessionHandle MustAcquire(SessionSlotTable& table)
    {
        const auto handle = table.Acquire();
        if (!handle)
        {
            ADD_FAILURE() << "no free slot";
            return {};
        }
        return *handle;
    }

    // 마지막 핀을 놓았으면 정리하고 다시 쓰게 한다(SessionPool 이 할 일). 다시 썼으면 true.
    bool UnpinAndRecycle(SessionSlotTable& table, const uint32_t index)
    {
        if (!table.Unpin(index))
        {
            return false;
        }
        table.Recycle(index);
        return true;
    }
} // namespace

TEST(SessionSlotTable, AcquireGivesDistinctSlotsUntilFull)
{
    SessionSlotTable table{3};
    const auto a = MustAcquire(table);
    const auto b = MustAcquire(table);
    const auto c = MustAcquire(table);
    EXPECT_NE(a.index, b.index);
    EXPECT_NE(b.index, c.index);
    EXPECT_NE(a.index, c.index);
    EXPECT_EQ(a.generation, 1u);
    EXPECT_FALSE(table.Acquire().has_value()); // 꽉 찼다
    EXPECT_EQ(table.FreeCount(), 0u);
}

// 빈 핸들(기본값)과 범위 밖 핸들은 어느 슬롯과도 맞지 않는다.
TEST(SessionSlotTable, EmptyAndOutOfRangeHandlesRejected)
{
    SessionSlotTable table{2};
    ASSERT_TRUE(table.Acquire());
    EXPECT_TRUE(SessionHandle{}.IsEmpty());
    EXPECT_FALSE(table.TryPin(SessionHandle{}));
    EXPECT_FALSE(table.Close(SessionHandle{}));
    EXPECT_FALSE(table.TryPin({.index = 99, .generation = 1}));
    EXPECT_FALSE(table.Close({.index = 99, .generation = 1}));
}

// 끊고 핀이 모두 풀려야 다시 쓴다. 다시 쓴 슬롯은 세대가 +1 이라 옛 핸들은 거절된다(ABA 방지).
TEST(SessionSlotTable, StaleHandleRejectedAfterRecycle)
{
    SessionSlotTable table{1};
    const auto old = MustAcquire(table); // 핀 1(시작)
    ASSERT_TRUE(table.TryPin(old));      // 핀 2(예: 걸어 둔 수신)
    ASSERT_TRUE(table.Close(old));       // 핀 3(끊는 쪽)
    EXPECT_FALSE(table.IsOpen(old));
    EXPECT_FALSE(table.TryPin(old)); // 끊는 중에는 새로 쥘 수 없다
    EXPECT_FALSE(UnpinAndRecycle(table, old.index));
    EXPECT_FALSE(UnpinAndRecycle(table, old.index));
    EXPECT_TRUE(UnpinAndRecycle(table, old.index)); // 마지막 핀
    EXPECT_EQ(table.FreeCount(), 1u);

    const auto next = MustAcquire(table);
    EXPECT_EQ(next.index, old.index);
    EXPECT_EQ(next.generation, old.generation + 1);
    EXPECT_FALSE(table.TryPin(old)); // 옛 핸들로 새 연결에 보낼 수 없다
    EXPECT_FALSE(table.Close(old));  // 옛 핸들로 새 연결을 끊을 수 없다
    EXPECT_TRUE(table.IsOpen(next));
    EXPECT_TRUE(table.TryPin(next));
}

// AddPin 은 끊는 중이어도 쥘 수 있고(이미 쥔 쪽만 부른다), 그 핀까지 놓아야 다시 쓰인다.
TEST(SessionSlotTable, AddPinHoldsSlotUntilReleased)
{
    SessionSlotTable table{1};
    const auto handle = MustAcquire(table); // 시작 핀
    EXPECT_TRUE(table.Close(handle));       // 끊는 핀
    table.AddPin(handle.index);             // 끊는 중이어도 더 쥔다
    EXPECT_FALSE(UnpinAndRecycle(table, handle.index));
    EXPECT_FALSE(UnpinAndRecycle(table, handle.index));
    EXPECT_TRUE(UnpinAndRecycle(table, handle.index)); // AddPin 몫이 마지막
}

TEST(SessionSlotTable, OnlyFirstCloseSucceeds)
{
    SessionSlotTable table{1};
    const auto handle = MustAcquire(table);
    EXPECT_TRUE(table.Close(handle));
    EXPECT_FALSE(table.Close(handle));
    EXPECT_FALSE(UnpinAndRecycle(table, handle.index)); // 끊는 쪽 핀
    EXPECT_TRUE(UnpinAndRecycle(table, handle.index));  // 시작 핀
}

// 여러 스레드가 쥐었다 놓는 중에 한 스레드가 끊는다. 슬롯은 정확히 한 번만 다시 쓰이고, 그 뒤 옛 핸들로는 못 쥔다.
TEST(SessionSlotTable, ConcurrentPinAndCloseRecycleExactlyOnce)
{
    constexpr auto Rounds = int32_t{2000};
    constexpr auto Pinners = int32_t{4};
    SessionSlotTable table{1};
    for (auto round = int32_t{0}; round < Rounds; ++round)
    {
        const auto handle = MustAcquire(table);
        std::atomic<int32_t> recycled{};
        std::atomic<bool> go{};
        {
            std::vector<std::jthread> threads;
            for (auto t = int32_t{0}; t < Pinners; ++t)
            {
                threads.emplace_back(
                    [&]
                    {
                        while (!go.load(std::memory_order_acquire))
                        {
                        }
                        for (auto i = int32_t{0}; i < 50; ++i)
                        {
                            if (table.TryPin(handle) && UnpinAndRecycle(table, handle.index))
                            {
                                recycled.fetch_add(1);
                            }
                        }
                    });
            }
            threads.emplace_back(
                [&]
                {
                    while (!go.load(std::memory_order_acquire))
                    {
                    }
                    if (table.Close(handle))
                    {
                        // 끊는 쪽 핀과 시작 핀을 놓는다
                        for (auto i = int32_t{0}; i < 2; ++i)
                        {
                            if (UnpinAndRecycle(table, handle.index))
                            {
                                recycled.fetch_add(1);
                            }
                        }
                    }
                });
            go.store(true, std::memory_order_release);
        }
        ASSERT_EQ(recycled.load(), 1) << "round " << round;
        ASSERT_FALSE(table.TryPin(handle));
        ASSERT_EQ(table.FreeCount(), 1u);
    }
}
