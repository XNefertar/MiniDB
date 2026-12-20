#pragma once

#include "io_backend.h"
#include "meta_format.h"

#include "minidb/common/result.h"
#include "minidb/common/status.h"

#include <filesystem>
#include <memory>

namespace minidb::storage::internal {

// Persists and loads MetaSnapshot using two alternating slots (meta.a/meta.b).
class MetaStore {
public:
    MetaStore(std::filesystem::path data_dir, IoBackend* io);
    ~MetaStore();
    MetaStore(const MetaStore&) = delete;
    MetaStore& operator=(const MetaStore&) = delete;

    common::Result<MetaSnapshot> Load() const;
    common::Status Persist(const MetaSnapshot& snapshot);

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

}  // namespace minidb::storage::internal
