#pragma once

#include "error_code.h"
#include <string>
#include <string_view>

namespace minidb::common {

class [[nodiscard]] Status {
public:
    Status() noexcept = default;

    static Status Ok() noexcept;
    static Status Error(ErrorCode code,
                        std::string message,
                        int system_errno = 0);
    
    static Status InvalidArgument(std::string message);
    static Status NotFound(std::string message);
    static Status IOError(std::string message, int system_errno = 0);

    bool ok() const noexcept;
    ErrorCode code() const noexcept;
    std::string_view message() const noexcept;
    int system_errno() const noexcept;

    std::string ToString() const;

private:
    ErrorCode _code{ErrorCode::kOk};
    std::string _message;
    int _system_errno{0};
};

} // namespace minidb::common