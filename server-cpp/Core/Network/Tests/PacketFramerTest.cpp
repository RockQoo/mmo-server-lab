#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <span>
#include <spanstream>
#include <string>
#include <string_view>
#include <vector>

#include "Network/PacketFramer.h"
#include "Network/PacketHeader.h"

using Network::FrameStatus;
using Network::PacketFramer;
using Network::PacketHeader;

namespace
{
    // "fe ff # 주석" 형식의 줄을 바이트로 바꾼다(Base ByteFormatTest 와 같은 도우미).
    std::vector<std::byte> LoadHex(const std::string& name)
    {
        auto file = std::ifstream{std::string{MMO_TESTDATA_DIR} + "/bytes/" + name};
        EXPECT_TRUE(file.is_open()) << name;

        auto bytes = std::vector<std::byte>{};
        auto line = std::string{};
        while (std::getline(file, line))
        {
            auto stream = std::ispanstream{std::string_view{line}.substr(0, line.find('#'))};
            auto token = std::string{};
            while (stream >> token)
            {
                bytes.push_back(static_cast<std::byte>(std::stoi(token, nullptr, 16)));
            }
        }
        return bytes;
    }

    std::vector<std::byte> Bytes(const std::initializer_list<uint8_t> values)
    {
        auto bytes = std::vector<std::byte>{};
        for (const auto value : values)
        {
            bytes.push_back(static_cast<std::byte>(value));
        }
        return bytes;
    }

    struct Received
    {
        uint16_t id{};
        std::vector<std::byte> body{};
        bool operator==(const Received&) const = default;
    };

    // 수신 버퍼 흉내: 조각을 하나씩 붙이고, 그때마다 다 온 패킷을 꺼내고 남은 바이트는 앞으로 당긴다.
    std::vector<Received> FeedInChunks(const std::vector<std::byte>& stream, const std::size_t chunk)
    {
        const PacketFramer framer;
        auto buffer = std::vector<std::byte>{};
        auto packets = std::vector<Received>{};
        for (auto offset = std::size_t{}; offset < stream.size(); offset += chunk)
        {
            const auto end = std::min(stream.size(), offset + chunk);
            buffer.insert(buffer.end(), stream.begin() + static_cast<std::ptrdiff_t>(offset),
                          stream.begin() + static_cast<std::ptrdiff_t>(end));
            auto pos = std::size_t{};
            for (;;)
            {
                const auto frame = framer.Next(std::span{buffer}.subspan(pos));
                if (frame.status != FrameStatus::Packet)
                {
                    EXPECT_EQ(frame.status, FrameStatus::NeedMore);
                    break;
                }
                packets.push_back({frame.header.id, {frame.body.begin(), frame.body.end()}});
                pos += frame.header.size;
            }
            buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(pos));
        }
        EXPECT_TRUE(buffer.empty());
        return packets;
    }

    std::vector<Received> Expected()
    {
        return {{0x0201, Bytes({0x07, 0x00, 0x00, 0x00})}, {0x0101, {}}};
    }
} // namespace

TEST(PacketHeader, WritesGoldenBytes)
{
    const auto golden = LoadHex("packets.hex");
    auto bytes = std::array<std::byte, Network::PacketHeaderSize>{};
    Network::WritePacketHeader(bytes, {.size = 8, .id = 0x0201});
    ASSERT_GE(golden.size(), bytes.size());
    EXPECT_TRUE(std::ranges::equal(bytes, std::span{golden}.first(bytes.size())));
    EXPECT_EQ(Network::ReadPacketHeader(bytes), (PacketHeader{.size = 8, .id = 0x0201}));
}

TEST(PacketFramer, CutsTwoPacketsFromGoldenStream)
{
    EXPECT_EQ(FeedInChunks(LoadHex("packets.hex"), 1024), Expected());
}

// 한 바이트씩, 두 바이트씩 ... 어떻게 쪼개져 와도 같은 패킷이 같은 순서로 나온다.
TEST(PacketFramer, SameResultForEveryChunkSize)
{
    const auto stream = LoadHex("packets.hex");
    for (auto chunk = std::size_t{1}; chunk <= stream.size(); ++chunk)
    {
        EXPECT_EQ(FeedInChunks(stream, chunk), Expected()) << "chunk " << chunk;
    }
}

TEST(PacketFramer, NeedMoreUntilHeaderAndBodyArrive)
{
    const PacketFramer framer;
    const auto stream = LoadHex("packets.hex");
    EXPECT_EQ(framer.Next(std::span{stream}.first(3)).status, FrameStatus::NeedMore); // 머리도 덜 옴

    const auto partial = framer.Next(std::span{stream}.first(6)); // 머리는 왔고 본문이 덜 옴
    EXPECT_EQ(partial.status, FrameStatus::NeedMore);
    EXPECT_EQ(partial.header, (PacketHeader{.size = 8, .id = 0x0201}));
    EXPECT_TRUE(partial.body.empty());
}

TEST(PacketFramer, SizeSmallerThanHeaderFails)
{
    const PacketFramer framer;
    EXPECT_EQ(framer.Next(Bytes({0x00, 0x00, 0x01, 0x01})).status, FrameStatus::TooSmall);
    EXPECT_EQ(framer.Next(Bytes({0x03, 0x00, 0x01, 0x01})).status, FrameStatus::TooSmall);
}

// 상한을 넘는 크기는 본문을 기다리지 않고 머리만 보고 바로 알린다.
TEST(PacketFramer, SizeOverLimitFailsWithoutWaitingForBody)
{
    const PacketFramer framer{1024};
    EXPECT_EQ(framer.MaxPacket(), 1024u);
    // 1024 = 상한: 크기는 괜찮고 본문을 기다린다
    EXPECT_EQ(framer.Next(Bytes({0x00, 0x04, 0x01, 0x01})).status, FrameStatus::NeedMore);
    // 1025: 본문 없이 머리만 와도 바로 실패
    const auto tooLarge = framer.Next(Bytes({0x01, 0x04, 0x01, 0x01}));
    EXPECT_EQ(tooLarge.status, FrameStatus::TooLarge);
    EXPECT_EQ(tooLarge.header.size, 1025);
}

TEST(PacketFramer, MaxSizePacketFits)
{
    const PacketFramer framer;
    auto stream = std::vector<std::byte>(Network::MaxPacketSize);
    Network::WritePacketHeader(std::span{stream}.first<Network::PacketHeaderSize>(),
                               {.size = static_cast<uint16_t>(Network::MaxPacketSize), .id = 0x0102});
    const auto frame = framer.Next(stream);
    EXPECT_EQ(frame.status, FrameStatus::Packet);
    EXPECT_EQ(frame.body.size(), Network::MaxPacketSize - Network::PacketHeaderSize);
}
