#pragma once

#include <cstdint>

namespace Network
{
    // SessionPool 의 슬롯 하나를 가리키는 값(세션 수명 R&D C안, performance.html 계획 I).
    // 8바이트라 메시지에 그냥 담는다.
    //
    // Id 가 아니라 Handle 이다(docs/coding-style.md "역할별 이름"): 슬롯은 다시 쓰이므로, 끊긴 뒤에도
    // 쥐고 있으면 옛것이 된다. 슬롯을 다시 쓸 때 세대가 +1 되어 옛 핸들(번호, 옛 세대)은 거절된다.
    // "이 연결이 누구인가"를 다른 서버에 알리는 식별자가 필요하면 다시 쓰지 않는 Id 를 따로 둔다.
    struct SessionHandle
    {
        uint32_t index{};
        uint32_t generation{}; // 1부터. 0 = 빈 핸들(어느 슬롯과도 맞지 않는다)

        [[nodiscard]] bool IsEmpty() const noexcept
        {
            return generation == 0;
        }

        bool operator==(const SessionHandle&) const = default;
    };

    static_assert(sizeof(SessionHandle) == 8);
} // namespace Network
