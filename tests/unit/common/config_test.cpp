#include "minidb/common/config.h"

#include <gtest/gtest.h>

namespace minidb::common {
namespace {

TEST(ConfigManagerTest, DefaultsContainBaselineKeys) {
    auto config = ConfigManager::FromDefaults();
    ASSERT_TRUE(config.ok());

    const auto page_size = config.value().GetBytes("storage.page_size_bytes");
    ASSERT_TRUE(page_size.ok());
    EXPECT_EQ(page_size.value(), 16384u);

    const auto partitions = config.value().GetU64("cluster.num_partitions");
    ASSERT_TRUE(partitions.ok());
    EXPECT_EQ(partitions.value(), 256u);

    const auto port = config.value().GetU64("network.rpc_port");
    ASSERT_TRUE(port.ok());
    EXPECT_EQ(port.value(), 7000u);

    EXPECT_FALSE(config.value().Raw().empty());
}

TEST(ConfigManagerTest, SetAndGetTypedValues) {
    ConfigManager config;
    ASSERT_TRUE(config.Set("answer", "42").ok());
    ASSERT_TRUE(config.Set("negative", "-7").ok());
    ASSERT_TRUE(config.Set("flag", "true").ok());
    ASSERT_TRUE(config.Set("name", "minidb").ok());

    const auto u64 = config.GetU64("answer");
    ASSERT_TRUE(u64.ok());
    EXPECT_EQ(u64.value(), 42u);

    const auto i64 = config.GetI64("negative");
    ASSERT_TRUE(i64.ok());
    EXPECT_EQ(i64.value(), -7);

    const auto flag = config.GetBool("flag");
    ASSERT_TRUE(flag.ok());
    EXPECT_TRUE(flag.value());

    const auto name = config.GetString("name");
    ASSERT_TRUE(name.ok());
    EXPECT_EQ(name.value(), "minidb");
}

TEST(ConfigManagerTest, MissingKeyReturnsNotFound) {
    ConfigManager config;
    const auto result = config.GetU64("missing");
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), ErrorCode::kNotFound);
}

TEST(ConfigManagerTest, InvalidValuesReturnInvalidArgument) {
    ConfigManager config;
    ASSERT_TRUE(config.Set("u64", "12abc").ok());
    ASSERT_TRUE(config.Set("negative", "-1").ok());
    ASSERT_TRUE(config.Set("bool", "maybe").ok());
    ASSERT_TRUE(config.Set("i64", "99999999999999999999999").ok());

    EXPECT_EQ(config.GetU64("u64").status().code(),
              ErrorCode::kInvalidArgument);
    EXPECT_EQ(config.GetU64("negative").status().code(),
              ErrorCode::kInvalidArgument);
    EXPECT_EQ(config.GetBool("bool").status().code(),
              ErrorCode::kInvalidArgument);
    EXPECT_EQ(config.GetI64("i64").status().code(),
              ErrorCode::kInvalidArgument);
}

TEST(ConfigManagerTest, SetRejectsEmptyOrWhitespaceKey) {
    ConfigManager config;
    EXPECT_EQ(config.Set("", "1").code(), ErrorCode::kInvalidArgument);
    EXPECT_EQ(config.Set("bad key", "1").code(), ErrorCode::kInvalidArgument);
}

TEST(ConfigManagerTest, ParsesByteSizesAndDurations) {
    ConfigManager config;
    ASSERT_TRUE(config.Set("plain", "4096").ok());
    ASSERT_TRUE(config.Set("kib", "16KiB").ok());
    ASSERT_TRUE(config.Set("mb", "2 MB").ok());
    ASSERT_TRUE(config.Set("us", "250us").ok());
    ASSERT_TRUE(config.Set("ms", "10ms").ok());
    ASSERT_TRUE(config.Set("seconds", "5s").ok());

    EXPECT_EQ(config.GetBytes("plain").value(), 4096u);
    EXPECT_EQ(config.GetBytes("kib").value(), 16384u);
    EXPECT_EQ(config.GetBytes("mb").value(), 2u * 1024u * 1024u);
    EXPECT_EQ(config.GetMicros("plain").value(), 4096u);
    EXPECT_EQ(config.GetMicros("us").value(), 250u);
    EXPECT_EQ(config.GetMicros("ms").value(), 10000u);
    EXPECT_EQ(config.GetMicros("seconds").value(), 5'000'000u);
}

TEST(ConfigManagerTest, RejectsOverflowInScaledValues) {
    ConfigManager config;
    ASSERT_TRUE(config.Set("huge", "18446744073709551615KiB").ok());
    EXPECT_EQ(config.GetBytes("huge").status().code(),
              ErrorCode::kInvalidArgument);
}

} // namespace
} // namespace minidb::common
