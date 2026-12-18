#include "minidb/common/types.h"

#include <cstdint>
#include <limits>
#include <unordered_set>

#include <gtest/gtest.h>

namespace minidb::common {
namespace {

TEST(PageIdTest, MakeAndAccessors) {
    const auto id = PageId::Make(3, 42);
    EXPECT_EQ(id.file_id(), 3u);
    EXPECT_EQ(id.page_no(), 42u);
    EXPECT_TRUE(id.valid());
    EXPECT_EQ(id.value, (static_cast<std::uint64_t>(3) << 32) | 42u);
}

TEST(PageIdTest, ZeroIsInvalid) {
    const PageId id;
    EXPECT_FALSE(id.valid());
    EXPECT_EQ(id.file_id(), 0u);
    EXPECT_EQ(id.page_no(), 0u);
}

TEST(PageIdTest, ComparisonAndOrdering) {
    const auto first = PageId::Make(1, 10);
    const auto same = PageId::Make(1, 10);
    const auto second = PageId::Make(1, 11);

    EXPECT_EQ(first, same);
    EXPECT_LT(first, second);
    EXPECT_GT(second, first);
    EXPECT_NE(first, second);
}

TEST(PageIdTest, UsableAsUnorderedMapKey) {
    std::unordered_set<PageId> ids;
    ids.insert(PageId::Make(0, 1));
    ids.insert(PageId::Make(0, 1));
    ids.insert(PageId::Make(1, 0));
    EXPECT_EQ(ids.size(), 2u);
}

TEST(RidTest, StoresPageAndSlot) {
    const RID rid{PageId::Make(2, 5), 7};
    EXPECT_EQ(rid.page_id, PageId::Make(2, 5));
    EXPECT_EQ(rid.slot_id, 7u);
    EXPECT_EQ(rid, (RID{PageId::Make(2, 5), 7}));
    EXPECT_NE(rid, (RID{PageId::Make(2, 5), 8}));
}

TEST(TypesTest, FixedWidthAliasesAndInvalidFrame) {
    static_assert(sizeof(LSN) == 8);
    static_assert(sizeof(FrameId) == 4);
    static_assert(sizeof(NodeId) == 4);
    static_assert(sizeof(ShardId) == 4);
    static_assert(sizeof(PartitionId) == 4);
    EXPECT_EQ(kInvalidFrameId, std::numeric_limits<FrameId>::max());
}

} // namespace
} // namespace minidb::common
