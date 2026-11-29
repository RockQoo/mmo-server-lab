using System.Buffers;
using System.Diagnostics;
using System.Globalization;
using System.Net.Sockets;
using Messaging;
using Network;

// 에코 서버: 받은 패킷을 그대로 Send 로 돌려준다. EchoClient(C#·C++)가 부하를 건다(performance.html 계획 I ①).
// 2초마다 연결 수와 프로세스 메모리(working set)를 찍는다(④ 연결당 메모리).
//
//     EchoServer --port 7000 [--mode basic|direct] [--basic 8]
//
//   --mode basic(기본): 설계대로. 받기 루프는 전달만 하고 PacketDispatcher 가 Basic 그룹(--basic 개, 키 = 세션 Id)에 넘긴다.
//                       Basic Lane 이 답을 만들어 Send(송신 Pipe 에 복사, 송신 루프가 모아 보냄). 끊김 정리도 Basic.
//   --mode direct:      비교용. OnPacket(받기 루프) 안에서 바로 답한다.
// C++ server-cpp/Tools/EchoServer 의 A안과 같은 역할. C# 은 Network 그룹이 없다(받기·송신 루프가 그 자리).
var options = EchoOptions.Parse(args);
var groups = new LaneGroupSet();
await using var groupsScope = groups.ConfigureAwait(false); // listener 보다 나중에 정리된다(멈추는 순서: 받기 → Lane)
var dispatcher = new PacketDispatcher();
LaneGroup? basic = null;
if (!options.Direct)
{
    basic = groups.Add(LaneGroupKind.Basic, options.Basic);
    dispatcher.Register(EchoEvents.EchoPacketId, basic, EchoEvents.EchoOnBasic);
}
var events = new EchoEvents(options.Direct ? null : dispatcher, basic);
var listener = Listener.Open("127.0.0.1", options.Port, socket =>
{
    Interlocked.Increment(ref events.Connected);
    Session.Start(socket, events);
});
await using (listener.ConfigureAwait(false))
{
    Console.WriteLine(string.Create(CultureInfo.InvariantCulture,
        $"C# EchoServer mode={(options.Direct ? "direct" : "basic")} basic={options.Basic} listening on {listener.Port}"));
    using var process = Process.GetCurrentProcess();
    while (true)
    {
        await Task.Delay(2000).ConfigureAwait(false);
        process.Refresh();
        Console.WriteLine(string.Create(CultureInfo.InvariantCulture,
            $"sessions={Volatile.Read(ref events.Connected)} workingSetMB={process.WorkingSet64 / (1024.0 * 1024.0):F1}"));
    }
}

internal sealed record EchoOptions(int Port, bool Direct, int Basic)
{
    public static EchoOptions Parse(string[] args)
    {
        var port = 7000;
        var direct = false;
        var basic = 8;
        for (var i = 0; i + 1 < args.Length; i += 2)
        {
            switch (args[i])
            {
                case "--port":
                    port = int.Parse(args[i + 1], CultureInfo.InvariantCulture);
                    break;
                case "--mode":
                    direct = args[i + 1] == "direct";
                    break;
                case "--basic":
                    basic = int.Parse(args[i + 1], CultureInfo.InvariantCulture);
                    break;
                default:
                    break;
            }
        }
        return new EchoOptions(port, direct, basic);
    }
}

// dispatcher·basic 이 있으면 basic 모드(받기 루프는 전달만), 없으면 direct 모드.
internal sealed class EchoEvents(PacketDispatcher? dispatcher, LaneGroup? basic) : ISessionEvents
{
    public const ushort EchoPacketId = 0x0101; // EchoClient(C#·C++)가 보내는 번호

#pragma warning disable CA1051 // 보이는 인스턴스 필드: Interlocked 로 직접 고치는 카운터라 필드로 둔다(도구 안에서만 쓴다)
    public int Connected;
#pragma warning restore CA1051

    // basic 모드의 에코 처리 함수(Basic Lane). 답을 만들어 Send 한다(Send 가 송신 Pipe 에 복사하므로 빌린 버퍼는 바로 돌려준다).
    public static void EchoOnBasic(Session session, PacketHeader header, ReadOnlySpan<byte> body)
    {
        var packet = ArrayPool<byte>.Shared.Rent(header.Size);
        try
        {
            header.Write(packet);
            body.CopyTo(packet.AsSpan(PacketHeader.HeaderSize));
            session.Send(packet.AsSpan(0, header.Size));
        }
        finally
        {
            ArrayPool<byte>.Shared.Return(packet);
        }
    }

    public void OnPacket(Session session, PacketHeader header, ReadOnlySequence<byte> body)
    {
        if (dispatcher is null)
        {
            var packet = ArrayPool<byte>.Shared.Rent(header.Size);
            try
            {
                header.Write(packet);
                body.CopyTo(packet.AsSpan(PacketHeader.HeaderSize));
                session.Send(packet.AsSpan(0, header.Size));
            }
            finally
            {
                ArrayPool<byte>.Shared.Return(packet);
            }
            return;
        }
        if (!dispatcher.TryDispatch(session, header, body))
        {
            session.Disconnect(); // 모르는 번호(또는 받은 패킷 상한 초과)
        }
    }

    public void OnDisconnected(Session session, DisconnectReason reason, SocketError socketError)
    {
        if (basic is null)
        {
            Interlocked.Decrement(ref Connected);
            return;
        }
        // 규칙: 받기 루프는 전달만. 정리는 처리 함수와 같은 Basic Lane 에 넘겨 앞서 넘긴 패킷 처리 뒤에 돈다.
        basic.LaneFor(session.Id).TryPost(() => Interlocked.Decrement(ref Connected));
    }
}
