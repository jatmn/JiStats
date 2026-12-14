#include "providers/openai/OpenAIAdapter.hpp"
#include "core/JsonParser.hpp"
#include "CodexAccount.hpp"
#include "db/StorageService.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <set>
#include <unordered_map>

namespace JiStats {

namespace {

bool tryGetIntegralNumber(const JsonValue& value, long long& out) {
    if (!value.isNumber()) {
        return false;
    }

    const double number = value.getNumber();
    if (!std::isfinite(number)) {
        return false;
    }

    double integerPart = 0.0;
    if (std::modf(number, &integerPart) != 0.0) {
        return false;
    }

    if (integerPart < static_cast<double>(std::numeric_limits<long long>::min()) ||
        integerPart >= static_cast<double>(std::numeric_limits<long long>::max())) {
        return false;
    }

    out = static_cast<long long>(integerPart);
    return true;
}

bool tryGetFiniteNumber(const JsonValue& value, double& out) {
    if (!value.isNumber()) {
        return false;
    }

    const double number = value.getNumber();
    if (!std::isfinite(number)) {
        return false;
    }

    out = number;
    return true;
}

bool tryGetRequiredNonNegativeIntegralField(
    const JsonValue& object,
    const char* fieldName,
    long long& out) {
    const JsonValue* value = object.getMember(fieldName);
    if (!value || !tryGetIntegralNumber(*value, out) || out < 0) {
        return false;
    }

    return true;
}

bool tryGetRequiredPositiveIntegralField(
    const JsonValue& object,
    const char* fieldName,
    long long& out) {
    return tryGetRequiredNonNegativeIntegralField(object, fieldName, out) && out > 0;
}

bool tryGetRequiredNonEmptyStringField(
    const JsonValue& object,
    const char* fieldName,
    std::string& out) {
    const JsonValue* value = object.getMember(fieldName);
    if (!value || !value->isString()) {
        return false;
    }

    out = value->getString();
    return !out.empty();
}

bool tryParseCostMinorUnits(const JsonValue& object, long long& out) {
    const JsonValue* exactCost = object.getMember("cost_minor_units");
    if (exactCost) {
        return tryGetIntegralNumber(*exactCost, out) && out >= 0;
    }

    const JsonValue* dollarsCost = object.getMember("cost_dollars");
    if (!dollarsCost) {
        out = 0;
        return true;
    }

    if (!dollarsCost->isNumber()) {
        return false;
    }

    const double dollars = dollarsCost->getNumber();
    if (!std::isfinite(dollars) || dollars < 0.0) {
        return false;
    }

    const double roundedMinorUnits = std::round(dollars * 10000.0);
    if (roundedMinorUnits > static_cast<double>(std::numeric_limits<long long>::max())) {
        return false;
    }

    out = static_cast<long long>(roundedMinorUnits);
    return true;
}

bool looksLikeUsageEventArray(const JsonValue& value) {
    if (!value.isArray()) {
        return false;
    }

    const auto& array = value.getArray();
    if (array.empty()) {
        return true;
    }

    for (const JsonValue& entry : array) {
        if (!entry.isObject()) {
            continue;
        }

        if (entry.getMember("timestamp") || entry.getMember("model") ||
            entry.getMember("request_type") || entry.getMember("input_tokens")) {
            return true;
        }
    }

    return false;
}

const JsonValue* findEventsArray(const JsonValue& root) {
    if (root.isArray()) {
        return &root;
    }

    if (!root.isObject()) {
        return nullptr;
    }

    const char* preferredKeys[] = {"events", "data"};
    for (const char* key : preferredKeys) {
        const JsonValue* candidate = root.getMember(key);
        if (candidate && looksLikeUsageEventArray(*candidate)) {
            return candidate;
        }
    }

    for (const auto& pair : root.getObject()) {
        if (looksLikeUsageEventArray(pair.second)) {
            return &pair.second;
        }
    }

    return nullptr;
}

bool tryParseUsageEvent(const JsonValue& eventJson, const std::string& filePath, UsageEvent& event) {
    if (!eventJson.isObject()) {
        return false;
    }

    long long timestamp = 0;
    long long inputTokens = 0;
    long long outputTokens = 0;
    long long totalTokens = 0;
    long long costMinorUnits = 0;
    std::string modelKey;
    std::string requestType;

    if (!tryGetRequiredNonNegativeIntegralField(eventJson, "timestamp", timestamp) ||
        timestamp == 0 ||
        !tryGetRequiredNonEmptyStringField(eventJson, "model", modelKey) ||
        !tryGetRequiredNonEmptyStringField(eventJson, "request_type", requestType) ||
        !tryGetRequiredNonNegativeIntegralField(eventJson, "input_tokens", inputTokens) ||
        !tryGetRequiredNonNegativeIntegralField(eventJson, "output_tokens", outputTokens) ||
        !tryGetRequiredNonNegativeIntegralField(eventJson, "total_tokens", totalTokens) ||
        !tryParseCostMinorUnits(eventJson, costMinorUnits)) {
        return false;
    }

    if (inputTokens + outputTokens != totalTokens) {
        return false;
    }

    event.eventTime = static_cast<std::time_t>(timestamp);
    event.modelKey = std::move(modelKey);
    event.requestType = std::move(requestType);
    event.inputTokens = inputTokens;
    event.outputTokens = outputTokens;
    event.totalTokens = totalTokens;
    event.costMinorUnits = costMinorUnits;
    event.sourceType = "api";
    event.sourceRunId = "fixture";
    event.rawReference = filePath;
    return true;
}

bool tryParseCodexRateLimitBucket(const JsonValue& object, const char* bucketKey, CodexRateLimitBucket& bucket,
                                  bool allowUndated = false) {
    const JsonValue* bucketValue = object.getMember(bucketKey);
    if (!bucketValue || bucketValue->isNull()) {
        bucket = {};
        bucket.bucketKey = bucketKey;
        return true;
    }

    if (!bucketValue->isObject()) {
        return false;
    }

    double usedPercent = 0.0;
    long long windowDurationMins = 0;
    long long resetsAt = 0;
    const JsonValue* usedPercentValue = bucketValue->getMember("usedPercent");
    if (!usedPercentValue) {
        usedPercentValue = bucketValue->getMember("used_percent");
    }

    const JsonValue* windowDurationValue = bucketValue->getMember("windowDurationMins");
    if (!windowDurationValue) {
        windowDurationValue = bucketValue->getMember("window_minutes");
    }

    const JsonValue* resetsAtValue = bucketValue->getMember("resetsAt");
    if (!resetsAtValue) {
        resetsAtValue = bucketValue->getMember("resets_at");
    }

    // The app-server schema allows null timestamps and durations. Keep a
    // complete sibling, but never invent the missing window boundaries.
    if (allowUndated &&
        (!windowDurationValue || windowDurationValue->isNull() || !resetsAtValue || resetsAtValue->isNull())) {
        bucket = {};
        return true;
    }
    if (!usedPercentValue || !tryGetFiniteNumber(*usedPercentValue, usedPercent) || usedPercent > 100 ||
        usedPercent < 0.0 || !windowDurationValue || !tryGetIntegralNumber(*windowDurationValue, windowDurationMins) ||
        windowDurationMins <= 0 || windowDurationMins > std::numeric_limits<int>::max() || !resetsAtValue ||
        !tryGetIntegralNumber(*resetsAtValue, resetsAt) || resetsAt <= 0) {
        return false;
    }

    bucket.bucketKey = bucketKey;
    bucket.usedPercent = usedPercent;
    bucket.windowDurationMinutes = static_cast<int>(windowDurationMins);
    bucket.resetsAt = static_cast<std::time_t>(resetsAt);
    bucket.present = true;
    return true;
}

bool tryParseUtcZuluTimestamp(const std::string& value, std::time_t& out, std::optional<int>* subsecond = nullptr) {
    if (value.empty() || value.back() != 'Z') {
        return false;
    }

    std::string normalized = value;
    const auto decimalPoint = value.find('.');
    if (decimalPoint != std::string::npos) {
        const auto end = value.size() - 1;
        if (decimalPoint + 1 == end) {
            return false;
        }
        int nanoseconds = 0;
        int place = 100000000;
        for (auto position = decimalPoint + 1; position < end; ++position) {
            const char digit = value[position];
            if (digit < '0' || digit > '9') {
                return false;
            }
            nanoseconds += (digit - '0') * place;
            place /= 10;
        }
        if (subsecond) {
            *subsecond = nanoseconds;
        }
        normalized.erase(decimalPoint, end - decimalPoint);
    }

    std::tm utcTime{};
    std::istringstream stream(normalized);
    stream >> std::get_time(&utcTime, "%Y-%m-%dT%H:%M:%SZ");
    if (stream.fail()) {
        return false;
    }

#ifdef _WIN32
    out = _mkgmtime(&utcTime);
#else
    out = timegm(&utcTime);
#endif
    return out != static_cast<std::time_t>(-1);
}

std::time_t tryExtractCodexEventTimestamp(const JsonValue& root, std::optional<int>* subsecond = nullptr) {
    if (!root.isObject()) {
        return 0;
    }

    const JsonValue* timestampValue = root.getMember("timestamp");
    if (!timestampValue || !timestampValue->isString()) {
        return 0;
    }

    std::time_t parsed = 0;
    return tryParseUtcZuluTimestamp(timestampValue->getString(), parsed, subsecond) ? parsed : 0;
}

// The app server may include model-specific buckets alongside the account limit.
// When a populated map is present, only its Codex entry represents the account.
const JsonValue* accountWindows(const JsonValue& result) {
    const auto* buckets = result.getMember("rateLimitsByLimitId");
    if (buckets && !buckets->isNull()) {
        if (!buckets->isObject())
            return nullptr;
        if (!buckets->getObject().empty())
            return buckets->getMember("codex");
    }
    return result.getMember("rateLimits");
}

bool tryExtractCodexRateLimitObject(
    const JsonValue& root,
    const JsonValue*& rateLimitsObject,
    std::string& sourceType) {
    if (!root.isObject()) {
        return false;
    }

    const JsonValue* directRateLimits = root.getMember("rateLimits");
    if (directRateLimits && directRateLimits->isObject()) {
        rateLimitsObject = directRateLimits;
        sourceType = "codex_local_fixture";
        return true;
    }

    const JsonValue* payload = root.getMember("payload");
    if (!payload || !payload->isObject()) {
        return false;
    }

    const JsonValue* typeValue = payload->getMember("type");
    if (!typeValue || !typeValue->isString() || typeValue->getString() != "token_count") {
        return false;
    }

    const JsonValue* rolloutRateLimits = payload->getMember("rate_limits");
    if (!rolloutRateLimits || !rolloutRateLimits->isObject()) {
        return false;
    }

    rateLimitsObject = rolloutRateLimits;
    sourceType = "codex_local_rollout";
    return true;
}

bool tryParseCodexRateLimitSnapshot(const JsonValue& rateLimitsObject, const std::string& sourceType,
                                    const std::string& sourcePath, std::time_t eventTime,
                                    CodexRateLimitSnapshot& snapshot) {
    if (!tryParseCodexRateLimitBucket(rateLimitsObject, "primary", snapshot.primary,
                                      sourceType == "codex_app_server")) {
        snapshot.error = "Codex rate-limit record has an invalid primary bucket";
        return false;
    }

    if (!tryParseCodexRateLimitBucket(rateLimitsObject, "secondary", snapshot.secondary,
                                      sourceType == "codex_app_server")) {
        snapshot.error = "Codex rate-limit record has an invalid secondary bucket";
        return false;
    }

    // Model-specific limits share the event stream with the account allowance.
    for (const auto key : {"limit_id", "limitId"}) {
        const auto* id = rateLimitsObject.getMember(key);
        if (!id || id->isNull())
            continue;
        if (!id->isString() || (!id->getString().empty() && id->getString() != "codex")) {
            snapshot.error = "Not a Codex account rate limit";
            return false;
        }
        snapshot.limitId = id->getString();
    }
    if (!snapshot.primary.present && !snapshot.secondary.present) {
        snapshot.error = "No Codex account windows reported";
        return false;
    }

    const JsonValue* planType = rateLimitsObject.getMember("plan_type");
    if (planType) {
        if (planType->isNull()) {
            snapshot.planType.clear();
        } else if (planType->isString()) {
            snapshot.planType = planType->getString();
        } else {
            snapshot.error = "Codex rate-limit record has an invalid plan_type";
            return false;
        }
    }

    const JsonValue* reachedType = rateLimitsObject.getMember("rateLimitReachedType");
    if (reachedType) {
        if (reachedType->isNull()) {
            snapshot.reachedType.clear();
        } else if (reachedType->isString()) {
            snapshot.reachedType = reachedType->getString();
        } else {
            snapshot.error = "Codex rate-limit record has an invalid rateLimitReachedType";
            return false;
        }
    }

    snapshot.success = true;
    snapshot.snapshotTime = eventTime;
    snapshot.eventTime = eventTime;
    snapshot.sourcePath = sourcePath;
    snapshot.sourceType = sourceType;
    return true;
}

bool tryReadCodexUsage(const JsonValue* usage, CodexTokenUsageSnapshot& snapshot) {
    if (!usage || !usage->isObject() ||
        !tryGetRequiredNonNegativeIntegralField(*usage, "input_tokens", snapshot.inputTokens) ||
        !tryGetRequiredNonNegativeIntegralField(*usage, "output_tokens", snapshot.outputTokens)) {
        return false;
    }

    if (snapshot.inputTokens > std::numeric_limits<long long>::max() - snapshot.outputTokens) {
        return false;
    }
    const long long sum = snapshot.inputTokens + snapshot.outputTokens;
    snapshot.totalTokens = sum;
    if (usage->getMember("total_tokens") &&
        !tryGetRequiredNonNegativeIntegralField(*usage, "total_tokens", snapshot.totalTokens)) {
        return false;
    }

    tryGetRequiredNonNegativeIntegralField(*usage, "cached_input_tokens", snapshot.cachedInputTokens);
    tryGetRequiredNonNegativeIntegralField(*usage, "reasoning_output_tokens", snapshot.reasoningOutputTokens);
    return snapshot.totalTokens >= sum && snapshot.cachedInputTokens <= snapshot.inputTokens &&
           snapshot.reasoningOutputTokens <= snapshot.outputTokens;
}

bool sameCodexUsage(const CodexTokenUsageSnapshot& left, const CodexTokenUsageSnapshot& right) {
    return left.inputTokens == right.inputTokens && left.outputTokens == right.outputTokens &&
           left.totalTokens == right.totalTokens && left.cachedInputTokens == right.cachedInputTokens &&
           left.reasoningOutputTokens == right.reasoningOutputTokens;
}

} // namespace

bool OpenAIAdapter::isRolloutFilePath(const std::filesystem::path& path) {
    const std::string filename = path.filename().string();
    return filename.size() >= 14 &&
        filename.rfind("rollout-", 0) == 0 &&
        path.extension() == ".jsonl";
}

namespace {

bool shouldReplaceCodexSnapshot(
    const CodexRateLimitSnapshot& candidate,
    const CodexRateLimitSnapshot& current) {
    if (!current.success) {
        return true;
    }

    if (candidate.eventTime != current.eventTime) {
        return candidate.eventTime > current.eventTime;
    }

    if (candidate.eventTime > 0) {
        const int candidateSubsecond = candidate.eventSubsecondNs.value_or(0);
        const int currentSubsecond = current.eventSubsecondNs.value_or(0);
        if (candidateSubsecond != currentSubsecond) {
            return candidateSubsecond > currentSubsecond;
        }
    }

    return candidate.sourcePath > current.sourcePath;
}

struct RolloutFileVersion {
    std::filesystem::file_time_type modified;
    std::uintmax_t size;

