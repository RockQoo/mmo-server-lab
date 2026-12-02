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
// 받은 패킷 상한(Codex 리뷰): 넘겼지만 처리되지 않은 바이트를 세션마다 세고, 상한을 넘으면 RecvOverflow 로 끊는다. 사람이 조작하는
// 클라이언트는 처리 속도보다 빨리 보낼 일이 없다. 몰려도 끊으면 안 되는 연결(서버끼리)은 받기를 잠시 멈추는 방식을 그때 더한다.
//
// 끊김 정리도 같은 그룹 Lane(LaneFor(session.Id))에 넘긴다(Session 규칙: 받기 루프는 전달만). 처리 함수는 세션·상태를 못 찾으면
// 로그를 남기고 버린다.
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

    // 표에서 찾아 그룹의 Lane 에 넘긴다. 넘기지 않았으면 false(부르는 쪽이 끊는다): 모르는 번호, Lane 이 멈춤, 넘겼지만 처리되지
    // 않은 양이 세션의 상한(maxPendingRecvBytes)을 넘음(이때는 이미 RecvOverflow 로 끊겼다).
    public bool TryDispatch(Session session, PacketHeader header, ReadOnlySequence<byte> body)
    {
        ArgumentNullException.ThrowIfNull(session);
        if (!_entries.TryGetValue(header.Id, out var entry))
        {
            return false;
        }
        // 처리되지 않고 쌓인 양을 복사하기 전에 센다(머리 크기로: 본문이 0 이어도 센다). 처리 함수가 끝나면 돌려준다.
        int bytes = header.Size;
        if (!session.TryReserveRecv(bytes))
        {
            return false;
        }
        var copy = body.ToArray(); // body 는 PipeReader 버퍼를 가리키므로(OnPacket 안에서만 유효) 복사해 넘긴다
        if (!Post(entry.Group.LaneFor(session.Id), entry.Handler, session, header, copy, bytes))
        {
            session.ReleaseRecv(bytes);
            return false;
        }
        return true;
    }

    public bool Contains(ushort id) => _entries.ContainsKey(id);

    // 람다를 따로 둔다: TryDispatch 안에 두면 매개변수를 캡처하는 클로저가 메서드 시작에서 만들어져, 일찍 false 로 나가는
    // 경로(모르는 번호)도 할당한다(리뷰 G44, performance.html 사례 9).
    private static bool Post(Lane lane, PacketHandler handler, Session session, PacketHeader header, byte[] copy, int bytes) =>
        lane.TryPost(() =>
        {
            handler(session, header, copy);
            session.ReleaseRecv(bytes);
        });
}
