#include "minidb/storage/record.h"

#include <cstdint>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace minidb::storage {
namespace {

TEST(RecordTest, HeaderLayoutAndRoundTrip) {
    RecordHeader header;
    header.begin_ts = 0x0102030405060708ULL;
    header.end_ts = 0x1112131415161718ULL;
    header.prev_version_page_id = common::PageId::Make(7, 42);
    header.prev_version_slot_id = 9;
    header.flags = kRecordFlagDeleted;

    std::vector<std::uint8_t> bytes(kRecordHeaderSize, 0);
    EncodeRecordHeader(bytes.data(), header);

    EXPECT_EQ(bytes[0], 0x08u);
    EXPECT_EQ(bytes[7], 0x01u);
    EXPECT_EQ(bytes[8], 0x18u);
    EXPECT_EQ(bytes[16], 42u);
    EXPECT_EQ(bytes[20], 7u);
    EXPECT_EQ(bytes[24], 9u);
    EXPECT_EQ(bytes[28], kRecordFlagDeleted);

    const auto decoded = DecodeRecordHeader(bytes.data());
    EXPECT_EQ(decoded, header);
    EXPECT_TRUE(decoded.IsDeleted());
    EXPECT_TRUE(decoded.HasPrevVersion());
}

TEST(RecordTest, TupleEncodeDecodeRoundTrip) {
    RecordHeader header;
    header.begin_ts = 123;
    header.end_ts = 456;
    header.prev_version_page_id = common::PageId::Make(2, 3);
    header.prev_version_slot_id = 4;
    header.flags = 0;

    const std::string_view text = "row-payload-bytes";
    const std::vector<std::uint8_t> payload(text.begin(), text.end());
    Tuple tuple(payload, header);

    EXPECT_EQ(tuple.EncodedSize(), kRecordHeaderSize + payload.size());
    EXPECT_EQ(tuple.PayloadSize(), payload.size());
    EXPECT_EQ(tuple.Header(), header);
    EXPECT_FALSE(tuple.IsDeleted());

    auto encoded = tuple.Encode();
    ASSERT_TRUE(encoded.ok()) << encoded.status().ToString();
    EXPECT_EQ(encoded.value().size(), tuple.EncodedSize());

    auto decoded = Tuple::Decode(encoded.value());
    ASSERT_TRUE(decoded.ok()) << decoded.status().ToString();
    EXPECT_EQ(decoded.value(), tuple);
    const auto decoded_payload = decoded.value().Payload();
    EXPECT_EQ(std::string_view(
                  reinterpret_cast<const char*>(decoded_payload.data()),
                  decoded_payload.size()),
              text);
}

TEST(RecordTest, EmptyPayloadAndDeletedFlag) {
    RecordHeader header;
    header.SetDeleted();
    Tuple tuple({}, header);

    auto encoded = tuple.Encode();
    ASSERT_TRUE(encoded.ok());
    EXPECT_EQ(encoded.value().size(), kRecordHeaderSize);

    auto decoded = Tuple::Decode(encoded.value());
    ASSERT_TRUE(decoded.ok());
    EXPECT_TRUE(decoded.value().IsDeleted());
    EXPECT_EQ(decoded.value().PayloadSize(), 0u);
}

TEST(RecordTest, DecodeRejectsTruncatedRecord) {
    std::vector<std::uint8_t> bytes(kRecordHeaderSize - 1, 0);
    auto decoded = Tuple::Decode(bytes);
    ASSERT_FALSE(decoded.ok());
    EXPECT_EQ(decoded.status().code(), common::ErrorCode::kInvalidArgument);
}

TEST(RecordTest, EncodeToReusesOutputBuffer) {
    const std::vector<std::uint8_t> payload{1, 2, 3};
    Tuple tuple(payload);
    std::vector<std::uint8_t> out{9, 9, 9, 9, 9};
    ASSERT_TRUE(tuple.EncodeTo(out).ok());
    EXPECT_EQ(out.size(), kRecordHeaderSize + payload.size());
    EXPECT_EQ(out[kRecordHeaderSize], 1u);
    EXPECT_EQ(out[kRecordHeaderSize + 2], 3u);
}

}  // namespace
}  // namespace minidb::storage
