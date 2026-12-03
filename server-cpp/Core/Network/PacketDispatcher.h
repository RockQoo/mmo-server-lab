#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <unordered_map>

#include "Messaging/LaneGroup.h"
#include "Network/PacketHeader.h"
#include "Network/Session.h"

// 패킷 번호 → (그룹, 처리 함수) 표(결정 004, docs/journal/network-group.html). 세션의 Network Lane 에서 표를 찾고,
// 본문을 복사해 그 그룹의 Lane 에 넘긴다. Lane 은 세션 Id 로 고르므로 같은 세션의 패킷은 같은 Lane 에서 받은
// 순서대로 처리된다.
//
//     dispatcher.Register(0x0101, groups.Get(LaneGroupKind::Basic), &OnEcho);  // 시작할 때
//     // SessionEvents::OnPacket(Network Lane) 안에서:
//     if (!dispatcher.Dispatch(session, header, body)) { session.Disconnect(); } // 모르는 번호
//
// 규칙
//   - Register 는 시작할 때 한 스레드에서만(Dispatch 가 돌기 전에). 그 뒤 Dispatch 는 여러 Network Lane 에서 동시에
//     불러도 된다(읽기만 한다).
//   - 처리 함수는 그룹의 Lane 에서 돈다. 세션은 처리하는 동안 살아 있다(넘길 때 참조를 쥔다). body 는 그 호출
//     안에서만 유효하다.
//   - 그룹은 Dispatcher 와 세션보다 오래 살아야 한다.
//   - 끊김 정리도 같은 그룹 Lane(LaneFor(session.Id()))에 넘긴다(Session.h 규칙). 처리 함수는 세션·상태를 못 찾으면
//     로그를 남기고 버린다.
//
// 받은 패킷 상한(Codex 리뷰): 넘겼지만 처리되지 않은 바이트를 세션마다 세고, 상한을 넘으면 RecvOverflow 로 끊는다.
// 사람이 조작하는 클라이언트는 처리 속도보다 빨리 보낼 일이 없다. 몰려도 끊으면 안 되는 연결(서버끼리)은 받기를 잠시
// 멈추는 방식을 그때 더한다.
//
// 나중에 할 것: 본문을 구조체로 바꿔 넘기기(Protocol 이 생기면 Register<패킷 타입>), 받기 한 번의 패킷을 Lane 마다
// 묶어 넘기기(결정 004), 본문 복사를 BufferPool 로(할당 비용이 보이면).
namespace Network
{
    class PacketDispatcher
    {
    public:
        // std::function 이다: move_only_function 은 빈 std::function 을 비지 않은 값으로 품어 Register 의 ASSERT 를
        // 지나 실행 중 Lane 에서 bad_function_call 이 난다(리뷰 C1-01, 안전 > 편의)
        using Handler = std::function<void(Session& session, PacketHeader header, std::span<const std::byte> body)>;

        PacketDispatcher() = default;
        ~PacketDispatcher() = default;
        PacketDispatcher(const PacketDispatcher&) = delete;
        PacketDispatcher& operator=(const PacketDispatcher&) = delete;
        PacketDispatcher(PacketDispatcher&&) = delete;
        PacketDispatcher& operator=(PacketDispatcher&&) = delete;

        // id 패킷을 group 의 Lane 에서 handler 로 처리하게 적는다. 같은 id 두 번, 빈 handler 는 ASSERT.
        void Register(uint16_t id, Messaging::LaneGroup& group, Handler handler);

        // 표에서 찾아 그룹의 Lane 에 넘긴다. 넘기지 않았으면 false(부르는 쪽이 끊는다): 모르는 번호, Lane 이 멈춤,
        // 넘겼지만 처리되지 않은 양이 세션의 상한(maxPendingRecvBytes)을 넘음(이때는 이미 RecvOverflow 로 끊겼다).
        [[nodiscard]] bool Dispatch(Session& session, PacketHeader header, std::span<const std::byte> body) const;

        [[nodiscard]] bool Contains(const uint16_t id) const
        {
            return _entries.contains(id);
        }

    private:
        struct Entry
        {
            Messaging::LaneGroup* group{};
            // 넘긴 일이 쥔다. Dispatcher 가 먼저 사라져도 이미 넘긴 일은 함수를 부를 수 있다.
            std::shared_ptr<const Handler> handler{};
        };

        std::unordered_map<uint16_t, Entry> _entries;
    };
} // namespace Network
