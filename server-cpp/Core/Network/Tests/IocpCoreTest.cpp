#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <mutex>
#include <set>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "Network/IoEngine.h"
#include "Network/IocpCore.h"
#include "Network/Socket.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <WinSock2.h> // WS2tcpip.h·Windows.h 보다 먼저

#include <WS2tcpip.h>
#include <Windows.h>

// 서버가 쓰는 이름은 컴파일할 때 고른 구현의 별칭이다(Windows = IocpCore, 비용 0).
static_assert(std::is_same_v<Network::IoEngine, Network::IocpCore>);

using Network::IocpCore;
using Network::IoOperation;

namespace
{
    // 완료를 센다. owner 로 이 구조체를 넘긴다.
    struct Counter
    {
        Counter() = default;
        Counter(const Counter&) = delete;
        Counter& operator=(const Counter&) = delete;
        Counter(Counter&&) = delete;
        Counter& operator=(Counter&&) = delete;
        ~Counter() = default;
        std::atomic<uint64_t> calls{};
        std::atomic<uint64_t> bytes{};
        std::mutex mutex;
        std::set<std::thread::id> threads; // 처리한 스레드
    };

    void Count(IoOperation& operation, const uint32_t bytes, const uint32_t error)
    {
        auto& counter = *static_cast<Counter*>(operation.owner);
        EXPECT_EQ(error, 0u);
        counter.bytes.fetch_add(bytes, std::memory_order_relaxed);
        {
            const std::scoped_lock lock{counter.mutex};
            counter.threads.insert(std::this_thread::get_id());
        }
        counter.calls.fetch_add(1, std::memory_order_release);
    }

    // 실제 소켓 I/O 의 완료 하나를 받는다(bytes, error). owner 로 이 구조체를 넘긴다.
    struct OneCompletion
    {
        OneCompletion() = default;
        OneCompletion(const OneCompletion&) = delete;
        OneCompletion& operator=(const OneCompletion&) = delete;
        OneCompletion(OneCompletion&&) = delete;
        OneCompletion& operator=(OneCompletion&&) = delete;
        ~OneCompletion() = default;
        std::promise<std::pair<uint32_t, uint32_t>> result;
        std::atomic<uint32_t> calls{};
    };

    void Complete(IoOperation& operation, const uint32_t bytes, const uint32_t error)
    {
        auto& completion = *static_cast<OneCompletion*>(operation.owner);
        if (completion.calls.fetch_add(1) == 0)
        {
            completion.result.set_value({bytes, error});
        }
    }

