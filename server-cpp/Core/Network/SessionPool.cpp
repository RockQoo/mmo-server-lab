#include "Network/SessionPool.h"

#include <atomic>
#include <chrono>
#include <format>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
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
            return uint64_t{std::to_underlying(reason)} | (uint64_t{osError} << 32);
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

        // 송신(A안 Session 과 같다). sendMutex 가 sendQueue·sendingBytes·sendPosted 를 지킨다.
        // sending·sendOffset 은 걸린 송신만 만진다.
        std::mutex sendMutex;
        std::vector<std::byte> sendQueue; // Send 가 쌓는 곳
        std::vector<std::byte> sending;   // 보내는 중(완료되면 sendQueue 와 바꾼다)
        std::size_t sendOffset{};
        std::size_t sendingBytes{}; // sending 의 크기(잠금 안에서 상한 검사에 쓴다, 리뷰 G05)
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
        // 취소한 I/O 의 완료를 모두 처리해 슬롯이 다 빌 때까지 기다린다. 기다리는 사이 엔진이 멈춰 끝날 수도 있어 가끔
        // 다시 본다(Listener::Close 와 같다).
        std::unique_lock lock{_idleMutex};
        while (!_idle.wait_for(lock, std::chrono::milliseconds{10},
                               [this] { return _table.FreeCount() == _table.Capacity(); }))
        {
            if (_engine.IsStopped())
            {
                // 엔진 스레드가 모두 끝나 남은 완료를 처리할 쪽이 없다(엔진을 먼저 멈춘 경우: 정해진 순서를 어김).
                // OS 가 아직 OVERLAPPED·버퍼에 쓸 수 있어 슬롯 메모리는 일부러 풀지 않는다. 소켓은 닫는다.
                for (auto index = uint32_t{}; index < _table.Capacity(); ++index)
                {
                    _slots[index].socket.Close();
                }
                _slots.release(); // NOLINT(bugprone-unused-return-value): 일부러 풀지 않는다(위)
                return;
            }
        }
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
            try
            {
                slot.recv = std::make_unique<RecvBuffer>(_maxPacketSize);
            }
            catch (...)
            {
                // 할당 실패(bad_alloc): 시작 핀을 놓아 자리를 돌려준 뒤 다시 던진다. 놓지 않으면 자리가 영영 사용
                // 중으로 남고 풀 소멸자가 그 자리를 기다리며 멈춘다(리뷰 G17, WorkerPool·IocpCore 와 같은 모양)
                (void)_table.Close(*acquired);
                (void)_table.Unpin(acquired->index);
                UnpinSlot(slot);
                throw;
            }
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
        try
        {
            const std::scoped_lock lock{slot.sendMutex};
            if (slot.sendingBytes + slot.sendQueue.size() + packet.size() > _maxSendQueueBytes) // 보내는 중인 것까지
            {
                overflow = true;
            }
            else
            {
                slot.sendQueue.insert(slot.sendQueue.end(), packet.begin(), packet.end()); // 실패하면 줄은 그대로
                if (!slot.sendPosted)
                {
                    slot.sendPosted = true;
                    std::swap(slot.sendQueue, slot.sending); // sending 은 비어 있었다(걸린 송신이 없으므로)
                    slot.sendingBytes = slot.sending.size();
                    post = true;
                }
            }
        }
        catch (...)
        {
            // 줄을 늘리다 할당 실패(bad_alloc): 부르는 동안 쥔 핀을 놓고 다시 던진다. 놓지 않으면 끊어도 자리가 비지
            // 않는다 (리뷰 G17)
            UnpinSlot(slot);
            throw;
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
        // 부른 쪽의 핀은 걸린 수신에 넘어간다. 걸자마자 다른 스레드가 완료를 처리하고 그 핀을 놓아도, 이 함수가
        // 아래에서 slot 을 읽는 동안 다른 연결로 넘어가지 않게 핀을 하나 더 쥔다.
        _table.AddPin(slot.handle.index);
        slot.recvOperation.ResetOverlapped();
        WSABUF buffer{.len = static_cast<ULONG>(writable.size()), .buf = reinterpret_cast<char*>(writable.data())};
        DWORD flags{};
        const auto posted = WSARecv(static_cast<SOCKET>(slot.socket.Native()), &buffer, 1, nullptr, &flags,
                                    ToOverlapped(slot.recvOperation), nullptr) != SOCKET_ERROR ||
                            WSAGetLastError() == WSA_IO_PENDING;
        return FinishPost(slot, posted);
    }

    // PostRecv·PostSend 끝: 걸기 전에 Disconnect 가 끼어들었으면 그 CancelIoEx 는 취소할 것이 없었으니 다시 취소하고
    // (A안과 같다), 거는 동안 쥔 핀을 놓는다. 실패했으면 오류 번호를 부른 쪽이 읽을 수 있게 남긴다.
    bool SessionPool::FinishPost(Slot& slot, const bool posted)
    {
        const auto error = posted ? 0 : WSAGetLastError();
        if (posted && !_table.IsOpen(slot.handle))
        {
            CancelIoEx(reinterpret_cast<HANDLE>(slot.socket.Native()), nullptr); // NOLINT(performance-no-int-to-ptr)
        }
        UnpinSlot(slot); // 걸린 I/O 가 이미 끝나 핀을 놓았으면 이것이 마지막: 여기서 정리된다
        if (!posted)
        {
            WSASetLastError(error);
        }
        return posted;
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
        auto cause = slot.closeCause.load(std::memory_order_acquire);
        // 다른 쪽(CloseSlot)이 먼저 끊었으면 그쪽이 "끊는 중"을 표시한 바로 뒤에 이유를 적는다. 그 사이에 여기 오면
        // 이유가 아직 0 이라 Requested 로 잘못 알린다. 적을 때까지 잠깐 기다린다(그쪽은 핀을 쥔 채 다음 줄에서 적는다).
        // 이유를 먼저 적고 끊는 중을 표시하면(A안) 옛 핸들이 다른 연결의 슬롯에 이유를 쓸 수 있어 C안은 이 순서다.
        while (!closedHere && cause == 0)
        {
            std::this_thread::yield();
            cause = slot.closeCause.load(std::memory_order_acquire);
        }
        if (cause != 0)
        {
            actual = static_cast<DisconnectReason>(static_cast<std::underlying_type_t<DisconnectReason>>(cause & 0xFF));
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
        slot.sendingBytes = 0;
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
        _table.AddPin(slot.handle.index); // PostRecv 와 같은 이유
        slot.sendOperation.ResetOverlapped();
        WSABUF buffer{.len = static_cast<ULONG>(slot.sending.size() - slot.sendOffset),
                      .buf = reinterpret_cast<char*>(slot.sending.data() + slot.sendOffset)};
        const auto posted = WSASend(static_cast<SOCKET>(slot.socket.Native()), &buffer, 1, nullptr, 0,
                                    ToOverlapped(slot.sendOperation), nullptr) != SOCKET_ERROR ||
                            WSAGetLastError() == WSA_IO_PENDING;
        return FinishPost(slot, posted);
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
            slot.sendingBytes = slot.sendQueue.size(); // 아래에서 sending 이 된다(비었으면 0)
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
