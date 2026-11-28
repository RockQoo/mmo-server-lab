using System.Buffers;

namespace Network;

public enum FrameStatus
{
    Packet,   // 패킷 하나가 다 왔다. Header, Body 가 채워진다
    NeedMore, // 머리 또는 본문이 아직 덜 왔다
    TooSmall, // 크기가 머리(4)보다 작다. 연결을 끊는다
    TooLarge, // 크기가 상한보다 크다. 연결을 끊는다
}

// NeedMore 라도 머리까지 왔으면 Header 가 채워진다. Body 는 Packet 일 때만, 넘긴 버퍼를 가리킨다(복사 없음).
public readonly record struct Frame(FrameStatus Status, PacketHeader Header, ReadOnlySequence<byte> Body);

// 받은 바이트 흐름에서 패킷을 하나씩 잘라 낸다. C++ Network::PacketFramer 와 같은 역할이다.
// C# 은 System.IO.Pipelines 의 PipeReader 가 넘기는 ReadOnlySequence<byte>(여러 조각일 수 있다)를 받는다.
// 상태가 없다: 다 오지 않은 바이트는 PipeReader 가 들고 있다(AdvanceTo 로 어디까지 썼는지 알린다).
//
//     var result = await reader.ReadAsync();
//     var buffer = result.Buffer;
//     while (true)
//     {
//         var frame = framer.Next(buffer);
//         if (frame.Status == FrameStatus.NeedMore) { break; }
//         if (frame.Status != FrameStatus.Packet) { /* 연결을 끊는다 */ }
//         Handle(frame.Header.Id, frame.Body);
//         buffer = buffer.Slice(frame.Header.Size);
//     }
//     reader.AdvanceTo(buffer.Start, buffer.End);   // 쓴 곳까지 버리고, 끝까지 봤다고 알린다
//
// 크기가 이상하면 본문이 다 오기를 기다리지 않고 바로 알린다(거짓 크기로 버퍼를 붙잡지 못하게).
public sealed class PacketFramer
{
    // maxPacketSize: 이 연결에서 받을 수 있는 가장 큰 패킷(머리 포함). 클라이언트 연결은 작게 둘 수 있다.
    public PacketFramer(int maxPacketSize = PacketHeader.MaxPacketSize)
    {
        ArgumentOutOfRangeException.ThrowIfLessThan(maxPacketSize, PacketHeader.HeaderSize);
        ArgumentOutOfRangeException.ThrowIfGreaterThan(maxPacketSize, PacketHeader.MaxPacketSize);
        MaxPacketSize = maxPacketSize;
    }

    public int MaxPacketSize { get; }

    // data 맨 앞에서 패킷 하나를 꺼낸다.
    public Frame Next(ReadOnlySequence<byte> data)
    {
        if (data.Length < PacketHeader.HeaderSize)
        {
            return new Frame(FrameStatus.NeedMore, default, default);
        }
        var header = ReadHeader(data);
        if (header.Size < PacketHeader.HeaderSize)
        {
            return new Frame(FrameStatus.TooSmall, header, default);
        }
        if (header.Size > MaxPacketSize)
        {
            return new Frame(FrameStatus.TooLarge, header, default);
        }
        if (data.Length < header.Size)
        {
            return new Frame(FrameStatus.NeedMore, header, default);
        }
        return new Frame(FrameStatus.Packet, header, data.Slice(PacketHeader.HeaderSize, header.Size - PacketHeader.HeaderSize));
    }

    // 머리 4바이트가 첫 조각에 다 있으면 바로 읽고, 조각 경계에 걸쳐 있으면 스택에 모아 읽는다.
    private static PacketHeader ReadHeader(ReadOnlySequence<byte> data)
    {
        var first = data.FirstSpan;
        if (first.Length >= PacketHeader.HeaderSize)
        {
            return PacketHeader.Read(first);
        }
        Span<byte> bytes = stackalloc byte[PacketHeader.HeaderSize];
        data.Slice(0, PacketHeader.HeaderSize).CopyTo(bytes);
        return PacketHeader.Read(bytes);
    }
}
