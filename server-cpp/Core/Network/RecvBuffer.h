#pragma once

#include <cstddef>
#include <cstring>
#include <memory>
#include <span>

#include "Base/Assert.h"

// 세션 하나의 수신 버퍼(고정 크기). 받은 바이트를 뒤에 붙이고(Writable → Commit), 다 온 패킷을 앞에서 읽고(Readable →
// Consume), 남은 덜 온 패킷을 맨 앞으로 당긴다(Compact). 크기는 그 연결의 최대 패킷 크기 이상이어야 한다: 그래야 덜 온
// 패킷 하나가 버퍼 전체를 차지해도 나머지를 받을 자리가 있다. OS 를 모르는 순수 코드다.
//
//   [ 읽은 것(버림) | Readable: 받았지만 아직 안 읽은 것 | Writable: 다음 수신 자리 ]
//   0              read                                 write                      capacity
namespace Network
{
    class RecvBuffer
    {
    public:
        explicit RecvBuffer(const std::size_t capacity)
            : _data{std::make_unique_for_overwrite<std::byte[]>(capacity)}, _capacity{capacity}
        {
            ASSERT(capacity > 0, "수신 버퍼 크기는 0 보다 커야 한다");
        }
        ~RecvBuffer() = default;
        RecvBuffer(const RecvBuffer&) = delete;
        RecvBuffer& operator=(const RecvBuffer&) = delete;
        RecvBuffer(RecvBuffer&&) noexcept = default;
        RecvBuffer& operator=(RecvBuffer&&) noexcept = default;

        [[nodiscard]] std::span<std::byte> Writable() noexcept
        {
            return {_data.get() + _write, _capacity - _write};
        }

        void Commit(const std::size_t bytes) noexcept
        {
            DEBUG_ASSERT(bytes <= _capacity - _write, "받은 바이트가 빈자리보다 많다");
            _write += bytes;
        }

        [[nodiscard]] std::span<const std::byte> Readable() const noexcept
        {
            return {_data.get() + _read, _write - _read};
        }

        void Consume(const std::size_t bytes) noexcept
        {
            DEBUG_ASSERT(bytes <= _write - _read, "읽은 바이트가 받은 것보다 많다");
            _read += bytes;
        }

        // 다 읽은 앞부분을 버리고 남은 바이트를 맨 앞으로 당긴다. 남은 것이 없으면 위치만 0 으로(복사 없음).
        void Compact() noexcept
        {
            const auto left = _write - _read;
            if (left > 0 && _read > 0)
            {
                std::memmove(_data.get(), _data.get() + _read, left);
            }
            _read = 0;
            _write = left;
        }

        // 받은 것을 모두 버린다(메모리는 그대로). 다른 연결이 이 버퍼를 다시 쓸 때(SessionPool 슬롯 재사용).
        void Clear() noexcept
        {
            _read = 0;
            _write = 0;
        }

        [[nodiscard]] std::size_t Capacity() const noexcept
        {
            return _capacity;
        }

    private:
        std::unique_ptr<std::byte[]> _data;
        std::size_t _capacity;
        std::size_t _read{};
        std::size_t _write{};
    };
} // namespace Network
