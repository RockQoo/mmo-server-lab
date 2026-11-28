using System.Buffers;
using System.IO.Pipelines;
using System.Net.Sockets;

namespace Network;

public enum DisconnectReason
{
    Closed,    // 상대가 연결을 닫았다
    Requested, // 이쪽에서 Disconnect() 를 불렀다
    BadPacket, // 패킷 크기가 이상하다(너무 작거나 상한보다 큼)
    Error,     // 소켓 오류(socketError 에 SocketError)
}

// 서버가 구현한다. 모든 세션이 같은 객체를 쓴다. C++ SessionEvents 와 같은 역할(C# 관례대로 I 접두사).
public interface ISessionEvents
{
    // body 는 이 호출 안에서만 유효하다(PipeReader 버퍼를 가리킨다). 남기려면 복사하거나 역직렬화한다.
    void OnPacket(Session session, PacketHeader header, ReadOnlySequence<byte> body);

    void OnDisconnected(Session session, DisconnectReason reason, SocketError socketError);
}

// 연결 하나. 받은 바이트를 패킷으로 잘라 OnPacket 을 부르고, 끊기면 OnDisconnected 를 한 번 부른다. C++ Network::Session 과
// 같은 역할이다(지금은 수신만).
//
// C++ 과 다른 점(C# 답게)
//   - 수명은 GC 가 맡는다: 수신 루프 Task 가 세션을 붙잡고 있어, 끊긴 완료가 지워진 메모리를 가리키는 일이 없다. 그래서 C# 은
//     세션 수명 R&D(performance.html 계획 I) 대상이 아니다. "끊긴 세션에 보내기"는 IsConnected 로 막는다(송신 조각).
//   - 수신은 System.IO.Pipelines: PipeReader 가 버퍼를 관리하고, 덜 온 바이트를 들고 있다(C++ 은 RecvBuffer).
//
//     var session = Session.Start(socket, events);
//     session.Disconnect();   // 어느 스레드에서든. 끊김은 OnDisconnected 로 알린다
//
// 한 세션의 이벤트는 한 번에 하나씩, 받은 순서대로 스레드 풀에서 돈다. 이벤트가 예외를 던지면 프로세스를 끝낸다(Lane 과 같은 규칙).
public sealed class Session
{
    private readonly ISessionEvents _events;
    private readonly PacketFramer _framer;
    private readonly PipeReader _reader;
    private int _disconnecting;
    private int _requested;

    private Session(Socket socket, ISessionEvents events, int maxPacketSize)
    {
        _events = events;
        _framer = new PacketFramer(maxPacketSize);
        _reader = PipeReader.Create(new NetworkStream(socket, ownsSocket: true));
    }

    // maxPacketSize: 이 연결의 최대 패킷(머리 포함). 클라이언트 연결은 작게 둘 수 있다.
    public static Session Start(Socket socket, ISessionEvents events, int maxPacketSize = PacketHeader.MaxPacketSize)
    {
        ArgumentNullException.ThrowIfNull(socket);
        ArgumentNullException.ThrowIfNull(events);
        var session = new Session(socket, events, maxPacketSize);
        _ = session.ReceiveLoop(); // 루프 Task 가 세션을 붙잡는다. 예외는 루프 안에서 모두 처리한다
        return session;
    }

    public bool IsConnected => Volatile.Read(ref _disconnecting) == 0;

    // 연결을 끊는다. 기다리던 수신을 깨우고, 수신 루프가 OnDisconnected(Requested) 를 부른다.
    // 어느 스레드에서든(OnPacket 안에서도) 불러도 되고 두 번 불러도 된다.
    public void Disconnect()
    {
        Volatile.Write(ref _requested, 1);
        if (Interlocked.Exchange(ref _disconnecting, 1) == 0)
        {
            _reader.CancelPendingRead();
        }
    }

    private async Task ReceiveLoop()
    {
        var reason = DisconnectReason.Closed;
        var error = SocketError.Success;
        try
        {
            reason = await ReadPackets().ConfigureAwait(false);
        }
        catch (IOException ex) when (ex.InnerException is SocketException socketError)
        {
            reason = DisconnectReason.Error;
            error = socketError.SocketErrorCode;
        }
        catch (SocketException ex)
        {
            reason = DisconnectReason.Error;
            error = ex.SocketErrorCode;
        }
        Interlocked.Exchange(ref _disconnecting, 1);
        if (Volatile.Read(ref _requested) == 1)
        {
            (reason, error) = (DisconnectReason.Requested, SocketError.Success);
        }
        await _reader.CompleteAsync().ConfigureAwait(false); // 스트림과 소켓을 닫는다(ownsSocket)
        try
        {
            _events.OnDisconnected(this, reason, error);
        }
#pragma warning disable CA1031 // 모든 예외를 잡지 마라: 잡아서 계속하려는 것이 아니라 프로세스를 끝내려는 것이다
        catch (Exception ex)
#pragma warning restore CA1031
        {
            Environment.FailFast("Session.OnDisconnected threw an exception", ex);
        }
    }

    // 끊길 때까지 받는다. 끊긴 이유를 돌려준다.
    private async Task<DisconnectReason> ReadPackets()
    {
        while (true)
        {
            var result = await _reader.ReadAsync().ConfigureAwait(false);
            if (result.IsCanceled || !IsConnected)
            {
                return DisconnectReason.Requested;
            }
            var buffer = result.Buffer;
            var status = DispatchPackets(ref buffer);
            _reader.AdvanceTo(buffer.Start, buffer.End);
            if (status is { } stopped)
            {
                return stopped;
            }
            if (result.IsCompleted)
            {
                return DisconnectReason.Closed; // 상대가 닫았다
            }
        }
    }

    // 다 온 패킷을 모두 넘기고 buffer 를 쓴 만큼 줄인다. 계속 받으면 null, 끊어야 하면 그 이유.
    private DisconnectReason? DispatchPackets(ref ReadOnlySequence<byte> buffer)
    {
        while (true)
        {
            var frame = _framer.Next(buffer);
            if (frame.Status == FrameStatus.NeedMore)
            {
                return null;
            }
            if (frame.Status != FrameStatus.Packet)
            {
                return DisconnectReason.BadPacket;
            }
            // 람다로 감싸지 않는다: 패킷마다 클로저가 할당된다(performance.html 사례 9)
            try
            {
                _events.OnPacket(this, frame.Header, frame.Body);
            }
#pragma warning disable CA1031 // 모든 예외를 잡지 마라: 잡아서 계속하려는 것이 아니라 프로세스를 끝내려는 것이다
            catch (Exception ex)
#pragma warning restore CA1031
            {
                Environment.FailFast("Session.OnPacket threw an exception", ex);
            }
            buffer = buffer.Slice(frame.Header.Size);
            if (!IsConnected)
            {
                return DisconnectReason.Requested; // OnPacket 안에서 Disconnect: 남은 패킷은 버린다
            }
        }
    }
}
