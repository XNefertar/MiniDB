#include "minidb/common/log.h"

#include <algorithm>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace minidb::common {
namespace {

struct LoggerGuard {
    LogLevel old_level{Logger::Instance().GetLevel()};
    ~LoggerGuard() {
        Logger::Instance().SetSink({});
        Logger::Instance().SetLevel(old_level);
    }
};

TEST(LoggerTest, LogsFormattedLineWithFields) {
    LoggerGuard guard;
    std::vector<std::string> lines;
    Logger::Instance().SetSink([&lines](std::string_view line) {
        lines.emplace_back(line);
    });
    Logger::Instance().SetLevel(LogLevel::kInfo);

    Logger::Instance().Log(LogLevel::kInfo, "storage", "page loaded",
                           {{"page_id", "42"}, {"shard", "1"}});

    ASSERT_EQ(lines.size(), 1u);
    const std::string& line = lines.front();
    EXPECT_NE(line.find("[INFO]"), std::string::npos);
    EXPECT_NE(line.find("[storage]"), std::string::npos);
    EXPECT_NE(line.find("page loaded"), std::string::npos);
    EXPECT_NE(line.find("page_id=42"), std::string::npos);
    EXPECT_NE(line.find("shard=1"), std::string::npos);
    EXPECT_EQ(line.back(), '\n');
}

TEST(LoggerTest, LevelFilteringDropsLowerLevels) {
    LoggerGuard guard;
    std::vector<std::string> lines;
    Logger::Instance().SetSink([&lines](std::string_view line) {
        lines.emplace_back(line);
    });
    Logger::Instance().SetLevel(LogLevel::kWarn);

    Logger::Instance().Log(LogLevel::kDebug, "m", "debug");
    Logger::Instance().Log(LogLevel::kInfo, "m", "info");
    Logger::Instance().Log(LogLevel::kWarn, "m", "warn");
    Logger::Instance().Log(LogLevel::kError, "m", "error");

    ASSERT_EQ(lines.size(), 2u);
    EXPECT_NE(lines[0].find("warn"), std::string::npos);
    EXPECT_NE(lines[1].find("error"), std::string::npos);
}

TEST(LoggerTest, EscapesFieldValuesAndMessageNewlines) {
    LoggerGuard guard;
    std::vector<std::string> lines;
    Logger::Instance().SetSink([&lines](std::string_view line) {
        lines.emplace_back(line);
    });
    Logger::Instance().SetLevel(LogLevel::kTrace);

    Logger::Instance().Log(LogLevel::kError, "mod", "line1\nline2",
                           {{"quoted", "a b\"c"}});

    ASSERT_EQ(lines.size(), 1u);
    const std::string& line = lines.front();
    EXPECT_NE(line.find("line1\\nline2"), std::string::npos);
    EXPECT_NE(line.find("quoted=\"a b\\\"c\""), std::string::npos);
    EXPECT_EQ(std::count(line.begin(), line.end(), '\n'), 1);
}

TEST(LoggerTest, ConcurrentLogsAreSerialized) {
    LoggerGuard guard;
    std::vector<std::string> lines;
    Logger::Instance().SetSink([&lines](std::string_view line) {
        lines.emplace_back(line);
    });
    Logger::Instance().SetLevel(LogLevel::kTrace);

    constexpr int kThreads = 4;
    constexpr int kPerThread = 25;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([i] {
            for (int j = 0; j < kPerThread; ++j) {
                Logger::Instance().Log(LogLevel::kInfo, "thread",
                                       "message");
            }
            (void)i;
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    EXPECT_EQ(lines.size(), static_cast<std::size_t>(kThreads * kPerThread));
}

TEST(LoggerTest, MacrosForwardLevelMessageAndFields) {
    LoggerGuard guard;
    std::vector<std::string> lines;
    Logger::Instance().SetSink([&lines](std::string_view line) {
        lines.emplace_back(line);
    });
    Logger::Instance().SetLevel(LogLevel::kTrace);

    LOG_INFO("config", "loaded", {{"key", "a"}, {"value", "b"}});
    LOG_WARN("config", "plain message");

    ASSERT_EQ(lines.size(), 2u);
    EXPECT_NE(lines[0].find("[INFO] [config]"), std::string::npos);
    EXPECT_NE(lines[0].find("key=a"), std::string::npos);
    EXPECT_NE(lines[0].find("value=b"), std::string::npos);
    EXPECT_NE(lines[1].find("[WARN] [config]"), std::string::npos);
    EXPECT_NE(lines[1].find("plain message"), std::string::npos);
}

} // namespace
} // namespace minidb::common
