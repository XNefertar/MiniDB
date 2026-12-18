#pragma once

#include "status.h"

#include <concepts>
#include <optional>
#include <utility>

namespace minidb::common {

template <class T>
class [[nodiscard]] Result {
public:
    Result(T value) : _status(Status::Ok()), _value(std::move(value)) {}

    Result(Status status)
        requires(!std::same_as<T, Status>)
        : _status(std::move(status)) {}

    bool ok() const noexcept { return _status.ok(); }

    T& value() & { return _value.value(); }
    const T& value() const& { return _value.value(); }
    T&& value() && { return std::move(_value).value(); }

    const Status& status() const& { return _status; }
    Status&& status() && { return std::move(_status); }

private:
    Status _status;
    std::optional<T> _value;
};

} // namespace minidb::common
