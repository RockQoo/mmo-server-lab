#pragma once

#include <array>
#include <cstdint>
#include <shared_mutex>
#include <utility>

#include "Base/Assert.h"

// 데이터와 읽기/쓰기 락을 묶어, 락 없이는 값에 손댈 수 없게 하는 래퍼. **Lane(스레드 어피니티)으로 막지 못하는
// 자리에서만** 쓴다. Lane 전용 상태는 다른 스레드가 애초에 만지지 않으므로 필요 없다.
//
//     Base::RwLocked<RouteTable> routes;
//     routes->Find(id);              // 읽기(shared_lock). 흔한 쪽이라 기본 문법을 준다
//     routes.Write()->Set(id, zone); // 쓰기(unique_lock). 임시 객체라 그 줄이 끝나면 풀린다
//
// 여러 호출에 걸쳐 같은 락을 쥐어야 하면 이름 있는 변수로 받는다(`auto writer = routes.Write();`). 찾은 결과로 바로
// 지우기까지 해야 해서 사이에 다른 스레드가 끼면 안 되는 경우가 그렇다. Read() 도 같은 이유로 짝을 이룬다.
//
// 같은 스레드에서 다시 잡기(재귀 호출 등)
//   - 이미 잡은 락을 다시 요청하면 실제로 다시 잡지 않고 넘어간다(shared_mutex 는 재귀로 잡으면 자기와 교착한다).
//   - 쓰기를 쥔 채 읽기를 요청하면 넘어간다(이미 혼자 쓰는 중이라 읽기는 안전하다).
//   - 읽기를 쥔 채 쓰기로 "올리기"를 요청하면 ASSERT 로 죽는다(다른 스레드의 읽기와 얽혀 교착한다. 조용히 넘기지
//     않고 바로 드러낸다).
// 그래서 스레드마다 지금 쥔 락 목록(thread_local, 최대 MaxLockDepth 단계)을 쌓아 둔다. 락 객체는 복사·이동이 안
// 되어 범위를 벗어날 수 없으므로 일 하나 안에서 쌓였다 비워진다(풀 Lane 에서 써도 된다, coding-style.md).
namespace Base
{
    namespace Detail
    {
        // 한 스레드에서 겹쳐 잡을 수 있는 RwLocked 수. 이보다 깊으면 ASSERT 로 죽는다.
        inline constexpr int32_t MaxLockDepth{32};

        // 스레드 하나가 지금 쥔 RwLocked 락 목록. 범위에 들어가고 나갈 때(RAII) 스택처럼 쌓고 뺀다.
        class RecursionGuard
        {
        public:
            // nullptr 이면 "이 스레드가 이미 잡은 락이라 다시 잡지 않았다"는 뜻이다. 짝인 UnlockShared·UnlockUnique
            // 도 nullptr 이면 아무것도 하지 않으므로, 부른 쪽은 받은 값을 들고 있다가 그대로 넘기면 된다.
            [[nodiscard]] std::shared_mutex* LockShared(std::shared_mutex& mutex)
            {
                for (int32_t i = _top; i >= 0; --i)
                {
                    if (_stack.at(static_cast<size_t>(i)).mutex == &mutex)
                    {
                        return nullptr;
                    }
                }
                ASSERT(_top + 1 < MaxLockDepth, "RwLocked 를 한 스레드에서 너무 깊게 겹쳐 잡음");
                mutex.lock_shared();
                _stack.at(static_cast<size_t>(++_top)) = Entry{&mutex, false};
                return &mutex;
            }

            [[nodiscard]] std::shared_mutex* LockUnique(std::shared_mutex& mutex)
            {
                for (int32_t i = _top; i >= 0; --i)
                {
                    const auto& entry = _stack.at(static_cast<size_t>(i));
                    if (entry.mutex != &mutex)
                    {
                        continue;
                    }
                    ASSERT(entry.uniqueLocked, "RwLocked 읽기를 쥔 채 쓰기로 올리기(교착하므로 금지)");
                    return nullptr;
                }
                ASSERT(_top + 1 < MaxLockDepth, "RwLocked 를 한 스레드에서 너무 깊게 겹쳐 잡음");
                mutex.lock();
                _stack.at(static_cast<size_t>(++_top)) = Entry{&mutex, true};
                return &mutex;
            }

