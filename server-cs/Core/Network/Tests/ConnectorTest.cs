using System.Diagnostics;
using System.Collections.Concurrent;
using System.Net.Sockets;

namespace Network.Tests;

// C++ ConnectorTest 와 같은 내용. 닫힌 포트에 연결하면 Windows 는 거절을 받고도 SYN 을 몇 번 더 보내 실패가 약 2초 뒤에 온다.
public class ConnectorTest
{
    // 받은(또는 연결된) 소켓을 모아 둔다. 핸들러는 스레드 풀에서 불린다.
    private sealed class Sockets : IDisposable
    {
        public ConcurrentQueue<Socket> Queue { get; } = new();

        public void Handler(Socket socket) => Queue.Enqueue(socket);

        public void Dispose()
        {
            foreach (var socket in Queue)
            {
                socket.Dispose();
            }
        }
    }

    // 조건이 참이 될 때까지 기다린다(최대 10초). 참이 되면 true.
    private static async Task<bool> WaitUntil(Func<bool> condition)
    {
        var start = Stopwatch.GetTimestamp(); // 단조 시계: 시스템 시각이 바뀌어도 기한이 흔들리지 않는다
        while (!condition())
        {
            if (Stopwatch.GetElapsedTime(start) > TimeSpan.FromSeconds(10))
            {
                return false;
            }
            await Task.Delay(5, TestContext.Current.CancellationToken);
        }
        return true;
    }

    // 지금 비어 있는 포트 하나(잠깐 열었다 닫는다)
    private static async Task<int> FreePort()
    {
        await using var listener = Listener.Open("127.0.0.1", 0, socket => socket.Dispose());
        return listener.Port;
    }

    [Fact]
    public async Task ConnectsToListener()
    {
        using var accepted = new Sockets();
        using var connected = new Sockets();
        await using var listener = Listener.Open("127.0.0.1", 0, accepted.Handler);
        await using var connector = Connector.Start("127.0.0.1", listener.Port, connected.Handler);

        Assert.True(await WaitUntil(() => connected.Queue.Count == 1 && accepted.Queue.Count == 1));
        Assert.Equal(0, connector.FailedAttempts);
        Assert.All(connected.Queue, socket =>
        {
            Assert.True(socket.Connected);
            Assert.True(socket.NoDelay);
        });
    }

    // 상대가 아직 안 떠 있으면 실패하고 다시 시도하다가, 열리면 붙는다(서버를 띄우는 순서를 신경 쓰지 않게)
    [Fact]
    public async Task RetriesUntilListenerOpens()
    {
        var port = await FreePort();
        using var connected = new Sockets();
        await using var connector = Connector.Start("127.0.0.1", port, connected.Handler, TimeSpan.FromMilliseconds(50));
        Assert.True(await WaitUntil(() => connector.FailedAttempts >= 1));
        Assert.Empty(connected.Queue);

        using var accepted = new Sockets();
        await using var listener = Listener.Open("127.0.0.1", port, accepted.Handler);
        Assert.True(await WaitUntil(() => connected.Queue.Count == 1 && accepted.Queue.Count == 1));
    }

    // 다시 시도하는 중에 멈추면 돌아오고, 그 뒤로 연결하지 않는다
    [Fact]
    public async Task DisposeWhileRetryingReturns()
    {
        var port = await FreePort();
        using var connected = new Sockets();
        var connector = Connector.Start("127.0.0.1", port, connected.Handler, TimeSpan.FromMilliseconds(50));
        Assert.True(await WaitUntil(() => connector.FailedAttempts >= 1));
        await connector.DisposeAsync();
        var attempts = connector.FailedAttempts;

        using var accepted = new Sockets();
        await using var listener = Listener.Open("127.0.0.1", port, accepted.Handler);
        await Task.Delay(200, TestContext.Current.CancellationToken); // 다시 시도 간격(50ms)의 4배
        Assert.Empty(connected.Queue);
        Assert.Empty(accepted.Queue);
        Assert.Equal(attempts, connector.FailedAttempts);
        await connector.DisposeAsync(); // 두 번 불러도 된다
    }

    [Fact]
    public void RejectsInvalidAddressAndPort()
    {
        Assert.Throws<FormatException>(() => Connector.Start("not-an-ip", 7000, socket => socket.Dispose()));
        Assert.Throws<ArgumentOutOfRangeException>(() => Connector.Start("127.0.0.1", 0, socket => socket.Dispose()));
        Assert.Throws<ArgumentOutOfRangeException>(
            () => Connector.Start("127.0.0.1", 7000, socket => socket.Dispose(), TimeSpan.Zero));
        Assert.Throws<ArgumentOutOfRangeException>(
            () => Connector.Start("127.0.0.1", 7000, socket => socket.Dispose(), TimeSpan.FromDays(50))); // R4
        Assert.Throws<ArgumentException>(() => Connector.Start("::1", 7000, socket => socket.Dispose())); // R3
    }
}
