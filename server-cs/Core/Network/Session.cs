using System.Buffers;
using System.Diagnostics;
using System.IO.Pipelines;
using System.Net.Sockets;

namespace Network;

public enum DisconnectReason
{
    None,         // 아직 끊기지 않았다(기본값)
    Closed,       // 상대가 연결을 닫았다
    Requested,    // 이쪽에서 Disconnect() 를 불렀다
    BadPacket,    // 패킷 크기가 이상하다(너무 작거나 상한보다 큼)
    Error,        // 소켓 오류(socketError 에 SocketError)
    SendOverflow, // 보낼 줄이 상한을 넘었다(상대가 받지 않는다)
    RecvOverflow, // 넘겼지만 처리되지 않은 받은 패킷이 상한을 넘었다(처리보다 빨리 보낸다)
}

// 서버가 구현한다. 모든 세션이 같은 객체를 쓴다. C++ SessionEvents 와 같은 역할(C# 관례대로 I 접두사).
public interface ISessionEvents
{
    // body 는 이 호출 안에서만 유효하다(PipeReader 버퍼를 가리킨다). 남기려면 복사하거나 역직렬화한다.
    void OnPacket(Session session, PacketHeader header, ReadOnlySequence<byte> body);

    void OnDisconnected(Session session, DisconnectReason reason, SocketError socketError);
}

// 연결 하나. 받은 바이트를 패킷으로 잘라 OnPacket 을 부르고, Send 로 패킷을 보내고, 끊기면 OnDisconnected 를 한 번 부른다.
// C++ Network::Session 과 같은 역할이다.
//
// C++ 과 다른 점(C# 답게)
//   - 수명은 GC 가 맡는다: 수신·송신 루프 Task 가 세션을 붙잡고 있어, 끊긴 완료가 지워진 메모리를 가리키는 일이 없다. 그래서
//     C# 은 세션 수명 R&D(performance.html 계획 I) 대상이 아니다.
//   - 수신은 System.IO.Pipelines: PipeReader 가 버퍼를 관리하고, 덜 온 바이트를 들고 있다(C++ 은 RecvBuffer).
//   - 송신도 Pipe: Send 가 Pipe.Writer 에 복사하고, 송신 루프가 Pipe.Reader 에서 쌓인 것을 꺼내 한 번에 보낸다(C++ 은 두 벡터
//     교체 + WSASend 하나). 버퍼는 Pipe 가 풀에서 빌린다.
//
//     var session = Session.Start(socket, events);
//     session.Send(packet);   // 머리까지 쓴 완성 패킷. 어느 스레드에서든
//     session.Disconnect();   // 어느 스레드에서든. 끊김은 OnDisconnected 로 알린다
//
// 한 세션의 이벤트는 한 번에 하나씩, 받은 순서대로 스레드 풀에서 돈다. 이벤트가 예외를 던지면 프로세스를 끝낸다(Lane 과 같은 규칙).
// 받기 루프는 전달만 한다(C++ 의 Network Lane 자리): OnPacket 은 PacketDispatcher 로, OnDisconnected 도 정리를 여기서 하지 않고
// 처리 함수와 같은 그룹 Lane(LaneFor(Id))에 넘긴다. 그래야 앞서 넘긴 패킷 처리 뒤에 정리가 돈다.
// Disconnect 는 바로 끊는다: 보낼 줄에 남은 것은 버린다(다 보내고 끊기는 나중에 추가).
public sealed class Session
{
    public const int DefaultMaxSendQueueBytes = 256 * 1024; // 패킷 최대(64KB)의 4배
    public const int DefaultMaxPendingRecvBytes = 256 * 1024; // PacketDispatcher 가 넘겼지만 처리되지 않은 받은 패킷 상한

    private static long s_nextId; // Id 를 매긴다

    private readonly ISessionEvents _events;
    private readonly PacketFramer _framer;
    private readonly Socket _socket;
    private readonly PipeReader _reader;
    // 상한은 아래 _queuedBytes 로 직접 센다. Pipe 의 상한(pauseWriterThreshold)을 쓰면 FlushAsync 가 기다리게 되어 Send 가
    // 동기 함수로 남을 수 없다.
    private readonly Pipe _sendPipe = new(new PipeOptions(pauseWriterThreshold: 0, resumeWriterThreshold: 0,
                                                          useSynchronizationContext: false));
    private readonly Lock _sendLock = new(); // _sendPipe.Writer 는 한 번에 하나만 쓴다
    private readonly int _maxSendQueueBytes;
    private readonly int _maxPendingRecvBytes;
    private long _pendingRecvBytes; // PacketDispatcher 가 넘겼지만 아직 처리되지 않은 바이트(Codex 리뷰)
    private long _queuedBytes; // Send 가 넣고 송신 루프가 아직 보내지 못한 바이트
    private int _disconnecting;
    private long _closeCause; // 처음 끊은 쪽: 아래 32비트 = 이유(None = 없음), 위 32비트 = SocketError

