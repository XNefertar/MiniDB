#include "minidb/storage/disk_manager.h"

#include "storage/disk/io_backend.h"
#include "storage/disk/meta_format.h"
#include "storage/disk/meta_store.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include <gtest/gtest.h>

namespace minidb::storage {
namespace {

class TempDir {
public:
    TempDir() {
        static std::atomic<std::uint64_t> counter{0};
        const auto stamp = std::chrono::steady_clock::now()
                               .time_since_epoch()
                               .count();
        _path = std::filesystem::temp_directory_path() /
                ("minidb_disk_open_" + std::to_string(stamp) + "_" +
                 std::to_string(counter.fetch_add(1)));
        std::filesystem::create_directories(_path);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(_path, ec);
    }

    const std::filesystem::path& Path() const { return _path; }

private:
    std::filesystem::path _path;
};

DiskManagerOptions MakeOptions(const std::filesystem::path& data_dir) {
    DiskManagerOptions options;
    options.data_dir = data_dir;
    options.shard_id = 3;
    options.max_open_files = 16;
    return options;
}

TEST(DiskManagerOpenTest, RejectsInvalidOptions) {
    auto options = MakeOptions({});
    auto result = DiskManager::Open(options);
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), common::ErrorCode::kInvalidArgument);

    TempDir temp;
    options = MakeOptions(temp.Path() / "shard");
    options.max_open_files = 0;
    result = DiskManager::Open(options);
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), common::ErrorCode::kInvalidArgument);
}

TEST(DiskManagerOpenTest, CreatesFreshShardAndCanReopen) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard_3";
    const auto options = MakeOptions(shard_dir);

    auto opened = DiskManager::Open(options);
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    auto manager = std::move(opened).value();
    ASSERT_NE(manager, nullptr);

    auto stats = manager->Stats();
    ASSERT_TRUE(stats.ok()) << stats.status().ToString();
    EXPECT_EQ(stats.value().file_count, 0u);
    EXPECT_EQ(stats.value().total_pages, 0u);
    EXPECT_EQ(stats.value().allocated_pages, 0u);
    EXPECT_EQ(stats.value().free_pages, 0u);

    ASSERT_TRUE(manager->Close().ok());
    ASSERT_TRUE(std::filesystem::is_directory(shard_dir));
    EXPECT_TRUE(std::filesystem::exists(shard_dir / "meta.a"));

    auto reopened = DiskManager::Open(options);
    ASSERT_TRUE(reopened.ok()) << reopened.status().ToString();
    ASSERT_TRUE(reopened.value()->Close().ok());
}

TEST(DiskManagerOpenTest, RejectsShardIdMismatch) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard";
    auto options = MakeOptions(shard_dir);

    auto opened = DiskManager::Open(options);
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    ASSERT_TRUE(opened.value()->Close().ok());

    options.shard_id = 99;
    auto mismatched = DiskManager::Open(options);
    ASSERT_FALSE(mismatched.ok());
    EXPECT_EQ(mismatched.status().code(),
              common::ErrorCode::kInvalidArgument);
}

TEST(DiskManagerOpenTest, RejectsCorruptedMetadata) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard";
    const auto options = MakeOptions(shard_dir);

    auto opened = DiskManager::Open(options);
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    ASSERT_TRUE(opened.value()->Close().ok());

    {
        std::ofstream out(shard_dir / "meta.a",
                          std::ios::binary | std::ios::trunc);
        out << "not valid metadata";
    }

    auto corrupted = DiskManager::Open(options);
    ASSERT_FALSE(corrupted.ok());
    EXPECT_EQ(corrupted.status().code(), common::ErrorCode::kPageCorrupted);
}

TEST(DiskManagerOpenTest, FallsBackToOtherMetadataSlot) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard";
    const auto options = MakeOptions(shard_dir);

    auto opened = DiskManager::Open(options);
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    ASSERT_TRUE(opened.value()->Close().ok());

    internal::PosixIoBackend io;
    internal::MetaStore store(shard_dir, &io);
    internal::MetaSnapshot snapshot;
    snapshot.shard_id = options.shard_id;
    snapshot.generation = 2;
    snapshot.next_file_id = 1;
    ASSERT_TRUE(store.Persist(snapshot).ok());
    ASSERT_TRUE(std::filesystem::exists(shard_dir / "meta.b"));

    {
        std::ofstream out(shard_dir / "meta.b",
                          std::ios::binary | std::ios::trunc);
        out << "corrupted";
    }

    auto reopened = DiskManager::Open(options);
    ASSERT_TRUE(reopened.ok()) << reopened.status().ToString();
    ASSERT_TRUE(reopened.value()->Close().ok());
}

TEST(DiskManagerOpenTest, ValidatesReferencedDataFiles) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard";
    std::filesystem::create_directories(shard_dir);

    internal::PosixIoBackend io;
    internal::MetaStore store(shard_dir, &io);
    internal::MetaSnapshot snapshot;
    snapshot.shard_id = 7;
    snapshot.generation = 1;
    snapshot.next_file_id = 2;
    snapshot.files.push_back(internal::MetaFileEntry{1, 1});
    ASSERT_TRUE(store.Persist(snapshot).ok());

    auto options = MakeOptions(shard_dir);
    options.shard_id = 7;

    auto missing = DiskManager::Open(options);
    ASSERT_FALSE(missing.ok());
    EXPECT_EQ(missing.status().code(), common::ErrorCode::kPageCorrupted);

    const auto data_path = shard_dir / "data_1.db";
    {
        std::ofstream out(data_path, std::ios::binary | std::ios::trunc);
        out << "wrong size";
    }
    auto wrong_size = DiskManager::Open(options);
    ASSERT_FALSE(wrong_size.ok());
    EXPECT_EQ(wrong_size.status().code(), common::ErrorCode::kPageCorrupted);

    std::filesystem::resize_file(data_path, kDiskPageSize);
    auto valid = DiskManager::Open(options);
    ASSERT_TRUE(valid.ok()) << valid.status().ToString();
    auto stats = valid.value()->Stats();
    ASSERT_TRUE(stats.ok());
    EXPECT_EQ(stats.value().file_count, 1u);
    EXPECT_EQ(stats.value().total_pages, 1u);
    EXPECT_EQ(stats.value().allocated_pages, 1u);
    EXPECT_EQ(stats.value().data_bytes, kDiskPageSize);
    ASSERT_TRUE(valid.value()->Close().ok());
}

}  // namespace
}  // namespace minidb::storage
