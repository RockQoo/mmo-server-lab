using System.Net;
using System.Net.Sockets;

namespace Network;

// TCP 접속을 받는다. C++ Network::Listener 와 같은 역할이다. 접속이 오면 스레드 풀에서 onAccept(Socket) 를 부른다.
// 받기 루프(Socket.AcceptAsync)를 여러 개(pendingAccepts) 돌려 몰려오는 접속을 기다리지 않고 받는다(C++ 은 AcceptEx 여러 개).
// 받은 소켓은 Nagle 을 끈다(NoDelay, 게임은 지연이 중요하다).
//
// C++ 과 다른 점(C# 답게)
//   - IoEngine 이 없다: 완료 처리는 .NET 런타임(Windows 에서는 IOCP 스레드 풀)이 한다. 같은 코드가 Linux 에서도 돈다.
//   - 실패는 예외다: 주소가 잘못되면 FormatException, 포트를 못 쓰면 SocketException(AddressAlreadyInUse 등).
//   - 닫기는 await using / DisposeAsync. 받기 루프가 모두 끝난 뒤 돌아온다.
//
//     await using var listener = Listener.Open("0.0.0.0", 7000, socket => { ... });
//
// onAccept 는 여러 스레드에서 동시에 불릴 수 있다. 예외를 던지면 프로세스를 끝낸다(Lane 과 같은 규칙, Environment.FailFast).
public sealed class Listener : IAsyncDisposable
{
    // 소켓 고갈처럼 계속되는 받기 오류 뒤 쉬는 시간(바로 다시 하면 루프가 실패만 반복하며 CPU 를 태운다)
    private static readonly TimeSpan s_retryDelay = TimeSpan.FromMilliseconds(100);

    private readonly Socket _socket;
    private readonly Action<Socket> _onAccept;
    private readonly CancellationTokenSource _closing = new();
    private readonly Task[] _loops;
    private int _disposed;

    private Listener(Socket socket, Action<Socket> onAccept, int pendingAccepts)
    {
        _socket = socket;
        _onAccept = onAccept;
        Port = ((IPEndPoint)socket.LocalEndPoint!).Port;
        _loops = new Task[pendingAccepts];
        for (var i = 0; i < pendingAccepts; ++i)
        {
            _loops[i] = AcceptLoop();
        }
    }

    // address: IPv4 문자열("0.0.0.0" 모든 주소, "127.0.0.1" 이 PC 만). port 0 이면 OS 가 빈 포트를 고른다(Port).
    public static Listener Open(string address, int port, Action<Socket> onAccept, int pendingAccepts = 16)
    {
        ArgumentNullException.ThrowIfNull(onAccept);
        ArgumentOutOfRangeException.ThrowIfLessThan(pendingAccepts, 1);
        var endPoint = new IPEndPoint(IPAddress.Parse(address), port);
        var socket = new Socket(AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp);
        try
        {
            socket.Bind(endPoint);
            socket.Listen();
            return new Listener(socket, onAccept, pendingAccepts);
        }
        catch
        {
            socket.Dispose();
            throw;
        }
    }

    public int Port { get; }

    public async ValueTask DisposeAsync()
    {
        if (Interlocked.Exchange(ref _disposed, 1) == 0)
        {
            await _closing.CancelAsync().ConfigureAwait(false);
            _socket.Dispose(); // 기다리던 AcceptAsync 가 모두 취소된다
        }
        await Task.WhenAll(_loops).ConfigureAwait(false);
        _closing.Dispose();
    }

    private async Task AcceptLoop()
    {
        await Task.Yield(); // 생성자 안에서 첫 AcceptAsync 를 돌리지 않고 스레드 풀로 넘긴다
        while (!_closing.IsCancellationRequested)
        {
            Socket accepted;
            try
            {
                accepted = await _socket.AcceptAsync(_closing.Token).ConfigureAwait(false);
            }
            catch (Exception ex) when (_closing.IsCancellationRequested &&
                                       ex is OperationCanceledException or SocketException or ObjectDisposedException)
            {
                return; // 닫는 중
            }
            catch (SocketException ex) when (ex.SocketErrorCode is SocketError.ConnectionReset or SocketError.ConnectionAborted)
            {
                continue; // 접속 도중 상대가 끊음: 이 루프는 바로 다음 접속을 받는다(C++ 은 같은 칸에 다시 건다)
            }
            catch (SocketException)
            {
                // 그 밖(소켓 고갈 등)은 곧바로 또 실패하기 쉬워 잠깐 쉬고 다시 받는다
                if (!await WaitBeforeRetry().ConfigureAwait(false))
                {
                    return; // 쉬는 사이 닫힘
                }
                continue;
            }
            if (TrySetNoDelay(accepted))
            {
                Handle(accepted);
            }
        }
    }

    private async Task<bool> WaitBeforeRetry()
    {
        try
        {
            await Task.Delay(s_retryDelay, _closing.Token).ConfigureAwait(false);
            return true;
        }
        catch (OperationCanceledException)
        {
            return false;
        }
    }

    // 설정이 실패하면(그새 상대가 끊어 소켓이 깨짐) 그 소켓만 닫고 루프는 계속 받는다
    private static bool TrySetNoDelay(Socket accepted)
    {
        try
        {
            accepted.NoDelay = true;
            return true;
        }
        catch (SocketException)
        {
            accepted.Dispose();
            return false;
        }
    }

    private void Handle(Socket accepted)
    {
        try
        {
            _onAccept(accepted);
        }
        // 잡아서 계속하려는 것이 아니라 프로세스를 끝내려는 것이다(위 클래스 주석, Lane 과 같다).
#pragma warning disable CA1031 // 모든 예외를 잡지 마라
        catch (Exception ex)
#pragma warning restore CA1031
        {
            Environment.FailFast("Listener onAccept threw an exception", ex);
        }
    }
}
