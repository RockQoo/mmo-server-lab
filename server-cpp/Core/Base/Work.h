#pragma once

namespace Base
{
    // UnitOfWork 에 쌓이는 변경 하나. DB 에 저장할 변경만 Work 로 만든다(이동·채팅은 Work 가 아니다, 결정 006).
    //
    // Core 는 무엇을 바꾸는지 모른다. 바꿀 대상(플레이어 데이터 등)과 값은 파생이 자기 멤버로 들고, Apply·Rollback 을
    // 순수 가상으로 강제해 새 Work 를 만들 때 되돌리기를 빠뜨리면 컴파일 에러가 나게 한다.
    //
    //     class GoldWork final : public Base::Work            // Common 이나 서버 쪽
    //     {
    //         void Apply() override    { _player.gold += _delta; }
    //         void Rollback() override { _player.gold -= _delta; }
    //         ...
    //     };
    //
    // Apply 는 직접 부르지 않는다. UnitOfWork::Add 가 부르고 바로 목록에 넣는다("적용한 것 = 목록에 있는 것").
    // Rollback 은 UnitOfWork 가 실패했을 때 역순으로 부른다.
    // Apply·Rollback 모두 던지지 않게 쓴다(던지면 프로세스가 끝난다: Add·Rollback 이 noexcept). Apply 예외를 그대로
    // 두면 앞서 적용한 변경이 성공으로 확정되고(리뷰 G10), 반쯤 되돌린 상태로 계속 도는 것보다 덤프를 남기는 편이
    // 낫다(Lane 과 같은 생각, 결정 006).
    class Work
    {
    public:
        virtual ~Work() = default;

        Work(const Work&) = delete;
        Work& operator=(const Work&) = delete;
        Work(Work&&) = delete;
        Work& operator=(Work&&) = delete;

        // 메모리에 적용한다(검사는 끝난 뒤다)
        virtual void Apply() = 0;
        // Apply 를 되돌린다. 순서 규칙(결정 006: 다음 요청은 이전 결과 뒤)이 있어 그사이 다른 변경이 끼지 않는다
        virtual void Rollback() = 0;

    protected:
        Work() = default;
    };
} // namespace Base
