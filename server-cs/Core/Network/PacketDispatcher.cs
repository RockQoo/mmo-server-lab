using System.Buffers;
using Messaging;

namespace Network;

// 처리 함수. 그룹의 Lane 에서 돈다. body 는 이 호출 안에서만 유효하다.
public delegate void PacketHandler(Session session, PacketHeader header, ReadOnlySpan<byte> body);

// 패킷 번호 → (그룹, 처리 함수) 표. C++ Network::PacketDispatcher 와 같은 역할이다(결정 004, docs/journal/network-group.html).
// 세션의 받기 루프(OnPacket)에서 표를 찾고, 본문을 복사해 그 그룹의 Lane 에 넘긴다. Lane 은 세션 Id 로 고르므로 같은 세션의
// 패킷은 같은 Lane 에서 받은 순서대로 처리된다.
//
//     dispatcher.Register(0x0101, groups.Get(LaneGroupKind.Basic), OnEcho);   // 시작할 때
//     // ISessionEvents.OnPacket 안에서:
//     if (!dispatcher.TryDispatch(session, header, body)) { session.Disconnect(); }   // 모르는 번호
//
// 규칙: Register 는 시작할 때 한 스레드에서만(TryDispatch 가 돌기 전에). 그 뒤 TryDispatch 는 여러 세션에서 동시에 불러도 된다
// (읽기만 한다. Dictionary 는 쓰기가 없으면 동시 읽기가 안전하다).
//
// C++ 과 다른 점(C#답게): bool 을 돌려주므로 TryDispatch(C# 관례), 처리 함수는 Span 을 받는 대리자(Action 은 Span 을 못 받는다),
// 본문 복사는 byte[](C++ 은 std::vector). 잘못 쓰면 예외(C++ 은 ASSERT).
public sealed class PacketDispatcher
{
    private readonly Dictionary<ushort, (LaneGroup Group, PacketHandler Handler)> _entries = [];

    // id 패킷을 group 의 Lane 에서 handler 로 처리하게 적는다. 같은 id 두 번이면 ArgumentException.
    public void Register(ushort id, LaneGroup group, PacketHandler handler)
    {
        ArgumentNullException.ThrowIfNull(group);
        ArgumentNullException.ThrowIfNull(handler);
        if (!_entries.TryAdd(id, (group, handler)))
        {
            throw new ArgumentException($"PacketDispatcher.Register twice for packet 0x{id:X4}", nameof(id));
        }
    }

    // 표에서 찾아 그룹의 Lane 에 넘긴다. 모르는 번호면 넘기지 않고 false(부르는 쪽이 끊는다). Lane 이 멈췄어도 false.
    public bool TryDispatch(Session session, PacketHeader header, ReadOnlySequence<byte> body)
    {
        ArgumentNullException.ThrowIfNull(session);
        if (!_entries.TryGetValue(header.Id, out var entry))
        {
            return false;
        }
        var copy = body.ToArray(); // body 는 PipeReader 버퍼를 가리키므로(OnPacket 안에서만 유효) 복사해 넘긴다
        var handler = entry.Handler;
        return entry.Group.LaneFor(session.Id).TryPost(() => handler(session, header, copy));
    }

    public bool Contains(ushort id) => _entries.ContainsKey(id);
}
