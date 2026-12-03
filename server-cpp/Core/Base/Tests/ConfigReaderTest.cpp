#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "Base/ConfigReader.h"

namespace
{
    using Base::ConfigReader;

    struct LaneConfig
    {
        std::string name{};
        int32_t count{};
        CONFIG_FIELDS(name, count)
    };

    // 64비트 끝값(리뷰 R1: nlohmann 의 부호 섞인 비교는 -1 과 UINT64_MAX 를 같다고 본다)
    struct WideConfig
    {
        uint64_t u{};
        int64_t i{};
        CONFIG_FIELDS(u, i)
    };

    // 리뷰 2차: 매크로 매개변수와 같은 이름의 필드(path, json), vector<bool>(프록시 원소)
    struct EdgeNamesConfig
    {
        std::string path{};
        std::string json{};
        std::vector<bool> flags{};
        CONFIG_FIELDS(path, json, flags)
    };

    struct TestConfig
    {
        uint16_t port{};
        bool verbose{};
        float tickSeconds{};
        std::vector<LaneConfig> lanes{};
        CONFIG_FIELDS(port, verbose, tickSeconds, lanes)
    };

    constexpr auto Valid = R"({
        // 주석은 허용한다
        "port": 7000,
        "verbose": true,
        "tickSeconds": 0.1, /* 100ms */
        "lanes": [ { "name": "zone", "count": 4 }, { "name": "db", "count": 2 } ]
    })";

    // 오류 글에 기대한 조각이 들어 있는지 본다(어디가 틀렸는지 알려 주는가).
    void ExpectError(const std::string_view text, const std::string_view expected)
    {
        const auto config = ConfigReader::Parse<TestConfig>(text, "test.json");
        ASSERT_FALSE(config.has_value()) << "should fail: " << text;
        EXPECT_TRUE(config.error().contains("test.json: ")) << config.error();
        EXPECT_TRUE(config.error().contains(expected)) << config.error();
    }
} // namespace

TEST(ConfigReader, ReadsNestedStructsWithComments)
{
    const auto config = ConfigReader::Parse<TestConfig>(Valid, "test.json");
    ASSERT_TRUE(config.has_value()) << config.error();
    EXPECT_EQ(config->port, 7000);
    EXPECT_TRUE(config->verbose);
    EXPECT_FLOAT_EQ(config->tickSeconds, 0.1f); // float 로 담으면 0.1 과 조금 다르지만 같은 값으로 본다
    ASSERT_EQ(config->lanes.size(), 2u);
    EXPECT_EQ(config->lanes[1].name, "db");
    EXPECT_EQ(config->lanes[1].count, 2);
}

TEST(ConfigReader, IntegerForFloatFieldIsFine)
{
    const auto config = ConfigReader::Parse<TestConfig>(
        R"({ "port": 1, "verbose": false, "tickSeconds": 1, "lanes": [] })", "test.json");
    ASSERT_TRUE(config.has_value()) << config.error();
    EXPECT_FLOAT_EQ(config->tickSeconds, 1.0f);
}

TEST(ConfigReader, MissingKeyFails)
{
    ExpectError(R"({ "port": 1, "verbose": false, "lanes": [] })", "/tickSeconds is missing");
    ExpectError(R"({ "port": 1, "verbose": false, "tickSeconds": 1, "lanes": [ { "name": "zone" } ] })",
                "/lanes/0/count is missing");
}

TEST(ConfigReader, UnknownKeyFails)
{
    ExpectError(R"({ "port": 1, "prot": 2, "verbose": false, "tickSeconds": 1, "lanes": [] })", "unknown key /prot");
    ExpectError(R"({ "port": 1, "verbose": false, "tickSeconds": 1,
                     "lanes": [ { "name": "zone", "count": 4, "cuont": 5 } ] })",
                "unknown key /lanes/0/cuont");
}

TEST(ConfigReader, ValueThatDoesNotFitFails)
{
    ExpectError(R"({ "port": 70000, "verbose": false, "tickSeconds": 1, "lanes": [] })",
                "/port value 70000 is out of range");
    ExpectError(R"({ "port": -1, "verbose": false, "tickSeconds": 1, "lanes": [] })", "/port value -1 is out of range");
    ExpectError(R"({ "port": 1.5, "verbose": false, "tickSeconds": 1, "lanes": [] })", "/port expected integer");
    ExpectError(R"({ "port": true, "verbose": false, "tickSeconds": 1, "lanes": [] })", "/port expected integer");
    // 리뷰 R2: 범위 밖 실수 → 정수는 바꾸기 전에 거절한다(static_cast 하면 정의되지 않은 동작)
    ExpectError(R"({ "port": 1e100, "verbose": false, "tickSeconds": 1, "lanes": [] })", "/port expected integer");
    // 리뷰 R3: float 에 담을 수 없는 값(바꾸면 무한대)
    ExpectError(R"({ "port": 1, "verbose": false, "tickSeconds": 1e100, "lanes": [] })", "/tickSeconds value");
    ExpectError(R"({ "port": 1, "verbose": false, "tickSeconds": -1e100, "lanes": [] })", "/tickSeconds value");
}

