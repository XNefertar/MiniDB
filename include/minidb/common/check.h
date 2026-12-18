#pragma once

namespace minidb::common::detail {

[[noreturn]] void CheckFailed(const char* file, int line,
                              const char* condition) noexcept;

} // namespace minidb::common::detail

// CHECK is always active and terminates the process on invariant violation.
#define CHECK(condition)                                                   \
    ((condition) ? static_cast<void>(0)                                    \
                 : ::minidb::common::detail::CheckFailed(                  \
                       __FILE__, __LINE__, #condition))

// DCHECK is compiled out in release builds (NDEBUG defined).
#if defined(NDEBUG)
#define DCHECK(condition) static_cast<void>(0)
#else
#define DCHECK(condition) CHECK(condition)
#endif
