#pragma once

#include "core/JsonParser.hpp"
#include "providers/IProviderAdapter.hpp"
#include <optional>

namespace JiStats::CodexAccount {

// One request to a user-selected, local Codex CLI. Never persist the RPC response.
std::wstring configuredExecutable();
QuotaResponse mapLimits(const JsonValue& result, std::time_t observed);
std::optional<JsonValue> readLimits(const std::wstring& executable);

} // namespace JiStats::CodexAccount
