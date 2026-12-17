#pragma once

#include <cstdint>

namespace minidb::common {
enum class ErrorCode : std::uint16_t {
    kOk = 0,

    // 1xxx 通用
    kInvalidArgument = 1000,
    kNotFound,
    kAlreadyExists,
    kUnsupported,
    kInternal,
    kUnimplemented,
    kTimeout,
    kCancelled,
    kResourceExhausted,

    // 2xxx 存储/IO
    kIOError = 2000,
    kNoSpace,
    kPageCorrupted,
    kBufferPoolExhausted,
    kRecordTooLarge,
    kWalError,
    kSchemaVersionMismatch,

    // 3xxx SQL
    kSyntaxError = 3000,
    kBindError,
    kTypeError,
    kConstraintViolation,


};


}