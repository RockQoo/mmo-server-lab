#include "Network/SessionPool.h"

#include <atomic>
#include <format>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "Network/RecvBuffer.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <WinSock2.h> // Windows.h 보다 먼저

#include <Windows.h>

namespace Network
{
    namespace
    {
        OVERLAPPED* ToOverlapped(IoOperation& operation)
        {
            return reinterpret_cast<OVERLAPPED*>(operation.overlapped.data());
        }

        // closeCause: 아래 8비트 = 이유(None = 아직 없음), 위 32비트 = OS 오류(A안 Session 과 같다)
        constexpr uint64_t EncodeCause(const DisconnectReason reason, const uint32_t osError) noexcept
        {
            return uint64_t{static_cast<uint8_t>(reason)} | (uint64_t{osError} << 32);
        }
    } // namespace

    // 연결 하나의 내용. 슬롯을 다시 쓸 때 Release 가 비운다. 핀을 쥔 쪽만 만진다.
    struct SessionPool::Slot
    {
        Slot() = default;
        ~Slot() = default;
        Slot(const Slot&) = delete;
        Slot& operator=(const Slot&) = delete;
        Slot(Slot&&) = delete;
        Slot& operator=(Slot&&) = delete;

        SessionPool* pool{};
        SessionHandle handle{}; // 지금 연결의 핸들(Add 가 정하고 Release 전까지 안 바뀐다)
        Socket socket{};
        std::unique_ptr<RecvBuffer> recv{}; // 슬롯을 처음 쓸 때 만들고, 다시 쓸 때는 비워서 그대로 쓴다
        IoOperation recvOperation{};
        std::atomic<uint64_t> closeCause{}; // 처음 끊은 쪽의 이유(CloseSlot)

        // 송신(A안 Session 과 같다). sendMutex 가 sendQueue·sendPosted 를 지킨다.
        // sending·sendOffset 은 걸린 송신만 만진다.
        std::mutex sendMutex;
        std::vector<std::byte> sendQueue; // Send 가 쌓는 곳
        std::vector<std::byte> sending;   // 보내는 중(완료되면 sendQueue 와 바꾼다)
        std::size_t sendOffset{};
        bool sendPosted{};
        IoOperation sendOperation{};
    };

    SessionPool::SessionPool(IoEngine& engine, SessionPoolEvents& events, const uint32_t maxSessions,
                             const std::size_t maxPacketSize, const std::size_t maxSendQueueBytes)
        : _engine{engine}, _events{events}, _framer{maxPacketSize}, _maxPacketSize{maxPacketSize},
          _maxSendQueueBytes{maxSendQueueBytes}, _table{maxSessions}, _slots{std::make_unique<Slot[]>(maxSessions)}
    {
        for (auto index = uint32_t{}; index < maxSessions; ++index)
        {
            auto& slot = _slots[index];
            slot.pool = this;
            slot.recvOperation = IoOperation(&OnRecv, &slot);
            slot.sendOperation = IoOperation(&OnSend, &slot);
        }
    }

    SessionPool::~SessionPool()
    {
        for (auto index = uint32_t{}; index < _table.Capacity(); ++index)
        {
            if (const auto handle = _table.OpenHandleAt(index); !handle.IsEmpty())
            {
                Disconnect(handle);
            }
        }
        if (_engine.IsStopped())
        {
            return; // 완료가 더는 오지 않는다(Listener::Close 와 같은 규칙)
        }
        std::unique_lock lock{_idleMutex};
        _idle.wait(lock, [this] { return _table.FreeCount() == _table.Capacity(); });
    }

