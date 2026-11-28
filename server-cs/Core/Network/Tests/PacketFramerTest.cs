using System.Buffers;
using System.Globalization;
using System.IO.Pipelines;

namespace Network.Tests;

// C++ PacketFramerTest 와 같은 내용, 같은 정답 파일(testdata/bytes/packets.hex).
// C# 은 실제 쓰임과 같게 Pipe 에 조각을 써 넣고 PipeReader 로 읽어 자른다. 여러 조각 ReadOnlySequence 도 따로 본다.
public class PacketFramerTest
{
    private static readonly (ushort Id, byte[] Body)[] s_expected = [(0x0201, [0x07, 0x00, 0x00, 0x00]), (0x0101, [])];

    // "fe ff # 주석" 형식의 줄을 바이트로 바꾼다(Base ByteFormatTest 와 같은 도우미).
    private static byte[] LoadHex(string name)
    {
        var path = Path.Combine(AppContext.BaseDirectory, "testdata", "bytes", name);
        return File.ReadLines(path)
            .Select(line => line.Split('#')[0])
            .SelectMany(line => line.Split(' ', StringSplitOptions.RemoveEmptyEntries))
            .Select(token => byte.Parse(token, NumberStyles.HexNumber, CultureInfo.InvariantCulture))
            .ToArray();
    }

    // 조각을 하나씩 Pipe 에 써 넣고, 그때마다 다 온 패킷을 꺼낸다(남은 바이트는 PipeReader 가 든다).
    private static async Task<List<(ushort Id, byte[] Body)>> FeedInChunks(byte[] stream, int chunk)
    {
        var pipe = new Pipe();
        var framer = new PacketFramer();
        var packets = new List<(ushort, byte[])>();
        for (var offset = 0; offset < stream.Length; offset += chunk)
        {
            await pipe.Writer.WriteAsync(stream.AsMemory(offset, Math.Min(chunk, stream.Length - offset)),
                TestContext.Current.CancellationToken);
            var result = await pipe.Reader.ReadAsync(TestContext.Current.CancellationToken);
            var buffer = result.Buffer;
            while (true)
            {
                var frame = framer.Next(buffer);
                if (frame.Status != FrameStatus.Packet)
                {
                    Assert.Equal(FrameStatus.NeedMore, frame.Status);
                    break;
                }
                packets.Add((frame.Header.Id, frame.Body.ToArray()));
                buffer = buffer.Slice(frame.Header.Size);
            }
            pipe.Reader.AdvanceTo(buffer.Start, buffer.End);
        }
        await pipe.Writer.CompleteAsync();
        var last = await pipe.Reader.ReadAsync(TestContext.Current.CancellationToken);
        Assert.True(last.Buffer.IsEmpty);
        return packets;
    }

    private static void AssertExpected(List<(ushort Id, byte[] Body)> packets)
    {
        Assert.Equal(s_expected.Length, packets.Count);
        for (var i = 0; i < s_expected.Length; ++i)
        {
            Assert.Equal(s_expected[i].Id, packets[i].Id);
            Assert.Equal(s_expected[i].Body, packets[i].Body);
        }
    }

    // 바이트 배열을 cut 위치마다 나눈 여러 조각 ReadOnlySequence(PipeReader 가 넘길 수 있는 모양)
    private sealed class Segment : ReadOnlySequenceSegment<byte>
    {
        public Segment(ReadOnlyMemory<byte> memory) => Memory = memory;

        public Segment Append(ReadOnlyMemory<byte> memory)
        {
            var next = new Segment(memory) { RunningIndex = RunningIndex + Memory.Length };
            Next = next;
            return next;
        }
    }

    private static ReadOnlySequence<byte> Split(byte[] bytes, int cut)
    {
        var first = new Segment(bytes.AsMemory(0, cut));
        var last = first.Append(bytes.AsMemory(cut));
        return new ReadOnlySequence<byte>(first, 0, last, last.Memory.Length);
    }

    private static ReadOnlySequence<byte> Seq(params byte[] bytes) => new(bytes);

