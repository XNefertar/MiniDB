#include "minidb/storage/table_heap.h"

#include "minidb/storage/buffer_pool_manager.h"
#include "minidb/storage/disk_manager.h"
#include "minidb/storage/page.h"
#include "minidb/storage/page_guard.h"
#include "minidb/storage/record.h"
#include "minidb/storage/slotted_page.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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
    common::Result<Page> ReadPage(common::PageId id) override {
        std::lock_guard<std::mutex> lock(_mutex);
        auto it = _pages.find(id);
        if (it == _pages.end()) {
            return common::Status::NotFound("page not found");
        }
        return it->second;
    }

    common::Status WritePage(common::PageId id, const Page& page) override {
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

    common::Status FreePage(common::PageId) override {
        return common::Status::Ok();
    }

    common::Status SyncFile(std::uint32_t) override {
        return common::Status::Ok();
    }

    common::Status SyncAll() override { return common::Status::Ok(); }

    common::Result<PageIdStats> Stats() const override {
        return PageIdStats{};
    }

    common::Status Close() override { return common::Status::Ok(); }

    common::Status ClaimPageForRecovery(common::PageId) override {
        return common::Status::Ok();
    }

private:
    mutable std::mutex _mutex;
    std::unordered_map<common::PageId, Page> _pages;
    std::atomic<std::uint32_t> _next_page_no{1};
};

Tuple MakeTuple(std::string_view text, RecordHeader header = {}) {
    std::vector<std::uint8_t> payload(text.begin(), text.end());
    return Tuple(std::span<const std::uint8_t>(payload), header);
}

std::string PayloadText(const Tuple& tuple) {
    const auto payload = tuple.Payload();
    return std::string(reinterpret_cast<const char*>(payload.data()),
                       payload.size());
}

std::string MakeRecordText(std::size_t index, std::size_t size = 1500) {
    std::string text = "item-" + std::to_string(index) + "-";
    text.resize(size, static_cast<char>('a' + (index % 26)));
    return text;
}

TEST(TableHeapTest, EmptyHeapScanIsExhausted) {
    MockDiskManager disk;
    BufferPoolManager bpm(8, &disk);
    TableHeap heap(&bpm, {});

    EXPECT_FALSE(heap.FirstPageId().valid());
    auto iterator = heap.BeginScan();
    ASSERT_TRUE(iterator.ok()) << iterator.status().ToString();
    auto next = iterator.value().Next();
    ASSERT_TRUE(next.ok()) << next.status().ToString();
    EXPECT_FALSE(next.value().has_value());
    EXPECT_FALSE(iterator.value().Valid());
}

TEST(TableHeapTest, InsertGetUpdateDeleteRoundTrip) {
    MockDiskManager disk;
    BufferPoolManager bpm(8, &disk);
    TableHeap heap(&bpm, {});

    RecordHeader header;
    header.begin_ts = 10;
    header.end_ts = 20;
    header.prev_version_page_id = common::PageId::Make(3, 4);
    header.prev_version_slot_id = 5;
    const Tuple tuple = MakeTuple("first-row", header);

    auto inserted = heap.InsertTuple(tuple);
    ASSERT_TRUE(inserted.ok()) << inserted.status().ToString();
    const common::RID rid = inserted.value();
    EXPECT_TRUE(rid.page_id.valid());
    EXPECT_EQ(rid.slot_id, 1u);
    EXPECT_EQ(heap.FirstPageId(), rid.page_id);

    auto got = heap.GetTuple(rid);
    ASSERT_TRUE(got.ok()) << got.status().ToString();
    ASSERT_TRUE(got.value().has_value());
    EXPECT_EQ(got.value()->Header(), header);
    EXPECT_EQ(PayloadText(*got.value()), "first-row");

    RecordHeader updated_header;
    updated_header.begin_ts = 30;
    const Tuple updated = MakeTuple("updated-row", updated_header);
    ASSERT_TRUE(heap.UpdateTuple(rid, updated).ok());
    auto got_updated = heap.GetTuple(rid);
    ASSERT_TRUE(got_updated.ok());
    ASSERT_TRUE(got_updated.value().has_value());
    EXPECT_EQ(got_updated.value()->Header(), updated_header);
    EXPECT_EQ(PayloadText(*got_updated.value()), "updated-row");

    ASSERT_TRUE(heap.DeleteTuple(rid).ok());
    auto got_deleted = heap.GetTuple(rid);
    ASSERT_TRUE(got_deleted.ok());
    EXPECT_FALSE(got_deleted.value().has_value());
    const auto delete_again = heap.DeleteTuple(rid);
    EXPECT_EQ(delete_again.code(), common::ErrorCode::kNotFound);

    auto iterator = heap.BeginScan();
    ASSERT_TRUE(iterator.ok());
    auto next = iterator.value().Next();
    ASSERT_TRUE(next.ok()) << next.status().ToString();
    EXPECT_FALSE(next.value().has_value());
}

