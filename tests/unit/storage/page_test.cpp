#include "minidb/storage/page.h"

#include "minidb/common/endian.h"

#include <gtest/gtest.h>

namespace minidb::storage {
namespace {

TEST(PageTest, InitSetsHeaderFieldsAndChecksum) {
    Page page;
    const auto page_id = common::PageId::Make(2, 7);
    page.Init(PageType::kData, page_id);

    const auto& header = page.Header();
    EXPECT_EQ(header.page_id, page_id.value);
    EXPECT_EQ(header.page_lsn, 0u);
    EXPECT_EQ(header.page_type, PageType::kData);
    EXPECT_EQ(header.flags, 0u);
    EXPECT_EQ(header.slot_count, 0u);
    EXPECT_EQ(header.free_space_offset, kPageSize);
    EXPECT_EQ(header.format_version, kPageFormatVersion);
    EXPECT_EQ(page.PageId(), page_id);
    EXPECT_EQ(page.PageLsn(), 0u);
    EXPECT_EQ(page.Checksum(), page.ComputeChecksum());
    EXPECT_TRUE(page.VerifyChecksum());
    EXPECT_FALSE(page.IsDirty());

    const auto bytes = page.Data();
    EXPECT_EQ(common::DecodeLittleEndian<std::uint64_t>(bytes.data() + 0),
              page_id.value);
    EXPECT_EQ(common::DecodeLittleEndian<std::uint16_t>(bytes.data() + 16),
              static_cast<std::uint16_t>(PageType::kData));
    EXPECT_EQ(bytes[24], kPageFormatVersion);
    EXPECT_EQ(common::DecodeLittleEndian<std::uint32_t>(bytes.data() + 28),
              page.Checksum());
}

TEST(PageTest, ChecksumCoversHeaderAndBodyExceptChecksumField) {
    Page page;
    page.Init(PageType::kData, common::PageId::Make(1, 1));
    const auto original = page.ComputeChecksum();

    page.Header().checksum = 0x12345678u;
    EXPECT_EQ(page.ComputeChecksum(), original);
    EXPECT_FALSE(page.VerifyChecksum());

    page.UpdateChecksum();
    EXPECT_TRUE(page.VerifyChecksum());

    page.Data()[kPageSize - 1] ^= 0x01u;
    EXPECT_FALSE(page.VerifyChecksum());
    EXPECT_NE(page.ComputeChecksum(), original);

    page.Data()[kPageSize - 1] ^= 0x01u;
    page.Header().reserved[0] = 1;
    EXPECT_FALSE(page.VerifyChecksum());
}

TEST(PageTest, LsnAndDirtyFlagAccessors) {
    Page page;
    page.Init(PageType::kBTreeLeaf, common::PageId::Make(3, 9));
    EXPECT_EQ(page.Header().page_type, PageType::kBTreeLeaf);

    page.SetPageLsn(42);
    EXPECT_EQ(page.PageLsn(), 42u);
    EXPECT_EQ(page.Header().page_lsn, 42u);

    page.MarkDirty();
    EXPECT_TRUE(page.IsDirty());
    EXPECT_NE(page.Header().flags & kPageFlagDirty, 0u);
    page.ClearDirty();
    EXPECT_FALSE(page.IsDirty());
    EXPECT_EQ(page.Header().flags & kPageFlagDirty, 0u);

    const auto moved = common::PageId::Make(4, 10);
    page.SetPageId(moved);
    EXPECT_EQ(page.PageId(), moved);
}

}  // namespace
}  // namespace minidb::storage
