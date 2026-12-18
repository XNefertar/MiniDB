#include "minidb/common/result.h"

#include <memory>
#include <string>
#include <utility>

#include <gtest/gtest.h>

namespace minidb::common {
namespace {

TEST(ResultTest, HoldsValueAndReportsOk) {
    const Result<int> result{42};
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.status().ok());
    EXPECT_EQ(result.value(), 42);
}

TEST(ResultTest, HoldsErrorStatus) {
    const Result<int> result{Status::NotFound("missing row")};
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), ErrorCode::kNotFound);
    EXPECT_EQ(result.status().message(), "missing row");
}

TEST(ResultTest, ValueAccessQualifiers) {
    Result<std::string> result{std::string{"hello"}};
    EXPECT_EQ(result.value(), "hello");

    const Result<std::string>& const_ref = result;
    EXPECT_EQ(const_ref.value(), "hello");

    std::string moved = std::move(result).value();
    EXPECT_EQ(moved, "hello");
    EXPECT_TRUE(result.ok());
}

TEST(ResultTest, StatusAccessQualifiers) {
    Result<int> result{Status::InvalidArgument("bad")};
    const Result<int>& const_ref = result;
    EXPECT_EQ(const_ref.status().code(), ErrorCode::kInvalidArgument);

    Status moved = std::move(result).status();
    EXPECT_EQ(moved.code(), ErrorCode::kInvalidArgument);
    EXPECT_EQ(moved.message(), "bad");
}

TEST(ResultTest, SupportsMoveOnlyValues) {
    auto value = std::make_unique<int>(7);
    int* raw = value.get();
    Result<std::unique_ptr<int>> result{std::move(value)};
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.value().get(), raw);
    EXPECT_EQ(*result.value(), 7);
}

TEST(ResultTest, ValueTypeCanBeStatus) {
    const Result<Status> result{Status::NotFound("nested")};
    ASSERT_TRUE(result.ok());
    ASSERT_TRUE(result.value().ok() == false);
    EXPECT_EQ(result.value().code(), ErrorCode::kNotFound);
}

} // namespace
} // namespace minidb::common