// 리뷰 C1-05: 좁은 정수 타입의 정확한 경계(부호 있는 쪽의 최솟값 아래 포함)
TEST(ConfigReader, NarrowIntegerBoundaries)
{
    const auto lane = [](const std::string& count)
    { return ConfigReader::Parse<LaneConfig>(R"({ "name": "a", "count": )" + count + " }", "test.json"); };
    ASSERT_TRUE(lane("-2147483648").has_value());
    EXPECT_EQ(lane("-2147483648")->count, INT32_MIN);
    ASSERT_TRUE(lane("2147483647").has_value());
    EXPECT_EQ(lane("2147483647")->count, INT32_MAX);
    EXPECT_FALSE(lane("-2147483649").has_value());
    EXPECT_FALSE(lane("2147483648").has_value());

    ExpectError(R"({ "port": 65536, "verbose": false, "tickSeconds": 1, "lanes": [] })",
                "/port value 65536 is out of range");
    const auto top = ConfigReader::Parse<TestConfig>(
        R"({ "port": 65535, "verbose": false, "tickSeconds": 1, "lanes": [] })", "test.json");
    ASSERT_TRUE(top.has_value()) << top.error();
    EXPECT_EQ(top->port, 65535);
}

TEST(ConfigReader, SixtyFourBitLimits)
{
    const auto edge =
        ConfigReader::Parse<WideConfig>(R"({ "u": 18446744073709551615, "i": -9223372036854775808 })", "test.json");
    ASSERT_TRUE(edge.has_value()) << edge.error();
    EXPECT_EQ(edge->u, UINT64_MAX);
    EXPECT_EQ(edge->i, INT64_MIN);

    const auto negativeUnsigned = ConfigReader::Parse<WideConfig>(R"({ "u": -1, "i": 0 })", "test.json");
    ASSERT_FALSE(negativeUnsigned.has_value());
    EXPECT_TRUE(negativeUnsigned.error().contains("/u value -1 is out of range")) << negativeUnsigned.error();

    const auto tooBigSigned = ConfigReader::Parse<WideConfig>(R"({ "u": 0, "i": 18446744073709551615 })", "test.json");
    ASSERT_FALSE(tooBigSigned.has_value());
    EXPECT_TRUE(tooBigSigned.error().contains("/i value 18446744073709551615 is out of range")) << tooBigSigned.error();
}

TEST(ConfigReader, FieldsNamedPathOrJsonAndBoolVector)
{
    const auto config = ConfigReader::Parse<EdgeNamesConfig>(
        R"({ "path": "logs", "json": "a.json", "flags": [ true, false, true ] })", "test.json");
    ASSERT_TRUE(config.has_value()) << config.error();
    EXPECT_EQ(config->path, "logs");
    EXPECT_EQ(config->json, "a.json");
    EXPECT_EQ(config->flags, (std::vector<bool>{true, false, true}));

    const auto bad = ConfigReader::Parse<EdgeNamesConfig>(R"({ "path": "", "json": "", "flags": [ 1 ] })", "test.json");
    ASSERT_FALSE(bad.has_value());
    EXPECT_TRUE(bad.error().contains("/flags/0 expected bool")) << bad.error();
}

TEST(ConfigReader, WrongTypeFails)
{
    ExpectError(R"({ "port": "7000", "verbose": false, "tickSeconds": 1, "lanes": [] })", "/port expected integer");
    ExpectError(R"({ "port": 1, "verbose": 1, "tickSeconds": 1, "lanes": [] })", "/verbose expected bool");
    ExpectError(R"({ "port": 1, "verbose": false, "tickSeconds": 1, "lanes": {} })", "/lanes expected array");
    ExpectError(R"({ "port": 1, "verbose": false, "tickSeconds": 1, "lanes": [ null ] })", "/lanes/0 expected object");
    ExpectError(R"([ 1 ])", "/ expected object");
}

TEST(ConfigReader, SyntaxErrorAndTrailingCommaFail)
{
    ExpectError(R"({ "port": 1, )", "invalid JSON");
    ExpectError(R"({ "port": 1, "verbose": false, "tickSeconds": 1, "lanes": [], })", "invalid JSON");
}

TEST(ConfigReader, ReadsFileAndReportsMissingFile)
{
    const auto path = std::filesystem::temp_directory_path() / "mmo_server_lab_config_reader_test.json";
    {
        std::ofstream file{path, std::ios::binary};
        file << Valid;
    }
    const auto config = ConfigReader::Read<TestConfig>(path);
    std::filesystem::remove(path);
    ASSERT_TRUE(config.has_value()) << config.error();
    EXPECT_EQ(config->port, 7000);

    const auto missing = ConfigReader::Read<TestConfig>(path);
    ASSERT_FALSE(missing.has_value());
    EXPECT_TRUE(missing.error().contains("cannot open file")) << missing.error();
}