    std::expected<SessionHandle, std::string> SessionPool::Add(Socket socket)
    {
        if (!socket.IsValid())
        {
            return std::unexpected(std::string{"invalid socket"});
        }
        const auto acquired = _table.Acquire(); // 핀 1개(시작하는 쪽 몫). 첫 수신이 이어받는다
        if (!acquired)
        {
            return std::unexpected(std::format("session pool is full ({})", _table.Capacity())); // socket 이 닫힌다
        }
        auto& slot = _slots[acquired->index];
        slot.handle = *acquired;
        const auto native = reinterpret_cast<HANDLE>(socket.Native()); // NOLINT(performance-no-int-to-ptr)
        if (CreateIoCompletionPort(native, reinterpret_cast<HANDLE>(_engine.NativeHandle()), 0, 0) == nullptr)
        {
            const auto error = GetLastError();
            (void)_table.Close(*acquired);       // 끊는 핀 +1
            (void)_table.Unpin(acquired->index); // 끊는 핀 -1(마지막 아님: 시작 핀이 남았다)
            UnpinSlot(slot);                     // 시작 핀: 마지막이라 바로 다시 쓸 수 있게 된다
            return std::unexpected(std::format("CreateIoCompletionPort(session) failed ({})", error));
        }
        slot.socket = std::move(socket);
        slot.closeCause.store(0, std::memory_order_relaxed);
        if (!slot.recv)
        {
            slot.recv = std::make_unique<RecvBuffer>(_maxPacketSize);
        }
        if (!PostRecv(slot))
        {
            const auto error = WSAGetLastError();
            (void)_table.Close(*acquired);
            (void)_table.Unpin(acquired->index);
            UnpinSlot(slot);
            return std::unexpected(std::format("first WSARecv failed (WSA {})", error));
        }
        return *acquired;
    }

    bool SessionPool::Disconnect(const SessionHandle handle) noexcept
    {
        return CloseSlot(handle, DisconnectReason::Requested, 0);
    }

    bool SessionPool::CloseSlot(const SessionHandle handle, const DisconnectReason reason,
                                const uint32_t osError) noexcept
    {
        if (!_table.Close(handle)) // 옛 핸들이거나 이미 끊는 중. 성공하면 핀 하나를 쥐어 슬롯이 넘어가지 않는다
        {
            return false;
        }
        auto& slot = _slots[handle.index];
        auto none = uint64_t{0};
        slot.closeCause.compare_exchange_strong(none, EncodeCause(reason, osError), std::memory_order_acq_rel);
        // 걸어 둔 수신·송신을 취소한다 → 오류로 완료 → OnRecv 가 Finish(A안과 같다). 소켓은 다시 쓸 때 닫는다.
        CancelIoEx(reinterpret_cast<HANDLE>(slot.socket.Native()), nullptr); // NOLINT(performance-no-int-to-ptr)
        UnpinSlot(slot);
        return true;
    }

    bool SessionPool::Send(const SessionHandle handle, const std::span<const std::byte> packet)
    {
        ASSERT(packet.size() >= PacketHeaderSize &&
                   ReadPacketHeader(packet.first<PacketHeaderSize>()).size == packet.size(),
               "Send 는 머리까지 쓴 완성 패킷을 받는다(머리의 크기 = packet.size())");
        if (!_table.TryPin(handle)) // 부르는 동안 쥐는 핀: 보내는 중에 자리가 다른 연결로 넘어가지 않는다
        {
            return false;
        }
        auto& slot = _slots[handle.index];
        auto overflow = false;
        auto post = false;
        {
            const std::scoped_lock lock{slot.sendMutex};
            if (slot.sendQueue.size() + packet.size() > _maxSendQueueBytes)
            {
                overflow = true;
            }
            else
            {
                slot.sendQueue.insert(slot.sendQueue.end(), packet.begin(), packet.end());
                if (!slot.sendPosted)
                {
                    slot.sendPosted = true;
                    std::swap(slot.sendQueue, slot.sending); // sending 은 비어 있었다(걸린 송신이 없으므로)
                    post = true;
                }
            }
        }
        if (overflow)
        {
            CloseSlot(handle, DisconnectReason::SendOverflow, 0);
            UnpinSlot(slot);
            return false;
        }
        if (!post)
        {
            UnpinSlot(slot); // 걸린 송신이 끝나면 같이 보낸다
            return true;
        }
        if (!PostSend(slot)) // 걸리면 부르는 동안 쥔 핀을 송신이 이어받는다
        {
            CloseSlot(handle, DisconnectReason::Error, static_cast<uint32_t>(WSAGetLastError()));
            UnpinSlot(slot);
        }
        return true; // 줄에는 넣었다(송신 실패로 끊기면 OnDisconnected 로 알린다)
    }

    std::size_t SessionPool::UsedCount()
    {
        return _table.Capacity() - _table.FreeCount();
    }

