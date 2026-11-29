#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "Network/SessionHandle.h"

// SessionPool 의 슬롯 관리(C안). 소켓도 세션 내용도 모르고 "어느 슬롯이 누구 것인가"만 맡는다.
// Core/Network 안에서만 쓴다.
//
// 슬롯마다 원자 값 하나: [세대 32비트 | 핀 수 30비트 | 끊는 중 1 | 사용 중 1]
//   - 핀: "지금 이 슬롯을 쓰고 있다". 걸린 I/O 하나, Send 호출 하나, 시작하는 쪽(Acquire),
//     끊는 쪽(Close)이 하나씩 쥔다.
//   - 세대 확인과 상태 바꾸기를 CAS 한 번으로 한다. 따로 하면 그 사이에 슬롯이 다른 연결에
//     넘어가, 옛 핸들로 남의 연결을 끊거나 남에게 보낼 수 있다(ABA).
//   - 끊는 중이고 마지막 핀이 풀리면 Unpin 이 true: 부른 쪽이 슬롯 내용을 정리한 뒤
//     Recycle(세대 +1, 빈 목록으로).
//
//     auto handle = table.Acquire();            // 핀 1개(시작하는 쪽 몫)를 쥔 채로
//     if (table.TryPin(*handle)) { ...; if (table.Unpin(handle->index)) { 정리; table.Recycle(handle->index); } }
//     if (table.Close(*handle))  { /* 핀 1개를 쥔 채로 */ if (table.Unpin(handle->index)) { 정리; Recycle; } }
//
// 모든 함수는 어느 스레드에서든 불러도 된다. 빈 목록만 mutex 로 지킨다(Acquire·Recycle, 접속·끊김 때만).
namespace Network
{
    class SessionSlotTable
    {
    public:
        explicit SessionSlotTable(uint32_t capacity);
        ~SessionSlotTable() = default;

        SessionSlotTable(const SessionSlotTable&) = delete;
        SessionSlotTable& operator=(const SessionSlotTable&) = delete;
        SessionSlotTable(SessionSlotTable&&) = delete;
        SessionSlotTable& operator=(SessionSlotTable&&) = delete;

        // 빈 슬롯 하나를 쓰기 시작한다. 핀 1개를 쥔 채로 돌려준다(놓을 때 Unpin). 꽉 찼으면 빈 optional.
        [[nodiscard]] std::optional<SessionHandle> Acquire();

        // handle 이 지금 그 슬롯을 가리키고 끊는 중이 아니면 핀을 하나 쥐고 true.
        [[nodiscard]] bool TryPin(SessionHandle handle) noexcept;

        // 이미 핀을 쥔 쪽이 하나 더 쥔다(끊는 중이어도). 자기 핀을 I/O 에 넘기고도 함수 끝까지 슬롯을 붙잡을 때 쓴다.
        void AddPin(uint32_t index) noexcept;

        // 끊기 시작한다. handle 이 맞고 처음 끊는 것이면 핀을 하나 쥔 채로 true(놓을 때 Unpin). 아니면 false.
        [[nodiscard]] bool Close(SessionHandle handle) noexcept;

        // 핀 하나를 놓는다. 끊는 중이고 마지막 핀이었으면 true: 슬롯 내용을 정리한 뒤 Recycle 을 불러야 한다.
        [[nodiscard]] bool Unpin(uint32_t index) noexcept;

        // 다 정리한 슬롯을 다시 쓸 수 있게 한다. 세대가 +1 되어 옛 핸들은 거절된다.
        void Recycle(uint32_t index);

        [[nodiscard]] bool IsOpen(SessionHandle handle) const noexcept;
        // index 슬롯이 지금 열려 있으면 그 핸들(모두 끊을 때 쓴다). 쓰지 않거나 끊는 중이면 빈 핸들.
        [[nodiscard]] SessionHandle OpenHandleAt(uint32_t index) const noexcept;
        [[nodiscard]] uint32_t Capacity() const noexcept
        {
            return _capacity;
        }
        [[nodiscard]] std::size_t FreeCount(); // 테스트·진단용(mutex 를 잡는다)

    private:
        // 슬롯마다 64B: 이웃 슬롯(다른 세션)과 캐시 줄을 나눠 쓰지 않게(alignas 는 C4324 경고라 패딩으로, Lane 과 같다)
        struct Slot
        {
            Slot() = default;
            ~Slot() = default;
            Slot(const Slot&) = delete;
            Slot& operator=(const Slot&) = delete;
            Slot(Slot&&) = delete;
            Slot& operator=(Slot&&) = delete;

            std::atomic<uint64_t> state{};
            std::array<std::byte, 64 - sizeof(std::atomic<uint64_t>)> padding{};
        };

        uint32_t _capacity;
        std::unique_ptr<Slot[]> _slots;
        std::mutex _freeMutex;
        std::vector<uint32_t> _free; // _freeMutex 가 지킨다. 빈 슬롯 번호
    };
} // namespace Network
