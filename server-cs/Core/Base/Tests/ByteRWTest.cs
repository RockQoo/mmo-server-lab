using System.Buffers;

namespace Base.Tests;

// 실패 처리: 쓰기는 길이 초과·잘못된 UTF-16, 읽기는 모자란 데이터·거짓 길이·잘못된 UTF-8.
// 실패하면 표시를 남기고 이후 작업은 무시한다(C++ ByteRWTest와 같은 규칙).
public class ByteRWTest
{
    [Fact]
    public void StringLongerThanMaxCountFails()
    {
        var buffer = new ArrayBufferWriter<byte>();
        var writer = new ByteWriter(buffer);
        writer.Write(new string('a', ByteWriter.MaxCount + 1));
        writer.Write(1); // 실패 뒤 쓰기는 무시된다

        Assert.False(writer.IsValid);
        Assert.Equal(0, buffer.WrittenCount);
    }

    [Fact]
    public void StringAtMaxCountSucceeds()
    {
        var buffer = new ArrayBufferWriter<byte>();
        var writer = new ByteWriter(buffer);
        writer.Write(new string('a', ByteWriter.MaxCount));

        Assert.True(writer.IsValid);
        Assert.Equal(2 + ByteWriter.MaxCount, buffer.WrittenCount);
    }

    // 글자 수는 상한 이하여도 UTF-8 바이트 수가 넘으면 실패('가'는 3바이트).
    [Fact]
    public void StringOverMaxCountInUtf8BytesFails()
    {
        var writer = new ByteWriter(new ArrayBufferWriter<byte>());
        writer.Write(new string('가', ByteWriter.MaxCount / 3 + 1));

        Assert.False(writer.IsValid);
    }

    // 문자열은 실제 UTF-8 바이트 수만큼만 버퍼를 요청한다(글자당 3바이트로 잡으면 긴 ASCII에서 버퍼가 3배로 커진다).
    [Fact]
    public void StringRequestsExactSize()
    {
        var output = new SizeHintRecorder();
        var writer = new ByteWriter(output);
        writer.Write(new string('a', 30_000));

        Assert.True(writer.IsValid);
        Assert.Equal(2 + 30_000, output.MaxSizeHint);
    }

    // 짝이 없는 서로게이트는 U+FFFD로 바꿔 쓰지 않고 실패로 본다.
    [Fact]
    public void LoneSurrogateFails()
    {
        var writer = new ByteWriter(new ArrayBufferWriter<byte>());
        writer.Write("a\uD800b");

        Assert.False(writer.IsValid);
    }

    [Fact]
    public void ReadPastEndFails()
    {
        var reader = new ByteReader([1, 2, 3]);

        Assert.Equal(0, reader.Read<int>());
        Assert.False(reader.IsValid);
        Assert.Equal(0, reader.Read<byte>()); // 실패 뒤 읽기는 기본값
    }

    // 길이가 남은 바이트보다 크면(거짓 길이) 실패. 그 길이만큼 메모리를 잡지 않는다.
    [Fact]
    public void LengthLargerThanRemainingFails()
    {
        var reader = new ByteReader([0xff, 0xff, (byte)'a']);

        Assert.Equal("", reader.ReadString());
        Assert.False(reader.IsValid);
    }

    [Fact]
    public void InvalidUtf8Fails()
    {
        var reader = new ByteReader([2, 0, 0xc0, 0x80]); // overlong 인코딩

        Assert.Equal("", reader.ReadString());
        Assert.False(reader.IsValid);
    }

    // 0/1이 아닌 바이트도 bool로 읽으면 true(C++과 같다).
    [Fact]
    public void NonZeroByteReadsAsTrue()
    {
        var reader = new ByteReader([7]);

        Assert.True(reader.ReadBool());
        Assert.True(reader.IsValid);
    }

    // 개수가 상한(uint16)을 넘으면 실패, 이후 쓰기는 무시(C++ TooLong... 과 같은 규칙).
    [Fact]
    public void ContainerLongerThanMaxCountFails()
    {
        var buffer = new ArrayBufferWriter<byte>();
        var writer = new ByteWriter(buffer);
        writer.Write<int[], IntegerArrayCodec<int>>(new int[ByteWriter.MaxCount + 1]);
        writer.Write(1);

        Assert.False(writer.IsValid);
        Assert.Equal(0, buffer.WrittenCount);
    }

    // 거짓 개수: 개수는 크게, 데이터는 조금. 실패하고 빈 컨테이너를 돌려준다(통째 복사와 원소별 둘 다).
    [Fact]
    public void ContainerCountLargerThanDataFails()
    {
        byte[] data = [3, 0, 1, 0, 0, 0];  // int 3개라 했지만 4바이트뿐

        var bulk = new ByteReader(data);
        Assert.Empty(bulk.Read<int[], IntegerArrayCodec<int>>());
        Assert.False(bulk.IsValid);

        var each = new ByteReader(data);
        Assert.Empty(each.Read<List<int>, ListCodec<int, IntegerCodec<int>>>());
        Assert.False(each.IsValid);
    }

