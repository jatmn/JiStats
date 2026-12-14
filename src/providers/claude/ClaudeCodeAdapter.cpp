#include "providers/claude/ClaudeCodeAdapter.hpp"
#include "core/RuntimeStatus.hpp"
#include "providers/claude/ClaudeCodeLocalParser.hpp"
#include "core/JsonParser.hpp"
#ifdef _WIN32
#include <windows.h>
#endif
#include <cmath>
#include <fstream>
#include <array>
#include <algorithm>
#include <filesystem>
#include <limits>

namespace JiStats {

namespace {

std::optional<long long> sumModelTokens(const std::vector<ClaudeCodeModelAggregate>& models) {
    long long total = 0;
    for (const auto& model : models) {
        for (const auto tokens :
             {model.inputTokens, model.outputTokens, model.cacheReadInputTokens, model.cacheCreationInputTokens}) {
            if (tokens > std::numeric_limits<long long>::max() - total) {
                return std::nullopt;
            }
            total += tokens;
        }
    }
    return total;
}

} // namespace

struct ClaudeCodeAdapter::Impl {
public:
    bool enabled = true;
    std::string mockStatsCachePath;
    std::string mockSettingsPath;
    std::string lastError;
};

ClaudeCodeAdapter::ClaudeCodeAdapter()
    : pImpl(std::make_unique<Impl>()) {
}

ClaudeCodeAdapter::~ClaudeCodeAdapter() = default;

UsageResponse ClaudeCodeAdapter::fetchUsage(std::time_t from, std::time_t to) {
    UsageResponse response;
    response.windowStart = from;
    response.windowEnd = to;

    const std::string statsCachePath = pImpl->mockStatsCachePath.empty()
        ? ClaudeCodeLocalParser::resolveDefaultStatsCachePath()
        : pImpl->mockStatsCachePath;

    if (statsCachePath.empty()) {
        pImpl->lastError = "Could not resolve Claude stats-cache path";
        response.error = pImpl->lastError;
        return response;
    }

    auto result = ClaudeCodeLocalParser::parseStatsCache(statsCachePath);
    if (!result.success) {
        pImpl->lastError = result.error;
        response.error = result.error;
        return response;
    }

    response.success = true;
    const bool includeLifetimeFallback = from <= 0 && to <= 0;
    for (const auto& event : ClaudeCodeLocalParser::toUsageEvents(result, includeLifetimeFallback)) {
        if (event.eventTime == 0) {
            continue;
        }
        if (from > 0 && event.eventTime < from) {
            continue;
        }
        if (to > 0 && event.eventTime > to) {
            continue;
        }
        response.events.push_back(event);
    }

    for (const auto& event : response.events) {
        response.totalInputTokens += event.inputTokens;
        response.totalOutputTokens += event.outputTokens;
        response.totalCost += event.costMinorUnits;
    }

    return response;
}

namespace {

std::time_t cacheSnapshotTime(const ClaudeCodeLocalParseResult& result) {
    const auto& date = result.lastComputedDate;
    if (date.size() != 10) {
        return 0;
    }

    const auto snapshotTime = parseRuntimeTimestamp(date + "T00:00:00Z");
    if (snapshotTime <= 0 || snapshotTime > result.parsedAt) {
        return 0;
    }

    std::tm utcDate{};
#ifdef _WIN32
    if (gmtime_s(&utcDate, &snapshotTime) != 0) {
#else
    if (gmtime_r(&snapshotTime, &utcDate) == nullptr) {
#endif
        return 0;
    }

    // Reject calendar dates that the timestamp parser normalized into a different day.
    char canonicalDate[11]{};
    std::strftime(canonicalDate, sizeof(canonicalDate), "%Y-%m-%d", &utcDate);
    return date == canonicalDate ? snapshotTime : 0;
}

struct Limit {
    int used;
    std::time_t reset;
    long long observedUs = 0;
    long long capturedUs = 0;
};

std::optional<Limit> readLimit(const JsonValue& limits, const char* key, std::time_t now) {
    const auto* window = limits.getMember(key);
    if (!window)
        return std::nullopt;
    const auto* used = window->getMember("used_percentage");
    const auto* reset = window->getMember("resets_at");
    if (!used || !used->isNumber() || !reset || !reset->isNumber())
        return std::nullopt;
    const double value = used->getNumber();
    const double end = reset->getNumber();
    if (!std::isfinite(value) || value < 0 || value > 100 || !std::isfinite(end) || end <= now ||
        end > 253402300799LL || std::trunc(end) != end)
        return std::nullopt;
    return Limit{static_cast<int>(std::lround(value)), static_cast<std::time_t>(end)};
}

std::optional<std::string> readLimitsFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return std::nullopt;
    std::string contents(1024, '\0');
    file.read(contents.data(), contents.size());
    if (!file.eof() || file.bad())
        return std::nullopt;
    contents.resize(file.gcount());
    return contents;
}

constexpr long long microsPerSecond = 1000000;
constexpr std::array windowKeys{"five_hour", "seven_day"};
using Windows = std::array<std::optional<Limit>, windowKeys.size()>;

Windows savedLimits(const std::filesystem::path& path, std::time_t now) {
    const auto contents = readLimitsFile(path);
    JsonValue limits;
    if (!contents || !JsonParser::parse(*contents, limits))
        return {};
    Windows saved;
    for (size_t i = 0; i < saved.size(); ++i) {
        const auto key = windowKeys[i];
        auto limit = readLimit(limits, key, now);
        if (!limit)
            continue;
        const auto* stamp = limits.getMember(key)->getMember("observed_us");
        // The original format shared one whole-second timestamp across both limits.
        const auto* legacy = limits.getMember("observed_at");
        const auto* value = stamp ? stamp : legacy;
        if (!value || !value->isNumber() || std::trunc(value->getNumber()) != value->getNumber())
            continue;
        const double micros = value->getNumber() * (stamp ? 1 : microsPerSecond);
        if (!(micros >= microsPerSecond && micros < (now + 1) * microsPerSecond))
            continue;
        limit->observedUs = static_cast<long long>(micros);
        limit->capturedUs = limit->observedUs;
        const auto* captured = limits.getMember(key)->getMember("captured_us");
        if (captured && captured->isNumber() && captured->getNumber() >= micros &&
            captured->getNumber() < (now + 1) * microsPerSecond &&
            std::trunc(captured->getNumber()) == captured->getNumber())
            limit->capturedUs = static_cast<long long>(captured->getNumber());
        saved[i] = limit;
    }
    return saved;
}

std::optional<QuotaResponse> readSubscription(const std::filesystem::path& path) {
    const auto [session, week] = savedLimits(path, std::time(nullptr));
    if (!session && !week)
        return std::nullopt;
    const auto& primary = session ? *session : *week;
    QuotaResponse result;
    result.success = true;
    result.providerSurface = ClaudeCodeAdapter::subscriptionSurface;
    result.snapshotTime = primary.observedUs / microsPerSecond;
    result.snapshotSubsecondNs = static_cast<int>(primary.observedUs % microsPerSecond) * 1000;
    result.windowType = session ? "interval" : "weekly";
    result.windowEnd = primary.reset;
    result.windowStart = primary.reset - (session ? 5 * 3600 : 7 * 86400);
    result.used = primary.used;
    result.limit = 100;
    result.remaining = 100 - primary.used;
    if (session && week) {
        result.secondarySnapshotTime = week->observedUs / microsPerSecond;
        result.secondarySnapshotSubsecondNs = static_cast<int>(week->observedUs % microsPerSecond) * 1000;
        result.secondaryWindowType = "weekly";
        result.secondaryWindowEnd = week->reset;
        result.secondaryWindowStart = week->reset - 7 * 86400;
        result.secondaryUsed = week->used;
        result.secondaryLimit = 100;
        result.secondaryRemaining = 100 - week->used;
    }
    return result;
}

} // namespace

#ifdef _WIN32
std::string ClaudeCodeAdapter::captureStatusLine(const std::string& input,
                                                 std::chrono::system_clock::time_point captured) {
    JsonValue root;
    if (input.size() > 65536 || !JsonParser::parse(input, root) || !root.isObject())
        return {};
    const auto* limits = root.getMember("rate_limits");
    if (!limits)
        return "Claude quota unavailable";
    const auto stats = ClaudeCodeLocalParser::resolveDefaultStatsCachePath();
    if (stats.empty())
        return {};
    const auto path = std::filesystem::path(stats).parent_path() / limitsFileName;
    const auto now = std::time(nullptr);
    const auto observed = std::chrono::duration_cast<std::chrono::microseconds>(captured.time_since_epoch()).count();
    // AppController holds the profile lock from the consent lookup through the atomic replacement.
    auto windows = savedLimits(path, now);
    bool changed = false;
    bool advanced = false;
    std::string label;
    for (size_t i = 0; i < windows.size(); ++i) {
        auto incoming = readLimit(*limits, windowKeys[i], now);
        if (!incoming)
            continue;
        auto& prior = windows[i];
        if (!prior || observed >= prior->capturedUs) {
            // Repaints still supersede slower commands, but are not new quota observations.
            const bool same = prior && prior->used == incoming->used && prior->reset == incoming->reset;
            incoming->capturedUs = observed;
            incoming->observedUs = same ? prior->observedUs : observed;
            if (!same && prior && observed <= prior->observedUs)
                incoming->observedUs = prior->observedUs + 1;
            advanced |= !prior || observed > prior->capturedUs;
            changed |= !same;
            prior = incoming;
        }
        if (!label.empty())
            label += " | ";
        label += std::string(i == 0 ? "5h " : "7d ") + std::to_string(100 - prior->used) + "% left";
    }
    if (!changed && !advanced)
        return label.empty() ? "Claude quota unavailable" : label;

    // Never serialize the input. Only the allowlisted values and their observation times leave memory.
    std::string data = "{";
    for (size_t i = 0; i < windows.size(); ++i) {
        const auto& limit = windows[i];
        if (!limit)
            continue;
        if (data.size() > 1)
            data += ",";
        data += "\"" + std::string(windowKeys[i]) + "\":{\"used_percentage\":" + std::to_string(limit->used) +
                ",\"resets_at\":" + std::to_string(limit->reset) +
                ",\"observed_us\":" + std::to_string(limit->observedUs) +
                ",\"captured_us\":" + std::to_string(limit->capturedUs) + "}";
    }
    data += "}";
    auto temp = path;
    temp += "." + std::to_string(GetCurrentProcessId()) + ".tmp";
    const HANDLE file =
        CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return {};
    DWORD written = 0;
    const bool ok =
        WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) && written == data.size();
    // The dashboard watches last-write time. An order-only update should not trigger a refresh.
    WIN32_FILE_ATTRIBUTE_DATA previous{};
    if (ok && !changed && GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &previous))
        SetFileTime(file, nullptr, nullptr, &previous.ftLastWriteTime);
    if (!CloseHandle(file) || !ok || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temp.c_str());
        return {};
    }
    return label;
}
#endif

