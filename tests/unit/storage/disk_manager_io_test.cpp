#include "minidb/storage/disk_manager.h"
#include "minidb/storage/page.h"
#include "minidb/storage/slotted_page.h"

#include "storage/disk/io_backend.h"
#include "storage/disk/meta_store.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <vector>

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
                ("minidb_disk_io_" + std::to_string(stamp) + "_" +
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
    options.shard_id = 5;
    options.max_open_files = 16;
    return options;
}

Page MakeValidPage(common::PageId id) {
    Page page;
    page.Init(PageType::kData, id);
    return page;
}

Page ReadRawPage(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    Page page;
    auto data = page.Data();
    in.read(reinterpret_cast<char*>(data.data()),
            static_cast<std::streamsize>(data.size()));
    EXPECT_TRUE(in.good());
    return page;
}

void WriteRawPage(const std::filesystem::path& path, const Page& page) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    const auto data = page.Data();
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
    ASSERT_TRUE(out.good());
}

void FlipFileByte(const std::filesystem::path& path, std::uint64_t offset) {
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    file.seekg(static_cast<std::streamoff>(offset));
    char byte = 0;
    file.read(&byte, 1);
    ASSERT_TRUE(file.good());
    byte = static_cast<char>(static_cast<unsigned char>(byte) ^ 0xFFu);
    file.seekp(static_cast<std::streamoff>(offset));
    file.write(&byte, 1);
    ASSERT_TRUE(file.good());
}

TEST(DiskManagerIoTest, AllocateWriteReadRoundTrip) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard";
    auto opened = DiskManager::Open(MakeOptions(shard_dir));
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    auto manager = std::move(opened).value();

    auto allocated = manager->AllocatePage();
    ASSERT_TRUE(allocated.ok()) << allocated.status().ToString();
    const auto page_id = allocated.value();
    EXPECT_EQ(page_id, common::PageId::Make(1, 0));

    auto stats = manager->Stats();
    ASSERT_TRUE(stats.ok());
    EXPECT_EQ(stats.value().file_count, 1u);
    EXPECT_EQ(stats.value().total_pages, 1u);
    EXPECT_EQ(stats.value().allocated_pages, 1u);
    EXPECT_EQ(stats.value().free_pages, 0u);
    EXPECT_EQ(stats.value().data_bytes, kDiskPageSize);

    const auto data_path = shard_dir / "data_1.db";
    ASSERT_TRUE(std::filesystem::exists(data_path));
    EXPECT_EQ(std::filesystem::file_size(data_path), kDiskPageSize);

    Page page;
    SlottedPage::Init(page, page_id);
    SlottedPage slotted(page);
    const std::vector<std::uint8_t> record = {1, 2, 3, 4, 5};
    auto rid_result = slotted.Insert(record);
    ASSERT_TRUE(rid_result.ok()) << rid_result.status().ToString();
    const auto rid = rid_result.value();

    ASSERT_TRUE(manager->WritePage(page_id, page).ok());

    auto read_result = manager->ReadPage(page_id);
    ASSERT_TRUE(read_result.ok()) << read_result.status().ToString();
    const auto& read_page = read_result.value();
    EXPECT_TRUE(read_page.VerifyChecksum());
    EXPECT_EQ(read_page.PageId(), page_id);
    EXPECT_EQ(std::memcmp(read_page.Data().data(), page.Data().data(),
                          kPageSize),
              0);

    SlottedPage read_slotted(
        const_cast<Page&>(read_page));
    auto record_result = read_slotted.Get(rid);
    ASSERT_TRUE(record_result.ok());
    const auto record_bytes = record_result.value();
    EXPECT_EQ(std::vector<std::uint8_t>(record_bytes.begin(),
                                        record_bytes.end()),
              record);

    stats = manager->Stats();
    ASSERT_TRUE(stats.ok());
    EXPECT_EQ(stats.value().read_ops, 1u);
    EXPECT_EQ(stats.value().write_ops, 1u);
    EXPECT_EQ(stats.value().io_errors, 0u);

    ASSERT_TRUE(manager->Close().ok());

    auto reopened = DiskManager::Open(MakeOptions(shard_dir));
    ASSERT_TRUE(reopened.ok()) << reopened.status().ToString();
    auto reopened_manager = std::move(reopened).value();
    auto reopened_stats = reopened_manager->Stats();
    ASSERT_TRUE(reopened_stats.ok());
    EXPECT_EQ(reopened_stats.value().file_count, 1u);
    EXPECT_EQ(reopened_stats.value().allocated_pages, 1u);
    auto read_again = reopened_manager->ReadPage(page_id);
    ASSERT_TRUE(read_again.ok()) << read_again.status().ToString();
    EXPECT_EQ(std::memcmp(read_again.value().Data().data(), page.Data().data(),
                          kPageSize),
              0);
    ASSERT_TRUE(reopened_manager->Close().ok());
}

