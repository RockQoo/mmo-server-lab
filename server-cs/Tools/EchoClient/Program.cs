using System.Buffers;
using System.Buffers.Binary;
using System.Diagnostics;
using System.Globalization;
using System.Net;
using System.Net.Sockets;
using Metrics;
using Network;

// 에코 부하 클라이언트(C#). 연결 K개마다 패킷 D개를 띄워 두고(파이프라인), 에코가 돌아오면 그 연결이 다음 패킷을 보낸다.
// 본문 앞 8바이트에 보낸 시각(Stopwatch)을 넣어 왕복 지연을 잰다. 서버는 바이트를 그대로 돌려주기만 해서 어느 언어의
// 서버에도 붙는다. 측정 방식은 C++ EchoClient 와 같다.
//
//     EchoClient --port 7000 --connections 64 --depth 4 --size 64 --warmup 1 --seconds 3
//
// 지연 분포는 연결마다 자기 칸 배열에 넣고 끝에 합친다(한 연결의 이벤트는 한 번에 하나라 다툼이 없다. 공유 히스토그램은
// 기록마다 여러 스레드가 같은 칸을 Interlocked 로 고쳐 측정 대상에 없는 쓰기 다툼이 섞인다). 칸 나누기는
// Metrics.LatencyHistogram 과 같다(C++ 과 같은 칸).
var options = Options.Parse(args);
var connections = new Connection[options.Connections];
for (var i = 0; i < connections.Length; ++i)
{
#pragma warning disable CA2000 // 소켓은 Session.Start 로 넘어가고 Session 이 닫는다(NetworkStream ownsSocket)
    var socket = new Socket(AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp) { NoDelay = true };
#pragma warning restore CA2000
    await socket.ConnectAsync(new IPEndPoint(IPAddress.Loopback, options.Port)).ConfigureAwait(false);
    connections[i] = new Connection(options.Size);
    connections[i].Start(socket);
}
foreach (var connection in connections)
{
    for (var d = 0; d < options.Depth; ++d)
    {
        connection.SendNext();
    }
}

await Task.Delay(TimeSpan.FromSeconds(options.Warmup)).ConfigureAwait(false);
Connection.Phase = Connection.Measuring;
var started = Stopwatch.GetTimestamp();
await Task.Delay(TimeSpan.FromSeconds(options.Seconds)).ConfigureAwait(false);
Connection.Phase = Connection.Stopping;
var elapsed = Stopwatch.GetElapsedTime(started);

// 모두 끊고 OnDisconnected 가 올 때까지 기다린 뒤 읽는다. 그 전에는 스레드 풀의 OnPacket 이 아직 칸을 고칠 수 있다.
// OnDisconnected 는 한 연결의 마지막 이벤트다.
var done = new Task[connections.Length];
for (var i = 0; i < connections.Length; ++i)
{
    connections[i].Stop();
    done[i] = connections[i].Done;
}
try
{
    await Task.WhenAll(done).WaitAsync(TimeSpan.FromSeconds(5)).ConfigureAwait(false);
}
catch (TimeoutException)
{
    await Console.Error.WriteLineAsync("some connections did not disconnect within 5s: measurement discarded")
        .ConfigureAwait(false);
    return 1;
}

var buckets = new long[LatencyHistogram.BucketCount];
long echoes = 0;
var disconnected = 0;
foreach (var connection in connections)
{
    echoes += connection.Echoes;
    disconnected += connection.Disconnected ? 1 : 0;
    for (var b = 0; b < buckets.Length; ++b)
    {
        buckets[b] += connection.Buckets[b];
    }
}
Console.WriteLine(string.Create(CultureInfo.InvariantCulture,
    $"client=cs connections={options.Connections} depth={options.Depth} size={options.Size} " +
    $"echoesPerSec={echoes / elapsed.TotalSeconds:F0} p50us={Percentile(buckets, echoes, 0.50) / 1000.0:F1} " +
    $"p99us={Percentile(buckets, echoes, 0.99) / 1000.0:F1} disconnected={disconnected}"));
return 0;

