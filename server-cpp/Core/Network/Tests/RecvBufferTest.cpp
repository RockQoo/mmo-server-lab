#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>

#include "Network/RecvBuffer.h"

using Network::RecvBuffer;

namespace
{
    void Fill(RecvBuffer& buffer, const std::size_t count, const uint8_t first)
    {
        auto writable = buffer.Writable();
        ASSERT_GE(writable.size(), count);
        for (auto i = std::size_t{}; i < count; ++i)
        {
            writable[i] = static_cast<std::byte>(first + i);
        }
        buffer.Commit(count);
    }
} // namespace

TEST(RecvBuffer, WriteReadConsume)
{
    RecvBuffer buffer{16};
    EXPECT_EQ(buffer.Writable().size(), 16u);
    Fill(buffer, 6, 1);
    EXPECT_EQ(buffer.Readable().size(), 6u);
    EXPECT_EQ(buffer.Writable().size(), 10u);
    buffer.Consume(4);
    ASSERT_EQ(buffer.Readable().size(), 2u);
    EXPECT_EQ(buffer.Readable()[0], std::byte{5});
}

// 남은 바이트를 맨 앞으로 당겨 빈자리를 넓힌다.
TEST(RecvBuffer, CompactMovesLeftoverToFront)
{
    RecvBuffer buffer{8};
    Fill(buffer, 8, 1);
    EXPECT_TRUE(buffer.Writable().empty());
    buffer.Consume(5);
    buffer.Compact();
    ASSERT_EQ(buffer.Readable().size(), 3u);
    EXPECT_EQ(buffer.Readable()[0], std::byte{6});
    EXPECT_EQ(buffer.Readable()[2], std::byte{8});
    EXPECT_EQ(buffer.Writable().size(), 5u);
}

TEST(RecvBuffer, CompactWhenAllReadResets)
{
    RecvBuffer buffer{8};
    Fill(buffer, 5, 1);
    buffer.Consume(5);
    buffer.Compact();
    EXPECT_TRUE(buffer.Readable().empty());
    EXPECT_EQ(buffer.Writable().size(), 8u);
}
