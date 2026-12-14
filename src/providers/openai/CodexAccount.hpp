#pragma once

#include "core/JsonParser.hpp"
#include "providers/IProviderAdapter.hpp"
#include <variant>

namespace JiStats::CodexAccount {

// One request to a user-selected, local Codex CLI. Never persist the RPC response.
enum class Failure {
    InvalidPath,
    Launch,
    Disconnected,
    TimedOut,
    Oversized,
    Protocol,
    InvalidRequest,
    Internal,
    Rejected,
    Unsupported
};
using Reply = std::variant<JsonValue, Failure>;

std::wstring configuredExecutable();
Failure classifyRpcError(const JsonValue& error);
QuotaResponse mapLimits(const Reply& result, std::time_t observed);
Reply readLimits(const std::wstring& executable);

} // namespace JiStats::CodexAccount
