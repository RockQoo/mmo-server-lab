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
        public ConcurrentQueue<SocketError> SocketErrors { get; } = new(); // OnDisconnected 의 socketError(Reasons 와 같은 순서)
        public ushort DisconnectOnId { get; init; } // 이 ID 패킷을 받으면 OnPacket 안에서 Disconnect(0 = 안 끊음)
        public bool Echo { get; init; } // 받은 패킷을 그대로 Send 로 돌려준다

        public void OnPacket(Session session, PacketHeader header, ReadOnlySequence<byte> body)
        {
            Packets.Enqueue((header.Id, body.ToArray()));
            if (Echo)
            {
                var packet = new byte[header.Size];
                header.Write(packet);
                body.CopyTo(packet.AsSpan(PacketHeader.HeaderSize));
                Assert.True(session.Send(packet));
            }
            if (header.Id == DisconnectOnId)
            {
                session.Disconnect();
            }
        }

        public void OnDisconnected(Session session, DisconnectReason reason, SocketError socketError)
        {
            Assert.False(session.IsConnected);
            SocketErrors.Enqueue(socketError);
            Reasons.Enqueue(reason);
        }
    }

    // Listener 가 받은 연결마다 Session 을 시작한다.
    private sealed class Server : IAsyncDisposable
    {
        private readonly Listener _listener;

        public Server(TestEvents events, int maxPacketSize = PacketHeader.MaxPacketSize,
                      int maxSendQueueBytes = Session.DefaultMaxSendQueueBytes, Action<Socket>? onAccept = null) // onAccept: 세션을 시작하기 전에 소켓에 할 일
        {
            Events = events;
            _listener = Listener.Open("127.0.0.1", 0, socket =>
            {
                onAccept?.Invoke(socket);
                Sessions.Enqueue(Session.Start(socket, events, maxPacketSize, maxSendQueueBytes));
            });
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

    private static byte[] Packet(ushort id, params ReadOnlySpan<byte> body)
    {
        var bytes = new byte[PacketHeader.HeaderSize + body.Length];
        new PacketHeader((ushort)bytes.Length, id).Write(bytes);
        body.CopyTo(bytes.AsSpan(PacketHeader.HeaderSize));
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

    // 상대가 RST 로 끊으면(클라이언트 강제 종료, 실제 서버에서 가장 흔한 끊김) OnDisconnected 가 한 번, 이유 Error, 소켓
    // 오류 ConnectionReset(리뷰 G32).
    [Fact]
    public async Task PeerResetNotifiesErrorOnce()
    {
        await using var server = new Server(new TestEvents());
        var client = await Connect(server.Port);
        Assert.True(await WaitUntil(() => server.Sessions.Count == 1));
        client.LingerState = new LingerOption(true, 0); // 닫을 때 RST
        client.Dispose();
        Assert.True(await WaitUntil(() => !server.Events.Reasons.IsEmpty));
        await Task.Delay(100, TestContext.Current.CancellationToken); // 두 번째 알림이 온다면 올 시간
        Assert.Equal([DisconnectReason.Error], server.Events.Reasons);
        Assert.Equal([SocketError.ConnectionReset], server.Events.SocketErrors);
    }

    // 보내는 중(상대가 받지 않아 송신이 걸려 있음)에 상대가 RST 로 끊어도 알림은 한 번, 이유 Error, ConnectionReset. 수신과
    // 송신이 함께 실패하는 경로(리뷰 G32).
    // 송신이 걸린 채인 것은 테스트 쪽에서 보장한다(리뷰 R1-2, C++ 과 같다): 서버 소켓 SendBufferSize 0 + 접속 전 작은 수신 창 +
    // 받지 않음. 첫 바이트가 도착한 것(Peek)으로 SendAsync 가 걸렸음을 확인한 뒤 끊는다.
    // 송신 루프는 Pipe 조각(4KB)마다 SendAsync 하므로(리뷰 R2-1) 첫 패킷을 32KB 로 보내 첫 조각을 4KB 로 채우고, 수신 창을 조각보다
    // 작게(1KB) 둔다. 그러면 첫 SendAsync 는 상대가 받지 않는 한 끝나지 않는다. 창이 4KB 면 첫 조각이 통째로 ACK 받고 끝나, 다음
    // SendAsync 가 걸리기 전에 RST 가 올 수 있었다(도착량이 4096 에서 멈추는 것을 확인).
    [Fact]
    public async Task PeerResetWhileSendingNotifiesErrorOnce()
    {
        await using var server = new Server(new TestEvents(), onAccept: socket => socket.SendBufferSize = 0);
        var client = new Socket(AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp) { ReceiveBufferSize = 1024 }; // 접속 전에 정해야 수신 창이 작게 잡힌다
        await client.ConnectAsync(new IPEndPoint(IPAddress.Loopback, server.Port), TestContext.Current.CancellationToken);
        Assert.True(await WaitUntil(() => server.Sessions.Count == 1));
        var session = server.Sessions.First();
        Assert.True(session.Send(Packet(0x0101, new byte[(32 * 1024) - PacketHeader.HeaderSize]))); // > 조각, > 창
        var packet = Packet(0x0101, new byte[1000]);
        for (var i = 0; i < 200; ++i) // 32KB + 200KB < 보낼 줄 상한(256KB)
        {
            Assert.True(session.Send(packet));
        }
        Assert.Equal(1, await client.ReceiveAsync(new byte[1], SocketFlags.Peek, TestContext.Current.CancellationToken)
                                    .AsTask().WaitAsync(TimeSpan.FromSeconds(5), TestContext.Current.CancellationToken)); // SendAsync 가 걸렸다
        client.LingerState = new LingerOption(true, 0); // 닫을 때 RST
        client.Dispose();
        Assert.True(await WaitUntil(() => !server.Events.Reasons.IsEmpty));
        await Task.Delay(100, TestContext.Current.CancellationToken);
        Assert.Equal([DisconnectReason.Error], server.Events.Reasons);
        Assert.Equal([SocketError.ConnectionReset], server.Events.SocketErrors);
        Assert.False(session.Send(packet));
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

    // OnPacket 에서 서버 쪽 소켓을 밖에서 닫는다(다음 받기가 IOException(안쪽 ObjectDisposedException) 을 던진다).
    private sealed class DisposeSocketEvents : ISessionEvents
    {
        public Socket? Socket { get; set; }
        public ConcurrentQueue<DisconnectReason> Reasons { get; } = new();

        public void OnPacket(Session session, PacketHeader header, ReadOnlySequence<byte> body) => Socket?.Dispose();

        public void OnDisconnected(Session session, DisconnectReason reason, SocketError socketError) => Reasons.Enqueue(reason);
    }

    // 받기 루프가 예상한 소켓 오류가 아닌 예외로 끝나도 OnDisconnected 는 한 번 온다(조용히 사라지지 않는다, 리뷰 G12).
    [Fact]
    public async Task UnexpectedReceiveExceptionStillNotifiesDisconnect()
    {
        var events = new DisposeSocketEvents();
        await using var listener = Listener.Open("127.0.0.1", 0, socket =>
        {
            events.Socket = socket;
            Session.Start(socket, events);
        });
        using var client = await Connect(listener.Port);
        Assert.True(await WaitUntil(() => events.Socket is not null));
        await Send(client, Packet(0x0101));
        Assert.True(await WaitUntil(() => !events.Reasons.IsEmpty), "OnDisconnected not called");
        await Task.Delay(100, TestContext.Current.CancellationToken); // 두 번째 알림이 온다면 올 시간
        Assert.Single(events.Reasons);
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

    // 정확히 size 바이트를 받는다(서버가 닫으면 받은 데까지)
    private static async Task<byte[]> ReceiveExactly(Socket client, int size)
    {
        var bytes = new byte[size];
        var received = 0;
        while (received < size)
        {
            var got = await client.ReceiveAsync(bytes.AsMemory(received), TestContext.Current.CancellationToken);
            if (got == 0)
            {
                return bytes[..received];
            }
            received += got;
        }
        return bytes;
    }

    // OnPacket 안에서 Send(에코): 보낸 바이트가 순서대로 그대로 돌아온다.
    [Fact]
    public async Task EchoesPacketsInOrder()
    {
        await using var server = new Server(new TestEvents { Echo = true });
        using var client = await Connect(server.Port);
        var bytes = Enumerable.Range(0, 50).SelectMany(i => Packet((ushort)(0x0100 + i), new byte[i])).ToArray();
        await Send(client, bytes);
        Assert.Equal(bytes, await ReceiveExactly(client, bytes.Length));
    }

    // 여러 스레드가 한 세션에 동시에 Send: 빠짐없이 도착하고, 스레드마다 보낸 순서가 지켜진다.
    [Fact]
    public async Task ConcurrentSendsArriveComplete()
    {
        const int Threads = 4;
        const int PerThread = 5000;
        const int PacketBytes = PacketHeader.HeaderSize + 3;
        await using var server = new Server(new TestEvents());
        using var client = await Connect(server.Port);
        Assert.True(await WaitUntil(() => server.Sessions.Count == 1));
        var session = server.Sessions.First();
        var senders = Task.WhenAll(Enumerable.Range(0, Threads).Select(t => Task.Run(() =>
        {
            for (var i = 0; i < PerThread; ++i)
            {
                Assert.True(session.Send(Packet((ushort)(0x0100 + t), (byte)t, (byte)(i & 0xFF), (byte)(i >> 8))));
            }
        }, TestContext.Current.CancellationToken)));
        var bytes = await ReceiveExactly(client, Threads * PerThread * PacketBytes);
        await senders;
        Assert.Equal(Threads * PerThread * PacketBytes, bytes.Length);
        var next = new int[Threads];
        for (var offset = 0; offset < bytes.Length; offset += PacketBytes)
        {
            var t = bytes[offset + 4];
            Assert.Equal(next[t], bytes[offset + 5] | (bytes[offset + 6] << 8));
            ++next[t];
        }
        Assert.All(next, count => Assert.Equal(PerThread, count));
    }

    // 끊긴 뒤 Send 는 false(보내지 않는다).
    [Fact]
    public async Task SendAfterDisconnectReturnsFalse()
    {
        await using var server = new Server(new TestEvents());
        using var client = await Connect(server.Port);
        Assert.True(await WaitUntil(() => server.Sessions.Count == 1));
        var session = server.Sessions.First();
        session.Disconnect();
        Assert.False(session.Send(Packet(0x0101)));
        Assert.True(await WaitUntil(() => !server.Events.Reasons.IsEmpty));
        Assert.True(await ServerClosed(client));
        Assert.Equal([DisconnectReason.Requested], server.Events.Reasons);
    }

    // 상대가 받지 않으면 보낼 줄이 쌓이다 상한을 넘고 SendOverflow 로 끊긴다.
    [Fact]
    public async Task SlowReceiverOverflowDisconnects()
    {
        await using var server = new Server(new TestEvents(), maxSendQueueBytes: 64 * 1024);
        using var client = await Connect(server.Port); // 받지 않는다
        Assert.True(await WaitUntil(() => server.Sessions.Count == 1));
        var session = server.Sessions.First();
        var packet = Packet(0x0101, new byte[1000]);
        var sent = 0;
        while (sent < 1_000_000 && session.Send(packet)) // 커널 버퍼가 차면 SendAsync 가 끝나지 않아 줄이 쌓인다
        {
            ++sent;
        }
        Assert.True(sent < 1_000_000);
        Assert.False(session.IsConnected);
        Assert.True(await WaitUntil(() => !server.Events.Reasons.IsEmpty));
        Assert.Equal([DisconnectReason.SendOverflow], server.Events.Reasons);
    }

    // 여러 스레드의 Send, 다른 스레드의 Disconnect, 상대 닫기(짝수 회차 FIN, 홀수 회차 RST)가 한꺼번에 겹쳐도
    // OnDisconnected 는 세션마다 정확히 한 번, 이유는 이 경합에서 나올 수 있는 것 중 하나, 끝난 뒤 Send 는 false(리뷰 G07).
    [Fact]
    public async Task SendDisconnectAndPeerCloseRaceNotifiesOnce()
    {
        const int Rounds = 200;
        const int Senders = 3;
        DisconnectReason[] allowed =
            [DisconnectReason.Requested, DisconnectReason.Closed, DisconnectReason.Error, DisconnectReason.SendOverflow];
        await using var server = new Server(new TestEvents());
        var packet = Packet(0x0101, new byte[100]);
        for (var round = 0; round < Rounds; ++round)
        {
            var client = await Connect(server.Port);
            Assert.True(await WaitUntil(() => server.Sessions.Count == round + 1));
            var session = server.Sessions.ElementAt(round);
            if (round % 2 == 1)
            {
                client.LingerState = new LingerOption(true, 0); // 닫을 때 RST
            }
            var go = false;
            void WaitGo()
            {
                while (!Volatile.Read(ref go))
                {
                }
            }
            var workers = Enumerable.Range(0, Senders).Select(_ => Task.Factory.StartNew(() =>
            {
                WaitGo();
                var watch = Stopwatch.StartNew();
                while (session.Send(packet) && watch.Elapsed < TimeSpan.FromSeconds(5))
                {
                }
            }, TestContext.Current.CancellationToken, TaskCreationOptions.LongRunning, TaskScheduler.Default)).ToList();
            workers.Add(Task.Factory.StartNew(() =>
            {
                WaitGo();
                session.Disconnect();
            }, TestContext.Current.CancellationToken, TaskCreationOptions.LongRunning, TaskScheduler.Default));
            Volatile.Write(ref go, true);
            client.Dispose();
            await Task.WhenAll(workers).WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            Assert.False(session.IsConnected);
            Assert.False(session.Send(packet));
            Assert.True(await WaitUntil(() => server.Events.Reasons.Count >= round + 1), $"round {round}");
        }
        await Task.Delay(100, TestContext.Current.CancellationToken); // 두 번째 알림이 온다면 올 시간
        Assert.Equal(Rounds, server.Events.Reasons.Count);
        Assert.All(server.Events.Reasons, reason => Assert.Contains(reason, allowed));
    }
}