    private Session(Socket socket, ISessionEvents events, int maxPacketSize, int maxSendQueueBytes, int maxPendingRecvBytes)
    {
        _events = events;
        _framer = new PacketFramer(maxPacketSize);
        _socket = socket;
        _reader = PipeReader.Create(new NetworkStream(socket, ownsSocket: true));
        _maxSendQueueBytes = maxSendQueueBytes;
        _maxPendingRecvBytes = maxPendingRecvBytes;
    }

    // maxPacketSize: 이 연결의 최대 패킷(머리 포함). 클라이언트 연결은 작게 둘 수 있다.
    // maxSendQueueBytes: 보내지 못하고 쌓인 바이트 상한. 넘으면 SendOverflow 로 끊는다.
    // maxPendingRecvBytes: PacketDispatcher 가 그룹에 넘겼지만 아직 처리되지 않은 받은 패킷의 바이트 상한. 넘으면 RecvOverflow 로 끊는다.
    public static Session Start(Socket socket, ISessionEvents events, int maxPacketSize = PacketHeader.MaxPacketSize,
                                int maxSendQueueBytes = DefaultMaxSendQueueBytes,
                                int maxPendingRecvBytes = DefaultMaxPendingRecvBytes)
    {
        ArgumentNullException.ThrowIfNull(socket);
        ArgumentNullException.ThrowIfNull(events);
        var session = new Session(socket, events, maxPacketSize, maxSendQueueBytes, maxPendingRecvBytes);
        _ = session.ReceiveLoop(); // 루프 Task 가 세션을 붙잡는다. 예외는 루프 안에서 모두 처리한다
        _ = session.SendLoop();
        return session;
    }

    // 세션 번호. 프로세스 안에서 1 부터 차례로 매기고 다시 쓰지 않는다. 같은 세션의 일을 같은 Lane 으로 보내는 키, 로그에 쓴다.
    // C++ Session::Id 와 같다(C# 은 LaneGroup.LaneFor 가 long 을 받아 long).
    public long Id { get; } = Interlocked.Increment(ref s_nextId);

    public bool IsConnected => Volatile.Read(ref _disconnecting) == 0;

    // 연결을 끊는다. 기다리던 수신을 깨우고, 수신 루프가 OnDisconnected(Requested) 를 부른다.
    // 어느 스레드에서든(OnPacket 안에서도) 불러도 되고 두 번 불러도 된다.
    public void Disconnect() => Close(DisconnectReason.Requested, SocketError.Success);

    // 완성 패킷(머리 포함, 머리의 크기 = packet.Length)을 보낼 줄에 복사한다. 어느 스레드에서든(OnPacket 안에서도) 불러도 된다.
    // 끊겼거나 끊기는 중이면 false(보내지 않는다). 상한을 넘으면 SendOverflow 로 끊고 false.
    public bool Send(ReadOnlySpan<byte> packet)
    {
        if (packet.Length < PacketHeader.HeaderSize || PacketHeader.Read(packet).Size != packet.Length)
        {
            throw new ArgumentException("Send takes a complete packet (header size == packet.Length)", nameof(packet));
        }
        lock (_sendLock)
        {
            if (!IsConnected)
            {
                return false;
            }
            if (Interlocked.Read(ref _queuedBytes) + packet.Length <= _maxSendQueueBytes)
            {
                _sendPipe.Writer.Write(packet);
                Interlocked.Add(ref _queuedBytes, packet.Length);
                var flush = _sendPipe.Writer.FlushAsync(); // 상한을 껐으므로 기다리지 않고 바로 끝난다
                Debug.Assert(flush.IsCompletedSuccessfully, "send pipe flush must complete synchronously");
                _ = flush.Result;
                return true;
            }
        }
        Close(DisconnectReason.SendOverflow, SocketError.Success);
        return false;
    }

    // 끊긴 이유를 처음 한 번만 적고(먼저 끊은 쪽이 이긴다) 기다리던 수신·송신을 깨운다.
    // PacketDispatcher 만 쓴다. 넘기기 전에 bytes 를 더하고, 상한을 넘으면 RecvOverflow 로 끊고 false. 처리가 끝나면(또는 넘기지
    // 못하면) ReleaseRecv. 어느 스레드에서든.
    internal bool TryReserveRecv(int bytes)
    {
        if (Interlocked.Add(ref _pendingRecvBytes, bytes) > _maxPendingRecvBytes)
        {
            Interlocked.Add(ref _pendingRecvBytes, -bytes);
            Close(DisconnectReason.RecvOverflow, SocketError.Success);
            return false;
        }
        return true;
    }

