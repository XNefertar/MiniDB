#include "minidb/common/check.h"

#include <gtest/gtest.h>

namespace minidb::common {
namespace {

TEST(CheckTest, CheckPassesAndEvaluatesConditionOnce) {
    int evaluations = 0;
    CHECK(++evaluations == 1);
    EXPECT_EQ(evaluations, 1);
}

TEST(CheckTest, CheckFailureAborts) {
    EXPECT_DEATH(CHECK(1 == 2), "CHECK failed");
}

TEST(CheckTest, CheckSupportsExpressions) {
    const int value = 7;
    CHECK(value == 7);
    CHECK(value > 0 && value < 10);
}

#ifndef NDEBUG
TEST(CheckTest, DCheckFailureAbortsInDebug) {
    EXPECT_DEATH(DCHECK(false), "CHECK failed");
}
#endif

TEST(CheckTest, DCheckPasses) {
    int evaluations = 0;
    DCHECK(++evaluations == 1);
#ifndef NDEBUG
    EXPECT_EQ(evaluations, 1);
#else
    EXPECT_EQ(evaluations, 0);
#endif
}

} // namespace
} // namespace minidb::common
