#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "Base/Assert.h"
#include "Network/PacketHeader.h"

// 받은 바이트 흐름에서 패킷을 하나씩 잘라 낸다. TCP 는 경계가 없어서 패킷이 쪼개져 오거나 여러 개가 붙어 온다.
// 상태가 없다: 남은 바이트는 부르는 쪽(수신 버퍼)이 들고 있다가 다음 수신 뒤 앞에서부터 다시 넘긴다.
//
//     auto pos = std::size_t{};
//     for (;;)
//     {
//         const auto frame = framer.Next(received.subspan(pos));
//         if (frame.status == FrameStatus::NeedMore) { break; }          // 남은 바이트는 다음 수신 뒤에
//         if (frame.status != FrameStatus::Packet) { /* 연결을 끊는다 */ }
//         Handle(frame.header.id, frame.body);
//         pos += frame.header.size;
//     }
//
// 크기가 이상하면 본문이 다 오기를 기다리지 않고 바로 알린다(거짓 크기로 버퍼를 붙잡지 못하게).
namespace Network
{
    enum class FrameStatus : uint8_t
    {
        Packet,   // 패킷 하나가 다 왔다. header, body 가 채워진다
        NeedMore, // 머리 또는 본문이 아직 덜 왔다
        TooSmall, // 크기가 머리(4)보다 작다. 연결을 끊는다
        TooLarge, // 크기가 상한보다 크다. 연결을 끊는다
    };

    struct Frame
    {
        FrameStatus status{};
        PacketHeader header{};             // NeedMore 라도 머리까지 왔으면 채워진다
        std::span<const std::byte> body{}; // Packet 일 때만. 넘긴 바이트를 가리킨다(복사 없음)
    };

    class PacketFramer
    {
    public:
        // maxPacketSize: 이 연결에서 받을 수 있는 가장 큰 패킷(머리 포함). 클라이언트 연결은 작게 둘 수 있다.
        explicit PacketFramer(const std::size_t maxPacketSize = MaxPacketSize) : _maxPacketSize{maxPacketSize}
        {
            ASSERT(maxPacketSize >= PacketHeaderSize && maxPacketSize <= MaxPacketSize, "패킷 상한은 4 ~ 65535");
        }

        // data 맨 앞에서 패킷 하나를 꺼낸다.
        [[nodiscard]] Frame Next(const std::span<const std::byte> data) const noexcept
        {
            if (data.size() < PacketHeaderSize)
            {
                return {.status = FrameStatus::NeedMore};
            }
            const auto header = ReadPacketHeader(data.first<PacketHeaderSize>());
            if (header.size < PacketHeaderSize)
            {
                return {.status = FrameStatus::TooSmall, .header = header};
            }
            if (header.size > _maxPacketSize)
            {
                return {.status = FrameStatus::TooLarge, .header = header};
            }
            if (data.size() < header.size)
            {
                return {.status = FrameStatus::NeedMore, .header = header};
            }
            return {.status = FrameStatus::Packet,
                    .header = header,
                    .body = data.subspan(PacketHeaderSize, header.size - PacketHeaderSize)};
        }

        [[nodiscard]] std::size_t MaxPacket() const noexcept
        {
            return _maxPacketSize;
        }

    private:
        std::size_t _maxPacketSize;
    };
} // namespace Network
