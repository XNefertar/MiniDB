#include "minidb/storage/slotted_page.h"

#include "minidb/common/endian.h"

#include <cstdint>
#include <map>
#include <random>
#include <span>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace minidb::storage {
namespace {

std::vector<std::uint8_t> Bytes(std::string_view text) {
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

std::string AsString(std::span<const std::uint8_t> data) {
    return std::string(reinterpret_cast<const char*>(data.data()),
                       data.size());
}

TEST(SlottedPageTest, InitAndInsertGetRoundTrip) {
    Page page;
    const auto page_id = common::PageId::Make(2, 5);
    SlottedPage::Init(page, page_id);

    const auto& header = page.Header();
    EXPECT_EQ(header.page_type, PageType::kData);
    EXPECT_EQ(header.format_version, kPageFormatVersion);
    EXPECT_EQ(header.slot_count, 0u);
    EXPECT_EQ(header.free_space_offset, kPageSize);
    EXPECT_EQ(header.page_id, page_id.value);
    EXPECT_TRUE(page.VerifyChecksum());

    SlottedPage slotted(page);
    ASSERT_TRUE(slotted.Validate().ok());
    EXPECT_EQ(slotted.SlotCount(), 0u);
    EXPECT_EQ(slotted.ContiguousFreeSpace(),
              kPageSize - layout::kPageHeaderSize);
    EXPECT_EQ(slotted.TotalFreeSpace(),
              kPageSize - layout::kPageHeaderSize);

    const auto first = Bytes("hello");
    auto first_result = slotted.Insert(first);
    ASSERT_TRUE(first_result.ok()) << first_result.status().ToString();
    const auto first_rid = first_result.value();
    EXPECT_EQ(first_rid.page_id, page_id);
    EXPECT_EQ(first_rid.slot_id, 0u);
    EXPECT_TRUE(page.IsDirty());
    EXPECT_TRUE(page.VerifyChecksum());

    const auto second = Bytes("world!");
    auto second_result = slotted.Insert(second);
    ASSERT_TRUE(second_result.ok()) << second_result.status().ToString();
    const auto second_rid = second_result.value();
    EXPECT_EQ(second_rid.page_id, page_id);
    EXPECT_EQ(second_rid.slot_id, 1u);

    auto first_get = slotted.Get(first_rid);
    ASSERT_TRUE(first_get.ok());
    EXPECT_EQ(AsString(first_get.value()), "hello");
    auto second_get = slotted.Get(second_rid);
    ASSERT_TRUE(second_get.ok());
    EXPECT_EQ(AsString(second_get.value()), "world!");

    EXPECT_EQ(slotted.SlotCount(), 2u);
    EXPECT_EQ(slotted.LiveSlotCount(), 2u);
    EXPECT_EQ(page.Header().slot_count, 2u);
    EXPECT_EQ(slotted.TotalFreeSpace(),
              kPageSize - layout::kPageHeaderSize - 2 * layout::kSlotSize -
                  11);
    EXPECT_TRUE(page.VerifyChecksum());
    ASSERT_TRUE(slotted.Validate().ok());
}

TEST(SlottedPageTest, RejectsRecordTooLarge) {
    Page page;
    SlottedPage::Init(page, common::PageId::Make(1, 1));
    SlottedPage slotted(page);

    std::vector<std::uint8_t> too_large(layout::kMaxRecordLength + 1, 0xAB);
    auto result = slotted.Insert(too_large);
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), common::ErrorCode::kRecordTooLarge);
    EXPECT_EQ(slotted.SlotCount(), 0u);

    std::vector<std::uint8_t> max_size(layout::kMaxRecordLength, 0xCD);
    auto max_result = slotted.Insert(max_size);
    ASSERT_TRUE(max_result.ok()) << max_result.status().ToString();
    auto got = slotted.Get(max_result.value());
    ASSERT_TRUE(got.ok());
    EXPECT_EQ(got.value().size(), layout::kMaxRecordLength);
    EXPECT_EQ(got.value().front(), 0xCD);
    EXPECT_EQ(got.value().back(), 0xCD);
}

