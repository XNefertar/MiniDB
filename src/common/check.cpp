// Common module: CHECK/DCHECK invariant helpers.

#include "minidb/common/check.h"

#include <cstdio>
#include <cstdlib>

namespace minidb::common::detail {

void CheckFailed(const char* file, int line, const char* condition) noexcept {
    std::fprintf(stderr, "CHECK failed at %s:%d: %s\n",
                 file != nullptr ? file : "<unknown>", line,
                 condition != nullptr ? condition : "<null>");
    std::fflush(stderr);
    std::abort();
}

} // namespace minidb::common::detail