QuotaResponse ClaudeCodeAdapter::fetchQuota() {
    QuotaResponse response;

    const std::string statsCachePath = pImpl->mockStatsCachePath.empty()
        ? ClaudeCodeLocalParser::resolveDefaultStatsCachePath()
        : pImpl->mockStatsCachePath;

    if (statsCachePath.empty()) {
        pImpl->lastError = "Could not resolve Claude stats-cache path";
        response.error = pImpl->lastError;
        return response;
    }

    if (const auto quota = readSubscription(std::filesystem::path(statsCachePath).parent_path() / limitsFileName)) {
        return *quota;
    }

    auto result = ClaudeCodeLocalParser::parseStatsCache(statsCachePath);
    if (!result.success) {
        pImpl->lastError = result.error;
        response.error = result.error;
        return response;
    }

    const auto totalTokens = result.hasModelTokenCounts ? sumModelTokens(result.modelUsage) : std::nullopt;
    if (!totalTokens && !result.totalMessages) {
        pImpl->lastError = "Claude stats-cache has no usable aggregate activity counters";
        response.error = pImpl->lastError;
        response.unavailable = true;
        return response;
    }

    response.success = true;
    response.snapshotTime = cacheSnapshotTime(result);
    response.providerSurface = ClaudeCodeLocalParser::kProviderSurface;
    response.windowType = "local_aggregate";

    // Prefer a positive token total, then the message count. A measured token total can also be zero.
    response.used = totalTokens && *totalTokens > 0 ? *totalTokens : result.totalMessages.value_or(0);

    // Local files do not contain limit/remaining; keep them at 0 to signal unknown.
    response.limit = 0;
    response.remaining = 0;

    return response;
}