    // 정수 배열은 원소 크기까지 따져 거짓 개수를 막는다: long 3개(24바이트)라 했는데 데이터는 그보다 적다.
    // 개수(3) 자체는 남은 바이트(8) 이하라 1바이트 기준 검사로는 통과하던 경우다.
    [Fact]
    public void IntegerArrayCountTimesSizeLargerThanDataFails()
    {
        var reader = new ByteReader([3, 0, 1, 0, 0, 0, 0, 0, 0, 0]);

        Assert.Empty(reader.Read<long[], IntegerArrayCodec<long>>());
        Assert.False(reader.IsValid);
        Assert.Equal(2, reader.ReadPos); // 개수만 읽고 멈춘다(배열을 만들지 않음)
    }

    // 값이 있다(1)고 해 놓고 값이 없으면, 0 이나 "" 가 아니라 null 이다(C++ 처럼 실패한 optional 은 비운다).
    [Fact]
    public void NullableWithMissingValueReadsAsNull()
    {
        var value = new ByteReader([1]);
        Assert.Null(value.Read<int?, NullableCodec<int, IntegerCodec<int>>>());
        Assert.False(value.IsValid);

        var reference = new ByteReader([1, 5, 0]);
        Assert.Null(reference.Read<string?, NullableRefCodec<string, StringCodec>>());
        Assert.False(reference.IsValid);
    }

    // 리뷰 G16·R1-5(C++ NonBlittableSequenceDoesNotReserveMoreThanRemaining 과 같은 입력): 원소별로 읽는 컨테이너는 거짓 개수로
    // 남은 바이트보다 큰 메모리를 미리 잡지 않는다. 개수 1000(남은 바이트와 같아 ReadCount 는 통과) + 첫 원소 길이 65535(곧 실패).
    // 할당량은 이 스레드가 할당한 바이트(GC.GetAllocatedBytesForCurrentThread)로 잰다. 여유는 객체 머리·빈 컨테이너 몫이다.
    private const int FalseCount = 1000;
    private const int AllocationLimit = FalseCount + 512;

    [Fact]
    public void NonBlittableArrayDoesNotReserveMoreThanRemaining()
    {
        Assert.InRange(FailedReadAllocation<string[], ArrayCodec<string, StringCodec>>(), 0, AllocationLimit);
    }

    [Fact]
    public void NonBlittableListDoesNotReserveMoreThanRemaining()
    {
        Assert.InRange(FailedReadAllocation<List<string>, ListCodec<string, StringCodec>>(), 0, AllocationLimit);
    }

    [Fact]
    public void DictionaryDoesNotReserveMoreThanRemaining()
    {
        Assert.InRange(FailedReadAllocation<Dictionary<string, string>, DictionaryCodec<string, string, StringCodec, StringCodec>>(),
                       0, AllocationLimit);
    }

    // 원소 바이트가 원소 크기(참조 8B)보다 작아 처음 배열이 모자라도, 늘려 가며 끝까지 읽어 길이가 정확히 개수다(리뷰 R1-5).
    [Fact]
    public void NonBlittableArrayGrowsToExactCount()
    {
        string[] values = [.. Enumerable.Range(0, 100).Select(i => ((char)('a' + (i % 26))).ToString())];
        var buffer = new ArrayBufferWriter<byte>();
        var writer = new ByteWriter(buffer);
        writer.Write<string[], ArrayCodec<string, StringCodec>>(values);
        Assert.True(writer.IsValid);
        var reader = new ByteReader(buffer.WrittenSpan);
        var read = reader.Read<string[], ArrayCodec<string, StringCodec>>();
        Assert.True(reader.IsValid);
        Assert.Equal(values, read);
    }

    // 실패하는 읽기 한 번이 할당한 바이트. 처음 한 번은 버린다(정적 초기화 같은 한 번만 하는 할당).
    private static long FailedReadAllocation<T, TCodec>() where TCodec : IByteCodec<T>
    {
        var data = new byte[2 + FalseCount];
        data[0] = FalseCount & 0xFF;
        data[1] = FalseCount >> 8;
        data[2] = 0xFF;
        data[3] = 0xFF;
        var allocated = 0L;
        for (var i = 0; i < 2; i++)
        {
            var reader = new ByteReader(data);
            var before = GC.GetAllocatedBytesForCurrentThread();
            var value = reader.Read<T, TCodec>();
            allocated = GC.GetAllocatedBytesForCurrentThread() - before;
            Assert.False(reader.IsValid);
            GC.KeepAlive(value);
        }
        return allocated;
    }

    // GetSpan에 요청한 크기 중 가장 큰 값을 기록하는 버퍼.
    private sealed class SizeHintRecorder : IBufferWriter<byte>
    {
        private readonly ArrayBufferWriter<byte> _inner = new();

        public int MaxSizeHint { get; private set; }

        public void Advance(int count) => _inner.Advance(count);

        public Memory<byte> GetMemory(int sizeHint = 0)
        {
            MaxSizeHint = Math.Max(MaxSizeHint, sizeHint);
            return _inner.GetMemory(sizeHint);
        }

        public Span<byte> GetSpan(int sizeHint = 0)
        {
            MaxSizeHint = Math.Max(MaxSizeHint, sizeHint);
            return _inner.GetSpan(sizeHint);
        }
    }
}