            void UnlockShared(std::shared_mutex* mutex)
            {
                if (mutex == nullptr)
                {
                    return;
                }
                Pop(*mutex);
                mutex->unlock_shared();
            }

            void UnlockUnique(std::shared_mutex* mutex)
            {
                if (mutex == nullptr)
                {
                    return;
                }
                Pop(*mutex);
                mutex->unlock();
            }

        private:
            struct Entry
            {
                std::shared_mutex* mutex{};
                bool uniqueLocked{};
            };

            // 잡은 순서의 거꾸로 푼다(RAII). 순서가 어긋나면(optional 로 먼저 풀기 등) 목록이 틀어지므로 막는다.
            void Pop(const std::shared_mutex& mutex)
            {
                ASSERT(_top >= 0 && _stack.at(static_cast<size_t>(_top)).mutex == &mutex,
                       "RwLocked 락을 잡은 순서의 거꾸로 풀지 않음");
                --_top;
            }

            std::array<Entry, MaxLockDepth> _stack{};
            int32_t _top{-1};
        };

        inline thread_local RecursionGuard t_rwLockedGuard;
    } // namespace Detail

    template <typename T>
    class RwLocked
    {
    public:
        template <typename... Args>
        explicit RwLocked(Args&&... args) : _value(std::forward<Args>(args)...)
        {
        }

        RwLocked(const RwLocked&) = delete;
        RwLocked& operator=(const RwLocked&) = delete;
        RwLocked(RwLocked&&) = delete;
        RwLocked& operator=(RwLocked&&) = delete;
        ~RwLocked() = default;

        // 읽기 락을 쥔 동안 const T 로만 보인다
        class ReadLock
        {
        public:
            ReadLock(const T& value, std::shared_mutex& mutex)
                : _value(value), _lockedMutex(Detail::t_rwLockedGuard.LockShared(mutex))
            {
            }

            ReadLock(const ReadLock&) = delete;
            ReadLock& operator=(const ReadLock&) = delete;
            ReadLock(ReadLock&&) = delete;
            ReadLock& operator=(ReadLock&&) = delete;

            ~ReadLock()
            {
                Detail::t_rwLockedGuard.UnlockShared(_lockedMutex);
            }

            [[nodiscard]] const T* operator->() const noexcept
            {
                return &_value;
            }
            [[nodiscard]] const T& operator*() const noexcept
            {
                return _value;
            }

        private:
            const T& _value;
            std::shared_mutex* _lockedMutex;
        };

        class WriteLock
        {
        public:
            WriteLock(T& value, std::shared_mutex& mutex)
                : _value(value), _lockedMutex(Detail::t_rwLockedGuard.LockUnique(mutex))
            {
            }

            WriteLock(const WriteLock&) = delete;
            WriteLock& operator=(const WriteLock&) = delete;
            WriteLock(WriteLock&&) = delete;
            WriteLock& operator=(WriteLock&&) = delete;

            ~WriteLock()
            {
                Detail::t_rwLockedGuard.UnlockUnique(_lockedMutex);
            }

            [[nodiscard]] T* operator->() const noexcept
            {
                return &_value;
            }
            [[nodiscard]] T& operator*() const noexcept
            {
                return _value;
            }

        private:
            T& _value;
            std::shared_mutex* _lockedMutex;
        };

        [[nodiscard]] ReadLock operator->() const
        {
            return ReadLock(_value, _mutex);
        }

        // 락 객체는 복사·이동이 막혀 있지만, 보장된 복사 생략(C++17) 덕에 값으로 돌려줘도 `auto writer = x.Write();`
        // 처럼 이름 있는 변수로 받을 수 있다.
        [[nodiscard]] ReadLock Read() const
        {
            return ReadLock(_value, _mutex);
        }
        [[nodiscard]] WriteLock Write()
        {
            return WriteLock(_value, _mutex);
        }

    private:
        mutable std::shared_mutex _mutex;
        T _value;
    };
} // namespace Base