TEST(DiskManagerIoTest, ReadAndWriteRejectInvalidIdsAndFreePages) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard";
    auto opened = DiskManager::Open(MakeOptions(shard_dir));
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    auto manager = std::move(opened).value();

    EXPECT_EQ(manager->ReadPage(common::PageId{}).status().code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(manager->ReadPage(common::PageId::Make(0, 1)).status().code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(manager->ReadPage(common::PageId::Make(1, 0)).status().code(),
              common::ErrorCode::kInvalidArgument);

    auto allocated = manager->AllocatePage();
    ASSERT_TRUE(allocated.ok());
    const auto page_id = allocated.value();

    EXPECT_EQ(manager->ReadPage(common::PageId::Make(1, 1)).status().code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(manager->WritePage(common::PageId::Make(1, 1),
                                 MakeValidPage(common::PageId::Make(1, 1)))
                  .code(),
              common::ErrorCode::kInvalidArgument);

    const auto page = MakeValidPage(page_id);
    ASSERT_TRUE(manager->WritePage(page_id, page).ok());
    ASSERT_TRUE(manager->FreePage(page_id).ok());

    EXPECT_EQ(manager->ReadPage(page_id).status().code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(manager->WritePage(page_id, page).code(),
              common::ErrorCode::kInvalidArgument);

    EXPECT_EQ(manager->FreePage(page_id).code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(manager->FreePage(common::PageId{}).code(),
              common::ErrorCode::kInvalidArgument);
    ASSERT_TRUE(manager->Close().ok());
}

TEST(DiskManagerIoTest, WritePageValidatesHeaderAndChecksum) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard";
    auto opened = DiskManager::Open(MakeOptions(shard_dir));
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    auto manager = std::move(opened).value();

    auto allocated = manager->AllocatePage();
    ASSERT_TRUE(allocated.ok());
    const auto page_id = allocated.value();

    auto wrong_id = MakeValidPage(common::PageId::Make(1, 1));
    EXPECT_EQ(manager->WritePage(page_id, wrong_id).code(),
              common::ErrorCode::kInvalidArgument);

    auto corrupted = MakeValidPage(page_id);
    corrupted.Data()[100] ^= 0x01u;
    EXPECT_EQ(manager->WritePage(page_id, corrupted).code(),
              common::ErrorCode::kPageCorrupted);

    auto bad_version = MakeValidPage(page_id);
    bad_version.Header().format_version = 99;
    bad_version.UpdateChecksum();
    EXPECT_EQ(manager->WritePage(page_id, bad_version).code(),
              common::ErrorCode::kUnsupportedVersion);

    EXPECT_EQ(manager->WritePage(common::PageId{}, corrupted).code(),
              common::ErrorCode::kInvalidArgument);
    ASSERT_TRUE(manager->Close().ok());
}

TEST(DiskManagerIoTest, ReadPageDetectsCorruptionAndShortReads) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard";
    auto opened = DiskManager::Open(MakeOptions(shard_dir));
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    auto manager = std::move(opened).value();

    auto allocated = manager->AllocatePage();
    ASSERT_TRUE(allocated.ok());
    const auto page_id = allocated.value();
    const auto data_path = shard_dir / "data_1.db";

    auto page = MakeValidPage(page_id);
    page.Data()[100] = 0xAAu;
    page.UpdateChecksum();
    ASSERT_TRUE(manager->WritePage(page_id, page).ok());
    ASSERT_TRUE(manager->ReadPage(page_id).ok());

    FlipFileByte(data_path, 100);
    auto corrupted = manager->ReadPage(page_id);
    ASSERT_FALSE(corrupted.ok());
    EXPECT_EQ(corrupted.status().code(),
              common::ErrorCode::kPageCorrupted);

    FlipFileByte(data_path, 100);
    ASSERT_TRUE(manager->ReadPage(page_id).ok());

    auto mismatched = ReadRawPage(data_path);
    mismatched.Header().page_id = common::PageId::Make(1, 1).value;
    mismatched.UpdateChecksum();
    WriteRawPage(data_path, mismatched);
    auto header_mismatch = manager->ReadPage(page_id);
    ASSERT_FALSE(header_mismatch.ok());
    EXPECT_EQ(header_mismatch.status().code(),
              common::ErrorCode::kPageCorrupted);

    WriteRawPage(data_path, page);
    std::filesystem::resize_file(data_path, kDiskPageSize / 2);
    auto short_read = manager->ReadPage(page_id);
    ASSERT_FALSE(short_read.ok());
    EXPECT_EQ(short_read.status().code(),
              common::ErrorCode::kPageCorrupted);

    auto stats = manager->Stats();
    ASSERT_TRUE(stats.ok());
    EXPECT_GE(stats.value().io_errors, 1u);
    ASSERT_TRUE(manager->Close().ok());
}

TEST(DiskManagerIoTest, SkippingChecksumVerificationAllowsCorruptedBody) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard";
    auto options = MakeOptions(shard_dir);
    options.verify_page_checksum = false;
    auto opened = DiskManager::Open(options);
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    auto manager = std::move(opened).value();

    auto allocated = manager->AllocatePage();
    ASSERT_TRUE(allocated.ok());
    const auto page_id = allocated.value();
    const auto data_path = shard_dir / "data_1.db";

    auto page = MakeValidPage(page_id);
    ASSERT_TRUE(manager->WritePage(page_id, page).ok());
    FlipFileByte(data_path, 100);

    auto read_result = manager->ReadPage(page_id);
    ASSERT_TRUE(read_result.ok()) << read_result.status().ToString();
    EXPECT_EQ(read_result.value().PageId(), page_id);
    EXPECT_FALSE(read_result.value().VerifyChecksum());
    ASSERT_TRUE(manager->Close().ok());
}

TEST(DiskManagerIoTest, AllocateAndFreePersistAcrossReopen) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard";
    auto options = MakeOptions(shard_dir);
    auto opened = DiskManager::Open(options);
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    auto manager = std::move(opened).value();

    auto first = manager->AllocatePage();
    auto second = manager->AllocatePage();
    ASSERT_TRUE(first.ok());
    ASSERT_TRUE(second.ok());
    const auto page0 = first.value();
    const auto page1 = second.value();
    EXPECT_EQ(page0, common::PageId::Make(1, 0));
    EXPECT_EQ(page1, common::PageId::Make(1, 1));

    const auto page1_data = MakeValidPage(page1);
    ASSERT_TRUE(manager->WritePage(page1, page1_data).ok());
    ASSERT_TRUE(manager->FreePage(page0).ok());

    auto stats = manager->Stats();
    ASSERT_TRUE(stats.ok());
    EXPECT_EQ(stats.value().total_pages, 2u);
    EXPECT_EQ(stats.value().allocated_pages, 1u);
    EXPECT_EQ(stats.value().free_pages, 1u);
    ASSERT_TRUE(manager->Close().ok());

    auto reopened = DiskManager::Open(options);
    ASSERT_TRUE(reopened.ok()) << reopened.status().ToString();
    auto reopened_manager = std::move(reopened).value();
    auto reopened_stats = reopened_manager->Stats();
    ASSERT_TRUE(reopened_stats.ok());
    EXPECT_EQ(reopened_stats.value().file_count, 1u);
    EXPECT_EQ(reopened_stats.value().total_pages, 2u);
    EXPECT_EQ(reopened_stats.value().allocated_pages, 1u);
    EXPECT_EQ(reopened_stats.value().free_pages, 1u);
    EXPECT_EQ(reopened_stats.value().data_bytes, 2u * kDiskPageSize);
    EXPECT_EQ(reopened_manager->ReadPage(page0).status().code(),
              common::ErrorCode::kInvalidArgument);
    ASSERT_TRUE(reopened_manager->ReadPage(page1).ok());

    auto reused = reopened_manager->AllocatePage();
    ASSERT_TRUE(reused.ok());
    EXPECT_EQ(reused.value(), page0);
    reopened_stats = reopened_manager->Stats();
    ASSERT_TRUE(reopened_stats.ok());
    EXPECT_EQ(reopened_stats.value().allocated_pages, 2u);
    EXPECT_EQ(reopened_stats.value().free_pages, 0u);
    ASSERT_TRUE(reopened_manager->Close().ok());
}

