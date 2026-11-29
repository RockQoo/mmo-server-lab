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
        // body 는 수신 버퍼를 가리키므로(OnPacket 안에서만 유효) 복사해 넘긴다.
        return entry.group->LaneFor(session.Id())
            .Post([self = session.shared_from_this(), header, handler = entry.handler,
                   copy = std::vector<std::byte>(body.begin(), body.end())] { (*handler)(*self, header, copy); });
    }
} // namespace Network