bool ClaudeCodeAdapter::validateCredentials() {
    const std::string statsCachePath = pImpl->mockStatsCachePath.empty()
        ? ClaudeCodeLocalParser::resolveDefaultStatsCachePath()
        : pImpl->mockStatsCachePath;

    if (statsCachePath.empty()) {
        pImpl->lastError = "Could not resolve Claude stats-cache path";
        return false;
    }

    std::error_code ec;
    return std::filesystem::is_regular_file(statsCachePath, ec) ||
           readSubscription(std::filesystem::path(statsCachePath).parent_path() / limitsFileName).has_value();
}

std::vector<Capability> ClaudeCodeAdapter::getCapabilities() {
    return {
        {"usage", "Local usage summary from Claude Code runtime artifacts", true,
         "Derived from ~/.claude/stats-cache.json aggregates"},
        {"quota", "Claude Code subscription limits", true,
         "Requires the optional Claude Code status line. Activity counts cannot establish quota."},
        {"local_aggregate", "Local aggregate activity", true,
         "Daily message/session counts and per-model token totals"},
    };
}

std::string ClaudeCodeAdapter::getProviderKey() const {
    return "claude_code";
}

std::string ClaudeCodeAdapter::getDisplayName() const {
    return "Claude Code";
}

bool ClaudeCodeAdapter::isEnabled() const {
    return pImpl->enabled;
}

void ClaudeCodeAdapter::setEnabled(bool enabled) {
    pImpl->enabled = enabled;
}

void ClaudeCodeAdapter::setMockStatsCachePath(const std::string& path) {
    pImpl->mockStatsCachePath = path;
}

void ClaudeCodeAdapter::setMockSettingsPath(const std::string& path) {
    pImpl->mockSettingsPath = path;
}

#ifdef JISTATS_ENABLE_TEST_HOOKS
std::string ClaudeCodeAdapter::getLastStatsCachePathForTesting() const {
    return pImpl->mockStatsCachePath;
}

std::string ClaudeCodeAdapter::getLastErrorForTesting() const {
    return pImpl->lastError;
}
#endif

} // namespace JiStats