TEST(SlottedPageTest, DeleteMarksSlotAndDoesNotReuseSlotId) {
    Page page;
    const auto page_id = common::PageId::Make(1, 2);
    SlottedPage::Init(page, page_id);
    SlottedPage slotted(page);

    const auto r0 = slotted.Insert(Bytes("a")).value();
    const auto r1 = slotted.Insert(Bytes("bb")).value();
    const auto r2 = slotted.Insert(Bytes("ccc")).value();

    ASSERT_TRUE(slotted.Delete(r1).ok());
    EXPECT_TRUE(slotted.IsDeleted(1));
    EXPECT_FALSE(slotted.IsDeleted(0));
    EXPECT_EQ(slotted.SlotCount(), 3u);
    EXPECT_EQ(slotted.LiveSlotCount(), 2u);

    auto deleted_get = slotted.Get(r1);
    ASSERT_FALSE(deleted_get.ok());
    EXPECT_EQ(deleted_get.status().code(), common::ErrorCode::kNotFound);
    auto delete_again = slotted.Delete(r1);
    ASSERT_FALSE(delete_again.ok());
    EXPECT_EQ(delete_again.code(), common::ErrorCode::kNotFound);

    const auto r3 = slotted.Insert(Bytes("dddd")).value();
    EXPECT_EQ(r3.slot_id, 3u);
    EXPECT_EQ(slotted.SlotCount(), 4u);
    EXPECT_EQ(slotted.LiveSlotCount(), 3u);

    ASSERT_TRUE(slotted.Get(r0).ok());
    ASSERT_TRUE(slotted.Get(r2).ok());
    auto new_get = slotted.Get(r3);
    ASSERT_TRUE(new_get.ok());
    EXPECT_EQ(AsString(new_get.value()), "dddd");
    EXPECT_TRUE(page.VerifyChecksum());
    ASSERT_TRUE(slotted.Validate().ok());
}

TEST(SlottedPageTest, CompactReclaimsDeletedSpaceAndKeepsRidsStable) {
    Page page;
    const auto page_id = common::PageId::Make(1, 3);
    SlottedPage::Init(page, page_id);
    SlottedPage slotted(page);

    std::vector<std::uint8_t> a(8000, 0xA1);
    std::vector<std::uint8_t> b(8000, 0xB2);
    std::vector<std::uint8_t> c(7000, 0xC3);

    const auto ra = slotted.Insert(a);
    ASSERT_TRUE(ra.ok()) << ra.status().ToString();
    const auto rb = slotted.Insert(b);
    ASSERT_TRUE(rb.ok()) << rb.status().ToString();
    ASSERT_TRUE(slotted.Delete(ra.value()).ok());

    const auto rc = slotted.Insert(c);
    ASSERT_TRUE(rc.ok()) << rc.status().ToString();
    EXPECT_EQ(rc.value().slot_id, 2u);
    EXPECT_EQ(page.Header().free_space_offset, kPageSize - 8000 - 7000);

    auto got_b = slotted.Get(rb.value());
    ASSERT_TRUE(got_b.ok());
    ASSERT_EQ(got_b.value().size(), b.size());
    EXPECT_EQ(std::vector<std::uint8_t>(got_b.value().begin(),
                                        got_b.value().end()),
              b);
    auto got_c = slotted.Get(rc.value());
    ASSERT_TRUE(got_c.ok());
    EXPECT_EQ(std::vector<std::uint8_t>(got_c.value().begin(),
                                        got_c.value().end()),
              c);
    EXPECT_TRUE(slotted.IsDeleted(ra.value().slot_id));
    EXPECT_TRUE(page.VerifyChecksum());
    ASSERT_TRUE(slotted.Validate().ok());
}

TEST(SlottedPageTest, UpdateKeepsRidForSmallerAndLargerRecords) {
    Page page;
    const auto page_id = common::PageId::Make(1, 4);
    SlottedPage::Init(page, page_id);
    SlottedPage slotted(page);

    const auto r0 = slotted.Insert(Bytes("first")).value();
    const auto r1 = slotted.Insert(Bytes("second")).value();
    const auto r2 = slotted.Insert(Bytes("third")).value();

    ASSERT_TRUE(slotted.Update(r1, Bytes("x")).ok());
    auto got = slotted.Get(r1);
    ASSERT_TRUE(got.ok());
    EXPECT_EQ(AsString(got.value()), "x");
    EXPECT_EQ(r1.slot_id, 1u);

    ASSERT_TRUE(slotted.Update(r1, Bytes("a much longer replacement")).ok());
    got = slotted.Get(r1);
    ASSERT_TRUE(got.ok());
    EXPECT_EQ(AsString(got.value()), "a much longer replacement");

    ASSERT_TRUE(slotted.Update(r0, Bytes("")).ok());
    got = slotted.Get(r0);
    ASSERT_TRUE(got.ok());
    EXPECT_TRUE(got.value().empty());

    auto got2 = slotted.Get(r2);
    ASSERT_TRUE(got2.ok());
    EXPECT_EQ(AsString(got2.value()), "third");
    EXPECT_TRUE(page.VerifyChecksum());
    ASSERT_TRUE(slotted.Validate().ok());
}