    [Fact]
    public void HeaderWritesGoldenBytes()
    {
        var golden = LoadHex("packets.hex");
        var bytes = new byte[PacketHeader.HeaderSize];
        new PacketHeader(8, 0x0201).Write(bytes);
        Assert.Equal(golden.AsSpan(0, PacketHeader.HeaderSize).ToArray(), bytes);
        Assert.Equal(new PacketHeader(8, 0x0201), PacketHeader.Read(bytes));
    }

    [Fact]
    public async Task CutsTwoPacketsFromGoldenStream()
    {
        AssertExpected(await FeedInChunks(LoadHex("packets.hex"), 1024));
    }

    // 한 바이트씩, 두 바이트씩 ... 어떻게 쪼개져 와도 같은 패킷이 같은 순서로 나온다.
    [Fact]
    public async Task SameResultForEveryChunkSize()
    {
        var stream = LoadHex("packets.hex");
        for (var chunk = 1; chunk <= stream.Length; ++chunk)
        {
            AssertExpected(await FeedInChunks(stream, chunk));
        }
    }

    // 머리나 본문이 조각 경계에 걸쳐 있어도 같다(머리는 스택에 모아 읽는다).
    [Fact]
    public void SameResultForEverySegmentBoundary()
    {
        var stream = LoadHex("packets.hex");
        var framer = new PacketFramer();
        for (var cut = 1; cut < stream.Length; ++cut)
        {
            var buffer = Split(stream, cut);
            var packets = new List<(ushort, byte[])>();
            while (framer.Next(buffer) is { Status: FrameStatus.Packet } frame)
            {
                packets.Add((frame.Header.Id, frame.Body.ToArray()));
                buffer = buffer.Slice(frame.Header.Size);
            }
            Assert.True(buffer.IsEmpty);
            AssertExpected(packets);
        }
    }

    [Fact]
    public void NeedMoreUntilHeaderAndBodyArrive()
    {
        var framer = new PacketFramer();
        var stream = LoadHex("packets.hex");
        Assert.Equal(FrameStatus.NeedMore, framer.Next(Seq(stream[..3])).Status); // 머리도 덜 옴

        var partial = framer.Next(Seq(stream[..6])); // 머리는 왔고 본문이 덜 옴
        Assert.Equal(FrameStatus.NeedMore, partial.Status);
        Assert.Equal(new PacketHeader(8, 0x0201), partial.Header);
        Assert.True(partial.Body.IsEmpty);
    }

    [Fact]
    public void SizeSmallerThanHeaderFails()
    {
        var framer = new PacketFramer();
        Assert.Equal(FrameStatus.TooSmall, framer.Next(Seq(0x00, 0x00, 0x01, 0x01)).Status);
        Assert.Equal(FrameStatus.TooSmall, framer.Next(Seq(0x03, 0x00, 0x01, 0x01)).Status);
    }

    // 상한을 넘는 크기는 본문을 기다리지 않고 머리만 보고 바로 알린다.
    [Fact]
    public void SizeOverLimitFailsWithoutWaitingForBody()
    {
        var framer = new PacketFramer(1024);
        Assert.Equal(1024, framer.MaxPacketSize);
        Assert.Equal(FrameStatus.NeedMore, framer.Next(Seq(0x00, 0x04, 0x01, 0x01)).Status); // 1024 = 상한
        var tooLarge = framer.Next(Seq(0x01, 0x04, 0x01, 0x01)); // 1025
        Assert.Equal(FrameStatus.TooLarge, tooLarge.Status);
        Assert.Equal(1025, tooLarge.Header.Size);
        Assert.Throws<ArgumentOutOfRangeException>(() => new PacketFramer(3));
    }

    [Fact]
    public void MaxSizePacketFits()
    {
        var framer = new PacketFramer();
        var stream = new byte[PacketHeader.MaxPacketSize];
        new PacketHeader(PacketHeader.MaxPacketSize, 0x0102).Write(stream);
        var frame = framer.Next(Seq(stream));
        Assert.Equal(FrameStatus.Packet, frame.Status);
        Assert.Equal(PacketHeader.MaxPacketSize - PacketHeader.HeaderSize, frame.Body.Length);
    }
}
