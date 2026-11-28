using System.Buffers;
using System.Diagnostics;
using System.Globalization;
using System.Net.Sockets;
using Network;

// 에코 서버: 받은 패킷을 그대로 Send 로 돌려준다. EchoClient(C#·C++)가 부하를 건다(performance.html 계획 I ①).
// 2초마다 연결 수와 프로세스 메모리(working set)를 찍는다(④ 연결당 메모리).
//
//     EchoServer --port 7000
var port = args.Length >= 2 && args[0] == "--port" ? int.Parse(args[1], CultureInfo.InvariantCulture) : 7000;
var events = new EchoEvents();
var listener = Listener.Open("127.0.0.1", port, socket =>
{
    Interlocked.Increment(ref events.Connected);
    Session.Start(socket, events);
});
await using (listener.ConfigureAwait(false))
{
    Console.WriteLine($"C# EchoServer listening on {listener.Port}");
    using var process = Process.GetCurrentProcess();
    while (true)
    {
        await Task.Delay(2000).ConfigureAwait(false);
        process.Refresh();
        Console.WriteLine(string.Create(CultureInfo.InvariantCulture,
            $"sessions={Volatile.Read(ref events.Connected)} workingSetMB={process.WorkingSet64 / (1024.0 * 1024.0):F1}"));
    }
}

internal sealed class EchoEvents : ISessionEvents
{
#pragma warning disable CA1051 // 보이는 인스턴스 필드: Interlocked 로 직접 고치는 카운터라 필드로 둔다(도구 안에서만 쓴다)
    public int Connected;
#pragma warning restore CA1051

    public void OnPacket(Session session, PacketHeader header, ReadOnlySequence<byte> body)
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

    public void OnDisconnected(Session session, DisconnectReason reason, SocketError socketError) =>
        Interlocked.Decrement(ref Connected);
}
