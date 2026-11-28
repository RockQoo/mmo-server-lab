using System.Buffers;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.Net;
using System.Net.Sockets;

namespace Network.Tests;

// C++ SessionTest 와 같은 입력. C# 은 수명을 GC 가 맡아 "세션이 사라진다" 확인 대신 끊김 알림과 소켓 닫힘을 본다.
public class SessionTest
{
    private sealed class TestEvents : ISessionEvents
    {
        public ConcurrentQueue<(ushort Id, byte[] Body)> Packets { get; } = new();
        public ConcurrentQueue<DisconnectReason> Reasons { get; } = new();
        public ushort DisconnectOnId { get; init; } // 이 ID 패킷을 받으면 OnPacket 안에서 Disconnect(0 = 안 끊음)

        public void OnPacket(Session session, PacketHeader header, ReadOnlySequence<byte> body)
        {
            Packets.Enqueue((header.Id, body.ToArray()));
            if (header.Id == DisconnectOnId)
            {
                session.Disconnect();
            }
        }

        public void OnDisconnected(Session session, DisconnectReason reason, SocketError socketError)
        {
            Assert.False(session.IsConnected);
            Reasons.Enqueue(reason);
        }
    }

    // Listener 가 받은 연결마다 Session 을 시작한다.
    private sealed class Server : IAsyncDisposable
    {
        private readonly Listener _listener;

        public Server(TestEvents events, int maxPacketSize = PacketHeader.MaxPacketSize)
        {
            Events = events;
            _listener = Listener.Open("127.0.0.1", 0, socket => Sessions.Enqueue(Session.Start(socket, events, maxPacketSize)));
        }

        public TestEvents Events { get; }
        public ConcurrentQueue<Session> Sessions { get; } = new();
        public int Port => _listener.Port;

        public ValueTask DisposeAsync() => _listener.DisposeAsync();
    }

    private static async Task<bool> WaitUntil(Func<bool> cond)
    {
        var watch = Stopwatch.StartNew();
        while (!cond())
        {
            if (watch.Elapsed > TimeSpan.FromSeconds(5))
            {
                return false;
            }
            await Task.Delay(1, TestContext.Current.CancellationToken);
        }
        return true;
    }

    private static async Task<Socket> Connect(int port)
    {
        var client = new Socket(AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp) { NoDelay = true };
        await client.ConnectAsync(new IPEndPoint(IPAddress.Loopback, port), TestContext.Current.CancellationToken);
        return client;
    }

    private static byte[] Packet(ushort id, params byte[] body)
    {
        var bytes = new byte[PacketHeader.HeaderSize + body.Length];
        new PacketHeader((ushort)bytes.Length, id).Write(bytes);
        body.CopyTo(bytes, PacketHeader.HeaderSize);
        return bytes;
    }

    private static async Task Send(Socket client, ReadOnlyMemory<byte> bytes)
    {
        Assert.Equal(bytes.Length, await client.SendAsync(bytes, TestContext.Current.CancellationToken));
    }

    // 서버가 연결을 닫았는지(받기가 0 또는 오류)
    private static async Task<bool> ServerClosed(Socket client)
    {
        try
        {
            return await client.ReceiveAsync(new byte[1], TestContext.Current.CancellationToken) == 0;
        }
        catch (SocketException)
        {
            return true;
        }
    }

    // 패킷이 쪼개져 오거나 붙어 와도 받은 순서대로 OnPacket 이 불린다.
    [Fact]
    public async Task ReceivesPacketsInOrderAcrossSends()
    {
        await using var server = new Server(new TestEvents());
        using var client = await Connect(server.Port);
        var b = Packet(0x0102, 4, 5, 6, 7, 8);
        await Send(client, Packet(0x0101, 1, 2, 3));
        await Send(client, b.AsMemory(0, 3)); // 머리도 덜 옴
        await Task.Delay(20, TestContext.Current.CancellationToken);
        await Send(client, b.AsMemory(3));
        await Send(client, Packet(0x0103).Concat(Packet(0x0104, 9)).ToArray()); // 두 패킷이 한 번에

        Assert.True(await WaitUntil(() => server.Events.Packets.Count == 4));
        var packets = server.Events.Packets.ToArray();
        Assert.Equal([0x0101, 0x0102, 0x0103, 0x0104], packets.Select(p => p.Id));
        Assert.Equal([1, 2, 3], packets[0].Body);
        Assert.Equal([4, 5, 6, 7, 8], packets[1].Body);
        Assert.Empty(packets[2].Body);
        Assert.Equal([9], packets[3].Body);
    }