TEST(TableHeapTest, RejectsReservedLinkSlotAndInvalidArguments) {
    MockDiskManager disk;
    BufferPoolManager bpm(8, &disk);
    TableHeap heap(&bpm, {});

    auto inserted = heap.InsertTuple(MakeTuple("row"));
    ASSERT_TRUE(inserted.ok());
    const common::RID link_rid{inserted.value().page_id, kTablePageLinkSlotId};

    EXPECT_EQ(heap.GetTuple(link_rid).status().code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(heap.UpdateTuple(link_rid, MakeTuple("x")).code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(heap.DeleteTuple(link_rid).code(),
              common::ErrorCode::kInvalidArgument);

    const common::RID invalid_rid;
    EXPECT_EQ(heap.GetTuple(invalid_rid).status().code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(heap.UpdateTuple(invalid_rid, MakeTuple("x")).code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(heap.DeleteTuple(invalid_rid).code(),
              common::ErrorCode::kInvalidArgument);

    TableHeap unconfigured(nullptr, {});
    EXPECT_EQ(unconfigured.InsertTuple(MakeTuple("x")).status().code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(unconfigured.GetTuple(inserted.value()).status().code(),
              common::ErrorCode::kInvalidArgument);
    EXPECT_EQ(unconfigured.BeginScan().status().code(),
              common::ErrorCode::kInvalidArgument);
}

TEST(TableHeapTest, RejectsRecordTooLarge) {
    MockDiskManager disk;
    BufferPoolManager bpm(8, &disk);
    TableHeap heap(&bpm, {});

    std::vector<std::uint8_t> too_large(kMaxTuplePayloadSize + 1, 0xAB);
    auto rejected = heap.InsertTuple(Tuple(too_large));
    ASSERT_FALSE(rejected.ok());
    EXPECT_EQ(rejected.status().code(), common::ErrorCode::kRecordTooLarge);
    EXPECT_FALSE(heap.FirstPageId().valid());

    std::vector<std::uint8_t> max_payload(kMaxTuplePayloadSize, 0xCD);
    auto accepted = heap.InsertTuple(Tuple(max_payload));
    ASSERT_TRUE(accepted.ok()) << accepted.status().ToString();
    auto got = heap.GetTuple(accepted.value());
    ASSERT_TRUE(got.ok());
    ASSERT_TRUE(got.value().has_value());
    EXPECT_EQ(got.value()->PayloadSize(), kMaxTuplePayloadSize);
}

TEST(TableHeapTest, ExpandsAcrossPagesAndScansSkippingDeleted) {
    MockDiskManager disk;
    BufferPoolManager bpm(16, &disk);
    TableHeap heap(&bpm, {});

    constexpr std::size_t kTupleCount = 40;
    std::vector<common::RID> rids;
    rids.reserve(kTupleCount);
    std::vector<std::string> expected;
    expected.reserve(kTupleCount);
    for (std::size_t i = 0; i < kTupleCount; ++i) {
        expected.push_back(MakeRecordText(i));
        auto inserted = heap.InsertTuple(MakeTuple(expected.back()));
        ASSERT_TRUE(inserted.ok()) << inserted.status().ToString();
        rids.push_back(inserted.value());
    }

    std::unordered_set<common::PageIdValue> pages;
    for (const auto& rid : rids) {
        pages.insert(rid.page_id.value);
    }
    EXPECT_GE(pages.size(), 2u);

    ASSERT_TRUE(heap.DeleteTuple(rids[5]).ok());
    ASSERT_TRUE(heap.DeleteTuple(rids[20]).ok());
    ASSERT_TRUE(heap.DeleteTuple(rids[39]).ok());

    auto iterator = heap.BeginScan();
    ASSERT_TRUE(iterator.ok());
    std::vector<std::string> seen;
    for (;;) {
        auto next = iterator.value().Next();
        ASSERT_TRUE(next.ok()) << next.status().ToString();
        if (!next.value().has_value()) {
            break;
        }
        seen.push_back(PayloadText(next.value()->first));
    }
    ASSERT_EQ(seen.size(), kTupleCount - 3);
    std::size_t expected_index = 0;
    for (std::size_t i = 0; i < kTupleCount; ++i) {
        if (i == 5 || i == 20 || i == 39) {
            continue;
        }
        EXPECT_EQ(seen[expected_index++], expected[i]);
    }
    EXPECT_FALSE(iterator.value().Valid());
}

TEST(TableHeapTest, ReusesFreeSpaceInEarlierPages) {
    MockDiskManager disk;
    BufferPoolManager bpm(16, &disk);
    TableHeap heap(&bpm, {});

    std::vector<std::uint8_t> payload(4000, 0x5A);
    for (int i = 0; i < 4; ++i) {
        auto inserted = heap.InsertTuple(Tuple(payload));
        ASSERT_TRUE(inserted.ok()) << inserted.status().ToString();
    }
    auto fifth = heap.InsertTuple(Tuple(payload));
    ASSERT_TRUE(fifth.ok()) << fifth.status().ToString();
    EXPECT_NE(fifth.value().page_id.value,
              heap.FirstPageId().value);

    const common::RID first_rid{heap.FirstPageId(), 1};
    ASSERT_TRUE(heap.DeleteTuple(first_rid).ok());

    // Fill the tail page (4 tuples per page) so the next insert must search
    // earlier pages before extending.
    for (int i = 0; i < 3; ++i) {
        auto inserted = heap.InsertTuple(Tuple(payload));
        ASSERT_TRUE(inserted.ok()) << inserted.status().ToString();
        EXPECT_EQ(inserted.value().page_id.value,
                  fifth.value().page_id.value);
    }
    auto reused = heap.InsertTuple(Tuple(payload));
    ASSERT_TRUE(reused.ok()) << reused.status().ToString();
    EXPECT_EQ(reused.value().page_id, heap.FirstPageId());
    EXPECT_EQ(reused.value().slot_id, 5u);
}

TEST(TableHeapTest, ReopensAndAppendsToExistingHeap) {
    MockDiskManager disk;
    common::PageId first_page;
    std::vector<common::RID> rids;
    {
        BufferPoolManager bpm(8, &disk);
        TableHeap heap(&bpm, {});
        for (std::size_t i = 0; i < 20; ++i) {
            auto inserted = heap.InsertTuple(MakeTuple(MakeRecordText(i)));
            ASSERT_TRUE(inserted.ok()) << inserted.status().ToString();
            rids.push_back(inserted.value());
        }
        first_page = heap.FirstPageId();
        ASSERT_TRUE(bpm.FlushAll().ok());
    }

    {
        BufferPoolManager bpm(8, &disk);
        TableHeap heap(&bpm, first_page);
        EXPECT_EQ(heap.FirstPageId(), first_page);
        auto got = heap.GetTuple(rids[13]);
        ASSERT_TRUE(got.ok()) << got.status().ToString();
        ASSERT_TRUE(got.value().has_value());
        EXPECT_EQ(PayloadText(*got.value()), MakeRecordText(13));

        auto appended = heap.InsertTuple(MakeTuple("after-reopen"));
        ASSERT_TRUE(appended.ok()) << appended.status().ToString();

        auto iterator = heap.BeginScan();
        ASSERT_TRUE(iterator.ok());
        std::vector<std::string> seen;
        for (;;) {
            auto next = iterator.value().Next();
            ASSERT_TRUE(next.ok()) << next.status().ToString();
            if (!next.value().has_value()) {
                break;
            }
            seen.push_back(PayloadText(next.value()->first));
        }
        EXPECT_EQ(seen.size(), 21u);
        EXPECT_EQ(seen.back(), "after-reopen");
        ASSERT_TRUE(bpm.FlushAll().ok());
    }
}

TEST(TableHeapTest, DetectsCorruptedPageLink) {
    MockDiskManager disk;
    BufferPoolManager bpm(8, &disk);
    TableHeap heap(&bpm, {});
    auto inserted = heap.InsertTuple(MakeTuple("row"));
    ASSERT_TRUE(inserted.ok());
    const common::PageId page_id = inserted.value().page_id;

    {
        auto fetched = bpm.FetchPage(page_id, PageLatchMode::kExclusive);
        ASSERT_TRUE(fetched.ok());
        PageGuard guard = std::move(fetched).value();
        ASSERT_TRUE(SlottedPage(*guard.GetPage())
                        .Delete(common::RID{page_id, kTablePageLinkSlotId})
                        .ok());
    }

    auto iterator = heap.BeginScan();
    ASSERT_TRUE(iterator.ok());
    auto next = iterator.value().Next();
    ASSERT_FALSE(next.ok());
    EXPECT_EQ(next.status().code(), common::ErrorCode::kPageCorrupted);
}

TEST(TableHeapTest, ConcurrentInsertsAreAllVisible) {
    MockDiskManager disk;
    BufferPoolManager bpm(16, &disk);
    TableHeap heap(&bpm, {});

    constexpr int kThreads = 4;
    constexpr int kPerThread = 40;
    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&heap, t]() {
            for (int i = 0; i < kPerThread; ++i) {
                std::string text = "t" + std::to_string(t) + "-" +
                                   std::to_string(i) + "-";
                text.resize(500, 'x');
                auto inserted = heap.InsertTuple(MakeTuple(text));
                ASSERT_TRUE(inserted.ok()) << inserted.status().ToString();
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }

    auto iterator = heap.BeginScan();
    ASSERT_TRUE(iterator.ok());
    std::unordered_set<std::string> seen;
    for (;;) {
        auto next = iterator.value().Next();
        ASSERT_TRUE(next.ok()) << next.status().ToString();
        if (!next.value().has_value()) {
            break;
        }
        EXPECT_TRUE(seen.insert(PayloadText(next.value()->first)).second);
    }
    EXPECT_EQ(seen.size(), static_cast<std::size_t>(kThreads * kPerThread));
}

}  // namespace
}  // namespace minidb::storage