    // 첫 수신은 Add 의 시작 핀을, 다음 수신은 수신 완료가 쥐고 있던 핀을 이어받는다(수신이 걸려 있는 동안 핀 1개).
    bool SessionPool::PostRecv(Slot& slot)
    {
        const auto writable = slot.recv->Writable();
        DEBUG_ASSERT(!writable.empty(), "수신 버퍼가 가득 찼다(버퍼 크기 >= 최대 패킷이면 생기지 않는다)");
        slot.recvOperation.ResetOverlapped();
        WSABUF buffer{.len = static_cast<ULONG>(writable.size()), .buf = reinterpret_cast<char*>(writable.data())};
        DWORD flags{};
        if (WSARecv(static_cast<SOCKET>(slot.socket.Native()), &buffer, 1, nullptr, &flags,
                    ToOverlapped(slot.recvOperation), nullptr) == SOCKET_ERROR &&
            WSAGetLastError() != WSA_IO_PENDING)
        {
            return false;
        }
        // 걸기 전에 Disconnect 가 끼어들었으면 그 CancelIoEx 는 취소할 것이 없었다. 다시 취소한다(A안과 같다).
        if (!_table.IsOpen(slot.handle))
        {
            CancelIoEx(reinterpret_cast<HANDLE>(slot.socket.Native()), nullptr); // NOLINT(performance-no-int-to-ptr)
        }
        return true;
    }

    void SessionPool::OnRecv(IoOperation& operation, const uint32_t bytes, const uint32_t error)
    {
        auto& slot = *static_cast<Slot*>(operation.owner);
        auto& pool = *slot.pool;
        // 이 완료는 수신 핀을 쥐고 있다. 다시 걸면 그 수신이 이어받고, 끝내면 Finish 가 놓는다.
        if (!pool._table.IsOpen(slot.handle))
        {
            pool.Finish(slot, DisconnectReason::Requested, 0); // 실제 이유는 Disconnect 가 적어 두었다
            return;
        }
        if (error != 0)
        {
            pool.Finish(slot, DisconnectReason::Error, error);
            return;
        }
        if (bytes == 0)
        {
            pool.Finish(slot, DisconnectReason::Closed, 0); // 상대가 정상적으로 닫았다
            return;
        }

        auto& recv = *slot.recv;
        recv.Commit(bytes);
        for (;;)
        {
            const auto frame = pool._framer.Next(recv.Readable());
            if (frame.status == FrameStatus::NeedMore)
            {
                break;
            }
            if (frame.status != FrameStatus::Packet)
            {
                pool.Finish(slot, DisconnectReason::BadPacket, 0);
                return;
            }
            pool._events.OnPacket(slot.handle, frame.header, frame.body);
            recv.Consume(frame.header.size);
            if (!pool._table.IsOpen(slot.handle))
            {
                pool.Finish(slot, DisconnectReason::Requested, 0); // OnPacket 안에서 끊김: 남은 패킷은 버린다
                return;
            }
        }
        recv.Compact();
        if (!pool.PostRecv(slot))
        {
            pool.Finish(slot, DisconnectReason::Error, static_cast<uint32_t>(WSAGetLastError()));
        }
    }

    // 수신 완료에서만 부른다(수신은 하나만 걸려 있어 한 번만 불린다). 수신 핀을 쥔 채로 들어온다.
    void SessionPool::Finish(Slot& slot, const DisconnectReason reason, const uint32_t osError)
    {
        const auto handle = slot.handle;
        const auto closedHere = _table.Close(handle); // 상대가 닫았거나 오류: 여기서 끊는 중으로(핀 하나 더)
        if (closedHere)
        {
            // 걸린 송신이 남아 있으면 취소한다(상대가 받지 않으면 송신 핀이 풀리지 않아 자리가 다시 쓰이지 않는다)
            CancelIoEx(reinterpret_cast<HANDLE>(slot.socket.Native()), nullptr); // NOLINT(performance-no-int-to-ptr)
        }
        auto actual = reason;
        auto actualError = osError;
        if (const auto cause = slot.closeCause.load(std::memory_order_acquire); cause != 0)
        {
            actual = static_cast<DisconnectReason>(static_cast<uint8_t>(cause & 0xFF));
            actualError = static_cast<uint32_t>(cause >> 32);
        }
        _events.OnDisconnected(handle, actual, actualError);
        if (closedHere)
        {
            UnpinSlot(slot); // 여기서 끊으며 쥔 핀
        }
        UnpinSlot(slot); // 수신 핀. 이 뒤로 slot 을 만지지 않는다(마지막이었으면 다시 쓰였다)
    }

