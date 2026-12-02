#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "Base/Ruid.h"
#include "Base/UnitOfWork.h"
#include "Base/Work.h"

namespace
{
    // 시험용 플레이어 데이터(실제는 Common 의 PlayerData). 시작 값을 멤버에 둔다(복사·이동 없이 만들려고)
    struct FakePlayer
    {
        int64_t gold{1000};
        std::string title{"none"};
        std::map<int64_t, std::string> items{{1, "sword"}}; // 아이템 id → 이름
        std::vector<std::string> rollbackLog{};             // Rollback 이 불린 순서
    };

    // 증감: New 는 실제로 바뀐 양. 되돌리기는 빼기
    class GoldWork final : public Base::Work
    {
    public:
        GoldWork(FakePlayer& player, const int64_t delta) noexcept : _player(player), _delta(delta)
        {
        }
        ~GoldWork() override = default;
        GoldWork(const GoldWork&) = delete;
        GoldWork& operator=(const GoldWork&) = delete;
        GoldWork(GoldWork&&) = delete;
        GoldWork& operator=(GoldWork&&) = delete;

        void Apply() override
        {
            _player.gold += _delta;
        }
        void Rollback() override
        {
            _player.gold -= _delta;
            _player.rollbackLog.emplace_back("gold");
        }

    private:
        FakePlayer& _player;
        int64_t _delta;
    };

    // 값 바꾸기: Prev 를 들고 있다가 되돌린다
    class TitleWork final : public Base::Work
    {
    public:
        TitleWork(FakePlayer& player, std::string newTitle) : _player(player), _new(std::move(newTitle))
        {
        }
        ~TitleWork() override = default;
        TitleWork(const TitleWork&) = delete;
        TitleWork& operator=(const TitleWork&) = delete;
        TitleWork(TitleWork&&) = delete;
        TitleWork& operator=(TitleWork&&) = delete;

        void Apply() override
        {
            _prev = _player.title;
            _player.title = _new;
        }
        void Rollback() override
        {
            _player.title = _prev;
            _player.rollbackLog.emplace_back("title:" + _prev);
        }

    private:
        FakePlayer& _player;
        std::string _new;
        std::string _prev{};
    };

    // 생성: 되돌리기는 지우기
    class AddItemWork final : public Base::Work
    {
    public:
        AddItemWork(FakePlayer& player, const int64_t id, std::string name)
            : _player(player), _id(id), _name(std::move(name))
        {
        }
        ~AddItemWork() override = default;
        AddItemWork(const AddItemWork&) = delete;
        AddItemWork& operator=(const AddItemWork&) = delete;
        AddItemWork(AddItemWork&&) = delete;
        AddItemWork& operator=(AddItemWork&&) = delete;

        void Apply() override
        {
            _player.items.emplace(_id, _name);
        }
        void Rollback() override
        {
            _player.items.erase(_id);
            _player.rollbackLog.emplace_back("add");
        }

    private:
        FakePlayer& _player;
        int64_t _id;
        std::string _name;
    };

    // 삭제: 지운 내용 전체(Prev)를 들고 있다가 되살린다
    class RemoveItemWork final : public Base::Work
    {
    public:
        RemoveItemWork(FakePlayer& player, const int64_t id) noexcept : _player(player), _id(id)
        {
        }
        ~RemoveItemWork() override = default;
        RemoveItemWork(const RemoveItemWork&) = delete;
        RemoveItemWork& operator=(const RemoveItemWork&) = delete;
        RemoveItemWork(RemoveItemWork&&) = delete;
        RemoveItemWork& operator=(RemoveItemWork&&) = delete;

        void Apply() override
        {
            _prev = _player.items.at(_id);
            _player.items.erase(_id);
        }
        void Rollback() override
        {
            _player.items.emplace(_id, _prev);
            _player.rollbackLog.emplace_back("remove");
        }

    private:
        FakePlayer& _player;
        int64_t _id;
        std::string _prev{};
    };

    // Apply 가 던지는 Work(리뷰 G10: 할당 실패, 컨테이너 예외 등)
    class ThrowingWork final : public Base::Work
    {
    public:
        ThrowingWork() noexcept = default;
        ~ThrowingWork() override = default;
        ThrowingWork(const ThrowingWork&) = delete;
        ThrowingWork& operator=(const ThrowingWork&) = delete;
        ThrowingWork(ThrowingWork&&) = delete;
        ThrowingWork& operator=(ThrowingWork&&) = delete;

        void Apply() override
        {
            throw std::runtime_error("apply failed");
        }
        void Rollback() override
        {
        }
    };

    enum class TestError : int32_t
    {
        Success = 0,
        NotEnoughGold = 1,
        InventoryFull = 2,
    };

    // 서버별 파생(ZoneUnitOfWork 등)과 같은 모양: 결말은 파생 소멸자에서. 시험에서는 실패면 Rollback 만 한다.
    class TestUnitOfWork final : public Base::UnitOfWork
    {
    public:
        explicit TestUnitOfWork(const Base::Ruid requestId) noexcept : UnitOfWork(requestId)
        {
        }
        TestUnitOfWork(const TestUnitOfWork&) = delete;
        TestUnitOfWork& operator=(const TestUnitOfWork&) = delete;
        TestUnitOfWork(TestUnitOfWork&&) = delete;
        TestUnitOfWork& operator=(TestUnitOfWork&&) = delete;