TEST(DiskManagerIoTest, SyncFileAndSyncAllUpdateStatsAndRejectUnknownFiles) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard";
    auto opened = DiskManager::Open(MakeOptions(shard_dir));
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    auto manager = std::move(opened).value();

    EXPECT_EQ(manager->SyncFile(0).code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(manager->SyncFile(1).code(),
              common::ErrorCode::kInvalidArgument);

    auto allocated = manager->AllocatePage();
    ASSERT_TRUE(allocated.ok());
    const auto page_id = allocated.value();
    ASSERT_TRUE(manager->WritePage(page_id, MakeValidPage(page_id)).ok());

    auto before = manager->Stats();
    ASSERT_TRUE(before.ok());
    ASSERT_TRUE(manager->SyncFile(1).ok());
    auto after_file_sync = manager->Stats();
    ASSERT_TRUE(after_file_sync.ok());
    EXPECT_EQ(after_file_sync.value().sync_ops,
              before.value().sync_ops + 1);
    EXPECT_EQ(manager->SyncFile(2).code(),
              common::ErrorCode::kInvalidArgument);

    ASSERT_TRUE(manager->SyncAll().ok());
    auto after_sync_all = manager->Stats();
    ASSERT_TRUE(after_sync_all.ok());
    EXPECT_GT(after_sync_all.value().sync_ops,
              after_file_sync.value().sync_ops);
    EXPECT_EQ(after_sync_all.value().io_errors, 0u);
    ASSERT_TRUE(manager->Close().ok());
}

