using System.Buffers;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.Net;
using System.Net.Sockets;
using Messaging;

namespace Network.Tests;

// C++ PacketDispatcherTest 와 같은 내용. C# 은 Network 그룹이 없다(세션 받기 루프가 그 자리)라 Basic 그룹만 만든다.
public class PacketDispatcherTest
{
    private const ushort EchoId = 0x0101;
    private const ushort RecordId = 0x0102;
    private const ushort ClosedLaneId = 0x0103;

    // 받기 루프의 OnPacket 이 Dispatcher 에 넘기고, 모르는 번호면 끊는다(서버가 할 일).
    private sealed class DispatchEvents(PacketDispatcher dispatcher) : ISessionEvents
    {
        private int _unknown;
        private int _rejectedKept;
        private int _disconnects;
        private int _lastReason;

        public int Unknown => Volatile.Read(ref _unknown);
        public int RejectedKept => Volatile.Read(ref _rejectedKept);
        public ushort KeepOnRejectId { get; set; } // 이 번호는 넘기지 못해도 끊지 않고 세기만 한다(0 = 없음). Open 전에 정한다
        public int Disconnects => Volatile.Read(ref _disconnects);
        public DisconnectReason LastReason => (DisconnectReason)Volatile.Read(ref _lastReason);

        public void OnPacket(Session session, PacketHeader header, ReadOnlySequence<byte> body)
        {
            if (!dispatcher.TryDispatch(session, header, body))
            {
                if (KeepOnRejectId != 0 && header.Id == KeepOnRejectId)
                {
                    Interlocked.Increment(ref _rejectedKept);
                    return;
                }
                Interlocked.Increment(ref _unknown);
                session.Disconnect();
            }
        }

        public void OnDisconnected(Session session, DisconnectReason reason, SocketError socketError)
        {
            Volatile.Write(ref _lastReason, (int)reason);
            Interlocked.Increment(ref _disconnects);
        }
    }

    // Basic 그룹(Lane 3) + Listener. 처리 함수는 시험마다 Register 한 뒤 Open 한다.
    private sealed class Server : IAsyncDisposable
    {
        private Listener? _listener;

        public Server()
        {
            Events = new DispatchEvents(Dispatcher);
            Basic = Groups.Add(LaneGroupKind.Basic, 3);
        }

        public PacketDispatcher Dispatcher { get; } = new();
        public DispatchEvents Events { get; }
        public LaneGroupSet Groups { get; } = new();
        public LaneGroup Basic { get; }
        public int Port => _listener!.Port;
        public int MaxPendingRecvBytes { get; set; } = Session.DefaultMaxPendingRecvBytes; // Open 전에 바꿀 수 있다

        public void Open() => _listener = Listener.Open("127.0.0.1", 0, socket =>
            Session.Start(socket, Events, PacketHeader.MaxPacketSize, Session.DefaultMaxSendQueueBytes, MaxPendingRecvBytes));

        // Basic 그룹의 Lane 중 하나에서 도는가
        public bool InBasicLane()
        {
            for (var i = 0; i < Basic.Count; i++)
            {
                if (Basic[i].IsInLane)
                {
                    return true;
                }
            }
            return false;
        }

        public async ValueTask DisposeAsync()
        {
            if (_listener is not null)
            {
                await _listener.DisposeAsync();
            }
            await Groups.DisposeAsync();
        }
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

    private static async Task Send(Socket client, ReadOnlyMemory<byte> bytes) =>
        Assert.Equal(bytes.Length, await client.SendAsync(bytes, TestContext.Current.CancellationToken));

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

    [Fact]
    public async Task ContainsOnlyRegisteredIds()
    {
        await using var groups = new LaneGroupSet();
        var basic = groups.Add(LaneGroupKind.Basic, 1);
        var dispatcher = new PacketDispatcher();
        dispatcher.Register(EchoId, basic, (_, _, _) => { });
        Assert.True(dispatcher.Contains(EchoId));
        Assert.False(dispatcher.Contains(RecordId));
        Assert.Throws<ArgumentException>(() => dispatcher.Register(EchoId, basic, (_, _, _) => { }));
    }