// 칸에서 q 분위의 위쪽 경계(ns)
static long Percentile(long[] buckets, long total, double q)
{
    var target = (long)Math.Ceiling(total * q);
    long seen = 0;
    for (var b = 0; b < buckets.Length; ++b)
    {
        seen += buckets[b];
        if (seen >= target && target > 0)
        {
            return LatencyHistogram.UpperBoundOf(b);
        }
    }
    return 0;
}

internal sealed record Options(int Port, int Connections, int Depth, int Size, int Warmup, int Seconds)
{
    public static Options Parse(string[] args)
    {
        var values = new Dictionary<string, int>
        {
            ["--port"] = 7000,
            ["--connections"] = 64,
            ["--depth"] = 4,
            ["--size"] = 64,
            ["--warmup"] = 1,
            ["--seconds"] = 3,
        };
        for (var i = 0; i + 1 < args.Length; i += 2)
        {
            values[args[i]] = int.Parse(args[i + 1], CultureInfo.InvariantCulture);
        }
        var size = Math.Max(values["--size"], PacketHeader.HeaderSize + sizeof(long));
        if (size > PacketHeader.MaxPacketSize)
        {
            Console.Error.WriteLine($"--size must be at most {PacketHeader.MaxPacketSize} (packet header size is 16 bits)");
            Environment.Exit(1);
        }
        return new Options(values["--port"], values["--connections"], values["--depth"], size, values["--warmup"],
            values["--seconds"]);
    }
}

// 연결 하나. 이벤트는 한 번에 하나씩 오므로(Session 규칙) 측정 칸은 잠금 없이 고친다. 보낼 패킷(_packet)만은 처음
// depth 개를 보내는 메인 흐름과 에코를 받은 스레드 풀이 같이 쓰므로 _sendLock 으로 막는다(C++ 과 같다).
internal sealed class Connection : ISessionEvents
{
    public const int WarmingUp = 0;
    public const int Measuring = 1;
    public const int Stopping = 2;

    private static int s_phase = WarmingUp;
    private readonly Lock _sendLock = new();
    private readonly TaskCompletionSource _done = new(TaskCreationOptions.RunContinuationsAsynchronously);
    private readonly byte[] _packet;
    private Session? _session;

    public Connection(int size)
    {
        _packet = new byte[size];
        new PacketHeader((ushort)size, 0x0101).Write(_packet);
    }

    public static int Phase
    {
        get => Volatile.Read(ref s_phase);
        set => Volatile.Write(ref s_phase, value);
    }

    public long[] Buckets { get; } = new long[LatencyHistogram.BucketCount];
    public long Echoes { get; private set; }
    public bool Disconnected { get; private set; }

    // OnDisconnected 가 끝나면 완료(그 뒤로 이 연결의 칸을 고치는 이벤트는 없다)
    public Task Done => _done.Task;

    public void Start(Socket socket) => _session = Session.Start(socket, this);

    public void Stop() => _session?.Disconnect();

    // 본문 앞 8바이트에 지금 시각을 넣어 보낸다
    public void SendNext()
    {
        lock (_sendLock) // 시각 쓰기부터 Send 의 복사가 끝날 때까지
        {
            BinaryPrimitives.WriteInt64LittleEndian(_packet.AsSpan(PacketHeader.HeaderSize), Stopwatch.GetTimestamp());
            _session!.Send(_packet);
        }
    }

    public void OnPacket(Session session, PacketHeader header, ReadOnlySequence<byte> body)
    {
        Span<byte> stamp = stackalloc byte[sizeof(long)];
        body.Slice(0, sizeof(long)).CopyTo(stamp);
        var sent = BinaryPrimitives.ReadInt64LittleEndian(stamp);
        var phase = Phase;
        if (phase == Measuring)
        {
            var nanoseconds = (long)((Stopwatch.GetTimestamp() - sent) * (1_000_000_000.0 / Stopwatch.Frequency));
            ++Buckets[LatencyHistogram.BucketOf((ulong)Math.Max(0, nanoseconds))];
            ++Echoes;
        }
        if (phase != Stopping)
        {
            SendNext();
        }
    }

    public void OnDisconnected(Session session, DisconnectReason reason, SocketError socketError)
    {
        if (Phase != Stopping)
        {
            Disconnected = true;
        }
        _done.TrySetResult();
    }
}
