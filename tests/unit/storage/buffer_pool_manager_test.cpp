#include "minidb/storage/buffer_pool_manager.h"
#include "minidb/storage/clock_replacer.h"
#include "minidb/storage/disk_manager.h"
#include "minidb/storage/page.h"
#include "minidb/storage/page_guard.h"
#include "minidb/storage/slotted_page.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace minidb::storage {
namespace {

class MockDiskManager final : public DiskManager {
public:
    MockDiskManager() = default;

    void AddPage(common::PageId id) {
        Page page;
        page.Init(PageType::kData, id);
        std::lock_guard<std::mutex> lock(_mutex);
        _pages[id] = page;
    }

    void SetFailRead(common::PageId id) {
        std::lock_guard<std::mutex> lock(_mutex);
        _fail_read_ids.insert(id);
    }

    void ClearFailReads() {
        std::lock_guard<std::mutex> lock(_mutex);
        _fail_read_ids.clear();
    }

    void RecordEvent(std::string event) {
        std::lock_guard<std::mutex> lock(_event_mutex);
        _events.push_back(std::move(event));
    }

    std::vector<std::string> Events() const {
        std::lock_guard<std::mutex> lock(_event_mutex);
        return _events;
    }

    std::optional<Page> PeekPage(common::PageId id) const {
        std::lock_guard<std::mutex> lock(_mutex);
        auto it = _pages.find(id);
        if (it == _pages.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    std::atomic<std::uint64_t> read_ops{0};
    std::atomic<std::uint64_t> write_ops{0};
    std::atomic<int> read_delay_ms{0};
    std::atomic<bool> fail_writes{false};

    common::Result<Page> ReadPage(common::PageId id) override {
        ++read_ops;
        const int delay = read_delay_ms.load();
        if (delay > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        }
        std::lock_guard<std::mutex> lock(_mutex);
        if (_fail_read_ids.contains(id)) {
            return common::Status::Error(common::ErrorCode::kIOError,
                                         "injected read failure");
        }
        auto it = _pages.find(id);
        if (it == _pages.end()) {
            return common::Status::NotFound("page not found");
        }
        return it->second;
    }

    common::Status WritePage(common::PageId id,
                             const Page& page) override {
        ++write_ops;
        if (fail_writes.load()) {
            return common::Status::IOError("injected write failure");
        }
        RecordEvent("write");
        std::lock_guard<std::mutex> lock(_mutex);
        _pages[id] = page;
        return common::Status::Ok();
    }

    common::Result<common::PageId> AllocatePage() override {
        const std::uint32_t page_no =
            _next_page_no.fetch_add(1, std::memory_order_relaxed);
        const common::PageId id = common::PageId::Make(1, page_no);
        Page page;
        page.Init(PageType::kData, id);
        std::lock_guard<std::mutex> lock(_mutex);
        _pages[id] = page;
        return id;
    }

    common::Status FreePage(common::PageId id) override {
        std::lock_guard<std::mutex> lock(_mutex);
        _freed_pages.push_back(id);
        return common::Status::Ok();
    }

    common::Status SyncFile(std::uint32_t) override {
        return common::Status::Ok();
    }
    common::Status SyncAll() override { return common::Status::Ok(); }

    common::Result<PageIdStats> Stats() const override {
        PageIdStats stats;
        {
            std::lock_guard<std::mutex> lock(_mutex);
            stats.total_pages = static_cast<std::uint64_t>(_pages.size());
        }
        stats.allocated_pages = stats.total_pages;
        stats.read_ops = read_ops.load();
        stats.write_ops = write_ops.load();
        return stats;
    }

    common::Status Close() override { return common::Status::Ok(); }
    common::Status ClaimPageForRecovery(common::PageId) override {
        return common::Status::Ok();
    }

private:
    mutable std::mutex _mutex;
    std::unordered_map<common::PageId, Page> _pages;
    std::unordered_set<common::PageId> _fail_read_ids;
    std::vector<common::PageId> _freed_pages;
    std::atomic<std::uint32_t> _next_page_no{100};

    mutable std::mutex _event_mutex;
    std::vector<std::string> _events;
};

class TempDir {
public:
    TempDir() {
        static std::atomic<std::uint64_t> counter{0};
        const auto stamp = std::chrono::steady_clock::now()
                               .time_since_epoch()
                               .count();
        _path = std::filesystem::temp_directory_path() /
                ("minidb_bpm_" + std::to_string(stamp) + "_" +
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
    options.shard_id = 1;
    options.max_open_files = 16;
    return options;
}

TEST(ClockReplacerTest, SecondChanceOrdering) {
    ClockReplacer replacer(3);
    EXPECT_EQ(replacer.Capacity(), 3u);
    EXPECT_EQ(replacer.EvictableCount(), 0u);

    replacer.Unpin(0);
    replacer.Unpin(1);
    replacer.Unpin(2);
    EXPECT_EQ(replacer.EvictableCount(), 3u);
    replacer.SetReferenced(0);

    common::FrameId victim = common::kInvalidFrameId;
    ASSERT_TRUE(replacer.Victim(&victim));
    EXPECT_EQ(victim, 1u);
    ASSERT_TRUE(replacer.Victim(&victim));
    EXPECT_EQ(victim, 2u);
    ASSERT_TRUE(replacer.Victim(&victim));
    EXPECT_EQ(victim, 0u);
    EXPECT_FALSE(replacer.Victim(&victim));
    EXPECT_EQ(replacer.EvictableCount(), 0u);
}

TEST(ClockReplacerTest, PinUnpinAndAllReferenced) {
    ClockReplacer replacer(2);
    replacer.Unpin(0);
    replacer.Unpin(1);
    replacer.Pin(0);
    EXPECT_FALSE(replacer.IsEvictable(0));
    EXPECT_TRUE(replacer.IsEvictable(1));
    EXPECT_EQ(replacer.EvictableCount(), 1u);

    replacer.Unpin(0);
    replacer.SetReferenced(0);
    replacer.SetReferenced(1);
    common::FrameId victim = common::kInvalidFrameId;
    ASSERT_TRUE(replacer.Victim(&victim));
    EXPECT_EQ(victim, 0u);
    ASSERT_TRUE(replacer.Victim(&victim));
    EXPECT_EQ(victim, 1u);
    EXPECT_FALSE(replacer.Victim(&victim));

    replacer.Unpin(0);
    replacer.Clear();
    EXPECT_EQ(replacer.EvictableCount(), 0u);
    // Out-of-range frames are ignored.
    replacer.Unpin(99);
    replacer.Pin(99);
    replacer.SetReferenced(99);
    EXPECT_FALSE(replacer.IsEvictable(99));
}

TEST(BufferPoolManagerTest, NewPageSlottedRoundTripWithDiskManager) {
    TempDir temp;
    auto opened = DiskManager::Open(MakeOptions(temp.Path()));
    ASSERT_TRUE(opened.ok()) << opened.status().ToString();
    auto disk = std::move(opened).value();

    BufferPoolManager bpm(4, disk.get());
    common::PageId page_id;
    auto created = bpm.NewPage(&page_id);
    ASSERT_TRUE(created.ok()) << created.status().ToString();
    ASSERT_TRUE(page_id.valid());

    {
        auto guard = std::move(created).value();
        ASSERT_TRUE(guard);
        EXPECT_EQ(guard.Mode(), PageLatchMode::kExclusive);
        ASSERT_NE(guard.GetPage(), nullptr);
        EXPECT_EQ(guard.GetPage()->PageId(), page_id);

        SlottedPage slotted(*guard.GetPage());
        const std::vector<std::uint8_t> record = {9, 8, 7, 6};
        auto inserted = slotted.Insert(record);
        ASSERT_TRUE(inserted.ok()) << inserted.status().ToString();
    }

    auto stats = bpm.Stats();
    EXPECT_EQ(stats.pages_created, 1u);
    EXPECT_EQ(stats.resident_pages, 1u);
    EXPECT_EQ(stats.dirty_frames, 1u);
    EXPECT_EQ(stats.pinned_frames, 0u);

    ASSERT_TRUE(bpm.FlushPage(page_id).ok());

    stats = bpm.Stats();
    EXPECT_EQ(stats.pages_flushed, 1u);
    EXPECT_EQ(stats.dirty_frames, 0u);

    auto disk_page = disk->ReadPage(page_id);
    ASSERT_TRUE(disk_page.ok()) << disk_page.status().ToString();
    EXPECT_TRUE(disk_page.value().VerifyChecksum());
    SlottedPage verify(const_cast<Page&>(disk_page.value()));
    auto record = verify.Get(common::RID{page_id, 0});
    ASSERT_TRUE(record.ok()) << record.status().ToString();
    const std::vector<std::uint8_t> expected = {9, 8, 7, 6};
    EXPECT_EQ(record.value().size(), expected.size());
    EXPECT_EQ(std::memcmp(record.value().data(), expected.data(),
                          expected.size()),
              0);

    auto hit = bpm.FetchPage(page_id, PageLatchMode::kShared);
    ASSERT_TRUE(hit.ok()) << hit.status().ToString();
    auto hit_guard = std::move(hit).value();
    EXPECT_EQ(hit_guard.Mode(), PageLatchMode::kShared);
    EXPECT_EQ(hit_guard.GetPage()->PageId(), page_id);
    hit_guard.Drop();
    stats = bpm.Stats();
    EXPECT_EQ(stats.cache_hits, 1u);
    EXPECT_EQ(stats.cache_misses, 0u);
}

TEST(BufferPoolManagerTest, FetchMissThenHitReadsDiskOnce) {
    MockDiskManager disk;
    const auto page_a = common::PageId::Make(1, 0);
    disk.AddPage(page_a);

    BufferPoolManager bpm(2, &disk);
    auto first = bpm.FetchPage(page_a, PageLatchMode::kShared);
    ASSERT_TRUE(first.ok()) << first.status().ToString();
    auto guard = std::move(first).value();
    EXPECT_EQ(guard.GetPage()->PageId(), page_a);
    guard.Drop();

    auto second = bpm.FetchPage(page_a, PageLatchMode::kShared);
    ASSERT_TRUE(second.ok()) << second.status().ToString();
    EXPECT_EQ(second.value().GetPage()->PageId(), page_a);
    second.value().Drop();

    const auto stats = bpm.Stats();
    EXPECT_EQ(stats.cache_misses, 1u);
    EXPECT_EQ(stats.cache_hits, 1u);
    EXPECT_EQ(disk.read_ops.load(), 1u);
    EXPECT_EQ(disk.write_ops.load(), 0u);
}

TEST(BufferPoolManagerTest, PinnedPageBlocksEvictionAndDirtyVictimFlushed) {
    MockDiskManager disk;
    const auto page_a = common::PageId::Make(1, 0);
    const auto page_b = common::PageId::Make(1, 1);
    disk.AddPage(page_a);
    disk.AddPage(page_b);

    BufferPoolManager bpm(1, &disk);
    auto fetched_a = bpm.FetchPage(page_a, PageLatchMode::kExclusive);
    ASSERT_TRUE(fetched_a.ok()) << fetched_a.status().ToString();
    auto guard_a = std::move(fetched_a).value();
    Page* page = guard_a.GetPage();
    ASSERT_NE(page, nullptr);
    SlottedPage slotted(*page);
    const std::vector<std::uint8_t> record = {1, 2, 3};
    ASSERT_TRUE(slotted.Insert(record).ok());

    auto blocked = bpm.FetchPage(page_b, PageLatchMode::kShared);
    ASSERT_FALSE(blocked.ok());
    EXPECT_EQ(blocked.status().code(),
              common::ErrorCode::kBufferPoolExhausted);

    guard_a.Drop();
    EXPECT_EQ(disk.write_ops.load(), 0u);

    auto fetched_b = bpm.FetchPage(page_b, PageLatchMode::kShared);
    ASSERT_TRUE(fetched_b.ok()) << fetched_b.status().ToString();
    auto guard_b = std::move(fetched_b).value();
    EXPECT_EQ(guard_b.GetPage()->PageId(), page_b);
    EXPECT_EQ(disk.write_ops.load(), 1u);

    const auto persisted = disk.PeekPage(page_a);
    ASSERT_TRUE(persisted.has_value());
    EXPECT_TRUE(persisted->VerifyChecksum());
    SlottedPage persisted_slotted(
        const_cast<Page&>(*persisted));
    auto record_result =
        persisted_slotted.Get(common::RID{page_a, 0});
    ASSERT_TRUE(record_result.ok());
    EXPECT_EQ(std::vector<std::uint8_t>(record_result.value().begin(),
                                        record_result.value().end()),
              record);
    guard_b.Drop();

    auto stats = bpm.Stats();
    EXPECT_EQ(stats.evictions, 1u);
    EXPECT_EQ(stats.pages_flushed, 1u);
}

TEST(BufferPoolManagerTest, EvictOneHonorsDirtyPolicy) {
    MockDiskManager disk;
    BufferPoolManager bpm(2, &disk);

    common::PageId id0;
    common::PageId id1;
    {
        auto p0 = bpm.NewPage(&id0);
        ASSERT_TRUE(p0.ok()) << p0.status().ToString();
        p0.value().Drop();
        auto p1 = bpm.NewPage(&id1);
        ASSERT_TRUE(p1.ok()) << p1.status().ToString();
        p1.value().Drop();
    }
    EXPECT_EQ(bpm.Stats().dirty_frames, 2u);

    auto skipped = bpm.EvictOne(/*flush_dirty=*/false);
    EXPECT_FALSE(skipped.ok());
    EXPECT_EQ(disk.write_ops.load(), 0u);
    EXPECT_EQ(bpm.Stats().evictions, 0u);

    auto evicted = bpm.EvictOne(/*flush_dirty=*/true);
    ASSERT_TRUE(evicted.ok()) << evicted.status().ToString();
    const common::PageId first_evicted = evicted.value();
    EXPECT_TRUE(first_evicted == id0 || first_evicted == id1);
    EXPECT_FALSE(bpm.IsResident(first_evicted));
    EXPECT_EQ(disk.write_ops.load(), 1u);
    EXPECT_EQ(bpm.Stats().evictions, 1u);

    EXPECT_FALSE(bpm.EvictOne(/*flush_dirty=*/false).ok());
    const common::PageId remaining =
        first_evicted == id0 ? id1 : id0;
    ASSERT_TRUE(bpm.FlushPage(remaining).ok());
    auto evicted_clean = bpm.EvictOne(/*flush_dirty=*/false);
    ASSERT_TRUE(evicted_clean.ok()) << evicted_clean.status().ToString();
    EXPECT_EQ(evicted_clean.value(), remaining);
    EXPECT_EQ(disk.write_ops.load(), 2u);
    EXPECT_EQ(bpm.Stats().evictions, 2u);
    EXPECT_EQ(bpm.Stats().resident_pages, 0u);
}

TEST(BufferPoolManagerTest, EvictOneFindsReferencedCleanVictim) {
    MockDiskManager disk;
    BufferPoolManager bpm(2, &disk);

    common::PageId id0;
    common::PageId id1;
    {
        auto p0 = bpm.NewPage(&id0);
        ASSERT_TRUE(p0.ok()) << p0.status().ToString();
        p0.value().Drop();
        auto p1 = bpm.NewPage(&id1);
        ASSERT_TRUE(p1.ok()) << p1.status().ToString();
        p1.value().Drop();
    }

    auto first_evicted = bpm.EvictOne(/*flush_dirty=*/true);
    ASSERT_TRUE(first_evicted.ok()) << first_evicted.status().ToString();
    const common::PageId dirty_remaining =
        first_evicted.value() == id0 ? id1 : id0;

    common::PageId clean_id;
    {
        auto p2 = bpm.NewPage(&clean_id);
        ASSERT_TRUE(p2.ok()) << p2.status().ToString();
        p2.value().Drop();
    }
    ASSERT_TRUE(bpm.FlushPage(clean_id).ok());

    auto stats = bpm.Stats();
    EXPECT_EQ(stats.resident_pages, 2u);
    EXPECT_EQ(stats.dirty_frames, 1u);
    const auto writes_before = disk.write_ops.load();

    // The clean page's reference bit is set and the dirty page is expected to
    // be skipped, so the search must wrap around and select the clean page.
    auto evicted = bpm.EvictOne(/*flush_dirty=*/false);
    ASSERT_TRUE(evicted.ok()) << evicted.status().ToString();
    EXPECT_EQ(evicted.value(), clean_id);
    EXPECT_FALSE(bpm.IsResident(clean_id));
    EXPECT_TRUE(bpm.IsResident(dirty_remaining));
    EXPECT_EQ(disk.write_ops.load(), writes_before);

    // Skipped dirty pages must still be evictable after the search finishes.
    auto dirty_evicted = bpm.EvictOne(/*flush_dirty=*/true);
    ASSERT_TRUE(dirty_evicted.ok()) << dirty_evicted.status().ToString();
    EXPECT_EQ(dirty_evicted.value(), dirty_remaining);
    EXPECT_GT(disk.write_ops.load(), writes_before);
}

TEST(BufferPoolManagerTest, FlushAllWritesEveryDirtyPage) {
    MockDiskManager disk;
    BufferPoolManager bpm(3, &disk);

    common::PageId id0;
    common::PageId id1;
    {
        auto p0 = bpm.NewPage(&id0);
        ASSERT_TRUE(p0.ok()) << p0.status().ToString();
        p0.value().Drop();
        auto p1 = bpm.NewPage(&id1);
        ASSERT_TRUE(p1.ok()) << p1.status().ToString();
        p1.value().Drop();
    }
    EXPECT_EQ(bpm.Stats().dirty_frames, 2u);

    ASSERT_TRUE(bpm.FlushAll().ok());
    EXPECT_EQ(disk.write_ops.load(), 2u);
    auto stats = bpm.Stats();
    EXPECT_EQ(stats.dirty_frames, 0u);
    EXPECT_EQ(stats.pages_flushed, 2u);

    ASSERT_TRUE(bpm.FlushAll().ok());
    EXPECT_EQ(disk.write_ops.load(), 2u);
}

TEST(BufferPoolManagerTest, PageGuardMoveAndEarlyDrop) {
    MockDiskManager disk;
    const auto page_a = common::PageId::Make(1, 0);
    const auto page_b = common::PageId::Make(1, 1);
    disk.AddPage(page_a);
    disk.AddPage(page_b);

    BufferPoolManager bpm(1, &disk);
    PageGuard empty;
    EXPECT_FALSE(static_cast<bool>(empty));
    EXPECT_EQ(empty.GetPage(), nullptr);
    EXPECT_EQ(empty.Mode(), PageLatchMode::kNone);
    empty.Drop();

    auto fetched = bpm.FetchPage(page_a, PageLatchMode::kExclusive);
    ASSERT_TRUE(fetched.ok());
    PageGuard guard = std::move(fetched).value();
    ASSERT_TRUE(guard);
    EXPECT_EQ(guard.Mode(), PageLatchMode::kExclusive);
    EXPECT_EQ(guard.GetPage()->PageId(), page_a);

    PageGuard moved(std::move(guard));
    EXPECT_FALSE(static_cast<bool>(guard));
    EXPECT_EQ(guard.GetPage(), nullptr);
    EXPECT_TRUE(moved);
    EXPECT_EQ(moved.GetPage()->PageId(), page_a);

    PageGuard assigned;
    assigned = std::move(moved);
    EXPECT_FALSE(static_cast<bool>(moved));
    EXPECT_TRUE(assigned);
    EXPECT_EQ(assigned.GetPage()->PageId(), page_a);

    assigned.Drop();
    EXPECT_FALSE(static_cast<bool>(assigned));
    EXPECT_EQ(assigned.GetPage(), nullptr);

    auto next = bpm.FetchPage(page_b, PageLatchMode::kShared);
    ASSERT_TRUE(next.ok()) << next.status().ToString();
    EXPECT_TRUE(next.value());
}

TEST(BufferPoolManagerTest, ConcurrentFetchSamePageLoadsOnce) {
    MockDiskManager disk;
    const auto page = common::PageId::Make(1, 0);
    disk.AddPage(page);
    disk.read_delay_ms.store(30);

    BufferPoolManager bpm(4, &disk);
    constexpr int kThreads = 8;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);

    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&]() {
            ready.fetch_add(1);
            while (!go.load()) {
                std::this_thread::yield();
            }
            auto result = bpm.FetchPage(page, PageLatchMode::kShared);
            if (!result.ok()) {
                failures.fetch_add(1);
                return;
            }
            auto guard = std::move(result).value();
            const Page* p = guard.GetPage();
            if (p == nullptr || p->PageId() != page) {
                failures.fetch_add(1);
            }
        });
    }

