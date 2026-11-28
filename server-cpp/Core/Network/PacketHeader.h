#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>

// 패킷 머리: [u16 크기][u16 ID], 리틀 엔디안 4바이트.
//   크기  머리를 포함한 패킷 전체 바이트 수(4 ~ 65535). 본문이 없는 패킷은 4
//   ID    패킷 종류. 위 8비트 분류, 아래 8비트 번호. 0x80xx 이상은 서버끼리만 쓴다(docs/journal/codegen.html 후보)
// 64KB 가 넘는 데이터는 나눠 보낸다. 직렬화의 길이·개수도 u16 이라 같은 상한이다.
namespace Network
{
    static_assert(std::endian::native == std::endian::little, "패킷 머리는 리틀 엔디안 CPU만 지원한다");

    struct PacketHeader
    {
        uint16_t size{};
        uint16_t id{};

        bool operator==(const PacketHeader&) const = default;
    };

    inline constexpr std::size_t PacketHeaderSize{4};
    inline constexpr std::size_t MaxPacketSize{std::numeric_limits<uint16_t>::max()};

    inline PacketHeader ReadPacketHeader(const std::span<const std::byte, PacketHeaderSize> bytes) noexcept
    {
        PacketHeader header{};
        std::memcpy(&header.size, bytes.data(), sizeof(header.size));
        std::memcpy(&header.id, bytes.data() + sizeof(header.size), sizeof(header.id));
        return header;
    }

    inline void WritePacketHeader(const std::span<std::byte, PacketHeaderSize> out, const PacketHeader header) noexcept
    {
        std::memcpy(out.data(), &header.size, sizeof(header.size));
        std::memcpy(out.data() + sizeof(header.size), &header.id, sizeof(header.id));
    }
} // namespace Network