        ~TestUnitOfWork() noexcept
        {
            if (HasError())
            {
                Rollback();
            }
        }
    };

    const Base::Ruid RequestId{12345};
} // namespace

TEST(UnitOfWorkTest, AddAppliesAndRecords)
{
    FakePlayer player;
    TestUnitOfWork uow(RequestId);
    EXPECT_TRUE(uow.IsEmpty());

    uow.Add<GoldWork>(player, -300);
    uow.Add<AddItemWork>(player, 2, "shield");

    EXPECT_EQ(player.gold, 700);
    EXPECT_EQ(player.items.size(), 2u);
    EXPECT_EQ(uow.Count(), 2u);
    EXPECT_FALSE(uow.HasError());
    EXPECT_EQ(uow.RequestId(), RequestId);
}

TEST(UnitOfWorkTest, SuccessKeepsChanges)
{
    FakePlayer player;
    {
        TestUnitOfWork uow(RequestId);
        uow.Add<GoldWork>(player, 500);
        uow.Add<TitleWork>(player, "hero");
        uow.Add<RemoveItemWork>(player, 1);
    }
    EXPECT_EQ(player.gold, 1500);
    EXPECT_EQ(player.title, "hero");
    EXPECT_TRUE(player.items.empty());
    EXPECT_TRUE(player.rollbackLog.empty());
}

TEST(UnitOfWorkTest, ErrorRollsBackEverythingInReverseOrder)
{
    const FakePlayer before;
    FakePlayer player;
    {
        TestUnitOfWork uow(RequestId);
        uow.Add<GoldWork>(player, -300);
        uow.Add<TitleWork>(player, "hero");
        uow.Add<AddItemWork>(player, 2, "shield");
        uow.Add<RemoveItemWork>(player, 1);
        uow.SetErrorCode(TestError::InventoryFull);
    }
    EXPECT_EQ(player.gold, before.gold);
    EXPECT_EQ(player.title, before.title);
    EXPECT_EQ(player.items, before.items);
    const std::vector<std::string> expected{"remove", "add", "title:none", "gold"};
    EXPECT_EQ(player.rollbackLog, expected);
}

// 같은 값을 두 번 Set 하면 역순이어야 처음 값으로 돌아온다(앞에서부터 되돌리면 중간 값 "a" 가 남는다)
TEST(UnitOfWorkTest, ReverseOrderRestoresFirstValueOfRepeatedSet)
{
    FakePlayer player;
    {
        TestUnitOfWork uow(RequestId);
        uow.Add<TitleWork>(player, "a");
        uow.Add<TitleWork>(player, "b");
        EXPECT_EQ(player.title, "b");
        uow.SetErrorCode(TestError::NotEnoughGold);
    }
    EXPECT_EQ(player.title, "none");
}

TEST(UnitOfWorkTest, KeepsFirstErrorCode)
{
    FakePlayer player;
    TestUnitOfWork uow(RequestId);
    uow.SetErrorCode(TestError::NotEnoughGold);
    uow.SetErrorCode(TestError::InventoryFull);
    EXPECT_TRUE(uow.HasError());
    EXPECT_EQ(uow.Error(), static_cast<int32_t>(TestError::NotEnoughGold));
}

TEST(UnitOfWorkTest, ErrorWithoutWorkDoesNothing)
{
    const FakePlayer before;
    FakePlayer player;
    {
        TestUnitOfWork uow(RequestId);
        uow.SetErrorCode(TestError::NotEnoughGold);
    }
    EXPECT_EQ(player.gold, before.gold);
    EXPECT_TRUE(player.rollbackLog.empty());
}

// 목록이 여러 번 늘어나도(꽉 찼을 때 두 배, Codex 리뷰 R1) 모두 기록되고 모두 되돌아간다
TEST(UnitOfWorkTest, ManyWorksAllRollBack)
{
    FakePlayer player;
    {
        TestUnitOfWork uow(RequestId);
        for (int64_t i = 0; i < 100; ++i)
        {
            uow.Add<GoldWork>(player, 1);
        }
        EXPECT_EQ(uow.Count(), 100u);
        EXPECT_EQ(player.gold, 1100);
        uow.SetErrorCode(TestError::NotEnoughGold);
    }
    EXPECT_EQ(player.gold, 1000);
    EXPECT_EQ(player.rollbackLog.size(), 100u);
}

// 두 번째 Apply 가 던지면 프로세스가 끝난다(리뷰 G10). 예외가 스코프를 빠져나가면 파생 소멸자가 실패 표시 없이 결말을
// 내 앞서 적용한 골드 차감이 성공으로 확정되기 때문이다(Add 가 noexcept, Work.h·결정 006). 수정 전에는 예외가 나와 골드
// 700 이 성공으로 남았다.
TEST(UnitOfWorkDeathTest, ApplyThatThrowsEndsProcess)
{
    EXPECT_DEATH(
        {
            FakePlayer player;
            TestUnitOfWork uow(RequestId);
            uow.Add<GoldWork>(player, -300);
            uow.Add<ThrowingWork>();
        },
        "");
}