    // 핀 하나를 놓는다. 마지막이었으면 슬롯을 비우고 다시 쓸 수 있게 한다.
    void SessionPool::UnpinSlot(Slot& slot)
    {
        const auto index = slot.handle.index;
        if (!_table.Unpin(index))
        {
            return;
        }
        slot.socket.Close();
        if (slot.recv)
        {
            slot.recv->Clear(); // 메모리는 남겨 다음 연결이 그대로 쓴다
        }
        slot.sendQueue.clear(); // 용량은 남긴다
        slot.sending.clear();
        slot.sendOffset = 0;
        slot.sendPosted = false;
        slot.handle = {};
        {
            // 잠금 안에서 Recycle 과 알림: 소멸자는 FreeCount 를 본 뒤 잠금을 놓고 잠든다. 그 사이에 알리면 놓친다
            const std::scoped_lock lock{_idleMutex};
            _table.Recycle(index);
            _idle.notify_all();
        }
    }
    bool SessionPool::PostSend(Slot& slot)
    {
        slot.sendOperation.ResetOverlapped();
        WSABUF buffer{.len = static_cast<ULONG>(slot.sending.size() - slot.sendOffset),
                      .buf = reinterpret_cast<char*>(slot.sending.data() + slot.sendOffset)};
        if (WSASend(static_cast<SOCKET>(slot.socket.Native()), &buffer, 1, nullptr, 0, ToOverlapped(slot.sendOperation),
                    nullptr) == SOCKET_ERROR &&
            WSAGetLastError() != WSA_IO_PENDING)
        {
            return false;
        }
        if (!_table.IsOpen(slot.handle))
        {
            CancelIoEx(reinterpret_cast<HANDLE>(slot.socket.Native()), nullptr); // NOLINT(performance-no-int-to-ptr)
        }
        return true;
    }

    // 송신 핀을 쥔 채로 들어온다. 다시 걸면 그 송신이 이어받고, 끝내면 놓는다.
    void SessionPool::OnSend(IoOperation& operation, const uint32_t bytes, const uint32_t error)
    {
        auto& slot = *static_cast<Slot*>(operation.owner);
        auto& pool = *slot.pool;
        const auto handle = slot.handle;
        if (!pool._table.IsOpen(handle))
        {
            pool.UnpinSlot(slot); // 끊는 중: 남은 것은 버린다. OnDisconnected 는 수신 완료가 부른다
            return;
        }
        if (error != 0 || bytes == 0)
        {
            pool.CloseSlot(handle, DisconnectReason::Error, error);
            pool.UnpinSlot(slot);
            return;
        }
        slot.sendOffset += bytes;
        auto more = slot.sendOffset < slot.sending.size(); // 일부만 보냈다
        if (!more)
        {
            // "더 보낼 것이 있나"는 잠금 안에서 정한다. 밖에서 sending 을 다시 보면, sendPosted 를 내린 뒤 다른
            // 스레드의 Send 가 새 송신을 걸어 둔 sending 을 보고 WSASend 를 하나 더 걸 수 있다.
            const std::scoped_lock lock{slot.sendMutex};
            slot.sending.clear();
            slot.sendOffset = 0;
            if (slot.sendQueue.empty())
            {
                slot.sendPosted = false;
            }
            else
            {
                std::swap(slot.sendQueue, slot.sending); // 그사이 쌓인 것을 한 번에
                more = true;
            }
        }
        if (!more)
        {
            pool.UnpinSlot(slot); // 보낼 것이 없다
            return;
        }
        if (!pool.PostSend(slot)) // 남은 것(일부만 보냈을 때) 또는 쌓인 것
        {
            pool.CloseSlot(handle, DisconnectReason::Error, static_cast<uint32_t>(WSAGetLastError()));
            pool.UnpinSlot(slot);
        }
    }
} // namespace Network