    [Fact]
    public async Task PeerCloseNotifiesOnce()
    {
        await using var server = new Server(new TestEvents());
        using (await Connect(server.Port))
        {
            Assert.True(await WaitUntil(() => server.Sessions.Count == 1));
            Assert.True(server.Sessions.First().IsConnected);
        }
        Assert.True(await WaitUntil(() => !server.Events.Reasons.IsEmpty));
        Assert.Equal([DisconnectReason.Closed], server.Events.Reasons);
    }

    [Fact]
    public async Task BadPacketDisconnects()
    {
        await using var server = new Server(new TestEvents());
        using var client = await Connect(server.Port);
        await Send(client, new byte[] { 0x02, 0x00, 0x01, 0x01 }); // 크기 2 < 머리 4
        Assert.True(await WaitUntil(() => !server.Events.Reasons.IsEmpty));
        Assert.True(await ServerClosed(client));
        Assert.Equal([DisconnectReason.BadPacket], server.Events.Reasons);
    }

    // 세션마다 상한을 줄 수 있다(클라이언트 연결은 작게).
    [Fact]
    public async Task PacketOverSessionLimitDisconnects()
    {
        await using var server = new Server(new TestEvents(), 64);
        using var client = await Connect(server.Port);
        await Send(client, Packet(0x0101, new byte[100]));
        Assert.True(await WaitUntil(() => !server.Events.Reasons.IsEmpty));
        Assert.Equal([DisconnectReason.BadPacket], server.Events.Reasons);
        Assert.Empty(server.Events.Packets);
    }

    // 다른 스레드에서 Disconnect: 기다리던 수신이 깨고 OnDisconnected(Requested), 상대는 끊김을 본다.
    [Fact]
    public async Task DisconnectFromOtherThread()
    {
        await using var server = new Server(new TestEvents());
        using var client = await Connect(server.Port);
        Assert.True(await WaitUntil(() => server.Sessions.Count == 1));
        var session = server.Sessions.First();
        session.Disconnect();
        session.Disconnect(); // 두 번 불러도 된다
        Assert.False(session.IsConnected);
        Assert.True(await WaitUntil(() => !server.Events.Reasons.IsEmpty));
        Assert.True(await ServerClosed(client));
        Assert.Equal([DisconnectReason.Requested], server.Events.Reasons);
    }

    // OnPacket 안에서 Disconnect: 같은 수신에 붙어 온 뒤 패킷은 버린다.
    [Fact]
    public async Task DisconnectInsideOnPacketDropsRest()
    {
        await using var server = new Server(new TestEvents { DisconnectOnId = 0x0102 });
        using var client = await Connect(server.Port);
        await Send(client, Packet(0x0101).Concat(Packet(0x0102)).Concat(Packet(0x0103)).ToArray());
        Assert.True(await WaitUntil(() => !server.Events.Reasons.IsEmpty));
        Assert.Equal(2, server.Events.Packets.Count);
        Assert.Equal([DisconnectReason.Requested], server.Events.Reasons);
    }

    // 여러 클라이언트가 동시에 많이 보내도 빠짐없이 받고, 모두 닫으면 모두 끊김을 알린다.
    [Fact]
    public async Task ManyClientsConcurrently()
    {
        const int Clients = 32;
        const int PerClient = 100;
        await using var server = new Server(new TestEvents());
        var senders = Enumerable.Range(0, Clients).Select(async c =>
        {
            using var client = await Connect(server.Port);
            for (var i = 0; i < PerClient; ++i)
            {
                await Send(client, Packet((ushort)(0x0100 + c), (byte)i));
            }
            Assert.True(await WaitUntil(() => server.Events.Packets.Count == Clients * PerClient));
        });
        await Task.WhenAll(senders);
        Assert.Equal(Clients * PerClient, server.Events.Packets.Count);
        Assert.True(await WaitUntil(() => server.Events.Reasons.Count == Clients));
    }
}
