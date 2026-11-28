using System.Buffers.Binary;

namespace Network;

// 패킷 머리: [u16 크기][u16 ID], 리틀 엔디안 4바이트. C++ Network::PacketHeader 와 같은 바이트다.
//   Size  머리를 포함한 패킷 전체 바이트 수(4 ~ 65535). 본문이 없는 패킷은 4
//   Id    패킷 종류. 위 8비트 분류, 아래 8비트 번호. 0x80xx 이상은 서버끼리만 쓴다(docs/journal/codegen.html 후보)
public readonly record struct PacketHeader(ushort Size, ushort Id)
{
    public const int HeaderSize = 4;
    public const int MaxPacketSize = ushort.MaxValue;

    public static PacketHeader Read(ReadOnlySpan<byte> bytes) =>
        new(BinaryPrimitives.ReadUInt16LittleEndian(bytes), BinaryPrimitives.ReadUInt16LittleEndian(bytes[2..]));

    public void Write(Span<byte> destination)
    {
        BinaryPrimitives.WriteUInt16LittleEndian(destination, Size);
        BinaryPrimitives.WriteUInt16LittleEndian(destination[2..], Id);
    }
}
