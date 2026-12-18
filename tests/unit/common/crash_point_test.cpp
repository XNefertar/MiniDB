#include "minidb/common/crash_point.h"

#include <gtest/gtest.h>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace minidb::common {
namespace {

struct CrashPointGuard {
    CrashPointGuard() { CrashPoint::ResetForTest(); }
    ~CrashPointGuard() { CrashPoint::ResetForTest(); }
};

TEST(CrashPointTest, DisabledByDefaultDoesNotCrash) {
    CrashPointGuard guard;
    CrashPoint::Hit("wal.append.before_write");
}

TEST(CrashPointTest, EnabledWithoutTargetOrMismatchDoesNotCrash) {
    CrashPointGuard guard;
    CrashPoint::SetEnabled(true);
    CrashPoint::Hit("wal.append.before_write");

    CrashPoint::SetTargetName("wal.fsync.after");
    CrashPoint::Hit("wal.append.before_write");
}

TEST(CrashPointTest, ResetForTestClearsTargetAndDisables) {
    CrashPointGuard guard;
    CrashPoint::SetTargetName("test.point");
    CrashPoint::SetEnabled(true);
    CrashPoint::ResetForTest();

    CrashPoint::Hit("test.point");
}

#if defined(__unix__) || defined(__APPLE__)
TEST(CrashPointTest, MatchingHitExitsWithCodeNine) {
    CrashPointGuard guard;
    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);

    if (pid == 0) {
        CrashPoint::SetTargetName("test.point");
        CrashPoint::SetEnabled(true);
        CrashPoint::Hit("test.point");
        ::_exit(0);
    }

    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 9);
}
#endif

} // namespace
} // namespace minidb::common
