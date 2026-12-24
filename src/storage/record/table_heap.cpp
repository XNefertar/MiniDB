#include "minidb/storage/table_heap.h"

#include "minidb/common/endian.h"
#include "minidb/storage/slotted_page.h"

#include <array>
#include <cstdint>
#include <unordered_set>
#include <utility>
#include <vector>

namespace minidb::storage {
namespace {

using TableItem = std::optional<std::pair<Tuple, common::RID>>;

std::array<std::uint8_t, TableHeap::kPageLinkSize> EncodePageLink(
    common::PageId next) noexcept {
    std::array<std::uint8_t, TableHeap::kPageLinkSize> bytes{};
    common::EncodeLittleEndian<std::uint64_t>(bytes.data(), next.value);
    return bytes;
}

common::Result<common::PageId> ReadPageLink(Page& page) {
    SlottedPage slotted(page);
    const common::RID link_rid{page.PageId(), kTablePageLinkSlotId};
    auto data = slotted.Get(link_rid);
    if (!data.ok() || data.value().size() != TableHeap::kPageLinkSize) {
        return common::Status::Error(
            common::ErrorCode::kPageCorrupted,
            "table heap page link slot is invalid");
    }
    const std::uint64_t raw =
        common::DecodeLittleEndian<std::uint64_t>(data.value().data());
    return common::PageId{raw};
}

common::Status WritePageLink(Page& page, common::PageId next) {
    const auto bytes = EncodePageLink(next);
    SlottedPage slotted(page);
    const auto status = slotted.Update(
        common::RID{page.PageId(), kTablePageLinkSlotId}, bytes);
    if (!status.ok()) {
        return common::Status::Error(
            common::ErrorCode::kPageCorrupted,
            "table heap page link slot is invalid");
    }
    return common::Status::Ok();
}

common::Result<Tuple> DecodeStoredTuple(
    std::span<const std::uint8_t> bytes) {
    auto decoded = Tuple::Decode(bytes);
    if (!decoded.ok()) {
        return common::Status::Error(
            common::ErrorCode::kPageCorrupted,
            "stored tuple record is malformed");
    }
    return decoded;
}

}  // namespace

TableHeap::TableHeap(BufferPoolManager* bpm, common::PageId first_page_id)
    : _bpm(bpm), _first_page_id(first_page_id) {}

common::PageId TableHeap::FirstPageId() const {
    std::lock_guard<std::mutex> lock(_mutex);
    return _first_page_id;
}

common::Status TableHeap::ResolveTailLocked() {
    if (_bpm == nullptr) {
        return common::Status::InvalidArgument(
            "table heap requires a buffer pool manager");
    }
    if (_last_page_id.valid() || !_first_page_id.valid()) {
        return common::Status::Ok();
    }
    std::unordered_set<common::PageId> visited;
    common::PageId current = _first_page_id;
    for (;;) {
        if (!visited.insert(current).second) {
            return common::Status::Error(
                common::ErrorCode::kPageCorrupted,
                "table heap page chain contains a cycle");
        }
        auto fetched = _bpm->FetchPage(current, PageLatchMode::kShared);
        if (!fetched.ok()) {
            return fetched.status();
        }
        PageGuard guard = std::move(fetched).value();
        Page* page = guard.GetPage();
        if (page == nullptr) {
            return common::Status::Error(common::ErrorCode::kInternal,
                                         "page guard has no page");
        }
        auto next = ReadPageLink(*page);
        if (!next.ok()) {
            return next.status();
        }
        if (!next.value().valid()) {
            _last_page_id = current;
            return common::Status::Ok();
        }
        current = next.value();
    }
}

common::Result<common::PageId> TableHeap::AllocateDataPageLocked() {
    common::PageId new_id{};
    auto created = _bpm->NewPage(&new_id, PageLatchMode::kExclusive);
    if (!created.ok()) {
        return created.status();
    }
    PageGuard guard = std::move(created).value();
    Page* page = guard.GetPage();
    if (page == nullptr) {
        return common::Status::Error(common::ErrorCode::kInternal,
                                     "page guard has no page");
    }
    const auto link_bytes = EncodePageLink(common::PageId{});
    auto link = SlottedPage(*page).Insert(link_bytes);
    if (!link.ok()) {
        return link.status();
    }
    if (link.value().slot_id != kTablePageLinkSlotId) {
        return common::Status::Error(
            common::ErrorCode::kInternal,
            "table heap page link was not stored in slot 0");
    }
    return new_id;
}

common::Result<common::RID> TableHeap::InsertTuple(const Tuple& tuple) {
    if (_bpm == nullptr) {
        return common::Status::InvalidArgument(
            "table heap requires a buffer pool manager");
    }
    auto encoded_result = tuple.Encode();
    if (!encoded_result.ok()) {
        return encoded_result.status();
    }
    const std::vector<std::uint8_t>& encoded = encoded_result.value();
    if (encoded.size() > layout::kMaxRecordLength) {
        return common::Status::Error(
            common::ErrorCode::kRecordTooLarge,
            "tuple record exceeds maximum slotted page record length");
    }

    std::lock_guard<std::mutex> lock(_mutex);
    const common::Status tail_status = ResolveTailLocked();
    if (!tail_status.ok()) {
        return tail_status;
    }

    if (!_last_page_id.valid()) {
        auto new_id = AllocateDataPageLocked();
        if (!new_id.ok()) {
            return new_id.status();
        }
        _first_page_id = new_id.value();
        _last_page_id = new_id.value();
        auto fetched = _bpm->FetchPage(_last_page_id, PageLatchMode::kExclusive);
        if (!fetched.ok()) {
            return fetched.status();
        }
        PageGuard guard = std::move(fetched).value();
        auto inserted = SlottedPage(*guard.GetPage()).Insert(encoded);
        if (!inserted.ok()) {
            return inserted.status();
        }
        return inserted.value();
    }

    {
        auto fetched = _bpm->FetchPage(_last_page_id, PageLatchMode::kExclusive);
        if (!fetched.ok()) {
            return fetched.status();
        }
        PageGuard guard = std::move(fetched).value();
        auto inserted = SlottedPage(*guard.GetPage()).Insert(encoded);
        if (inserted.ok()) {
            return inserted.value();
        }
        if (inserted.status().code() != common::ErrorCode::kNoSpace) {
            return inserted.status();
        }
    }

    // Tail page is full: reuse free space in earlier pages before extending.
    std::unordered_set<common::PageId> visited;
    common::PageId current = _first_page_id;
    while (current.valid() && current != _last_page_id) {
        if (!visited.insert(current).second) {
            return common::Status::Error(
                common::ErrorCode::kPageCorrupted,
                "table heap page chain contains a cycle");
        }
        auto fetched = _bpm->FetchPage(current, PageLatchMode::kExclusive);
        if (!fetched.ok()) {
            return fetched.status();
        }
        PageGuard guard = std::move(fetched).value();
        auto next = ReadPageLink(*guard.GetPage());
        if (!next.ok()) {
            return next.status();
        }
        auto inserted = SlottedPage(*guard.GetPage()).Insert(encoded);
        if (inserted.ok()) {
            return inserted.value();
        }
        if (inserted.status().code() != common::ErrorCode::kNoSpace) {
            return inserted.status();
        }
        current = next.value();
    }

    auto new_id = AllocateDataPageLocked();
    if (!new_id.ok()) {
        return new_id.status();
    }
    {
        auto fetched = _bpm->FetchPage(_last_page_id, PageLatchMode::kExclusive);
        if (!fetched.ok()) {
            return fetched.status();
        }
        PageGuard guard = std::move(fetched).value();
        const common::Status link_status =
            WritePageLink(*guard.GetPage(), new_id.value());
        if (!link_status.ok()) {
            return link_status;
        }
    }
    {
        auto fetched = _bpm->FetchPage(new_id.value(), PageLatchMode::kExclusive);
        if (!fetched.ok()) {
            return fetched.status();
        }
        PageGuard guard = std::move(fetched).value();
        auto inserted = SlottedPage(*guard.GetPage()).Insert(encoded);
        if (!inserted.ok()) {
            return inserted.status();
        }
        _last_page_id = new_id.value();
        return inserted.value();
    }
}

common::Result<std::optional<Tuple>> TableHeap::GetTuple(common::RID rid) const {
    if (_bpm == nullptr) {
        return common::Status::InvalidArgument(
            "table heap requires a buffer pool manager");
    }
    if (!rid.page_id.valid()) {
        return common::Status::InvalidArgument("RID page id must be valid");
    }
    if (rid.slot_id == kTablePageLinkSlotId) {
        return common::Status::InvalidArgument(
            "slot 0 is reserved for the table page link");
    }
    auto fetched = _bpm->FetchPage(rid.page_id, PageLatchMode::kShared);
    if (!fetched.ok()) {
        return fetched.status();
    }
    PageGuard guard = std::move(fetched).value();
    Page* page = guard.GetPage();
    if (page == nullptr) {
        return common::Status::Error(common::ErrorCode::kInternal,
                                     "page guard has no page");
    }
    SlottedPage slotted(*page);
    auto raw = slotted.Get(rid);
    if (!raw.ok()) {
        if (raw.status().code() == common::ErrorCode::kNotFound) {
            return std::optional<Tuple>{};
        }
        return raw.status();
    }
    auto tuple = DecodeStoredTuple(raw.value());
    if (!tuple.ok()) {
        return tuple.status();
    }
    return std::optional<Tuple>{std::move(tuple).value()};
}

common::Status TableHeap::UpdateTuple(common::RID rid, const Tuple& tuple) {
    if (_bpm == nullptr) {
        return common::Status::InvalidArgument(
            "table heap requires a buffer pool manager");
    }
    if (!rid.page_id.valid()) {
        return common::Status::InvalidArgument("RID page id must be valid");
    }
    if (rid.slot_id == kTablePageLinkSlotId) {
        return common::Status::InvalidArgument(
            "slot 0 is reserved for the table page link");
    }
    auto encoded = tuple.Encode();
    if (!encoded.ok()) {
        return encoded.status();
    }
    if (encoded.value().size() > layout::kMaxRecordLength) {
        return common::Status::Error(
            common::ErrorCode::kRecordTooLarge,
            "tuple record exceeds maximum slotted page record length");
    }
    auto fetched = _bpm->FetchPage(rid.page_id, PageLatchMode::kExclusive);
    if (!fetched.ok()) {
        return fetched.status();
    }
    PageGuard guard = std::move(fetched).value();
    return SlottedPage(*guard.GetPage()).Update(rid, encoded.value());
}

common::Status TableHeap::DeleteTuple(common::RID rid) {
    if (_bpm == nullptr) {
        return common::Status::InvalidArgument(
            "table heap requires a buffer pool manager");
    }
    if (!rid.page_id.valid()) {
        return common::Status::InvalidArgument("RID page id must be valid");
    }
    if (rid.slot_id == kTablePageLinkSlotId) {
        return common::Status::InvalidArgument(
            "slot 0 is reserved for the table page link");
    }
    auto fetched = _bpm->FetchPage(rid.page_id, PageLatchMode::kExclusive);
    if (!fetched.ok()) {
        return fetched.status();
    }
    PageGuard guard = std::move(fetched).value();
    return SlottedPage(*guard.GetPage()).Delete(rid);
}

common::Result<TableIterator> TableHeap::BeginScan() const {
    if (_bpm == nullptr) {
        return common::Status::InvalidArgument(
            "table heap requires a buffer pool manager");
    }
    common::PageId first{};
    {
        std::lock_guard<std::mutex> lock(_mutex);
        first = _first_page_id;
    }
    return TableIterator(_bpm, first);
}

TableIterator::TableIterator(BufferPoolManager* bpm,
                             common::PageId first_page_id)
    : _bpm(bpm),
      _next_page_id(first_page_id),
      _done(bpm == nullptr || !first_page_id.valid()) {}

common::Result<TableItem> TableIterator::Next() {
    if (_done || _bpm == nullptr) {
        return TableItem{};
    }
    for (;;) {
        if (!_guard) {
            if (!_next_page_id.valid()) {
                _done = true;
                return TableItem{};
            }
            auto fetched = _bpm->FetchPage(_next_page_id, PageLatchMode::kShared);
            if (!fetched.ok()) {
                _done = true;
                return fetched.status();
            }
            _guard = std::move(fetched).value();
            _current_page_id = _next_page_id;
            _next_page_id = common::PageId{};
            auto next_link = ReadPageLink(*_guard.GetPage());
            if (!next_link.ok()) {
                _done = true;
                return next_link.status();
            }
            _next_page_id = next_link.value();
            _next_slot = 1;
        }
        Page* page = _guard.GetPage();
        if (page == nullptr) {
            _done = true;
            return common::Status::Error(common::ErrorCode::kInternal,
                                         "page guard has no page");
        }
        SlottedPage slotted(*page);
        const std::uint32_t slot_count = slotted.SlotCount();
        while (_next_slot < slot_count) {
            const std::uint32_t slot = _next_slot++;
            const common::RID rid{_current_page_id, slot};
            auto raw = slotted.Get(rid);
            if (!raw.ok()) {
                if (raw.status().code() == common::ErrorCode::kNotFound) {
                    continue;
                }
                _done = true;
                return raw.status();
            }
            auto tuple = DecodeStoredTuple(raw.value());
            if (!tuple.ok()) {
                _done = true;
                return tuple.status();
            }
            return TableItem{std::pair<Tuple, common::RID>{
                std::move(tuple).value(), rid}};
        }
        _guard.Drop();
        if (!_next_page_id.valid()) {
            _done = true;
            return TableItem{};
        }
    }
}

}  // namespace minidb::storage
