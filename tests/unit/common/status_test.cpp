#include "minidb/common/status.h"

#include <cerrno>
#include <string_view>

#include <gtest/gtest.h>

namespace minidb::common {
namespace {

TEST(StatusTest, OkStatusIsDefaultAndReportsOk) {
    const Status status;
    EXPECT_TRUE(status.ok());
    EXPECT_EQ(status.code(), ErrorCode::kOk);
    EXPECT_EQ(status.message(), "");
    EXPECT_EQ(status.system_errno(), 0);
    EXPECT_EQ(status.ToString(), "OK");
}

TEST(StatusTest, ErrorStoresCodeMessageAndErrno) {
    const Status status =
        Status::Error(ErrorCode::kIOError, "disk full", ENOSPC);
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), ErrorCode::kIOError);
    EXPECT_EQ(status.message(), "disk full");
    EXPECT_EQ(status.system_errno(), ENOSPC);

    const std::string text = status.ToString();
    EXPECT_NE(text.find("IOError(2000)"), std::string::npos);
    EXPECT_NE(text.find("disk full"), std::string::npos);
    EXPECT_NE(text.find("errno=" + std::to_string(ENOSPC)), std::string::npos);
}

TEST(StatusTest, ConvenienceFactoriesSetExpectedCodes) {
    const auto invalid = Status::InvalidArgument("bad arg");
    EXPECT_EQ(invalid.code(), ErrorCode::kInvalidArgument);
    EXPECT_EQ(invalid.message(), "bad arg");

    const auto missing = Status::NotFound("no such key");
    EXPECT_EQ(missing.code(), ErrorCode::kNotFound);
    EXPECT_EQ(missing.message(), "no such key");

    const auto io = Status::IOError("read failed", EIO);
    EXPECT_EQ(io.code(), ErrorCode::kIOError);
    EXPECT_EQ(io.system_errno(), EIO);
}

TEST(StatusTest, ErrorCodeNamesCoverAllCategories) {
    const auto check = [](ErrorCode code, std::string_view name,
                          std::string_view prefix) {
        const Status status = Status::Error(code, {});
        const std::string text = status.ToString();
        EXPECT_NE(text.find(std::string{name} + "("), std::string::npos)
            << text;
        EXPECT_EQ(text.rfind(std::string{prefix}, 0), 0u) << text;
    };

    EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::kInvalidArgument), 1000u);
    EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::kIOError), 2000u);
    EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::kSyntaxError), 3000u);
    EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::kTxnAborted), 4000u);
    EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::kConnectionClosed), 5000u);
    EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::kNotLeader), 6000u);

    check(ErrorCode::kSyntaxError, "SyntaxError", "");
    check(ErrorCode::kWriteConflict, "WriteConflict", "");
    check(ErrorCode::kConnectionClosed, "ConnectionClosed", "");
    check(ErrorCode::kNotLeader, "NotLeader", "");
    check(ErrorCode::kConfigVersionMismatch, "ConfigVersionMismatch", "");
    check(ErrorCode::kStateMachineDiverged, "StateMachineDiverged", "");
}

TEST(StatusTest, OkStatusWithMessageFormatsPrefixedMessage) {
    const Status status = Status::Error(ErrorCode::kOk, "already done");
    EXPECT_TRUE(status.ok());
    EXPECT_EQ(status.ToString(), "OK: already done");
}

} // namespace
} // namespace minidb::common