    // 등록한 번호는 Basic 그룹의 Lane 에서 처리되고, 거기서 Send 한 답이 돌아온다.
    [Fact]
    public async Task RunsHandlerInGroupLaneAndRepliesFromThere()
    {
        await using var server = new Server();
        var outsideBasic = false;
        server.Dispatcher.Register(EchoId, server.Basic, (session, header, body) =>
        {
            if (!server.InBasicLane())
            {
                Volatile.Write(ref outsideBasic, true);
            }
            Assert.True(session.Send(Packet(header.Id, body)));
        });
        server.Open();
        using var client = await Connect(server.Port);
        var packet = Packet(EchoId, 1, 2, 3, 4);
        for (var i = 0; i < 20; i++)
        {
            await Send(client, packet);
        }
        for (var i = 0; i < 20; i++)
        {
            Assert.Equal(packet, await ReceiveExactly(client, packet.Length));
        }
        Assert.False(Volatile.Read(ref outsideBasic));
        Assert.Equal(0, server.Events.Unknown);
    }

    // 같은 세션의 패킷은 받은 순서대로 처리된다(같은 Lane). 세션 여러 개가 Basic Lane 3개에 나뉘어도 세션마다 순서가 맞다.
    [Fact]
    public async Task KeepsOrderPerSession()
    {
        const int Clients = 4;
        const int PerClient = 500;
        await using var server = new Server();
        var seen = new ConcurrentDictionary<long, ConcurrentQueue<int>>();
        var handled = 0;
        server.Dispatcher.Register(RecordId, server.Basic, (session, _, body) =>
        {
            seen.GetOrAdd(session.Id, _ => new ConcurrentQueue<int>()).Enqueue(body[0] | (body[1] << 8));
            Interlocked.Increment(ref handled);
        });
        server.Open();
        var clients = new List<Socket>();
        for (var c = 0; c < Clients; c++)
        {
            clients.Add(await Connect(server.Port));
        }
        try
        {
            for (var i = 0; i < PerClient; i++)
            {
                foreach (var client in clients)
                {
                    await Send(client, Packet(RecordId, (byte)(i & 0xFF), (byte)(i >> 8)));
                }
            }
            Assert.True(await WaitUntil(() => Volatile.Read(ref handled) == Clients * PerClient));
            Assert.Equal(Clients, seen.Count);
            Assert.All(seen.Values, order => Assert.Equal(Enumerable.Range(0, PerClient), order));
        }
        finally
        {
            clients.ForEach(client => client.Dispose());
        }
    }

    // 모르는 번호면 TryDispatch 가 false 라 서버가 끊는다.
    [Fact]
    public async Task UnknownIdIsRejected()
    {
        await using var server = new Server();
        server.Dispatcher.Register(EchoId, server.Basic, (_, _, _) => { });
        server.Open();
        using var client = await Connect(server.Port);
        await Send(client, Packet(0x0999, 1));
        Assert.True(await ServerClosed(client));
        Assert.Equal(1, server.Events.Unknown);
        Assert.True(await WaitUntil(() => server.Events.Disconnects == 1));
    }

    // 처리 함수가 멈춰 넘긴 패킷이 쌓이면, 쌓인 양이 상한(1KB)을 넘을 때 RecvOverflow 로 끊긴다(Codex 리뷰).
    [Fact]
    public async Task PendingOverLimitDisconnects()
    {
        // release 를 server 보다 먼저 만들어 나중에 정리한다: 그룹 Lane 이 다 멈춘 뒤에 Dispose(Codex 리뷰 R2).
        using var release = new ManualResetEventSlim();
        await using var server = new Server { MaxPendingRecvBytes = 1024 };
        try
        {
            server.Dispatcher.Register(RecordId, server.Basic, (_, _, _) => release.Wait());
            server.Open();
            using var client = await Connect(server.Port);
            var packet = Packet(RecordId, new byte[100]); // 104바이트 x 50 = 5200 > 1024
            try
            {
                for (var i = 0; i < 50; i++)
                {
                    await client.SendAsync(packet, TestContext.Current.CancellationToken);
                }
            }
            catch (SocketException)
            {
                // 서버가 끊은 뒤의 보내기는 실패한다
            }
            Assert.True(await WaitUntil(() => server.Events.Disconnects == 1));
            Assert.Equal(DisconnectReason.RecvOverflow, server.Events.LastReason);
            Assert.True(await ServerClosed(client));
        }
        finally
        {
            release.Set(); // 확인이 실패해도 멈춘 처리 함수를 풀어 준다(그룹이 멈출 때 기다리지 않게)
        }
    }