    bool operator==(const RolloutFileVersion& other) const {
        return modified == other.modified && size == other.size;
    }
};

std::optional<RolloutFileVersion> readRolloutFileVersion(const std::filesystem::path& path) {
    std::error_code error;
    const auto modified = std::filesystem::last_write_time(path, error);
    if (error) {
        return std::nullopt;
    }
    const auto size = std::filesystem::file_size(path, error);
    if (error) {
        return std::nullopt;
    }
    return RolloutFileVersion{modified, size};
}

struct CachedRolloutQuota {
    RolloutFileVersion version;
    CodexRateLimitSnapshot snapshot;
    bool seen;
};

using RolloutQuotaCache = std::unordered_map<std::filesystem::path, CachedRolloutQuota>;

CodexRateLimitSnapshot readLatestRolloutQuota(const std::string& directoryPath, RolloutQuotaCache* cache);

std::string tryGetEnvironmentVariable(const char* name) {
    if (!name || *name == '\0') {
        return {};
    }

    char* value = nullptr;
    std::size_t valueLength = 0;
    if (_dupenv_s(&value, &valueLength, name) != 0 || value == nullptr) {
        return {};
    }

    const std::string resolvedValue(value);
    free(value);
    return resolvedValue;
}

std::string resolveCodexRolloutDirectoryImpl() {
    const std::string codexHome = tryGetEnvironmentVariable("CODEX_HOME");
    if (!codexHome.empty()) {
        return (std::filesystem::path(codexHome) / "sessions").string();
    }

    const std::string userProfile = tryGetEnvironmentVariable("USERPROFILE");
    if (!userProfile.empty()) {
        return (std::filesystem::path(userProfile) / ".codex" / "sessions").string();
    }

    const std::string home = tryGetEnvironmentVariable("HOME");
    if (!home.empty()) {
        return (std::filesystem::path(home) / ".codex" / "sessions").string();
    }

    return {};
}

const CodexRateLimitBucket* chooseCodexQuotaBucket(const CodexRateLimitSnapshot& snapshot) {
    if (snapshot.primary.present) {
        return &snapshot.primary;
    }

    if (snapshot.secondary.present) {
        return &snapshot.secondary;
    }

    return nullptr;
}

bool tryMapCodexSnapshotToQuotaResponse(
    const CodexRateLimitSnapshot& snapshot,
    QuotaResponse& response) {
    const CodexRateLimitBucket* bucket = chooseCodexQuotaBucket(snapshot);
    if (!bucket) {
        response.error = "Codex rollout snapshot does not contain a usable rate-limit bucket";
        response.snapshotTime = snapshot.snapshotTime > 0 ? snapshot.snapshotTime : std::time(nullptr);
        response.rawResponse = snapshot.rawResponse;
        return false;
    }

    const long long usedPercent = std::clamp<long long>(
        static_cast<long long>(std::llround(bucket->usedPercent)),
        0,
        100);
    const long long windowDurationSeconds =
        static_cast<long long>(bucket->windowDurationMinutes) * 60LL;

    response.success = true;
    response.snapshotTime = snapshot.snapshotTime;
    if (snapshot.snapshotTime > 0) {
        // A dated Zulu timestamp without a fraction denotes the start of its second.
        response.snapshotSubsecondNs = snapshot.eventSubsecondNs.value_or(0);
    }
    response.windowEnd = bucket->resetsAt;
    response.windowStart = (bucket->resetsAt > windowDurationSeconds)
        ? (bucket->resetsAt - windowDurationSeconds)
        : 0;
    response.used = usedPercent;
    response.limit = 100;
    response.remaining = response.limit - response.used;
    const auto windowType = [](int minutes) {
        if (minutes >= 30 * 24 * 60)
            return "monthly";
        if (minutes == 7 * 24 * 60)
            return "weekly";
        if (minutes == 24 * 60)
            return "daily";
        return "interval";
    };
    response.windowType = windowType(bucket->windowDurationMinutes);
    if (snapshot.primary.present && snapshot.secondary.present) {
        const long long secondaryUsedPercent = std::clamp<long long>(
            static_cast<long long>(std::llround(snapshot.secondary.usedPercent)),
            0,
            100);
        const long long secondaryWindowDurationSeconds =
            static_cast<long long>(snapshot.secondary.windowDurationMinutes) * 60LL;
        response.secondaryWindowEnd = snapshot.secondary.resetsAt;
        response.secondaryWindowStart = (snapshot.secondary.resetsAt > secondaryWindowDurationSeconds)
            ? (snapshot.secondary.resetsAt - secondaryWindowDurationSeconds)
            : 0;
        response.secondaryUsed = secondaryUsedPercent;
        response.secondaryLimit = 100;
        response.secondaryRemaining = response.secondaryLimit - response.secondaryUsed;
        response.secondaryWindowType = windowType(snapshot.secondary.windowDurationMinutes);
    }
    response.providerSurface = snapshot.sourceType == "codex_app_server" ? "openai_subscription_codex_account"
                                                                         : "openai_subscription_codex_local";
    response.rawResponse = snapshot.rawResponse;
    return true;
}

} // namespace

QuotaResponse CodexAccount::mapLimits(const Reply& reply, std::time_t observed) {
    QuotaResponse quota;
    quota.providerSurface = "openai_subscription_codex_account";
    quota.snapshotTime = observed;
    if (const auto* failure = std::get_if<Failure>(&reply)) {
        switch (*failure) {
            case Failure::InvalidPath:
                quota.error = "Set JISTATS_CODEX_EXE to the full path of codex.exe";
                break;
            case Failure::Launch:
                quota.error = "Cannot start Codex. Check the selected executable";
                break;
            case Failure::Disconnected:
                quota.error = "Codex closed the connection before replying";
                break;
            case Failure::TimedOut:
                quota.error = "Codex timed out. Check your connection and retry";
                break;
            case Failure::Oversized:
                quota.error = "Codex reply exceeded 256 KiB";
                break;
            case Failure::Protocol:
                quota.error = "Invalid Codex reply. Check the CLI version";
                break;
            case Failure::InvalidRequest:
                quota.error = "Codex could not process the request. Check the CLI version";
                break;
            case Failure::Internal:
                quota.error = "Internal Codex error. Retry shortly";
                break;
            case Failure::Rejected:
                quota.error = "Codex rejected the request";
                break;
            case Failure::Unsupported:
                quota.error = "Codex command unsupported. Update the CLI";
                break;
        }
        return quota;
    }

    const auto* limits = accountWindows(std::get<JsonValue>(reply));
    CodexRateLimitSnapshot snapshot;
    if (!limits || !tryParseCodexRateLimitSnapshot(*limits, "codex_app_server", {}, observed, snapshot)) {
        quota.error = "Codex reported no supported account limits";
        return quota;
    }
    if (snapshot.primary.resetsAt <= observed)
        snapshot.primary = {};
    if (snapshot.secondary.resetsAt <= observed)
        snapshot.secondary = {};
    if (!tryMapCodexSnapshotToQuotaResponse(snapshot, quota))
        quota.error = "Codex returned expired limits. Retry shortly";
    return quota;
}

// Private implementation (PImpl) for OpenAIAdapter
struct OpenAIAdapter::Impl {
    bool enabled_ = true;
    std::mutex rolloutQuotaMutex;
    RolloutQuotaCache rolloutQuotaCache;
};

OpenAIAdapter::OpenAIAdapter(const std::string& apiKey, const std::string& groupId)
    : pImpl(std::make_unique<Impl>()) {
    (void)apiKey;
    (void)groupId;
}

OpenAIAdapter::~OpenAIAdapter() = default;

// IProviderAdapter implementation
UsageResponse OpenAIAdapter::fetchUsage(std::time_t from, std::time_t to) {
    UsageResponse resp;
    resp.success = true;
    resp.windowStart = from;
    resp.windowEnd = to;
    resp.rawResponse.clear();
    // No real data here in scaffold
    return resp;
}

bool OpenAIAdapter::hasDirectQuotaApiConfigured() const {
    return !CodexAccount::configuredExecutable().empty();
}

QuotaResponse OpenAIAdapter::fetchQuota() {
    QuotaResponse q;
    const auto configured = CodexAccount::configuredExecutable();
    if (!configured.empty()) {
        q.providerSurface = "openai_subscription_codex_account";
        if (!isEnabled())
            return q;
        const auto result = CodexAccount::readLimits(configured);
        return CodexAccount::mapLimits(result, std::time(nullptr));
    }
    std::lock_guard<std::mutex> lock(pImpl->rolloutQuotaMutex);
    const std::string rolloutDirectory = resolveCodexRolloutDirectoryImpl();
    if (rolloutDirectory.empty()) {
        pImpl->rolloutQuotaCache.clear();
        q.success = false;
        q.error = "Unable to determine the local Codex rollout directory";
        q.snapshotTime = std::time(nullptr);
        return q;
    }

    const CodexRateLimitSnapshot snapshot = readLatestRolloutQuota(rolloutDirectory, &pImpl->rolloutQuotaCache);
    if (!snapshot.success) {
        q.success = false;
        q.providerSurface = "openai_subscription_codex_local";
        q.unavailable = snapshot.missingRollouts;
        q.error = snapshot.error;
        q.snapshotTime = std::time(nullptr);
        q.rawResponse = snapshot.rawResponse;
        return q;
    }

    if (!tryMapCodexSnapshotToQuotaResponse(snapshot, q)) {
        q.success = false;
        return q;
    }

    return q;
}

bool OpenAIAdapter::validateCredentials() {
    // In scaffolding, assume credentials are valid; real validation to be added later
    return true;
}

std::vector<Capability> OpenAIAdapter::getCapabilities() {
    return {
        {"usage", "Fetch and mirror usage data", true, ""},
        {"quota", "Quota mirroring capability", true, ""}
    };
}

std::string OpenAIAdapter::getProviderKey() const {
    return "openai";
}

std::string OpenAIAdapter::getDisplayName() const {
    return "OpenAI";
}

bool OpenAIAdapter::isEnabled() const {
    return pImpl ? pImpl->enabled_ : true;
}

void OpenAIAdapter::setEnabled(bool enabled) {
    if (pImpl) pImpl->enabled_ = enabled;
}

// Fixture parsing helpers
std::vector<UsageEvent> OpenAIAdapter::parseFixtureFile(const std::string& filePath) {
    std::vector<UsageEvent> events;

    // Read file content
    std::ifstream in(filePath);
    if (!in.is_open()) {
        return events;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    const std::string content = buffer.str();

    // Parse JSON using proper JsonParser
    JsonValue root;
    if (!JsonParser::parse(content, root)) {
        return events;
    }

    const JsonValue* eventsArray = findEventsArray(root);
    if (!eventsArray) {
        return events;
    }

    // Process each event in the array
    for (const JsonValue& eventJson : eventsArray->getArray()) {
        UsageEvent event;
        if (tryParseUsageEvent(eventJson, filePath, event)) {
            events.push_back(std::move(event));
        }
    }

    return events;
}

namespace {

CodexRateLimitSnapshot readRolloutQuota(const std::string& filePath, std::optional<std::size_t>& bytesRead) {
    CodexRateLimitSnapshot snapshot;

    std::ifstream in(filePath, std::ios::binary);
    if (!in.is_open()) {
        snapshot.error = "Failed to open Codex rate-limit file";
        return snapshot;
    }

    // Live rollouts are JSONL. Only the standalone fixture reader also accepts pretty-printed JSON.
    CodexRateLimitSnapshot latestSnapshot;
    bool malformedLimitLine = false;
    std::string line;
    std::size_t consumed = 0;
    while (std::getline(in, line)) {
        consumed += line.size() + (in.eof() ? 0 : 1);
        if (line.find("rate_limits") == std::string::npos && line.find("rateLimits") == std::string::npos &&
            line.find("\\u") == std::string::npos) {
            continue;
        }
        JsonValue lineRoot;
        if (!JsonParser::parse(line, lineRoot)) {
            malformedLimitLine = true;
            continue;
        }

        const JsonValue* rateLimitsObject = nullptr;
        std::string sourceType;
        if (!tryExtractCodexRateLimitObject(lineRoot, rateLimitsObject, sourceType)) {
            continue;
        }

        CodexRateLimitSnapshot candidate;
        const std::time_t eventTime = tryExtractCodexEventTimestamp(lineRoot, &candidate.eventSubsecondNs);
        if (!tryParseCodexRateLimitSnapshot(*rateLimitsObject, sourceType, filePath, eventTime, candidate)) {
            snapshot.error = candidate.error;
            continue;
        }

        if (shouldReplaceCodexSnapshot(candidate, latestSnapshot)) {
            latestSnapshot = std::move(candidate);
        }
    }

    if (in.eof() && !in.bad()) {
        bytesRead = consumed;
    }
    if (latestSnapshot.success) {
        return latestSnapshot;
    }

    if (snapshot.error.empty()) {
        snapshot.error =
            malformedLimitLine ? "Malformed Codex rate-limit record" : "No supported account limits in this Codex file";
    }
    return snapshot;
}

CodexRateLimitSnapshot readLatestRolloutQuota(const std::string& directoryPath, RolloutQuotaCache* cache) {
    CodexRateLimitSnapshot latestSnapshot;

    if (directoryPath.empty()) {
        latestSnapshot.error = "Codex rollout directory path is empty";
        return latestSnapshot;
    }

    std::error_code ec;
    const std::filesystem::path root(directoryPath);
    const bool exists = std::filesystem::exists(root, ec);
    if (!exists || !std::filesystem::is_directory(root, ec)) {
        if (cache != nullptr) {
            cache->clear();
        }
        latestSnapshot.missingRollouts = !exists && !ec;
        latestSnapshot.error = latestSnapshot.missingRollouts ? "Codex rollout directory does not exist"
                                                              : "Cannot access the Codex rollout directory";
        return latestSnapshot;
    }

    std::size_t rolloutFileCount = 0;
    std::size_t failedSnapshotCount = 0;
    std::string lastFailureError;
    std::string lastFailurePath;

    const auto readFile = [&](const std::filesystem::path& path) {
        ++rolloutFileCount;
        CodexRateLimitSnapshot parsed;
        const CodexRateLimitSnapshot* candidate = &parsed;
        std::optional<std::size_t> bytesRead;
        if (cache == nullptr) {
            parsed = readRolloutQuota(path.string(), bytesRead);
        } else {
            const auto version = readRolloutFileVersion(path);
            auto cached = cache->find(path);
            if (cached != cache->end() && version == cached->second.version) {
                cached->second.seen = true;
                candidate = &cached->second.snapshot;
            } else {
                parsed = readRolloutQuota(path.string(), bytesRead);
                // Cache only complete reads of files that remained stable while being read.
                if (version && bytesRead == version->size && readRolloutFileVersion(path) == version) {
                    cached = cache->insert_or_assign(path, CachedRolloutQuota{*version, std::move(parsed), true}).first;
                    candidate = &cached->second.snapshot;
                }
            }
        }
        if (!candidate->success) {
            ++failedSnapshotCount;
            lastFailureError = candidate->error;
            lastFailurePath = path.filename().string();
            return;
        }

        if (shouldReplaceCodexSnapshot(*candidate, latestSnapshot)) {
            latestSnapshot = *candidate;
        }
    };

    // A denied subtree must neither look empty nor prevent reading its siblings.
    bool accessFailed = false;
    std::vector<std::filesystem::path> directories{root};
    while (!directories.empty()) {
        const auto directory = std::move(directories.back());
        directories.pop_back();
        for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code entryError;
            if (it->is_directory(entryError)) {
                if (!it->is_symlink(entryError) && !entryError)
                    directories.push_back(it->path());
            } else if (!entryError && OpenAIAdapter::isRolloutFilePath(it->path()) && it->is_regular_file(entryError)) {
                readFile(it->path());
            }
            if (entryError)
                accessFailed = true;
        }
        if (ec)
            accessFailed = true;
    }

    if (cache != nullptr) {
        for (auto entry = cache->begin(); entry != cache->end();) {
            if (entry->second.seen) {
                entry->second.seen = false;
                ++entry;
            } else {
                entry = cache->erase(entry);
            }
        }
    }

    if (!latestSnapshot.success) {
        if (rolloutFileCount == 0) {
            latestSnapshot.missingRollouts = !accessFailed;
            latestSnapshot.error = accessFailed ? "Cannot access the Codex rollout directory"
                                                : "No Codex rollout files were found in the directory";
        } else if (failedSnapshotCount > 0) {
            latestSnapshot.error =
                "Codex rollout files were found, but none contained a supported rate-limit snapshot";
            if (!lastFailurePath.empty() && !lastFailureError.empty()) {
                latestSnapshot.error +=
                    " (last failed file: " + lastFailurePath + "; error: " + lastFailureError + ")";
            } else if (!lastFailureError.empty()) {
                latestSnapshot.error += " (last parse error: " + lastFailureError + ")";
            }
        } else {
            latestSnapshot.error =
                "No supported Codex rollout rate-limit snapshot was found in the directory";
        }
    }

    return latestSnapshot;
}

} // namespace

CodexRateLimitSnapshot OpenAIAdapter::parseCodexRateLimitFixtureFile(const std::string& filePath) {
    std::optional<std::size_t> bytesRead;
    auto snapshot = readRolloutQuota(filePath, bytesRead);
    if (!snapshot.success && bytesRead) {
        std::ifstream input(filePath, std::ios::binary);
        const std::string content{std::istreambuf_iterator<char>(input), {}};
        JsonValue root;
        const JsonValue* limits = nullptr;
        std::string source;
        if (JsonParser::parse(content, root) && tryExtractCodexRateLimitObject(root, limits, source)) {
            snapshot = {};
            const auto eventTime = tryExtractCodexEventTimestamp(root, &snapshot.eventSubsecondNs);
            tryParseCodexRateLimitSnapshot(*limits, source, filePath, eventTime, snapshot);
        }
    }
    return snapshot;
}

CodexRateLimitSnapshot
OpenAIAdapter::parseLatestCodexRateLimitSnapshotFromRolloutDirectory(const std::string& directoryPath) {
    return readLatestRolloutQuota(directoryPath, nullptr);
}

std::vector<CodexTokenUsageSnapshot>
OpenAIAdapter::parseCodexTokenUsageFromRolloutFile(const std::string& filePath,
                                                   std::vector<CodexTokenUsageSnapshot>* savedCounters) {
    std::vector<CodexTokenUsageSnapshot> snapshots;

    std::ifstream in(filePath);
    if (!in.is_open()) {
        return snapshots;
    }

    std::set<std::string> responseIds;
    std::optional<CodexTokenUsageSnapshot> cumulative;
    std::optional<CodexTokenUsageSnapshot> lastStandalone;
    std::string sessionId;
    bool hasRequestLedger = false;

    std::string line;
    size_t lineNumber = 0;
    while (std::getline(in, line)) {
        ++lineNumber;
        if (line.find("\"token_count\"") == std::string::npos &&
            line.find("\"token_usage_record\"") == std::string::npos &&
            line.find("\"turn_context\"") == std::string::npos && line.find("\"session_meta\"") == std::string::npos) {
            continue;
        }
        JsonValue root;
        if (!JsonParser::parse(line, root) || !root.isObject()) {
            continue;
        }

        const JsonValue* type = root.getMember("type");
        const JsonValue* payload = root.getMember("payload");
        if (!type || !type->isString() || !payload || !payload->isObject()) {
            continue;
        }
        if (type->getString() == "session_meta") {
            const auto* id = payload->getMember("id");
            if (sessionId.empty() && id && id->isString()) {
                sessionId = id->getString();
            }
            continue;
        }
        if (type->getString() == "turn_context") {
            hasRequestLedger = false;
            lastStandalone.reset();
            continue;
        }

        CodexTokenUsageSnapshot snapshot;
        snapshot.eventTime = tryExtractCodexEventTimestamp(root, &snapshot.eventSubsecondNs);
        if (snapshot.eventTime <= 0) {
            continue;
        }
        snapshot.sourcePath = filePath;

        if (type->getString() == "token_usage_record") {
            const auto* id = payload->getMember("response_id");
            const auto* threadId = payload->getMember("thread_id");
            if (!sessionId.empty() && threadId && threadId->isString() && threadId->getString() != sessionId) {
                continue;
            }
            if (id && id->isString() && !id->getString().empty() &&
                tryReadCodexUsage(payload->getMember("usage"), snapshot) && snapshot.totalTokens > 0 &&
                snapshot.totalTokens == snapshot.inputTokens + snapshot.outputTokens) {
                hasRequestLedger = true;
                if (responseIds.insert(id->getString()).second) {
                    snapshot.requestId = "response:" + id->getString();
                    snapshots.push_back(std::move(snapshot));
                }
            }
            continue;
        }

        const JsonValue* eventType = payload->getMember("type");
        const JsonValue* info = payload->getMember("info");
        if (!eventType || !eventType->isString() || eventType->getString() != "token_count" || !info ||
            !info->isObject()) {
            continue;
        }

        const JsonValue* latest = info->getMember("last_token_usage");
        const JsonValue* total = info->getMember("total_token_usage");
        snapshot.sourceLine = lineNumber;
        CodexTokenUsageSnapshot nextCumulative = snapshot;
        const bool hasCumulative = total && !total->isNull();
        if (hasCumulative && !tryReadCodexUsage(total, nextCumulative)) {
            continue;
        }
        const bool repeatedCounter = hasCumulative && cumulative && sameCodexUsage(*cumulative, nextCumulative);
        if (hasCumulative) {
            cumulative = nextCumulative;
        }
        const auto rememberSavedCounter = [&] {
            // A counter suppressed for new collection may still be present in older SQLite history.
            if (savedCounters && hasCumulative) {
                savedCounters->push_back(nextCumulative);
            }
        };
        if (repeatedCounter || hasRequestLedger) {
            rememberSavedCounter();
            continue;
        }

        if (!latest || latest->isNull()) {
            if (hasCumulative) {
                snapshots.push_back(std::move(nextCumulative));
            }
            continue;
        }

        if (!tryReadCodexUsage(latest, snapshot) || snapshot.totalTokens == 0 ||
            snapshot.totalTokens != snapshot.inputTokens + snapshot.outputTokens ||
            (hasCumulative && (snapshot.inputTokens > nextCumulative.inputTokens ||
                               snapshot.outputTokens > nextCumulative.outputTokens)) ||
            (!hasCumulative && lastStandalone && sameCodexUsage(*lastStandalone, snapshot))) {
            rememberSavedCounter();
            continue;
        }
        lastStandalone = snapshot;
        snapshot.requestId = "line:" + std::to_string(lineNumber);
        if (hasCumulative) {
            snapshot.cumulativeAtRequest = CodexTokenUsageSnapshot::CumulativeTotals{
                nextCumulative.inputTokens, nextCumulative.outputTokens, nextCumulative.totalTokens};
        }
        snapshots.push_back(std::move(snapshot));
    }

    return snapshots;
}

CodexTokenUsageBatch OpenAIAdapter::collectCodexTokenUsageSnapshots(const std::string& directoryPath) {
    CodexTokenUsageBatch batch;

    if (directoryPath.empty()) {
        return batch;
    }

    std::error_code ec;
    const std::filesystem::path root(directoryPath);
    if (!std::filesystem::exists(root, ec) || !std::filesystem::is_directory(root, ec)) {
        return batch;
    }

    // A resumed session keeps its original filename and directory.
    const auto cutoff = std::filesystem::file_time_type::clock::now() - std::chrono::hours(72);
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> recent;
    for (std::filesystem::recursive_directory_iterator
             it(root, std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        std::error_code fileError;
        if (!isRolloutFilePath(it->path()) || !it->is_regular_file(fileError)) {
            continue;
        }
        const auto writtenAt = it->last_write_time(fileError);
        if (!fileError && writtenAt >= cutoff) {
            recent.emplace_back(writtenAt, it->path());
        }
    }
    constexpr std::size_t kMaxRolloutFilesToScan = 100;
    const auto filesToScan = std::min(recent.size(), kMaxRolloutFilesToScan);
    std::partial_sort(recent.begin(), recent.begin() + filesToScan, recent.end(), std::greater<>());
    for (std::size_t index = 0; index < filesToScan; ++index) {
        auto snapshots = parseCodexTokenUsageFromRolloutFile(recent[index].second.string(), &batch.savedCounters);
        batch.observations.insert(batch.observations.end(), std::make_move_iterator(snapshots.begin()),
                                  std::make_move_iterator(snapshots.end()));
    }

    const auto retainRecent = [](std::vector<CodexTokenUsageSnapshot>& snapshots) {
        std::stable_sort(snapshots.begin(), snapshots.end(),
                         [](const CodexTokenUsageSnapshot& a, const CodexTokenUsageSnapshot& b) {
                             return a.eventTime < b.eventTime;
                         });
        constexpr std::size_t kMaxSnapshotsToRetain = 1000;
        if (snapshots.size() > kMaxSnapshotsToRetain) {
            snapshots.erase(snapshots.begin(), snapshots.end() - kMaxSnapshotsToRetain);
        }
    };
    retainRecent(batch.observations);
    retainRecent(batch.savedCounters);
    return batch;
}

bool OpenAIAdapter::persistCodexTokenUsageSnapshots(StorageService& storage, int providerId, int accountId,
                                                    const CodexTokenUsageBatch& batch) {
    const auto makeEvent = [&](const CodexTokenUsageSnapshot& snapshot) {
        PersistedUsageEvent event;
        event.providerId = providerId;
        event.accountId = accountId;
        event.eventTime = snapshot.eventTime;
        event.eventSubsecondNs = snapshot.eventSubsecondNs;
        event.sourceType = "codex_local_rollout";
        event.sourceRunId =
            snapshot.requestId.empty() ? "line:" + std::to_string(snapshot.sourceLine) : snapshot.requestId;
        event.requestType = snapshot.requestId.empty() ? "codex_turn" : "codex_request";
        event.modelKey = "codex";
        event.inputTokens = snapshot.inputTokens;
        event.outputTokens = snapshot.outputTokens;
        event.totalTokens = snapshot.totalTokens;
        event.rawReference = snapshot.sourcePath;
        return event;
    };

    std::vector<PersistedUsageEvent> events;
    std::vector<PersistedUsageEvent> savedCounters;
    events.reserve(batch.observations.size());
    savedCounters.reserve(batch.savedCounters.size());
    for (const auto& snapshot : batch.observations) {
        events.push_back(makeEvent(snapshot));
        if (const auto& totals = snapshot.cumulativeAtRequest) {
            auto event = events.back();
            // Link a legacy baseline to the request from the same token_count record.
            event.requestType = "codex_turn";
            event.inputTokens = totals->inputTokens;
            event.outputTokens = totals->outputTokens;
            event.totalTokens = totals->totalTokens;
            savedCounters.push_back(std::move(event));
        }
    }
    for (const auto& snapshot : batch.savedCounters) {
        savedCounters.push_back(makeEvent(snapshot));
    }
    return storage.insertUsageEvents(events, savedCounters);
}

std::string OpenAIAdapter::resolveCodexRolloutDirectory() {
    return resolveCodexRolloutDirectoryImpl();
}

} // namespace JiStats