TEST(SlottedPageTest, UpdateFailureLeavesRecordUnchanged) {
    Page page;
    const auto page_id = common::PageId::Make(1, 5);
    SlottedPage::Init(page, page_id);
    SlottedPage slotted(page);
    const auto rid = slotted.Insert(Bytes("original")).value();

    std::vector<std::uint8_t> too_large(layout::kMaxRecordLength + 1, 1);
    auto result = slotted.Update(rid, too_large);
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.code(), common::ErrorCode::kRecordTooLarge);

    const auto filler = std::vector<std::uint8_t>(3000, 3);
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(slotted.Insert(filler).ok());
    }
    const auto larger = std::vector<std::uint8_t>(5000, 2);
    auto no_space = slotted.Update(rid, larger);
    ASSERT_FALSE(no_space.ok());
    EXPECT_EQ(no_space.code(), common::ErrorCode::kNoSpace);

    auto got = slotted.Get(rid);
    ASSERT_TRUE(got.ok());
    EXPECT_EQ(AsString(got.value()), "original");
    EXPECT_TRUE(page.VerifyChecksum());
    ASSERT_TRUE(slotted.Validate().ok());
}

TEST(SlottedPageTest, RejectsInvalidRids) {
    Page page;
    const auto page_id = common::PageId::Make(1, 6);
    SlottedPage::Init(page, page_id);
    SlottedPage slotted(page);
    const auto rid = slotted.Insert(Bytes("data")).value();

    auto wrong_page = slotted.Get(common::RID{common::PageId::Make(9, 9), 0});
    ASSERT_FALSE(wrong_page.ok());
    EXPECT_EQ(wrong_page.status().code(),
              common::ErrorCode::kInvalidArgument);

    auto out_of_range = slotted.Get(common::RID{page_id, 5});
    ASSERT_FALSE(out_of_range.ok());
    EXPECT_EQ(out_of_range.status().code(),
              common::ErrorCode::kInvalidArgument);

    ASSERT_TRUE(slotted.Delete(rid).ok());
    auto update_deleted = slotted.Update(rid, Bytes("new"));
    ASSERT_FALSE(update_deleted.ok());
    EXPECT_EQ(update_deleted.code(), common::ErrorCode::kNotFound);
    auto delete_deleted = slotted.Delete(rid);
    ASSERT_FALSE(delete_deleted.ok());
    EXPECT_EQ(delete_deleted.code(), common::ErrorCode::kNotFound);
}

TEST(SlottedPageTest, ReturnsNoSpaceWhenPageIsFull) {
    Page page;
    SlottedPage::Init(page, common::PageId::Make(1, 7));
    SlottedPage slotted(page);

    const std::vector<std::uint8_t> record(1000, 0x5A);
    std::vector<common::RID> rids;
    common::Status last_error;
    for (;;) {
        auto result = slotted.Insert(record);
        if (!result.ok()) {
            last_error = result.status();
            break;
        }
        rids.push_back(result.value());
    }
    EXPECT_EQ(last_error.code(), common::ErrorCode::kNoSpace);
    EXPECT_GT(rids.size(), 0u);
    EXPECT_TRUE(page.VerifyChecksum());
    ASSERT_TRUE(slotted.Validate().ok());

    auto got = slotted.Get(rids.back());
    ASSERT_TRUE(got.ok());
    EXPECT_EQ(got.value().size(), record.size());
}

TEST(SlottedPageTest, DetectsCorruptedHeaderAndSlot) {
    Page page;
    SlottedPage::Init(page, common::PageId::Make(1, 8));
    SlottedPage slotted(page);
    const auto rid = slotted.Insert(Bytes("payload")).value();

    page.Header().format_version = 0;
    auto bad_version = slotted.Validate();
    ASSERT_FALSE(bad_version.ok());
    EXPECT_EQ(bad_version.code(),
              common::ErrorCode::kUnsupportedVersion);
    page.Header().format_version = kPageFormatVersion;

    page.Header().page_type = PageType::kBTreeLeaf;
    auto bad_type = slotted.Get(rid);
    ASSERT_FALSE(bad_type.ok());
    EXPECT_EQ(bad_type.status().code(),
              common::ErrorCode::kInvalidArgument);
    page.Header().page_type = PageType::kData;

    page.Header().free_space_offset = 0;
    auto bad_offset = slotted.Validate();
    ASSERT_FALSE(bad_offset.ok());
    EXPECT_EQ(bad_offset.code(),
              common::ErrorCode::kPageCorrupted);
    page.Header().free_space_offset =
        static_cast<std::uint16_t>(kPageSize - 7);

    auto* slot_base = page.Data().data() + layout::kSlotDirectoryOffset;
    common::EncodeLittleEndian(slot_base + 0,
                               static_cast<std::uint16_t>(kPageSize - 2));
    common::EncodeLittleEndian(slot_base + 2,
                               static_cast<std::uint16_t>(8));
    auto bad_slot = slotted.Get(rid);
    ASSERT_FALSE(bad_slot.ok());
    EXPECT_EQ(bad_slot.status().code(),
              common::ErrorCode::kPageCorrupted);
}

