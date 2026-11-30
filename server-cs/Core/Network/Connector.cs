using System.Net;
using System.Net.Sockets;

namespace Network;

// 다른 서버에 먼저 연결한다(Gateway → World, World → Zone, BotServer → Gateway). C++ Network::Connector 와 같은 역할이다.
// 연결되면 스레드 풀에서 onConnected(Socket) 를 한 번 부르고, 서버는 받은 Socket 을 Session 에 넘긴다(Nagle 끔).
//
//     await using var connector = Connector.Start("127.0.0.1", 7000, socket => { ... });
//
// 처음 연결이 될 때까지 retryInterval(기본 2초)마다 다시 시도한다(서버를 띄우는 순서를 신경 쓰지 않게). 연결된 뒤 끊기면
// 다시 붙지 않는다: 다시 붙으면 등록·경로표 맞추기 같은 게임 절차가 따라와서 게임 쪽이 Connector 를 다시 Start 한다.
//
// C++ 과 다른 점(C# 답게)
//   - 연결 루프 하나(Socket.ConnectAsync → 실패하면 Task.Delay 뒤 다시). C++ 은 ConnectEx + Scheduler 로 다시 시도를
//     예약한다. C# 은 쉬는 동안 스레드를 잡지 않는 await 가 같은 역할이라 Scheduler 가 필요 없다.
//   - 실패는 예외다: 주소가 잘못되면 FormatException, 포트가 범위 밖이면 ArgumentOutOfRangeException.
//   - 멈추기는 await using / DisposeAsync. 연결 루프가 끝난 뒤 돌아온다(쉬는 중이면 바로 깨어 끝난다).
//
// onConnected 가 예외를 던지면 프로세스를 끝낸다(Listener 와 같은 규칙). onConnected 안에서 DisposeAsync 를 기다리면
// 자기 루프를 기다리게 된다(C++ 의 "onConnected 안에서 Stop 금지"와 같다).
public sealed class Connector : IAsyncDisposable
{
    private static readonly TimeSpan s_maxRetryInterval = TimeSpan.FromMilliseconds(uint.MaxValue - 1);

    private readonly CancellationTokenSource _closing = new();
    private readonly IPEndPoint _remote;
    private readonly Action<Socket> _onConnected;
    private readonly TimeSpan _retryInterval;
    private readonly Task _loop;
    private int _failedAttempts;
    private int _disposed;

    private Connector(IPEndPoint remote, Action<Socket> onConnected, TimeSpan retryInterval)
    {
        _remote = remote;
        _onConnected = onConnected;
        _retryInterval = retryInterval;
        _loop = ConnectLoop();
    }

    public static TimeSpan DefaultRetryInterval { get; } = TimeSpan.FromSeconds(2);

    // 실패한 연결 시도 수(상태 확인·시험용)
    public int FailedAttempts => Volatile.Read(ref _failedAttempts);

    // 연결을 걸고 돌아온다(기다리지 않는다). address 는 IPv4 문자열만(Listener 와 같다).
    public static Connector Start(string address, int port, Action<Socket> onConnected, TimeSpan? retryInterval = null)
    {
        ArgumentNullException.ThrowIfNull(onConnected);
        ArgumentOutOfRangeException.ThrowIfLessThan(port, 1);
        ArgumentOutOfRangeException.ThrowIfGreaterThan(port, IPEndPoint.MaxPort);
        var interval = retryInterval ?? DefaultRetryInterval;
        ArgumentOutOfRangeException.ThrowIfLessThanOrEqual(interval, TimeSpan.Zero);
        // Task.Delay 가 받는 상한. 넘으면 첫 실패 뒤 Delay 가 던져 루프가 죽는다(Codex 리뷰 R4)
        ArgumentOutOfRangeException.ThrowIfGreaterThan(interval, s_maxRetryInterval);
        var ip = IPAddress.Parse(address);
        // Parse 는 IPv6 도 받는다. IPv4 소켓에 IPv6 끝점을 넘기면 다시 시도 밖의 예외로 루프가 죽는다(Codex 리뷰 R3)
        if (ip.AddressFamily != AddressFamily.InterNetwork)
        {
            throw new ArgumentException($"not an IPv4 address: '{address}'", nameof(address));
        }
        return new Connector(new IPEndPoint(ip, port), onConnected, interval);
    }

    public async ValueTask DisposeAsync()
    {
        if (Interlocked.Exchange(ref _disposed, 1) == 0)
        {
            await _closing.CancelAsync().ConfigureAwait(false); // 걸어 둔 ConnectAsync·쉬는 Delay 가 취소된다
        }
        await _loop.ConfigureAwait(false);
        _closing.Dispose();
    }

    private async Task ConnectLoop()
    {
        await Task.Yield(); // 생성자 안에서 첫 ConnectAsync 를 돌리지 않고 스레드 풀로 넘긴다
        while (!_closing.IsCancellationRequested)
        {
            Socket? connected;
            try
            {
                connected = await TryConnect().ConfigureAwait(false);
            }
            catch (Exception ex) when (_closing.IsCancellationRequested &&
                                       ex is OperationCanceledException or SocketException or ObjectDisposedException)
            {
                return; // 멈추는 중
            }
            if (connected is null)
            {
                // 상대가 아직 안 떴음(거절) 등. 쉬었다가 새 소켓으로 다시 건다
                Interlocked.Increment(ref _failedAttempts);
                if (!await WaitBeforeRetry().ConfigureAwait(false))
                {
                    return; // 쉬는 사이 멈춤
                }
                continue;
            }
            Handle(connected);
            return;
        }
    }

    // 연결되면 그 소켓(넘긴다), 실패하면 null(소켓은 닫았다). 멈추는 중의 취소 예외는 그대로 나간다.
    private async Task<Socket?> TryConnect()
    {
        Socket? socket = new(AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp);
        try
        {
            await socket.ConnectAsync(_remote, _closing.Token).ConfigureAwait(false);
            socket.NoDelay = true;
            var connected = socket;
            socket = null; // 넘긴다: 아래 finally 가 닫지 않게
            return connected;
        }
        catch (SocketException) when (!_closing.IsCancellationRequested)
        {
            return null;
        }
        finally
        {
            socket?.Dispose();
        }
    }

    private async Task<bool> WaitBeforeRetry()
    {
        try
        {
            await Task.Delay(_retryInterval, _closing.Token).ConfigureAwait(false);
            return true;
        }
        catch (OperationCanceledException)
        {
            return false;
        }
    }

    private void Handle(Socket connected)
    {
        try
        {
            _onConnected(connected);
        }
        // 잡아서 계속하려는 것이 아니라 프로세스를 끝내려는 것이다(위 클래스 주석, Listener 와 같다).
#pragma warning disable CA1031 // 모든 예외를 잡지 마라
        catch (Exception ex)
#pragma warning restore CA1031
        {
            Environment.FailFast("Connector onConnected threw an exception", ex);
        }
    }
}
