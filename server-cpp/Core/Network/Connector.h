#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "Messaging/Lane.h"
#include "Network/IoEngine.h"
#include "Network/Socket.h"
#include "Scheduling/Scheduler.h"

// 다른 서버에 먼저 연결한다(Gateway → World, World → Zone, BotServer → Gateway). Listener 와 짝이다: 연결되면 IOCP
// 스레드에서 onConnected(Socket) 를 한 번 부르고, 서버는 받은 Socket 을 Session 에 넘긴다(Nagle 끔, Listener 와 같다).
//
//     auto connector = Network::Connector::Start(engine, scheduler, lane, "127.0.0.1", 7000,
//                                                [](Network::Socket socket) { ... });
//     if (!connector) { /* connector.error(): 주소가 잘못됨 */ }
//
// 처음 연결이 될 때까지 retryInterval 마다 다시 시도한다(서버를 띄우는 순서를 신경 쓰지 않게). 연결된 뒤 끊기면 다시
// 붙지 않는다: 다시 붙으면 등록·경로표 맞추기 같은 게임 절차가 따라와서 게임 쪽이 Connector 를 다시 Start 한다.
// 다시 시도는 Scheduler 가 시각을 재고 retryLane 에서 연결을 건다(Windows ConnectEx, 기다리지 않음).
//
// 규칙
//   - IoEngine, Scheduler, retryLane 은 Connector 보다 오래 산다(Connector 를 먼저 멈춘다).
//   - Stop(소멸자)은 걸어 둔 연결과 예약한 다시 시도가 모두 끝날 때까지 기다린다. 예약한 다시 시도는 취소하므로
//     retryInterval 을 기다리지 않는다. 예약하는 도중(Scheduler 에 등록했지만 번호를 아직 적지 않은 틈)에 Stop 이 와도,
//     예약한 쪽이 번호를 받은 뒤 멈추는 중인지 보고 스스로 취소한다(리뷰 G52).
//   - Stop 은 onConnected 안(IOCP 스레드)이나 retryLane, retryLane 이 풀 Lane 이면 같은 풀의 일꾼에서 부르면 안 된다
//     (자기를 기다리게 된다. ASSERT).
//   - 주소는 IPv4 문자열만(Listener 와 같다). DNS 이름은 막히는 호출이라 필요해지면 넣는다. retryInterval 은 0 보다
//   크다.
namespace Network
{
    class Connector
    {
    public:
        using ConnectHandler = std::move_only_function<void(Socket)>;
        using Duration = Scheduling::Scheduler::Duration;
        static constexpr std::chrono::milliseconds DefaultRetryInterval{2000};

        // 연결을 걸고 돌아온다(기다리지 않는다). 주소가 잘못되면 그 내용을 적은 글.
        static std::expected<std::unique_ptr<Connector>, std::string> Start(
            IoEngine& engine, Scheduling::Scheduler& scheduler, Messaging::Lane& retryLane, std::string_view address,
            uint16_t port, ConnectHandler onConnected, Duration retryInterval = DefaultRetryInterval);

        // Stop()과 같다
        ~Connector();

        Connector(const Connector&) = delete;
        Connector& operator=(const Connector&) = delete;
        Connector(Connector&&) = delete;
        Connector& operator=(Connector&&) = delete;

        // 연결 시도를 멈춘다(걸어 둔 연결·예약한 다시 시도 취소). 이미 연결됐으면 Socket 은 받은 쪽 것이라 그대로다.
        // 두 번, 동시에 불러도 된다.
        void Stop();

        // 실패한 연결 시도 수(상태 확인·시험용)
        [[nodiscard]] uint32_t FailedAttempts() const noexcept
        {
            return _failedAttempts.load(std::memory_order_relaxed);
        }

    private:
        struct ConnectContext;
        class RetryToken;

        Connector(IoEngine& engine, Scheduling::Scheduler& scheduler, Messaging::Lane& retryLane,
                  ConnectHandler onConnected, Duration retryInterval);

        // 연결을 하나 건다. 걸지 못하면 다시 시도를 예약한다.
        void PostConnect();
        // 걸었으면 true. 실패하면 false(소켓은 닫혔다). _mutex 안에서 부른다.
        [[nodiscard]] bool TryConnectLocked();
        void ScheduleRetry();
        static void OnConnected(IoOperation& operation, uint32_t bytes, uint32_t error);
        void FinishIo();
        void FinishRetry();

        IoEngine& _engine;
        Scheduling::Scheduler& _scheduler;
        Messaging::Lane& _retryLane;
        ConnectHandler _onConnected;
        Duration _retryInterval;
        uint32_t _remoteAddress{}; // IPv4, 네트워크 바이트 순서
        uint16_t _port{};

        std::unique_ptr<ConnectContext> _context; // 걸어 둔 연결(OS 가 주소를 쥐어 움직이지 않게 힙에)
        std::mutex _mutex;
        std::condition_variable _pendingZero;
        bool _closing{};                // _mutex 안에서만
        uint32_t _pendingIo{};          // 걸어 두고 완료를 처리하지 않은 연결 수(0 또는 1, _mutex 안에서만)
        uint32_t _pendingRetries{};     // 예약하고 아직 돌거나 치워지지 않은 다시 시도 수(_mutex 안에서만)
        Scheduling::TimerId _retryId{}; // 마지막 예약(_mutex 안에서만). Stop 이 취소한다
        std::atomic<uint32_t> _failedAttempts{};
    };
} // namespace Network