TEST(SlottedPageTest, RandomizedOperationsMatchReference) {
    Page page;
    const auto page_id = common::PageId::Make(7, 11);
    SlottedPage::Init(page, page_id);
    SlottedPage slotted(page);

    std::mt19937 rng(20241221u);
    std::map<std::uint32_t, std::vector<std::uint8_t>> live;
    std::vector<std::uint32_t> deleted_slots;
    std::size_t live_bytes = 0;

    auto random_record = [&rng](std::size_t max_len) {
        std::uniform_int_distribution<std::size_t> len_dist(0, max_len);
        const auto length = len_dist(rng);
        std::vector<std::uint8_t> record(length);
        std::uniform_int_distribution<int> byte_dist(0, 255);
        for (auto& byte : record) {
            byte = static_cast<std::uint8_t>(byte_dist(rng));
        }
        return record;
    };

    for (int iter = 0; iter < 3000; ++iter) {
        const int op = static_cast<int>(rng() % 100);
        if ((op < 35 && live_bytes < 9000) || live.empty()) {
            const auto record = random_record(600);
            auto result = slotted.Insert(record);
            if (!result.ok()) {
                EXPECT_EQ(result.status().code(), common::ErrorCode::kNoSpace);
            } else {
                const auto rid = result.value();
                ASSERT_EQ(rid.slot_id, static_cast<std::uint32_t>(
                                           slotted.SlotCount() - 1));
                live.emplace(rid.slot_id, record);
                live_bytes += record.size();
            }
        } else if (op < 60 && !live.empty()) {
            std::uniform_int_distribution<std::size_t> pick(
                0, live.size() - 1);
            auto it = live.begin();
            std::advance(it, static_cast<std::ptrdiff_t>(pick(rng)));
            const auto slot_id = it->first;
            ASSERT_TRUE(
                slotted.Delete(common::RID{page_id, slot_id}).ok());
            live_bytes -= it->second.size();
            deleted_slots.push_back(slot_id);
            live.erase(it);
        } else if (op < 90 && !live.empty()) {
            std::uniform_int_distribution<std::size_t> pick(
                0, live.size() - 1);
            auto it = live.begin();
            std::advance(it, static_cast<std::ptrdiff_t>(pick(rng)));
            const auto slot_id = it->first;
            const auto record = random_record(700);
            const auto old_size = it->second.size();
            auto status = slotted.Update(
                common::RID{page_id, slot_id}, record);
            if (status.ok()) {
                live_bytes = live_bytes - old_size + record.size();
                it->second = record;
            } else {
                EXPECT_EQ(status.code(), common::ErrorCode::kNoSpace);
            }
        } else {
            ASSERT_TRUE(slotted.Compact().ok());
        }

        if (iter % 50 == 0) {
            ASSERT_TRUE(slotted.Validate().ok());
            EXPECT_TRUE(page.VerifyChecksum());
            EXPECT_EQ(slotted.LiveSlotCount(), live.size());
            for (const auto& [slot_id, record] : live) {
                auto got = slotted.Get(common::RID{page_id, slot_id});
                ASSERT_TRUE(got.ok()) << got.status().ToString();
                EXPECT_EQ(std::vector<std::uint8_t>(
                              got.value().begin(), got.value().end()),
                          record);
            }
            for (const auto slot_id : deleted_slots) {
                auto got = slotted.Get(common::RID{page_id, slot_id});
                ASSERT_FALSE(got.ok());
                EXPECT_EQ(got.status().code(), common::ErrorCode::kNotFound);
            }
        }
    }

    ASSERT_TRUE(slotted.Validate().ok());
    EXPECT_TRUE(page.VerifyChecksum());
    EXPECT_EQ(slotted.LiveSlotCount(), live.size());
}

}  // namespace
}  // namespace minidb::storage
