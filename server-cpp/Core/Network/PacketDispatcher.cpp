#include "Network/PacketDispatcher.h"

#include <utility>
#include <vector>

#include "Base/Assert.h"

namespace Network
{
    void PacketDispatcher::Register(const uint16_t id, Messaging::LaneGroup& group, Handler handler)
    {
        ASSERT(handler != nullptr, "PacketDispatcher::Register needs a handler");
        const auto [it, added] =
            _entries.try_emplace(id, Entry{&group, std::make_shared<const Handler>(std::move(handler))});
        static_cast<void>(it);
        ASSERT(added, "PacketDispatcher::Register twice for the same packet id");
    }

    bool PacketDispatcher::Dispatch(Session& session, const PacketHeader header,
                                    const std::span<const std::byte> body) const
    {
        const auto found = _entries.find(header.id);
        if (found == _entries.end())
        {
            return false;
        }
        const auto& entry = found->second;
        // 처리되지 않고 쌓인 양을 복사하기 전에 센다(머리 크기로: 본문이 0 이어도 센다). 넘으면 세션이 RecvOverflow 로
        // 끊긴다. 처리 함수가 끝나면 돌려준다.
        const std::size_t bytes = header.size;
        if (!session.ReserveRecv(bytes))
        {
            return false;
        }
        // body 는 수신 버퍼를 가리키므로(OnPacket 안에서만 유효) 복사해 넘긴다.
        if (!entry.group->LaneFor(session.Id())
                 .Post(
                     [self = session.shared_from_this(), header, handler = entry.handler,
                      copy = std::vector<std::byte>(body.begin(), body.end()), bytes]
                     {
                         (*handler)(*self, header, copy);
                         self->ReleaseRecv(bytes);
                     }))
        {
            session.ReleaseRecv(bytes);
            return false;
        }
        return true;
    }
} // namespace Network