    internal void ReleaseRecv(int bytes) => Interlocked.Add(ref _pendingRecvBytes, -bytes);

    private void Close(DisconnectReason reason, SocketError socketError)
    {
        Debug.Assert(reason != DisconnectReason.None, "close needs a reason");
        var cause = ((long)socketError << 32) | (uint)reason;
        Interlocked.CompareExchange(ref _closeCause, cause, 0);
        if (Interlocked.Exchange(ref _disconnecting, 1) == 0)
        {
            _reader.CancelPendingRead();
            _sendPipe.Reader.CancelPendingRead();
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
#pragma warning disable CA1031 // 모든 예외를 잡지 마라: 그 밖의 예외(소켓이 밖에서 닫힘 등)도 이 세션만 끊고 알린다
        catch (Exception)
#pragma warning restore CA1031
        {
            // 세션 하나의 예외는 그 세션만 책임진다(리뷰 G12). 서버는 계속 돈다. OnPacket 예외는 여기 오지 않는다(FailFast)
            reason = DisconnectReason.Error;
            error = SocketError.SocketError;
        }
        // 자기 이유도 Close 처럼 끊는 중 표시보다 먼저 적는다. 표시만 하고 적지 않으면, 이유를 읽기 전에 다른 스레드의
        // Disconnect 가 빈 칸에 Requested 를 적는다(리뷰 G48·R1-4, C++ Session::Finish 와 같다)
        Interlocked.CompareExchange(ref _closeCause, ((long)error << 32) | (uint)reason, 0);
        Interlocked.Exchange(ref _disconnecting, 1);
        if (Interlocked.Read(ref _closeCause) is var cause and not 0)
        {
            (reason, error) = ((DisconnectReason)(int)(cause & 0xFFFF_FFFF), (SocketError)(int)(cause >> 32));
        }
        lock (_sendLock)
        {
#pragma warning disable CA1849 // 동기 Complete: lock 안이라 await 할 수 없고, 메모리 Pipe 의 Complete 는 막지 않는다
            _sendPipe.Writer.Complete(); // 이 뒤로 Send 는 쓰지 않는다(IsConnected 가 false)
#pragma warning restore CA1849
        }
        _sendPipe.Reader.CancelPendingRead();
        // 스트림과 소켓을 닫는다(ownsSocket). 보내는 중이던 SendAsync 도 이것으로 깨어난다(C++ Finish 의 CancelIoEx 역할)
        await _reader.CompleteAsync().ConfigureAwait(false);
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
                return DisconnectReason.Requested; // OnPacket 안에서 끊김: 남은 패킷은 버린다
            }
        }
    }

    // 보낼 줄에 쌓인 것을 꺼내 보낸다. 끊기면 끝난다(OnDisconnected 는 수신 루프가 부른다).
    private async Task SendLoop()
    {
        var reader = _sendPipe.Reader;
        try
        {
            while (true)
            {
                var result = await reader.ReadAsync().ConfigureAwait(false);
                if (result.IsCanceled || !IsConnected)
                {
                    break;
                }
                var buffer = result.Buffer;
                foreach (var segment in buffer)
                {
                    var rest = segment;
                    while (!rest.IsEmpty) // 일부만 보냈으면 남은 것을 다시 보낸다
                    {
                        var sent = await _socket.SendAsync(rest, SocketFlags.None).ConfigureAwait(false);
                        // 보낸 만큼 바로 뺀다. 묶음이 다 나갈 때 한꺼번에 빼면 이미 보낸 바이트가 상한에 남아 끊긴다
                        Interlocked.Add(ref _queuedBytes, -sent);
                        rest = rest[sent..];
                    }
                }
                reader.AdvanceTo(buffer.End);
                if (result.IsCompleted)
                {
                    break;
                }
            }
        }
        catch (SocketException ex)
        {
            Close(DisconnectReason.Error, ex.SocketErrorCode); // 끊는 중이면 이유는 이미 적혀 있다
        }
        catch (ObjectDisposedException)
        {
            // 수신 루프가 소켓을 닫았다(끊는 중)
        }
#pragma warning disable CA1031 // 모든 예외를 잡지 마라: 그 밖의 예외도 이 세션만 끊는다(리뷰 G12, 수신 루프와 같다)
        catch (Exception)
#pragma warning restore CA1031
        {
            Close(DisconnectReason.Error, SocketError.SocketError);
        }
        await reader.CompleteAsync().ConfigureAwait(false);
    }
}