TEST(DiskManagerIoTest, SyncAllPersistsLatestMetadata) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard";
    auto opened = DiskManager::Open(MakeOptions(shard_dir));
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    auto manager = std::move(opened).value();

    auto allocated = manager->AllocatePage();
    ASSERT_TRUE(allocated.ok());

    internal::PosixIoBackend io;
    internal::MetaStore store(shard_dir, &io);
    auto before = store.Load();
    ASSERT_TRUE(before.ok()) << before.status().ToString();
    ASSERT_TRUE(manager->SyncAll().ok());
    auto after = store.Load();
    ASSERT_TRUE(after.ok()) << after.status().ToString();
    EXPECT_GT(after.value().generation, before.value().generation);
    ASSERT_EQ(after.value().files.size(), 1u);
    EXPECT_EQ(after.value().files[0].file_id, 1u);
    EXPECT_EQ(after.value().files[0].page_count, 1u);
    ASSERT_TRUE(manager->Close().ok());
}

TEST(DiskManagerIoTest, ClaimPageForRecoveryClearsFreeListAndExtendsFile) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard";
    auto options = MakeOptions(shard_dir);
    auto opened = DiskManager::Open(options);
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    auto manager = std::move(opened).value();

    auto first = manager->AllocatePage();
    auto second = manager->AllocatePage();
    ASSERT_TRUE(first.ok());
    ASSERT_TRUE(second.ok());
    const auto page0 = first.value();
    ASSERT_TRUE(manager->FreePage(page0).ok());

    EXPECT_EQ(manager->ClaimPageForRecovery(common::PageId{}).code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(
        manager->ClaimPageForRecovery(common::PageId::Make(0, 1)).code(),
        common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(manager->ClaimPageForRecovery(
                  common::PageId::Make(1, kMaxPagesPerFile))
                  .code(),
              common::ErrorCode::kInvalidArgument);

    ASSERT_TRUE(manager->ClaimPageForRecovery(page0).ok());
    auto stats = manager->Stats();
    ASSERT_TRUE(stats.ok());
    EXPECT_EQ(stats.value().free_pages, 0u);
    EXPECT_EQ(stats.value().allocated_pages, 2u);
    ASSERT_TRUE(manager->WritePage(page0, MakeValidPage(page0)).ok());
    ASSERT_TRUE(manager->ReadPage(page0).ok());

    const auto reclaimed = common::PageId::Make(2, 5);
    ASSERT_TRUE(manager->ClaimPageForRecovery(reclaimed).ok());
    stats = manager->Stats();
    ASSERT_TRUE(stats.ok());
    EXPECT_EQ(stats.value().file_count, 2u);
    EXPECT_EQ(stats.value().total_pages, 8u);
    EXPECT_EQ(stats.value().free_pages, 0u);
    EXPECT_EQ(std::filesystem::file_size(shard_dir / "data_2.db"),
              6u * kDiskPageSize);

    ASSERT_TRUE(manager->WritePage(reclaimed, MakeValidPage(reclaimed)).ok());
    auto read_result = manager->ReadPage(reclaimed);
    ASSERT_TRUE(read_result.ok()) << read_result.status().ToString();
    EXPECT_EQ(read_result.value().PageId(), reclaimed);
    ASSERT_TRUE(manager->Close().ok());

    auto reopened = DiskManager::Open(options);
    ASSERT_TRUE(reopened.ok()) << reopened.status().ToString();
    auto reopened_manager = std::move(reopened).value();
    auto reopened_stats = reopened_manager->Stats();
    ASSERT_TRUE(reopened_stats.ok());
    EXPECT_EQ(reopened_stats.value().file_count, 2u);
    EXPECT_EQ(reopened_stats.value().total_pages, 8u);
    EXPECT_EQ(reopened_stats.value().free_pages, 0u);
    ASSERT_TRUE(reopened_manager->ReadPage(reclaimed).ok());
    ASSERT_TRUE(reopened_manager->Close().ok());
}

TEST(DiskManagerIoTest, ClosedManagerRejectsAllOperations) {
    TempDir temp;
    const auto shard_dir = temp.Path() / "shard";
    auto opened = DiskManager::Open(MakeOptions(shard_dir));
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    auto manager = std::move(opened).value();

    auto allocated = manager->AllocatePage();
    ASSERT_TRUE(allocated.ok());
    const auto page_id = allocated.value();

    ASSERT_TRUE(manager->Close().ok());
    ASSERT_TRUE(manager->Close().ok());

    const auto page = MakeValidPage(page_id);
    EXPECT_EQ(manager->ReadPage(page_id).status().code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(manager->WritePage(page_id, page).code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(manager->AllocatePage().status().code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(manager->FreePage(page_id).code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(manager->SyncFile(1).code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(manager->SyncAll().code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(manager->ClaimPageForRecovery(page_id).code(),
              common::ErrorCode::kInvalidArgument);
}

}  // namespace
}  // namespace minidb::storage
