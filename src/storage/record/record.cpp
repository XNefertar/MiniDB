#include "minidb/storage/record.h"

#include "minidb/common/endian.h"

#include <cstring>

namespace minidb::storage {

void EncodeRecordHeader(std::uint8_t* dst,
                        const RecordHeader& header) noexcept {
    common::EncodeLittleEndian<std::uint64_t>(dst + 0, header.begin_ts);
    common::EncodeLittleEndian<std::uint64_t>(dst + 8, header.end_ts);
    common::EncodeLittleEndian<std::uint64_t>(
        dst + 16, header.prev_version_page_id.value);
    common::EncodeLittleEndian<std::uint32_t>(
        dst + 24, header.prev_version_slot_id);
    common::EncodeLittleEndian<std::uint32_t>(dst + 28, header.flags);
}

RecordHeader DecodeRecordHeader(const std::uint8_t* src) noexcept {
    RecordHeader header;
    header.begin_ts =
        common::DecodeLittleEndian<std::uint64_t>(src + 0);
    header.end_ts = common::DecodeLittleEndian<std::uint64_t>(src + 8);
    header.prev_version_page_id =
        common::PageId{common::DecodeLittleEndian<std::uint64_t>(src + 16)};
    header.prev_version_slot_id =
        common::DecodeLittleEndian<std::uint32_t>(src + 24);
    header.flags = common::DecodeLittleEndian<std::uint32_t>(src + 28);
    return header;
}

Tuple::Tuple(std::span<const std::uint8_t> payload, RecordHeader header)
    : _header(header), _payload(payload.begin(), payload.end()) {}

common::Status Tuple::EncodeTo(std::vector<std::uint8_t>& out) const {
    out.resize(kRecordHeaderSize + _payload.size());
    EncodeRecordHeader(out.data(), _header);
    if (!_payload.empty()) {
        std::memcpy(out.data() + kRecordHeaderSize, _payload.data(),
                    _payload.size());
    }
    return common::Status::Ok();
}

common::Result<std::vector<std::uint8_t>> Tuple::Encode() const {
    std::vector<std::uint8_t> out;
    const common::Status status = EncodeTo(out);
    if (!status.ok()) {
        return status;
    }
    return out;
}

common::Result<Tuple> Tuple::Decode(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < kRecordHeaderSize) {
        return common::Status::Error(
            common::ErrorCode::kInvalidArgument,
            "record is shorter than RecordHeader");
    }
    RecordHeader header = DecodeRecordHeader(bytes.data());
    const auto payload = bytes.subspan(kRecordHeaderSize);
    return Tuple(payload, header);
}

}  // namespace minidb::storage
