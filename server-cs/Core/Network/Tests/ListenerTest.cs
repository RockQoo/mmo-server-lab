using System.Collections.Concurrent;
using System.Net;
using System.Net.Sockets;

namespace Network.Tests;

// C++ ListenerTest 와 같은 내용. C# 은 엔진이 없어 "엔진 먼저 멈춤" 시험이 없다.
public class ListenerTest
{
    // 받은 소켓을 모아 둔다(onAccept 는 여러 스레드에서 불린다)
    private sealed class Accepted : IDisposable
    {
        private readonly SemaphoreSlim _arrived = new(0);

        public ConcurrentQueue<Socket> Sockets { get; } = new();

        public void Handler(Socket socket)
        {
            Sockets.Enqueue(socket);
            _arrived.Release();
        }

        public async Task WaitFor(int count)
        {
            for (var i = 0; i < count; ++i)
            {
                Assert.True(await _arrived.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));
            }
        }

        public void Dispose()
        {
            foreach (var socket in Sockets)
            {
                socket.Dispose();
            }
            _arrived.Dispose();
        }
    }

    private static async Task<Socket> Connect(int port)
    {
        var client = new Socket(AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp);
        await client.ConnectAsync(new IPEndPoint(IPAddress.Loopback, port), TestContext.Current.CancellationToken);
        return client;
    }

    [Fact]
    public async Task OpensOnFreePort()
    {
        using var accepted = new Accepted();
        await using var listener = Listener.Open("127.0.0.1", 0, accepted.Handler);
        Assert.NotEqual(0, listener.Port);
    }

    // 받은 소켓은 진짜로 연결된 소켓이다(클라이언트가 보낸 바이트를 받는다). Nagle 은 꺼져 있다.
    [Fact]
    public async Task AcceptsConnectedSocketWithNoDelay()
    {
        using var accepted = new Accepted();
        await using var listener = Listener.Open("127.0.0.1", 0, accepted.Handler);

        using var client = await Connect(listener.Port);
        await accepted.WaitFor(1);
        await client.SendAsync("hi"u8.ToArray(), TestContext.Current.CancellationToken);

        Assert.True(accepted.Sockets.TryDequeue(out var dequeued));
        using var server = dequeued;
        var received = new byte[2];
        var total = 0;
        while (total < 2)
        {
            total += await server.ReceiveAsync(received.AsMemory(total), TestContext.Current.CancellationToken);
        }
        Assert.Equal("hi"u8.ToArray(), received);
        Assert.True(server.NoDelay);
    }

    // 받기 루프(4개)보다 많은 접속이 몰려와도 다 받는다.
    [Fact]
    public async Task AcceptsMoreThanPendingCount()
    {
        const int Clients = 64;
        using var accepted = new Accepted();
        await using var listener = Listener.Open("127.0.0.1", 0, accepted.Handler, 4);

        var clients = new List<Socket>();
        try
        {
            for (var i = 0; i < Clients; ++i)
            {
                clients.Add(await Connect(listener.Port));
            }
            await accepted.WaitFor(Clients);
            Assert.Equal(Clients, accepted.Sockets.Count);
        }
        finally
        {
            clients.ForEach(c => c.Dispose());
        }
    }

    [Fact]
    public async Task FailsOnPortInUseAndBadAddress()
    {
        using var accepted = new Accepted();
        await using var first = Listener.Open("127.0.0.1", 0, accepted.Handler);

        var inUse = Assert.Throws<SocketException>(() => Listener.Open("127.0.0.1", first.Port, accepted.Handler));
        Assert.Equal(SocketError.AddressAlreadyInUse, inUse.SocketErrorCode);
        Assert.Throws<FormatException>(() => Listener.Open("not-an-address", 0, accepted.Handler));
    }

    // 받기 루프가 기다리는 채로 닫아도 멈추지 않고(루프가 모두 끝난 뒤 돌아온다), 포트가 풀린다.
    [Fact]
    public async Task CloseWaitsForAcceptLoopsThenFreesPort()
    {
        for (var round = 0; round < 20; ++round)
        {
            using var accepted = new Accepted();
            var listener = Listener.Open("127.0.0.1", 0, accepted.Handler, 16);
            var port = listener.Port;
            await listener.DisposeAsync();
            await listener.DisposeAsync(); // 두 번 불러도 된다
            Assert.Empty(accepted.Sockets);

            await using var again = Listener.Open("127.0.0.1", port, accepted.Handler, 1); // 같은 포트를 다시 열 수 있다
        }
    }
}