    // 루프백으로 연결한 두 소켓(client, server). server 쪽을 IOCP 에 붙여 쓴다.
    std::pair<Network::Socket, Network::Socket> ConnectedPair()
    {
        auto listening = Network::Socket{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
        sockaddr_in local{};
        local.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &local.sin_addr);
        EXPECT_EQ(
            bind(static_cast<SOCKET>(listening.Native()), reinterpret_cast<const sockaddr*>(&local), sizeof(local)), 0);
        EXPECT_EQ(listen(static_cast<SOCKET>(listening.Native()), 1), 0);
        auto length = static_cast<int32_t>(sizeof(local));
        EXPECT_EQ(getsockname(static_cast<SOCKET>(listening.Native()), reinterpret_cast<sockaddr*>(&local), &length),
                  0);
        auto client = Network::Socket{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
        EXPECT_EQ(
            connect(static_cast<SOCKET>(client.Native()), reinterpret_cast<const sockaddr*>(&local), sizeof(local)), 0);
        auto server = Network::Socket{accept(static_cast<SOCKET>(listening.Native()), nullptr, nullptr)};
        return {std::move(client), std::move(server)};
    }

    // socket 을 iocp 에 붙이고 수신 하나를 건다.
    void PostRecv(IocpCore& iocp, const Network::Socket& socket, IoOperation& operation, std::array<char, 16>& buffer)
    {
        const auto native = reinterpret_cast<HANDLE>(socket.Native()); // NOLINT(performance-no-int-to-ptr)
        ASSERT_NE(CreateIoCompletionPort(native, reinterpret_cast<HANDLE>(iocp.NativeHandle()), 0, 0), nullptr);
        WSABUF wsaBuffer{.len = static_cast<ULONG>(buffer.size()), .buf = buffer.data()};
        DWORD flags{};
        const auto posted = WSARecv(static_cast<SOCKET>(socket.Native()), &wsaBuffer, 1, nullptr, &flags,
                                    reinterpret_cast<OVERLAPPED*>(operation.overlapped.data()), nullptr);
        ASSERT_TRUE(posted == 0 || WSAGetLastError() == WSA_IO_PENDING) << "WSA " << WSAGetLastError();
    }
} // namespace

TEST(IocpCore, CallsHandlerOnIocpThreadWithBytes)
{
    Counter counter;
    {
        IocpCore iocp("TestIocp", 2);
        EXPECT_EQ(iocp.ThreadCount(), 2u);
        IoOperation operation(&Count, &counter);
        ASSERT_TRUE(iocp.Post(operation, 123));
        iocp.Stop(); // 그 전에 넣은 완료는 처리하고 끝난다
    }
    EXPECT_EQ(counter.calls.load(), 1u);
    EXPECT_EQ(counter.bytes.load(), 123u);
    EXPECT_FALSE(counter.threads.contains(std::this_thread::get_id()));
}

// 여러 스레드가 많이 넣어도 하나도 빠지거나 두 번 불리지 않는다. Stop 전에 넣은 것은 다 처리된다.
TEST(IocpCore, ProcessesEveryPostBeforeStop)
{
    constexpr auto Producers = std::size_t{4};
    constexpr auto PerProducer = std::size_t{5'000};
    Counter counter;
    std::vector<IoOperation> operations(Producers * PerProducer, IoOperation(&Count, &counter));
    {
        IocpCore iocp("TestIocp", 4);
        std::vector<std::jthread> producers;
        for (auto p = std::size_t{}; p < Producers; ++p)
        {
            producers.emplace_back(
                [&, p]
                {
                    for (auto i = std::size_t{}; i < PerProducer; ++i)
                    {
                        EXPECT_TRUE(iocp.Post(operations[(p * PerProducer) + i], 1));
                    }
                });
        }
        producers.clear(); // 모두 넣을 때까지 기다린다
        iocp.Stop();
        EXPECT_LE(counter.threads.size(), 4u);
    }
    EXPECT_EQ(counter.calls.load(), Producers * PerProducer);
    EXPECT_EQ(counter.bytes.load(), Producers * PerProducer);
}

// 스레드 하나가 끝 신호를 여러 개 꺼내도(한 번에 최대 64개) 모든 스레드가 끝난다. 스레드가 많을수록 잘 일어난다.
TEST(IocpCore, StopFinishesManyThreads)
{
    for (auto round = int32_t{}; round < 20; ++round)
    {
        IocpCore iocp("TestIocp", 16);
        iocp.Stop();
    }
}

TEST(IocpCore, StopTwiceAndConcurrentlyIsSafe)
{
    IocpCore iocp("TestIocp", 4);
    {
        std::jthread a{[&] { iocp.Stop(); }};
        std::jthread b{[&] { iocp.Stop(); }};
    }
    iocp.Stop();
    Counter counter;
    IoOperation operation(&Count, &counter);
    EXPECT_FALSE(iocp.Post(operation, 1)); // 멈춘 뒤에는 넣지 않는다
    EXPECT_EQ(counter.calls.load(), 0u);
}

// handler 안에서 다시 Post 해도 된다(IOCP 스레드에서 다음 일 넘기기).
TEST(IocpCore, HandlerCanPostAgain)
{
    struct Chain
    {
        Chain() = default;
        Chain(const Chain&) = delete;
        Chain& operator=(const Chain&) = delete;
        Chain(Chain&&) = delete;
        Chain& operator=(Chain&&) = delete;
        ~Chain() = default;
        IocpCore* iocp{};
        std::atomic<int32_t> left{10};
        std::atomic<bool> done{};
    };
    Chain chain;
    {
        IocpCore iocp("TestIocp", 2);
        chain.iocp = &iocp;
        constexpr IoOperation::Handler Again = [](IoOperation& op, uint32_t, uint32_t)
        {
            auto& c = *static_cast<Chain*>(op.owner);
            if (c.left.fetch_sub(1) > 1)
            {
                c.iocp->Post(op, 0);
            }
            else
            {
                c.done.store(true);
                c.done.notify_one();
            }
        };
        IoOperation operation(Again, &chain);
        ASSERT_TRUE(iocp.Post(operation, 0));
        chain.done.wait(false);
    }
    EXPECT_EQ(chain.left.load(), 0);
}

// 실패한 실제 I/O 완료는 NTSTATUS 를 Windows 오류 번호로 바꿔 handler 에 넘긴다(리뷰 G39). 걸어 둔 수신을 취소하면
// ERROR_OPERATION_ABORTED(995), 0바이트로 한 번만 온다.
TEST(IocpCore, CancelledRecvCompletesWithOperationAborted)
{
    OneCompletion completion;
    auto future = completion.result.get_future();
    IoOperation operation(&Complete, &completion); // iocp 보다 오래(완료가 쓴다)
    std::array<char, 16> buffer{};
    IocpCore iocp("TestIocp", 2);            // 소켓보다 먼저(WSAStartup 을 엔진이 부른다)
    auto [client, server] = ConnectedPair(); // iocp 보다 먼저 닫힌다(걸린 수신의 완료를 엔진이 처리)
    PostRecv(iocp, server, operation, buffer);
    ASSERT_NE(CancelIoEx(reinterpret_cast<HANDLE>(server.Native()), nullptr),
              FALSE); // NOLINT(performance-no-int-to-ptr)
    ASSERT_EQ(future.wait_for(std::chrono::seconds{5}), std::future_status::ready);
    const auto [bytes, error] = future.get();
    EXPECT_EQ(bytes, 0u);
    EXPECT_EQ(error, static_cast<uint32_t>(ERROR_OPERATION_ABORTED));
    iocp.Stop();
    EXPECT_EQ(completion.calls.load(), 1u);
}

// 상대가 RST 로 끊으면(SO_LINGER 0 으로 닫기) 걸어 둔 수신이 0 이 아닌 오류로 완료된다(성공 0바이트 = 정상 종료와
// 구분된다).
TEST(IocpCore, ResetConnectionCompletesRecvWithError)
{
    OneCompletion completion;
    auto future = completion.result.get_future();
    IoOperation operation(&Complete, &completion); // iocp 보다 오래(완료가 쓴다)
    std::array<char, 16> buffer{};
    IocpCore iocp("TestIocp", 2);            // 소켓보다 먼저(WSAStartup 을 엔진이 부른다)
    auto [client, server] = ConnectedPair(); // iocp 보다 먼저 닫힌다(걸린 수신의 완료를 엔진이 처리)
    PostRecv(iocp, server, operation, buffer);
    const linger abort{.l_onoff = 1, .l_linger = 0};
    ASSERT_EQ(setsockopt(static_cast<SOCKET>(client.Native()), SOL_SOCKET, SO_LINGER,
                         reinterpret_cast<const char*>(&abort), sizeof(abort)),
              0);
    client.Close();
    ASSERT_EQ(future.wait_for(std::chrono::seconds{5}), std::future_status::ready);
    const auto [bytes, error] = future.get();
    EXPECT_EQ(bytes, 0u);
    EXPECT_NE(error, 0u);
    iocp.Stop();
}