    // 처리가 끝난 패킷의 몫은 상한에서 돌려받는다(리뷰 G18): 상한 1KB 에서 104바이트 패킷을 5개씩 보내고 처리되기를 기다리기를
    // 50번(합 26,000바이트 = 상한의 25배) 해도 끊기지 않는다. 처리 뒤 ReleaseRecv 가 빠지면 10번째 패킷에서 RecvOverflow 로 끊긴다.
    [Fact]
    public async Task ProcessedPacketsReturnPendingBudget()
    {
        const int Batches = 50;
        const int PerBatch = 5; // 처리 직후 아직 돌려받기 전인 1개를 더해도 6 x 104 = 624 < 1024
        await using var server = new Server { MaxPendingRecvBytes = 1024 };
        var handled = 0;
        server.Dispatcher.Register(RecordId, server.Basic, (_, _, _) => Interlocked.Increment(ref handled));
        server.Open();
        using var client = await Connect(server.Port);
        var packet = Packet(RecordId, new byte[100]);
        for (var b = 1; b <= Batches; b++)
        {
            for (var i = 0; i < PerBatch; i++)
            {
                await Send(client, packet);
            }
            var expected = b * PerBatch;
            Assert.True(await WaitUntil(() => Volatile.Read(ref handled) == expected || server.Events.Disconnects != 0),
                        $"batch {b}: handled {Volatile.Read(ref handled)}");
            Assert.Equal(0, server.Events.Disconnects);
        }
        Assert.Equal(Batches * PerBatch, Volatile.Read(ref handled));
    }

    // Lane 이 멈춰 넘기지 못한 패킷의 몫도 돌려받는다(리뷰 G18): 멈춘 그룹에 등록한 번호를 50번(5,200바이트 > 상한 1KB) 보내도
    // RecvOverflow 로 끊기지 않고, 그 뒤 정상 번호가 처리된다. 거절 뒤 ReleaseRecv 가 빠지면 10번째에서 끊긴다.
    [Fact]
    public async Task LaneRejectReturnsPendingBudget()
    {
        var closed = new LaneGroup(1);
        await closed.DisposeAsync(); // 멈춘 그룹: TryPost 가 false
        await using var server = new Server { MaxPendingRecvBytes = 1024 };
        server.Events.KeepOnRejectId = ClosedLaneId;
        var handled = 0;
        server.Dispatcher.Register(ClosedLaneId, closed, (_, _, _) => { });
        server.Dispatcher.Register(RecordId, server.Basic, (_, _, _) => Interlocked.Increment(ref handled));
        server.Open();
        using var client = await Connect(server.Port);
        var rejected = Packet(ClosedLaneId, new byte[100]);
        for (var i = 0; i < 50; i++)
        {
            await Send(client, rejected);
        }
        Assert.True(await WaitUntil(() => server.Events.RejectedKept == 50 || server.Events.Disconnects != 0),
                    $"rejected {server.Events.RejectedKept}");
        Assert.Equal(0, server.Events.Disconnects);
        await Send(client, Packet(RecordId, new byte[100]));
        Assert.True(await WaitUntil(() => Volatile.Read(ref handled) == 1));
        Assert.Equal(0, server.Events.Disconnects);
    }

    // 모르는 번호로 일찍 false 를 돌려주는 경로는 할당하지 않는다(리뷰 G44: 매개변수를 캡처하는 람다의 클로저는 메서드
    // 시작에서 만들어진다, performance.html 사례 9). 이 스레드의 할당 바이트로 잰다.
    [Fact]
    public async Task UnknownIdDoesNotAllocate()
    {
        await using var server = new Server();
        server.Dispatcher.Register(EchoId, server.Basic, (_, _, _) => { });
        var sessions = new ConcurrentQueue<Session>();
        await using var listener = Listener.Open("127.0.0.1", 0, socket => sessions.Enqueue(Session.Start(socket, server.Events)));
        using var client = await Connect(listener.Port);
        Assert.True(await WaitUntil(() => !sessions.IsEmpty));
        sessions.TryPeek(out var session);
        var unknown = new PacketHeader(PacketHeader.HeaderSize, 0x7777);
        Assert.False(server.Dispatcher.TryDispatch(session!, unknown, ReadOnlySequence<byte>.Empty)); // JIT 데우기

        var before = GC.GetAllocatedBytesForCurrentThread();
        for (var i = 0; i < 100; i++)
        {
            server.Dispatcher.TryDispatch(session!, unknown, ReadOnlySequence<byte>.Empty);
        }
        Assert.Equal(0, GC.GetAllocatedBytesForCurrentThread() - before);
    }
}
