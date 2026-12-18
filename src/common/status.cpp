#include "minidb/common/status.h"

#include <string>
#include <system_error>
#include <utility>

using namespace minidb::common;

namespace {

std::string_view ErrorCodeName(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::kOk:
            return "OK";
        case ErrorCode::kInvalidArgument:
            return "InvalidArgument";
        case ErrorCode::kNotFound:
            return "NotFound";
        case ErrorCode::kAlreadyExists:
            return "AlreadyExists";
        case ErrorCode::kUnsupported:
            return "Unsupported";
        case ErrorCode::kInternal:
            return "Internal";
        case ErrorCode::kUnimplemented:
            return "Unimplemented";
        case ErrorCode::kTimeout:
            return "Timeout";
        case ErrorCode::kCancelled:
            return "Cancelled";
        case ErrorCode::kResourceExhausted:
            return "ResourceExhausted";
        case ErrorCode::kIOError:
            return "IOError";
        case ErrorCode::kNoSpace:
            return "NoSpace";
        case ErrorCode::kPageCorrupted:
            return "PageCorrupted";
        case ErrorCode::kBufferPoolExhausted:
            return "BufferPoolExhausted";
        case ErrorCode::kRecordTooLarge:
            return "RecordTooLarge";
        case ErrorCode::kWalError:
            return "WalError";
        case ErrorCode::kSchemaVersionMismatch:
            return "SchemaVersionMismatch";
        case ErrorCode::kSyntaxError:
            return "SyntaxError";
        case ErrorCode::kBindError:
            return "BindError";
        case ErrorCode::kTypeError:
            return "TypeError";
        case ErrorCode::kConstraintViolation:
            return "ConstraintViolation";
        case ErrorCode::kTxnAborted:
            return "TxnAborted";
        case ErrorCode::kWriteConflict:
            return "WriteConflict";
        case ErrorCode::kDeadlock:
            return "Deadlock";
        case ErrorCode::kLockTimeout:
            return "LockTimeout";
        case ErrorCode::kTxnNotFound:
            return "TxnNotFound";
        case ErrorCode::kTxnTooLarge:
            return "TxnTooLarge";
        case ErrorCode::kCrossShardTxnUnsupported:
            return "CrossShardTxnUnsupported";
        case ErrorCode::kShardKeyRequired:
            return "ShardKeyRequired";
        case ErrorCode::kConnectionClosed:
            return "ConnectionClosed";
        case ErrorCode::kInvalidFrame:
            return "InvalidFrame";
        case ErrorCode::kUnimplementedMethod:
            return "UnimplementedMethod";
        case ErrorCode::kOverloaded:
            return "Overloaded";
        case ErrorCode::kUnsupportedVersion:
            return "UnsupportedVersion";
        case ErrorCode::kNotLeader:
            return "NotLeader";
        case ErrorCode::kShardUnavailable:
            return "ShardUnavailable";
        case ErrorCode::kShardMoved:
            return "ShardMoved";
        case ErrorCode::kStaleRoutingTable:
            return "StaleRoutingTable";
        case ErrorCode::kConfigVersionMismatch:
            return "ConfigVersionMismatch";
        case ErrorCode::kRaftUnavailable:
            return "RaftUnavailable";
        case ErrorCode::kStateMachineDiverged:
            return "StateMachineDiverged";
    }
    return "Unknown";
}

} // namespace

Status Status::Ok() noexcept {
    return Status{};
}

Status Status::Error(ErrorCode code, std::string message, int system_errno) {
    Status st{};
    st._code = code;
    st._message = std::move(message);
    st._system_errno = system_errno;
    return st;
}

Status Status::InvalidArgument(std::string message) {
    return Error(ErrorCode::kInvalidArgument, std::move(message));
}

Status Status::NotFound(std::string message) {
    return Error(ErrorCode::kNotFound, std::move(message));
}

Status Status::IOError(std::string message, int system_errno) {
    return Error(ErrorCode::kIOError, std::move(message), system_errno);
}

bool Status::ok() const noexcept {
    return _code == ErrorCode::kOk;
}

ErrorCode Status::code() const noexcept {
    return _code;
}

std::string_view Status::message() const noexcept {
    return std::string_view{_message};
}

int Status::system_errno() const noexcept {
    return _system_errno;
}

std::string Status::ToString() const {
    if (ok()) {
        return _message.empty() ? std::string{"OK"} : "OK: " + _message;
    }

    std::string result{ErrorCodeName(_code)};
    result += '(';
    result += std::to_string(static_cast<int>(_code));
    result += ')';
    if (!_message.empty()) {
        result += ": ";
        result += _message;
    }
    if (_system_errno != 0) {
        result += " (errno=";
        result += std::to_string(_system_errno);
        const std::string sys_msg =
            std::error_code{_system_errno, std::generic_category()}.message();
        if (!sys_msg.empty()) {
            result += ": ";
            result += sys_msg;
        }
        result += ')';
    }
    return result;
}