    while (ready.load() < kThreads) {
        std::this_thread::yield();
    }
    go.store(true);
    for (auto& thread : threads) {
        thread.join();
    }

    EXPECT_EQ(failures.load(), 0);
    EXPECT_EQ(disk.read_ops.load(), 1u);
    const auto stats = bpm.Stats();
    EXPECT_EQ(stats.cache_misses, 1u);
    EXPECT_EQ(stats.cache_hits,
              static_cast<std::uint64_t>(kThreads - 1));
    EXPECT_EQ(stats.pinned_frames, 0u);
}

TEST(BufferPoolManagerTest, ConcurrentFetchAndEvictStress) {
    MockDiskManager disk;
    constexpr int kPages = 8;
    for (int i = 0; i < kPages; ++i) {
        disk.AddPage(common::PageId::Make(1, static_cast<std::uint32_t>(i)));
    }

    BufferPoolManager bpm(4, &disk);
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    constexpr int kThreads = 4;
    threads.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            for (int iter = 0; iter < 100; ++iter) {
                const int page_no = (t * 3 + iter) % kPages;
                const auto id = common::PageId::Make(
                    1, static_cast<std::uint32_t>(page_no));
                auto result = bpm.FetchPage(id, PageLatchMode::kShared);
                if (!result.ok()) {
                    failures.fetch_add(1);
                    return;
                }
                auto guard = std::move(result).value();
                const Page* p = guard.GetPage();
                if (p == nullptr || p->PageId() != id) {
                    failures.fetch_add(1);
                    return;
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    EXPECT_EQ(failures.load(), 0);
    const auto stats = bpm.Stats();
    EXPECT_EQ(stats.pinned_frames, 0u);
    EXPECT_GT(stats.cache_hits + stats.cache_misses, 0u);
    EXPECT_EQ(disk.write_ops.load(), 0u);
}

TEST(BufferPoolManagerTest, WalFlushRunsBeforeDirtyPageWrite) {
    MockDiskManager disk;
    const auto page = common::PageId::Make(1, 0);
    disk.AddPage(page);

    std::atomic<bool> fail_wal{false};
    std::atomic<common::LSN> flushed_lsn{0};
    BufferPoolManager bpm(
        2, &disk,
        [&](common::LSN lsn) -> common::Status {
            flushed_lsn.store(lsn);
            disk.RecordEvent("wal");
            if (fail_wal.load()) {
                return common::Status::Error(common::ErrorCode::kWalError,
                                             "injected WAL failure");
            }
            return common::Status::Ok();
        });

    auto fetched = bpm.FetchPage(page, PageLatchMode::kExclusive);
    ASSERT_TRUE(fetched.ok());
    auto guard = std::move(fetched).value();
    guard.GetPage()->SetPageLsn(42);
    guard.GetPage()->UpdateChecksum();
    guard.MarkDirty();
    guard.Drop();

    fail_wal.store(true);
    auto failed = bpm.FlushPage(page);
    EXPECT_FALSE(failed.ok());
    EXPECT_EQ(disk.write_ops.load(), 0u);
    EXPECT_EQ(bpm.Stats().dirty_frames, 1u);
    EXPECT_EQ(bpm.Stats().wal_flush_failures, 1u);
    EXPECT_EQ(flushed_lsn.load(), 42u);

    fail_wal.store(false);
    ASSERT_TRUE(bpm.FlushPage(page).ok());
    EXPECT_EQ(disk.write_ops.load(), 1u);
    EXPECT_EQ(bpm.Stats().pages_flushed, 1u);
    EXPECT_EQ(bpm.Stats().dirty_frames, 0u);
    EXPECT_EQ(flushed_lsn.load(), 42u);

    const auto events = disk.Events();
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[0], "wal");
    EXPECT_EQ(events[1], "wal");
    EXPECT_EQ(events[2], "write");
}

TEST(BufferPoolManagerTest, FailedReadRestoresVictim) {
    MockDiskManager disk;
    const auto page_a = common::PageId::Make(1, 0);
    const auto page_b = common::PageId::Make(1, 1);
    disk.AddPage(page_a);
    disk.AddPage(page_b);
    disk.SetFailRead(page_b);

    BufferPoolManager bpm(1, &disk);
    auto a = bpm.FetchPage(page_a, PageLatchMode::kShared);
    ASSERT_TRUE(a.ok()) << a.status().ToString();
    a.value().Drop();
    EXPECT_TRUE(bpm.IsResident(page_a));
    EXPECT_EQ(disk.read_ops.load(), 1u);

    auto b = bpm.FetchPage(page_b, PageLatchMode::kShared);
    ASSERT_FALSE(b.ok());
    EXPECT_EQ(b.status().code(), common::ErrorCode::kIOError);
    EXPECT_EQ(disk.read_ops.load(), 2u);
    EXPECT_TRUE(bpm.IsResident(page_a));
    EXPECT_FALSE(bpm.IsResident(page_b));
    EXPECT_EQ(bpm.Stats().io_errors, 1u);

    auto a_again = bpm.FetchPage(page_a, PageLatchMode::kShared);
    ASSERT_TRUE(a_again.ok()) << a_again.status().ToString();
    EXPECT_EQ(a_again.value().GetPage()->PageId(), page_a);
    EXPECT_EQ(disk.read_ops.load(), 2u);
    a_again.value().Drop();

    disk.ClearFailReads();
    auto b_again = bpm.FetchPage(page_b, PageLatchMode::kShared);
    ASSERT_TRUE(b_again.ok()) << b_again.status().ToString();
    EXPECT_EQ(b_again.value().GetPage()->PageId(), page_b);
    EXPECT_EQ(bpm.Stats().cache_hits, 1u);
}

TEST(BufferPoolManagerTest, RejectsInvalidConfigurationAndArguments) {
    MockDiskManager disk;
    const auto page = common::PageId::Make(1, 0);
    disk.AddPage(page);

    BufferPoolManager no_frames(0, &disk);
    auto result = no_frames.FetchPage(page);
    EXPECT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), common::ErrorCode::kInvalidArgument);

    BufferPoolManager no_disk(4, nullptr);
    result = no_disk.FetchPage(page);
    EXPECT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), common::ErrorCode::kInvalidArgument);

    BufferPoolManager bpm(2, &disk);
    auto invalid_id = bpm.FetchPage(common::PageId{}, PageLatchMode::kShared);
    EXPECT_FALSE(invalid_id.ok());
    EXPECT_EQ(invalid_id.status().code(),
              common::ErrorCode::kInvalidArgument);

    auto null_out = bpm.NewPage(nullptr);
    EXPECT_FALSE(null_out.ok());
    EXPECT_EQ(null_out.status().code(), common::ErrorCode::kInvalidArgument);

    auto invalid_flush = bpm.FlushPage(common::PageId{});
    EXPECT_FALSE(invalid_flush.ok());
    EXPECT_EQ(invalid_flush.code(),
              common::ErrorCode::kInvalidArgument);

    // Flushing a valid non-resident page is a no-op.
    EXPECT_TRUE(bpm.FlushPage(common::PageId::Make(1, 55)).ok());
}

}  // namespace
}  // namespace minidb::storage
