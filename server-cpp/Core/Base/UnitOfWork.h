#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <ranges>
#include <type_traits>
#include <utility>
#include <vector>

#include "Base/Assert.h"
#include "Base/Ruid.h"
#include "Base/Work.h"

namespace Base
{
    // 요청 하나가 만든 변경(Work)을 모아 두는 기반 클래스(Unit of Work 패턴, 결정 006).
    //
    // 콘텐츠는 서버별 파생(ZoneUnitOfWork 등)을 지역 변수로 만들고 "검사 → Add" 만 한다. 실패하면 SetErrorCode.
    //
    //     ZoneUnitOfWork uow(requestId, ...);
    //     if (player.gold < price) { uow.SetErrorCode(ErrorCode::NotEnoughGold); return; }
    //     uow.Add<GoldWork>(player, -price);      // Apply 하고 목록에 넣는다
    //     uow.Add<AddItemWork>(player, itemId);
    //     // 스코프 끝: 파생 소멸자가 결말을 낸다(실패면 Rollback, 성공이면 World 로 보내기 등)
    //
    // 결말은 파생 소멸자에서 낸다. 기반 소멸자에서는 파생이 이미 사라져 가상 함수가 파생으로 가지 않기 때문이다.
    // 그래서 기반 소멸자는 protected 이고 아무것도 하지 않는다(기반 포인터로 delete 하면 컴파일 에러: 파생 소멸자를
    // 건너뛰는 길을 막는다). 파생은 final 로 닫고 소멸자를 noexcept 로 쓴다.
    //
    // 스레드: 한 UnitOfWork 는 그 플레이어의 Lane 하나에서만 쓴다(락 없음).
    class UnitOfWork
    {
    public:
        using WorkList = std::vector<std::unique_ptr<Work>>;

        // requestId 는 이 요청을 가리킨다. Work 목록 밖에 둬서 실패로 목록이 비어도 응답을 짝지을 수 있다.
        explicit UnitOfWork(const Ruid requestId) noexcept : _requestId(requestId)
        {
        }

        UnitOfWork(const UnitOfWork&) = delete;
        UnitOfWork& operator=(const UnitOfWork&) = delete;
        UnitOfWork(UnitOfWork&&) = delete;
        UnitOfWork& operator=(UnitOfWork&&) = delete;

        // 검사가 끝난 뒤에 부른다. Work 를 만들고 Apply 한 뒤 목록에 넣는다. 적용과 기록이 한 곳이라 적용하고 기록을
        // 빠뜨리는 일이 없다. 실패 표시(SetErrorCode) 뒤에 부르면 ASSERT(실패한 요청에 변경을 더하는 코드 실수).
        // noexcept: Work 생성·자리 잡기·Apply 가 던지면 프로세스가 끝난다. 예외가 스코프를 빠져나가면 파생 소멸자가
        // 실패 표시 없이 결말을 내 앞서 적용한 변경이 성공으로 확정되기 때문이다(리뷰 G10, Work.h·결정 006). 예외가
        // 나가면 끝나는 것이 의도라 clang-tidy 의 예외 탈출 검사를 이 함수에서만 끈다.
        template <typename T, typename... Args>
            requires std::derived_from<T, Work>
        T& Add(Args&&... args) noexcept // NOLINT(bugprone-exception-escape)
        {
            ASSERT(!HasError(), "SetErrorCode 뒤에 Add");
            auto work = std::make_unique<T>(std::forward<Args>(args)...);
            T& added = *work;
            // 자리를 먼저 잡는다: Apply 뒤 push_back 이 할당에 실패하면 적용만 되고 기록이 빠진다. 꽉 찼을 때만 두 배로
            // (reserve(size + 1) 은 MSVC 가 딱 그만큼만 잡아 Add 마다 다시 할당한다, Codex 리뷰 R1)
            if (_works.size() == _works.capacity())
            {
                _works.reserve(_works.empty() ? InitialCapacity : _works.capacity() * 2);
            }
            added.Apply();
            _works.push_back(std::move(work));
            return added;
        }

        // 실패를 표시한다. 콘텐츠의 에러 enum 을 받고 Core 는 0 이 아니면 실패로만 본다. 처음 실패만 남긴다(뒤의
        // 실패는 처음 실패 때문에 연달아 난 것일 가능성이 높다). 0(성공)을 넘기면 ASSERT.
        template <typename E>
            requires std::is_scoped_enum_v<E>
        void SetErrorCode(const E errorCode) noexcept
        {
            const auto value = static_cast<int32_t>(errorCode);
            ASSERT(value != 0, "SetErrorCode 에 성공(0)");
            if (_errorCode == 0)
            {
                _errorCode = value;
            }
        }

        [[nodiscard]] bool HasError() const noexcept
        {
            return _errorCode != 0;
        }
        [[nodiscard]] int32_t Error() const noexcept
        {
            return _errorCode;
        }
        [[nodiscard]] Ruid RequestId() const noexcept
        {
            return _requestId;
        }
        [[nodiscard]] bool IsEmpty() const noexcept
        {
            return _works.empty();
        }
        [[nodiscard]] std::size_t Count() const noexcept
        {
            return _works.size();
        }

    protected:
        ~UnitOfWork() = default;

        // 파생이 기록 순서대로 훑는다(직렬화 등)
        [[nodiscard]] const WorkList& Works() const noexcept
        {
            return _works;
        }

        // 나중에 적용한 것부터 되돌리고 목록을 비운다(두 번 되돌리지 않게). 파생 소멸자가 실패일 때 부른다.
        void Rollback() noexcept
        {
            for (const auto& work : _works | std::views::reverse)
            {
                work->Rollback();
            }
            _works.clear();
        }

    private:
        static constexpr std::size_t InitialCapacity{4}; // 요청 하나의 변경은 보통 몇 개다(추측)

        WorkList _works{};
        Ruid _requestId{};
        int32_t _errorCode{}; // 0 = 성공
    };
} // namespace Base
