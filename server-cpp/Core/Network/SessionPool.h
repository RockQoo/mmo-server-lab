#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <span>
#include <string>

#include "Network/IoEngine.h"
#include "Network/PacketFramer.h"
#include "Network/PacketHeader.h"
#include "Network/Session.h" // DisconnectReason
#include "Network/SessionHandle.h"
#include "Network/SessionSlotTable.h"
#include "Network/Socket.h"

// 세션 수명 R&D C안(performance.html 계획 I): 세션 자리(슬롯)를 최대 동접만큼 미리 만들어 다시 쓰고, 게임 코드는
// SessionHandle(번호, 세대) 값으로 가리킨다. A안(Session, shared_ptr)과 같은 일을 하고 벤치로 비교한다. 진 쪽은 지운다.
//
//     Network::SessionPool pool(engine, events, 5000);
//     auto handle = pool.Add(std::move(socket));   // 빈 자리에 넣고 수신 시작. 꽉 차면 오류(소켓은 닫힌다)
//     pool.Disconnect(*handle);                    // 옛 핸들이면 아무것도 안 함
//
// 수명: 슬롯은 지우지 않는다. 걸어 둔 I/O 마다 슬롯의 핀을 하나 쥔다(SessionSlotTable). 끊기고 핀이 모두 풀리면 소켓을
// 닫고 수신 버퍼를 비운 뒤 세대 +1 로 다시 쓴다. 옛 핸들은 세대가 달라 거절된다.
//
// 규칙(A안과 같다)
//   - OnPacket·OnDisconnected 는 IOCP 스레드에서 돈다. 한 세션의 이벤트는 한 번에 하나씩, 받은 순서대로다.
//   - body 는 OnPacket 안에서만 유효하다. OnDisconnected 뒤로 그 핸들은 옛것이다.
//   - SessionPoolEvents 는 풀보다 오래 살아야 한다. 풀은 엔진보다 먼저 사라져야 한다.
// (지금은 수신만. Send 는 다음 단계에 추가)
namespace Network
{
    // 서버가 구현한다. 세션 객체 대신 핸들을 받는다(SessionEvents 와 같은 역할. 비교가 끝나면 이긴 쪽이 SessionEvents
    // 이름을 가져간다).
    class SessionPoolEvents
    {
    public:
        virtual void OnPacket(SessionHandle handle, PacketHeader header, std::span<const std::byte> body) = 0;
        virtual void OnDisconnected(SessionHandle handle, DisconnectReason reason, uint32_t osError) = 0;

    protected:
        SessionPoolEvents() = default;
        ~SessionPoolEvents() = default;
        SessionPoolEvents(const SessionPoolEvents&) = default;
        SessionPoolEvents& operator=(const SessionPoolEvents&) = default;
        SessionPoolEvents(SessionPoolEvents&&) = default;
        SessionPoolEvents& operator=(SessionPoolEvents&&) = default;
    };

    class SessionPool
    {
    public:
        // maxSessions: 최대 동접(슬롯 수). maxPacketSize: 연결마다 최대 패킷이자 수신 버퍼 크기.
        SessionPool(IoEngine& engine, SessionPoolEvents& events, uint32_t maxSessions,
                    std::size_t maxPacketSize = MaxPacketSize);
        // 열린 연결을 모두 끊고, 걸어 둔 I/O 가 다 끝날 때까지 기다린다(엔진이 이미 멈췄으면 기다리지 않는다).
        ~SessionPool();

        SessionPool(const SessionPool&) = delete;
        SessionPool& operator=(const SessionPool&) = delete;
        SessionPool(SessionPool&&) = delete;
        SessionPool& operator=(SessionPool&&) = delete;

        // 빈 자리에 연결을 넣고 첫 수신을 건다. 꽉 찼거나 실패하면 오류 글(소켓은 닫힌다, 이벤트는 불리지 않는다).
        std::expected<SessionHandle, std::string> Add(Socket socket);

        // 연결을 끊는다. 걸어 둔 수신을 취소하고 그 완료에서 OnDisconnected(Requested). 옛 핸들이면 false.
        // 어느 스레드에서든(OnPacket 안에서도) 불러도 된다.
        bool Disconnect(SessionHandle handle) noexcept;

        [[nodiscard]] bool IsConnected(SessionHandle handle) const noexcept
        {
            return _table.IsOpen(handle);
        }
        // 지금 쓰고 있는 슬롯 수(끊는 중 포함). 테스트·진단용(mutex 를 잡는다).
        [[nodiscard]] std::size_t UsedCount();

    private:
        struct Slot;

        bool PostRecv(Slot& slot);
        static void OnRecv(IoOperation& operation, uint32_t bytes, uint32_t error);
        void Finish(Slot& slot, DisconnectReason reason, uint32_t osError);
        void UnpinSlot(Slot& slot);

        IoEngine& _engine;
        SessionPoolEvents& _events;
        PacketFramer _framer; // 상태가 없어 모든 슬롯이 같이 쓴다
        std::size_t _maxPacketSize;
        SessionSlotTable _table;
        std::unique_ptr<Slot[]> _slots;
        std::mutex _idleMutex;
        std::condition_variable _idle; // 슬롯이 다시 쓸 수 있게 될 때마다 알린다(소멸자가 기다린다)
    };
} // namespace Network
