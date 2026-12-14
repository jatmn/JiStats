#include <catch_amalgamated.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <sddl.h>

#if defined(JISTATS_USE_SYSTEM_SQLITE) || defined(JISTATS_HAS_SQLITE)
#include <sqlite3.h>
#endif

#include "app/AppController.hpp"
#include "app/TrayController.hpp"
#include "core/HttpClient.hpp"
#include "core/Logger.hpp"
#include "db/SettingsService.hpp"
#include "db/StorageService.hpp"
#include "gui/DashboardPresenter.hpp"
#include "platform/WindowsCredentialStore.hpp"
#include "providers/IProviderAdapter.hpp"
#include "providers/ProviderManager.hpp"
#include "providers/SubscriptionQuotaAdapter.hpp"
#include "providers/claude/ClaudeCodeAdapter.hpp"
#include "providers/kimi/KimiAdapter.hpp"
#include "providers/minimax/MiniMaxAdapter.hpp"
#include "providers/openai/OpenAIAdapter.hpp"
#include "providers/openai/OpenAIExportImport.hpp"
#include "reporting/AnalysisQueryEngine.hpp"
#include "taskbar/TaskbarPresenter.hpp"
#include "app_controller_test_support.hpp"
#include "runtime_test_support.hpp"
#include "settings_window_test_support.hpp"
#include "sqlite_test_support.hpp"
#include "temp_test_directory.hpp"

#include <windows.h>
#include <commctrl.h>

using namespace JiStats;
using namespace JiStats::TestSupport;

#ifdef JISTATS_ENABLE_TEST_HOOKS
namespace JiStats {
std::chrono::milliseconds dormantRefreshWatcherIntervalForTesting();
std::chrono::milliseconds adaptiveWatcherIntervalOrDormantForTesting(
    bool watcherActive,
    int baseIntervalMs,
    int maxIntervalMs,
    size_t unchangedPasses);
}
#endif

namespace {

std::wstring readControlText(HWND control) {
    const int length = GetWindowTextLengthW(control);
    std::wstring result(static_cast<size_t>(length) + 1, L'\0');
    const int copied = GetWindowTextW(control, result.data(), length + 1);
    result.resize(static_cast<size_t>(copied));
    return result;
}

const std::filesystem::path kOpenAIExportFixturePath =
    std::filesystem::path("docs/fixtures/openai/chatgpt-export-redacted/conversations.json");

void writeFile(const std::filesystem::path& path, const std::string& contents) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream output(path, std::ios::binary);
    REQUIRE(output.is_open());
    output << contents;
}

std::string formatReportDayLabelForTest(std::time_t value) {
    std::tm utcTime{};
    gmtime_s(&utcTime, &value);
    char buffer[16]{};
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d", &utcTime);
    return buffer;
}

void writeRecentKimiFixture(const std::filesystem::path& root, std::time_t now) {
    const std::time_t startedAt = std::max<std::time_t>(1, now - 120);
    const std::time_t updatedAt = std::max<std::time_t>(startedAt, now - 30);
    const std::time_t finishedAt = std::max<std::time_t>(updatedAt, now - 5);

    writeFile(
        root / "config.toml",
        R"toml(default_model = "kimi-code/kimi-for-coding"

[models."kimi-code/kimi-for-coding"]
type = "kimi"
base_url = "https://api.kimi.com/coding/v1"
)toml");
    writeFile(
        root / "kimi.json",
        R"json({
  "work_dirs": [
    {
      "path": "C:/Users/example/current-project",
      "last_session_id": "session-recent"
    }
  ]
})json");
    writeFile(
        root / "sessions/session-recent/state.json",
        R"json({
  "plan_mode": true,
  "approval": {
    "yolo": false,
    "auto_approve_actions": true
  },
  "dynamic_subagents": ["a"],
  "additional_dirs": []
})json");

    std::ostringstream runtimeJson;
    runtimeJson << "{\n"
                << "  \"status\": \"completed\",\n"
                << "  \"started_at\": \"" << toUtcIso(startedAt) << "\",\n"
                << "  \"updated_at\": \"" << toUtcIso(updatedAt) << "\",\n"
                << "  \"finished_at\": \"" << toUtcIso(finishedAt) << "\",\n"
                << "  \"exit_code\": 0,\n"
                << "  \"interrupted\": false,\n"
                << "  \"timed_out\": false\n"
                << "}\n";
    writeFile(
        root / "sessions/session-recent/tasks/task-recent/runtime.json",
        runtimeJson.str());
    writeFile(
        root / "sessions/session-recent/notifications/notify-recent/event.json",
        R"json({
  "category": "task",
  "type": "task.completed",
  "source_kind": "background_task",
  "severity": "success",
  "payload": {
    "status": "completed",
    "exit_code": 0,
    "interrupted": false,
    "timed_out": false
  }
})json");
}

void writeInstalledButIdleKimiFixture(const std::filesystem::path& root) {
    writeFile(
        root / "config.toml",
        R"toml(default_model = "kimi-code/kimi-for-coding"

[models."kimi-code/kimi-for-coding"]
type = "kimi"
base_url = "https://api.kimi.com/coding/v1"
)toml");
    writeFile(
        root / "kimi.json",
        R"json({
  "work_dirs": []
})json");
    std::error_code ec;
    std::filesystem::create_directories(root / "sessions", ec);
}

void writeNestedRecentKimiFixture(const std::filesystem::path& root, std::time_t now) {
    const std::time_t startedAt = std::max<std::time_t>(1, now - 180);
    const std::time_t updatedAt = std::max<std::time_t>(startedAt, now - 60);
    const std::time_t finishedAt = std::max<std::time_t>(updatedAt, now - 10);

    writeFile(
        root / "config.toml",
        R"toml(default_model = "kimi-code/kimi-for-coding"

[models."kimi-code/kimi-for-coding"]
type = "kimi"
base_url = "https://api.kimi.com/coding/v1"
)toml");
    writeFile(
        root / "kimi.json",
        R"json({
  "work_dirs": [
    {
      "path": "C:/Users/example/current-project",
      "last_session_id": null
    }
  ]
})json");
    writeFile(
        root / "sessions/root-session/run-recent/state.json",
        R"json({
  "plan_mode": true,
  "approval": {
    "yolo": false,
    "auto_approve_actions": true
  },
  "dynamic_subagents": ["a"],
  "additional_dirs": []
})json");

    std::ostringstream runtimeJson;
    runtimeJson << "{\n"
                << "  \"status\": \"completed\",\n"
                << "  \"started_at\": \"" << toUtcIso(startedAt) << "\",\n"
                << "  \"updated_at\": \"" << toUtcIso(updatedAt) << "\",\n"
                << "  \"finished_at\": \"" << toUtcIso(finishedAt) << "\",\n"
                << "  \"exit_code\": 0,\n"
                << "  \"interrupted\": false,\n"
                << "  \"timed_out\": false\n"
                << "}\n";
    writeFile(
        root / "sessions/root-session/run-recent/tasks/task-recent/runtime.json",
        runtimeJson.str());
    writeFile(
        root / "sessions/root-session/run-recent/notifications/notify-recent/event.json",
        R"json({
  "category": "task",
  "type": "task.completed",
  "source_kind": "background_task",
  "severity": "success",
  "payload": {
    "status": "completed",
    "exit_code": 0,
    "interrupted": false,
    "timed_out": false
  }
})json");
}

std::time_t utcDayStartForTest(std::time_t value) {
    std::tm tm{};
    gmtime_s(&tm, &value);
    tm.tm_hour = 0;
    tm.tm_min = 0;
    tm.tm_sec = 0;
    return _mkgmtime(&tm);
}

std::optional<std::time_t> parseUtcIsoForTest(const std::string& value) {
    if (value.empty()) {
        return std::nullopt;
    }

    std::tm tm{};
    std::istringstream stream(value);
    stream >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
    if (stream.fail()) {
        return std::nullopt;
    }
    return _mkgmtime(&tm);
}

AnalysisDateRangePreset parseAnalysisPresetForTest(const std::string& value) {
    if (value == "today") {
        return AnalysisDateRangePreset::Today;
    }
    if (value == "last_24_hours") {
        return AnalysisDateRangePreset::Last24Hours;
    }
    if (value == "this_month") {
        return AnalysisDateRangePreset::ThisMonth;
    }
    if (value == "custom") {
        return AnalysisDateRangePreset::Custom;
    }
    return AnalysisDateRangePreset::Last7Days;
}

struct FakeStartupHooksState {
    std::wstring executablePath = L"C:\\Program Files\\JiStats\\JiStats.exe";
    std::wstring registryValue;
    std::vector<std::wstring> writeAttempts;
    bool failWrite = false;
    std::string writeError = "Injected startup rewrite failure";
};

StartupManager::TestHooks makeStartupHooks(const std::shared_ptr<FakeStartupHooksState>& state) {
    StartupManager::TestHooks hooks;
    hooks.executablePathProvider = [state]() {
        return state->executablePath;
    };
    hooks.writeRegistryValue = [state](const std::wstring& value, std::string& error) {
        state->writeAttempts.push_back(value);
        if (state->failWrite) {
            error = state->writeError;
            return false;
        }
        state->registryValue = value;
        return true;
    };
    hooks.readRegistryValue = [state]() {
        return state->registryValue;
    };
    return hooks;
}

} // namespace

void JiStats::TestSupport::seedStartupPreferences(
    const std::string& path, bool enabled, bool startBackground, bool openaiSubscriptionTrackingEnabled,
    bool miniMaxSubscriptionTrackingEnabled, bool claudeCodeEnabled, bool kimiCodeEnabled, bool scheduledExportEnabled,
    int scheduledExportIntervalMinutes, const std::string& scheduledExportPath,
    const std::string& lastSelectedProviderId, const std::string& lastSelectedAccountId,
    const std::string& analysisSelectedProviderId, const std::string& analysisSelectedAccountId,
    const std::string& analysisDateRangePreset, const std::string& analysisCustomRangeStartUtc,
    const std::string& analysisCustomRangeEndUtc) {
    StorageService storage;
    REQUIRE(storage.init(path));
    REQUIRE(storage.beginTransaction());

    const auto setSetting = [&storage](const std::string& key, const std::string& value) {
        return storage.execute(
            "INSERT OR REPLACE INTO settings ([key], value, updated_at_utc) "
            "VALUES (?, ?, strftime('%Y-%m-%dT%H:%M:%SZ', 'now'));",
            {key, value}).success();
    };

    REQUIRE(setSetting(
        "runtime.openai_subscription_tracking_enabled",
        openaiSubscriptionTrackingEnabled ? "true" : "false"));
    REQUIRE(setSetting(
        "runtime.minimax_subscription_tracking_enabled",
        miniMaxSubscriptionTrackingEnabled ? "true" : "false"));
    REQUIRE(setSetting("runtime.claude_code_enabled", claudeCodeEnabled ? "true" : "false"));
    REQUIRE(setSetting("runtime.kimi_code_enabled", kimiCodeEnabled ? "true" : "false"));
    REQUIRE(setSetting("runtime.startup_enabled", enabled ? "true" : "false"));
    REQUIRE(setSetting("runtime.startup_background", startBackground ? "true" : "false"));
    REQUIRE(setSetting(
        "reporting.scheduled_export_enabled",
        scheduledExportEnabled ? "true" : "false"));
    REQUIRE(setSetting(
        "reporting.scheduled_export_interval_minutes",
        std::to_string(scheduledExportIntervalMinutes)));
    REQUIRE(setSetting("reporting.scheduled_export_path", scheduledExportPath));
    REQUIRE(setSetting("ui.last_selected_provider_id", lastSelectedProviderId));
    REQUIRE(setSetting("ui.last_selected_account_id", lastSelectedAccountId));
    REQUIRE(setSetting("ui.analysis_selected_provider_id", analysisSelectedProviderId));
    REQUIRE(setSetting("ui.analysis_selected_account_id", analysisSelectedAccountId));
    REQUIRE(setSetting("ui.analysis_date_range_preset", analysisDateRangePreset));
    REQUIRE(setSetting("ui.analysis_custom_range_start_utc", analysisCustomRangeStartUtc));
    REQUIRE(setSetting("ui.analysis_custom_range_end_utc", analysisCustomRangeEndUtc));

    REQUIRE(storage.commitTransaction());
    storage.close();
}

namespace {

DashboardPreferences loadStartupPreferences(const std::string& path) {
    StorageService storage;
    DashboardPreferences preferences;
    const bool opened = storage.init(path);
    CHECK(opened);
    if (!opened) {
        return preferences;
    }

    SettingsService settings(storage);
    preferences.openaiSubscriptionTrackingEnabled =
        settings.getBool("runtime.openai_subscription_tracking_enabled").value_or(false);
    preferences.miniMaxSubscriptionTrackingEnabled =
        settings.getBool("runtime.minimax_subscription_tracking_enabled").value_or(false);
    preferences.claudeCodeEnabled =
        settings.getBool("runtime.claude_code_enabled").value_or(false);
    preferences.kimiCodeEnabled =
        settings.getBool("runtime.kimi_code_enabled").value_or(false);
    preferences.startupEnabled =
        settings.getBool("runtime.startup_enabled").value_or(false);
    preferences.startupStartInBackground =
        settings.getBool("runtime.startup_background").value_or(false);
    preferences.scheduledExportEnabled =
        settings.getBool("reporting.scheduled_export_enabled").value_or(false);
    preferences.scheduledExportIntervalMinutes =
        settings.getInt("reporting.scheduled_export_interval_minutes").value_or(1440);
    preferences.scheduledExportPath =
        settings.getString("reporting.scheduled_export_path").value_or("");
    preferences.lastSelectedProviderId =
        settings.getString("ui.last_selected_provider_id").value_or("");
    preferences.lastSelectedAccountId =
        settings.getString("ui.last_selected_account_id").value_or("");
    preferences.analysisSelectedProviderId =
        settings.getString("ui.analysis_selected_provider_id").value_or("");
    preferences.analysisSelectedAccountId =
        settings.getString("ui.analysis_selected_account_id").value_or("");
    preferences.analysisDateRangePreset = parseAnalysisPresetForTest(
        settings.getString("ui.analysis_date_range_preset").value_or("last_7_days"));
    if (const auto stored = settings.getString("ui.analysis_custom_range_start_utc")) {
        if (const auto parsed = parseUtcIsoForTest(*stored)) {
            preferences.analysisCustomRangeStartUtc = *parsed;
        }
    }
    if (const auto stored = settings.getString("ui.analysis_custom_range_end_utc")) {
        if (const auto parsed = parseUtcIsoForTest(*stored)) {
            preferences.analysisCustomRangeEndUtc = *parsed;
        }
    }

    storage.close();
    return preferences;
}

void enableAllProviderTracking(AppController& app) {
    DashboardPreferences preferences = app.getDashboardViewModelForTesting().preferences;
    preferences.openaiSubscriptionTrackingEnabled = true;
    preferences.miniMaxSubscriptionTrackingEnabled = true;
    preferences.claudeCodeEnabled = true;
    preferences.kimiCodeEnabled = true;
    app.applyDashboardPreferencesForTesting(preferences);
}

std::optional<int> loadRuntimeAccountId(StorageService& storage, const std::string& providerKey) {
    const auto providerId = loadProviderId(storage, providerKey);
    if (!providerId.has_value()) {
        return std::nullopt;
    }

    const QueryResult result = storage.execute(
        "SELECT id FROM accounts WHERE provider_id = ? AND account_key = ? LIMIT 1;",
        {std::to_string(*providerId), providerKey + ".runtime_status"});
    if (!result.success() || result.rowCount() == 0) {
        return std::nullopt;
    }

    return result.getInt(0, 0);
}

std::optional<PersistedConnectivityState> loadConnectivityStateForProvider(
    const std::string& path,
    const std::string& providerKey) {
    StorageService storage;
    REQUIRE(storage.init(path));
    const auto providerId = loadProviderId(storage, providerKey);
    const auto accountId = loadRuntimeAccountId(storage, providerKey);
    REQUIRE(providerId.has_value());
    REQUIRE(accountId.has_value());
    auto state = storage.getConnectivityState(*providerId, *accountId);
    storage.close();
    return state;
}

std::optional<PersistedSyncState> loadRuntimeSyncStateForProvider(
    const std::string& path,
    const std::string& providerKey) {
    StorageService storage;
    REQUIRE(storage.init(path));
    const auto providerId = loadProviderId(storage, providerKey);
    const auto accountId = loadRuntimeAccountId(storage, providerKey);
    REQUIRE(providerId.has_value());
    REQUIRE(accountId.has_value());
    auto state = storage.getSyncState(*providerId, *accountId, "runtime_refresh");
    storage.close();
    return state;
}

std::optional<PersistedRuntimeState> loadPersistedRuntimeState(const std::string& path) {
    StorageService storage;
    REQUIRE(storage.init(path));
    auto state = storage.getRuntimeState();
    storage.close();
    return state;
}

std::vector<PersistedGapMarker> loadRuntimeGapMarkersForProvider(
    const std::string& path,
    const std::string& providerKey,
    std::time_t from,
    std::time_t to) {
    StorageService storage;
    REQUIRE(storage.init(path));
    const auto providerId = loadProviderId(storage, providerKey);
    const auto accountId = loadRuntimeAccountId(storage, providerKey);
    REQUIRE(providerId.has_value());
    REQUIRE(accountId.has_value());
    auto markers = storage.getGapMarkers(*providerId, *accountId, from, to);
    storage.close();
    return markers;
}

UsageResponse makeBackfillUsageResponseWithOneEvent(std::time_t eventTime) {
    UsageResponse usage;
    usage.success = true;
    usage.windowStart = eventTime - 60;
    usage.windowEnd = eventTime + 60;

    UsageEvent event;
    event.eventTime = eventTime;
    event.modelKey = "gpt-5";
    event.requestType = "chat";
    event.inputTokens = 120;
    event.outputTokens = 80;
    event.totalTokens = 200;
    event.costMinorUnits = 15;
    event.sourceType = "api";
    event.sourceRunId = "recovery-backfill-1";
    event.rawReference = "evt-1";
    usage.events.push_back(event);

    usage.totalInputTokens = event.inputTokens;
    usage.totalOutputTokens = event.outputTokens;
    usage.totalCost = event.costMinorUnits;
    usage.isBackfilled = true;
    return usage;
}

int ensureRuntimeAccountId(
    StorageService& storage,
    const std::string& providerKey,
    const std::string& displayName) {
    const int providerId = ensureProviderId(storage, providerKey, displayName);
    if (const auto existing = loadRuntimeAccountId(storage, providerKey)) {
        return *existing;
    }

    auto insert = storage.execute(
        "INSERT INTO accounts (provider_id, account_key, display_name, scope_type, scope_identifier) "
        "VALUES (?, ?, ?, ?, ?);",
        {
            std::to_string(providerId),
            providerKey + ".runtime_status",
            displayName + " Runtime",
            "runtime",
            providerKey + ".runtime_status"
        });
    REQUIRE(insert.success());
    return static_cast<int>(insert.lastInsertRowId());
}

void seedRuntimeUsageEvent(
    const std::string& path,
    const std::string& providerKey,
    const std::string& displayName,
    std::time_t eventTime,
    int totalTokens,
    int costMinorUnits,
    const std::string& modelKey = "gpt-5") {
    StorageService storage;
    REQUIRE(storage.init(path));
    const int providerId = ensureProviderId(storage, providerKey, displayName);
    const int accountId = ensureRuntimeAccountId(storage, providerKey, displayName);
    const int inputTokens = totalTokens / 2;
    const int outputTokens = totalTokens - inputTokens;
    PersistedUsageEvent event;
    event.providerId = providerId;
    event.accountId = accountId;
    event.eventTime = eventTime;
    event.sourceType = "api";
    event.sourceRunId = providerKey + "-usage-" + std::to_string(eventTime);
    event.modelKey = modelKey;
    event.requestType = "chat";
    event.inputTokens = inputTokens;
    event.outputTokens = outputTokens;
    event.totalTokens = totalTokens;
    event.costMinorUnits = costMinorUnits;
    event.rawReference = providerKey + "://" + modelKey + "/" + std::to_string(eventTime);
    REQUIRE(storage.insertUsageEvents({event}));
    storage.close();
}

struct UsageStorageIds {
    int providerId = 0;
    int accountId = 0;
};

UsageStorageIds seedUsageProviderAccount(
    StorageService& storage,
    const std::string& providerKey,
    const std::string& accountKey,
    const std::string& accountDisplayName) {
    UsageStorageIds ids;
    ids.providerId = static_cast<int>(requireSingleId(
        storage.execute(
            "SELECT id FROM providers WHERE provider_key = ? LIMIT 1;",
            {providerKey})));

    auto accountInsert = storage.execute(
        "INSERT INTO accounts (provider_id, account_key, display_name, scope_type, scope_identifier) "
        "VALUES (?, ?, ?, ?, ?);",
        {
            std::to_string(ids.providerId),
            accountKey,
            accountDisplayName,
            "user",
            accountKey
        });
    REQUIRE(accountInsert.success());
    ids.accountId = static_cast<int>(accountInsert.lastInsertRowId());
    return ids;
}

void insertUsageEvent(
    StorageService& storage,
    int providerId,
    int accountId,
    const std::string& eventTimeUtc,
    const std::string& modelKey,
    int totalTokens,
    int costMinorUnits) {
    const int inputTokens = totalTokens / 2;
    const int outputTokens = totalTokens - inputTokens;
    const auto eventTime = parseUtcIsoForTest(eventTimeUtc);
    REQUIRE(eventTime.has_value());

    PersistedUsageEvent event;
    event.providerId = providerId;
    event.accountId = accountId;
    event.eventTime = *eventTime;
    event.sourceType = "api";
    event.sourceRunId = "seeded-usage-" + std::to_string(*eventTime);
    event.modelKey = modelKey;
    event.requestType = "chat";
    event.inputTokens = inputTokens;
    event.outputTokens = outputTokens;
    event.totalTokens = totalTokens;
    event.costMinorUnits = costMinorUnits;
    event.rawReference = "seed://usage/" + modelKey + "/" + std::to_string(*eventTime);
    REQUIRE(storage.insertUsageEvents({event}));
}

std::optional<DashboardSummaryItem> findUsageSummary(
    const std::vector<DashboardSummaryItem>& summaries,
    const std::string& label) {
    const auto it = std::find_if(
        summaries.begin(),
        summaries.end(),
        [&label](const DashboardSummaryItem& summary) {
            return summary.label == label;
        });
    if (it == summaries.end()) {
        return std::nullopt;
    }
    return *it;
}

std::optional<AnalysisDailySummary> findAnalysisDailySummary(
    const std::vector<AnalysisDailySummary>& rows,
    const std::string& dateLabel) {
    const auto it = std::find_if(rows.begin(), rows.end(), [&](const AnalysisDailySummary& row) {
        return row.dateLabel == dateLabel;
    });
    if (it == rows.end()) {
        return std::nullopt;
    }
    return *it;
}

std::optional<AnalysisBreakdownRow> findAnalysisBreakdownRow(
    const std::vector<AnalysisBreakdownRow>& rows,
    const std::string& label) {
    const auto it = std::find_if(rows.begin(), rows.end(), [&](const AnalysisBreakdownRow& row) {
        return row.label == label;
    });
    if (it == rows.end()) {
        return std::nullopt;
    }
    return *it;
}

std::optional<AnalysisTrendPoint> findAnalysisTrendPoint(
    const std::vector<AnalysisTrendPoint>& rows,
    const std::string& dateLabel) {
    const auto it = std::find_if(rows.begin(), rows.end(), [&](const AnalysisTrendPoint& row) {
        return row.dateLabel == dateLabel;
    });
    if (it == rows.end()) {
        return std::nullopt;
    }
    return *it;
}

std::vector<std::filesystem::path> listHtmlReports(const std::filesystem::path& directory) {
    std::vector<std::filesystem::path> reports;
    std::error_code ec;
    if (!std::filesystem::exists(directory, ec)) {
        return reports;
    }

    for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
        if (ec) {
            break;
        }
        if (entry.is_regular_file(ec) && entry.path().extension() == ".html") {
            reports.push_back(entry.path());
        }
    }

    std::sort(reports.begin(), reports.end());
    return reports;
}

class FakeWindowsCredentialBackend final : public IWindowsCredentialBackend {
  public:
    enum class WriteFailure { None, Reject, AfterWrite };

    bool writeGenericCredential(const WindowsCredentialWriteRequest& request, std::string& error) override {
        if (request.targetName.empty() || request.secret.empty()) {
            error = "Credential target name and secret are required";
            return false;
        }

        if (writeFailure != WriteFailure::Reject) {
            secrets_[request.targetName] = request.secret;
        }
        if (writeFailure != WriteFailure::None) {
            error = "Synthetic credential store write failure";
            return false;
        }
        error.clear();
        return true;
    }

    std::optional<std::string> readGenericCredential(
        const std::string& targetName,
        std::string& error) override {
        const auto it = secrets_.find(targetName);
        if (it == secrets_.end()) {
            error = "Credential not found: " + targetName;
            return std::nullopt;
        }

        error.clear();
        return it->second;
    }

    bool deleteGenericCredential(
        const std::string& targetName,
        std::string& error) override {
        const auto it = secrets_.find(targetName);
        if (it == secrets_.end()) {
            error = "Credential not found: " + targetName;
            return false;
        }

        secrets_.erase(it);
        error.clear();
        return true;
    }

    std::vector<WindowsCredentialSummary> listGenericCredentials(
        const std::string& prefixFilter,
        std::string& error) override {
        std::vector<WindowsCredentialSummary> summaries;
        for (const auto& [targetName, secret] : secrets_) {
            if (!prefixFilter.empty() && targetName.rfind(prefixFilter, 0) != 0) {
                continue;
            }

            WindowsCredentialSummary summary;
            summary.targetName = targetName;
            summaries.push_back(std::move(summary));
        }
        error.clear();
        return summaries;
    }

    std::optional<std::string> peek(const std::string& targetName) const {
        const auto it = secrets_.find(targetName);
        if (it == secrets_.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    WriteFailure writeFailure = WriteFailure::None;

  private:
    std::map<std::string, std::string> secrets_;
};

std::shared_ptr<FakeWindowsCredentialBackend> makeFakeCredentialBackend() {
    return std::make_shared<FakeWindowsCredentialBackend>();
}

std::optional<MiniMaxCredentialProfileSummary> findMiniMaxSummary(
    const DashboardViewModel& viewModel,
    const std::string& planKey) {
    const auto it = std::find_if(
        viewModel.minimaxCredentialProfiles.begin(),
        viewModel.minimaxCredentialProfiles.end(),
        [&planKey](const MiniMaxCredentialProfileSummary& summary) {
            return summary.planKey == planKey;
        });
    if (it == viewModel.minimaxCredentialProfiles.end()) {
        return std::nullopt;
    }
    return *it;
}

void seedMiniMaxCredentialMetadata(
    const std::string& path,
    const std::string& planKey,
    const std::string& accountDisplayName) {
    StorageService storage;
    REQUIRE(storage.init(path));

    const auto providerResult = storage.execute(
        "SELECT id FROM providers WHERE provider_key = 'minimax' LIMIT 1;");
    REQUIRE(providerResult.success());
    REQUIRE(providerResult.rowCount() == 1);
    const int providerId = providerResult.getInt(0, 0);

    const std::string accountKey = planKey + ".default";
    const auto accountInsert = storage.execute(
        "INSERT INTO accounts (provider_id, account_key, display_name, scope_type, scope_identifier) "
        "VALUES (?, ?, ?, ?, ?);",
        {
            std::to_string(providerId),
            accountKey,
            accountDisplayName,
            "subscription",
            accountKey
        });
    REQUIRE(accountInsert.success());
    const int accountId = static_cast<int>(accountInsert.lastInsertRowId());

    PersistedCredentialProfile profile;
    profile.providerId = providerId;
    profile.accountId = accountId;
    profile.profileName = planKey == "token_plan" ? "MiniMax Token Plan" : "MiniMax Coding Plan";
    profile.secretRef = MiniMaxAdapter::buildSecretRef(MiniMaxSubscriptionCredentialProfile{
        "minimax",
        accountKey,
        accountDisplayName,
        "subscription",
        accountKey,
        profile.profileName,
        planKey,
        profile.profileName,
        "subscription_key",
        "",
        planKey == "token_plan" ? "token_plan_remains" : "coding_plan_remains",
        "unknown",
        0,
        ""
    });
    profile.credentialType = "subscription_key";
    profile.lastValidatedAt = 1713900000;
    REQUIRE(storage.upsertCredentialProfile(profile));
    storage.close();
}

class CountingDetectionProviderAdapter final : public IProviderAdapter {
public:
    CountingDetectionProviderAdapter(
        std::string providerKey,
        std::string displayName,
        bool validateResult)
        : providerKey_(std::move(providerKey)),
          displayName_(std::move(displayName)),
          validateResult_(validateResult) {}

    UsageResponse fetchUsage(std::time_t from, std::time_t to) override {
        (void)from;
        (void)to;
        return makeUsageResponse(std::time(nullptr));
    }

    QuotaResponse fetchQuota() override {
        ++quotaFetchCount_;
        return makeQuotaResponse(std::time(nullptr), 0, 0, "local", providerKey_ + "_local");
    }

    bool validateCredentials() override {
        ++validateCredentialsCount_;
        return validateResult_;
    }

    std::vector<Capability> getCapabilities() override {
        return {{"local_detection", "Local detection", true, ""}};
    }

    std::string getProviderKey() const override {
        return providerKey_;
    }

    std::string getDisplayName() const override {
        return displayName_;
    }

    bool isEnabled() const override {
        return enabled_;
    }

    void setEnabled(bool enabled) override {
        enabled_ = enabled;
    }

    int getValidateCredentialsCount() const {
        return validateCredentialsCount_.load();
    }

    int getQuotaFetchCount() const {
        return quotaFetchCount_.load();
    }

private:
    std::string providerKey_;
    std::string displayName_;
    bool validateResult_ = false;
    bool enabled_ = true;
    std::atomic<int> validateCredentialsCount_{0};
    std::atomic<int> quotaFetchCount_{0};
};

} // namespace

TEST_CASE("AppController cleans up logger state after forced startup failure", "[app][startup]") {
    if (Logger::isInitialized()) {
        Logger::shutdown();
    }

    TempTestDatabase dbPath;
    AppController app;
    app.setDatabasePathForTesting(dbPath.path());
    app.setHeadlessForTesting(true);
    app.setForceDashboardInitFailureForTesting(true);

    REQUIRE_FALSE(app.init());
    REQUIRE(app.getState() == "error");
    REQUIRE_FALSE(Logger::isInitialized());

    app.shutdown();
    REQUIRE_FALSE(Logger::isInitialized());
}

TEST_CASE("AppController honors launch-in-background startup mode", "[app][startup]") {
    auto startupState = std::make_shared<FakeStartupHooksState>();

    TempTestDatabase dbPath;
    AppController app;
    app.setDatabasePathForTesting(dbPath.path());
    app.setHeadlessForTesting(true);
    app.setStartupManagerTestHooks(makeStartupHooks(startupState));
    REQUIRE(app.init(true));

    CHECK_FALSE(app.isDashboardVisibleForTesting());

    app.shutdown();
}

TEST_CASE("AppController shows the dashboard and tray while startup quota is pending", "[app][startup][shell]") {
    requireSqlite();
    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true);
    const auto now = std::time(nullptr);
    std::promise<void> releaseQuota;
    auto provider = std::make_shared<ControlledQuotaProviderAdapter>(
        "openai", "OpenAI", makeQuotaResponse(now, 20, 100, "interval", "openai_subscription_codex_local"),
        releaseQuota.get_future().share());
    auto providers = std::make_shared<ProviderManager>();
    providers->addProvider(provider);
    ScopedTrayTestHandler tray([](TrayController::TestOperation, TrayStatus, const std::string&,
                                  std::string&) -> std::optional<bool> { return true; });
    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providers);

    auto startup = std::async(std::launch::async, [&]() { return app.init(true); });
    const bool fetchPending =
        waitForCondition([&]() { return provider->getQuotaFetchCount() > provider->getCompletedQuotaFetchCount(); });
    const auto starting = app.getDashboardViewModelForTesting();
    const auto trayStarting = app.getTrayStateForTesting();
    const bool hiddenAtLaunch = !app.isDashboardVisibleForTesting();
    const bool trayShowHandled = app.dispatchTrayEventForTesting(TrayController::TestEvent::MenuShowDashboard);
    const bool dashboardShown = waitForCondition([&]() { return app.isDashboardVisibleForTesting(); });
    const HWND dashboard = FindWindowW(L"JiStatsDashboardWindow", nullptr);
    const HWND settings = FindWindowExW(dashboard, nullptr, L"Button", L"&Settings...");
    const bool settingsDisabled = settings != nullptr && !IsWindowEnabled(settings);
    const bool requested = app.dispatchTrayEventForTesting(TrayController::TestEvent::MenuPreferences);
    const bool openedEarly = app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences);
    releaseQuota.set_value();

    REQUIRE(startup.get());
    CHECK(fetchPending);
    CHECK(starting.startupPending);
    CHECK(starting.providers.empty());
    CHECK(trayStarting.initialized);
    CHECK(trayStarting.status == TrayStatus::Syncing);
    CHECK(trayStarting.tooltip.find("Starting") != std::string::npos);
    CHECK(hiddenAtLaunch);
    CHECK(trayShowHandled);
    CHECK(dashboardShown);
    CHECK(settingsDisabled);
    CHECK(requested);
    CHECK_FALSE(openedEarly);
    CHECK(waitForCondition(
        [&app] { return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences); }));
    CHECK(waitForCondition([settings]() { return settings != nullptr && IsWindowEnabled(settings) != FALSE; }));
    const auto ready = app.getDashboardViewModelForTesting();
    CHECK_FALSE(ready.startupPending);
    const auto* openai = findProviderStatus(ready, "openai");
    REQUIRE(openai != nullptr);
    REQUIRE_FALSE(openai->quotas.empty());
    CHECK(openai->quotas.front().used == 20);
}

TEST_CASE("AppController stops starting provider requests when exiting during startup", "[app][startup][shell]") {
    requireSqlite();
    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true, false, true);
    const auto now = std::time(nullptr);
    std::promise<void> releaseQuota;
    auto first = std::make_shared<ControlledQuotaProviderAdapter>(
        "claude_code", "Claude Code", makeQuotaResponse(now, 10, 100, "interval", "claude_code_local"),
        releaseQuota.get_future().share());
    auto later = std::make_shared<ControlledQuotaProviderAdapter>(
        "openai", "OpenAI", makeQuotaResponse(now, 20, 100, "interval", "openai_subscription_codex_local"));
    auto providers = std::make_shared<ProviderManager>();
    providers->addProvider(first);
    providers->addProvider(later);
    ScopedTrayTestHandler tray([](TrayController::TestOperation, TrayStatus, const std::string&,
                                  std::string&) -> std::optional<bool> { return true; });
    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providers);

    auto startup = std::async(std::launch::async, [&]() { return app.init(); });
    const bool fetchPending =
        waitForCondition([&]() { return first->getQuotaFetchCount() > first->getCompletedQuotaFetchCount(); });
    const bool exitHandled = app.dispatchTrayEventForTesting(TrayController::TestEvent::MenuExit);
    releaseQuota.set_value();

    REQUIRE(startup.get());
    CHECK(fetchPending);
    CHECK(exitHandled);
    CHECK(later->getQuotaFetchCount() == 0);
    CHECK(app.run() == 0);
}

TEST_CASE("AppController preserves recovery when Exit interrupts the deferred startup refresh",
          "[app][startup][recovery]") {
    requireSqlite();
    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true);
    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        REQUIRE(SettingsService(storage).setBool("runtime.cursor_subscription_tracking_enabled", true));
    }
    const auto now = std::time(nullptr);
    const auto gapStart = now - 3 * 3600;
    const std::string marker = "catchup:" + std::to_string(gapStart);
    seedRuntimeState(dbPath.path(), gapStart, gapStart, marker);
    seedPersistedQuotaSnapshot(dbPath.path(), "openai", "cached-openai", "OpenAI", "openai_subscription",
                               "OpenAI Subscription", "interval", now - 300, 30, 100, 70);
    seedPersistedQuotaSnapshot(dbPath.path(), "cursor", "cached-cursor", "Cursor", "cursor_subscription_api",
                               "Cursor Subscription", "weekly", now - 300, 30, 100, 70);

    std::promise<void> releaseQuota;
    auto first = std::make_shared<ControlledQuotaProviderAdapter>(
        "cursor", "Cursor", makeQuotaResponse(now, 10, 100, "weekly", "cursor_subscription_api"),
        releaseQuota.get_future().share());
    auto later = std::make_shared<ControlledQuotaProviderAdapter>(
        "openai", "OpenAI", makeQuotaResponse(now, 10, 100, "interval", "openai_subscription_codex_local"));
    auto providers = std::make_shared<ProviderManager>();
    providers->addProvider(first);
    providers->addProvider(later);
    ScopedTrayTestHandler tray([](TrayController::TestOperation, TrayStatus, const std::string&,
                                  std::string&) -> std::optional<bool> { return true; });
    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providers);

    REQUIRE(app.init());
    const bool fetchPending =
        waitForCondition([&]() { return first->getQuotaFetchCount() > first->getCompletedQuotaFetchCount(); });
    const bool quit = app.dispatchTrayEventForTesting(TrayController::TestEvent::MenuExit);
    releaseQuota.set_value();
    app.shutdown();

    CHECK(fetchPending);
    CHECK(quit);
    CHECK(later->getQuotaFetchCount() == 0);
    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const auto runtime = storage.getRuntimeState();
    REQUIRE(runtime.has_value());
    CHECK(runtime->recoveryMarker == marker);
}

TEST_CASE("AppController does not count recovery twice after Exit during rollup rebuild", "[app][startup][recovery]") {
#if defined(JISTATS_USE_SYSTEM_SQLITE) || defined(JISTATS_HAS_SQLITE)
    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true);
    const auto now = std::time(nullptr);
    const auto gapStart = now - 3 * 3600;
    const auto retryTime = now + 120;
    const std::string marker = "catchup:" + std::to_string(gapStart);
    seedRuntimeState(dbPath.path(), gapStart, gapStart, marker);
    seedPersistedQuotaSnapshot(dbPath.path(), "openai", "cached-openai", "OpenAI", "openai_subscription",
                               "OpenAI Subscription", "interval", now - 300, 30, 100, 70);

    auto providers = makeProviderManager(
        {makeCurrentQuotaProvider("openai", "OpenAI", 10, 100, now, "interval", "openai_subscription_codex_local")});
    static std::atomic<AppController*> appToExit{nullptr};
    const auto extension = reinterpret_cast<void (*)()>(+[](sqlite3* db, char**, const sqlite3_api_routines*) {
        return sqlite3_trace_v2(
            db, SQLITE_TRACE_STMT,
            [](unsigned, void*, void* statement, void*) {
                const char* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
                constexpr char rebuildScopeQuery[] = "SELECT DISTINCT provider_id, account_id FROM usage_events ";
                if (sql != nullptr && sqlite3_strnicmp(sql, rebuildScopeQuery, sizeof(rebuildScopeQuery) - 1) == 0) {
                    if (auto* app = appToExit.exchange(nullptr)) {
                        app->requestShutdown();
                    }
                }
                return 0;
            },
            nullptr);
    });

    {
        AppController app;
        app.setHeadlessForTesting(true);
        app.setDatabasePathForTesting(dbPath.path());
        app.setProviderManagerForTesting(providers);
        app.setCurrentTimeForTesting(now);
        REQUIRE(sqlite3_auto_extension(extension) == SQLITE_OK);
        appToExit.store(&app);
        const bool started = app.init();
        const bool interrupted = waitForCondition([&]() { return appToExit.load() == nullptr; });
        app.shutdown();
        appToExit.store(nullptr);
        sqlite3_cancel_auto_extension(extension);
        REQUIRE(started);
        REQUIRE(interrupted);
    }

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const auto interruptedRuntime = storage.getRuntimeState();
    REQUIRE(interruptedRuntime.has_value());
    CHECK(interruptedRuntime->recoveryMarker == marker);
    const auto countBeforeRetry =
        storage.execute("SELECT COUNT(*) FROM gap_markers WHERE source_kind = 'runtime_recovery';");
    REQUIRE(countBeforeRetry.success());
    CHECK(countBeforeRetry.getInt(0, 0) == 0);

    AppController restarted;
    restarted.setHeadlessForTesting(true);
    restarted.setDatabasePathForTesting(dbPath.path());
    restarted.setProviderManagerForTesting(providers);
    restarted.setCurrentTimeForTesting(retryTime);
    REQUIRE(restarted.init());
    REQUIRE(waitForCondition([&]() {
        const auto runtime = storage.getRuntimeState();
        return runtime && runtime->recoveryMarker.empty();
    }));
    restarted.shutdown();

    const auto completed = storage.execute(
        "SELECT period_start_utc, period_end_utc FROM gap_markers WHERE source_kind = 'runtime_recovery';");
    REQUIRE(completed.success());
    REQUIRE(completed.rowCount() == 1);
    CHECK(completed.getString(0, 0) == toUtcIso(gapStart));
    CHECK(completed.getString(0, 1) == toUtcIso(retryTime));
#else
    requireSqlite();
#endif
}

TEST_CASE("AppController shows the dashboard while a version 12 WAL reader holds startup", "[app][startup][shell]") {
#if defined(JISTATS_USE_SYSTEM_SQLITE) || defined(JISTATS_HAS_SQLITE)
    TempTestDatabase dbPath;
    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    REQUIRE(storage.execute("PRAGMA main.journal_mode = WAL;").getString(0, 0) == "wal");
    REQUIRE(storage
                .execute("ALTER TABLE quota_snapshot_rollups_daily DROP COLUMN observed_billing_windows;"
                         "DELETE FROM schema_version WHERE version >= 13;"
                         "ALTER TABLE quota_snapshots DROP COLUMN snapshot_subsecond_ns;"
                         "ALTER TABLE credential_profiles DROP COLUMN last_validation_error;"
                         "ALTER TABLE credential_profiles DROP COLUMN validation_state;")
                .success());
    storage.close();

    sqlite3* raw = nullptr;
    const int opened = sqlite3_open_v2(dbPath.path().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> reader(raw, sqlite3_close);
    REQUIRE(opened == SQLITE_OK);
    REQUIRE(sqlite3_exec(reader.get(), "BEGIN; SELECT MAX(version) FROM schema_version;", nullptr, nullptr, nullptr) ==
            SQLITE_OK);

    ScopedTrayTestHandler tray([](TrayController::TestOperation, TrayStatus, const std::string&,
                                  std::string&) -> std::optional<bool> { return true; });
    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    auto startup = std::async(std::launch::async, [&]() { return app.init(); });
    const bool visibleWithReader = waitForCondition([]() {
        const HWND dashboard = FindWindowW(L"JiStatsDashboardWindow", nullptr);
        return dashboard != nullptr && IsWindowVisible(dashboard) != FALSE;
    });
    const auto starting = app.getDashboardViewModelForTesting();
    const auto stage = startup.wait_for(std::chrono::milliseconds(150));
    reader.reset();

    REQUIRE(startup.get());
    CHECK(visibleWithReader);
    CHECK(starting.startupPending);
    CHECK(stage == std::future_status::timeout);
    CHECK_FALSE(app.getDashboardViewModelForTesting().startupPending);
    REQUIRE(storage.init(dbPath.path()));
    CHECK(storage.execute("SELECT MAX(version) FROM schema_version;").getInt(0, 0) == 20);
#else
    requireSqlite();
#endif
}

TEST_CASE("AppController explains a rejected database during background startup", "[app][startup]") {
    requireSqlite();

    TempTestDatabase dbPath;
    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    REQUIRE(storage
                .execute("DELETE FROM schema_version; INSERT INTO schema_version (version, description) VALUES (11, "
                         "'Unsupported fixture');")
                .success());
    storage.close();

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    REQUIRE(app.init(true));

    const auto warning = app.getStartupWarning();
    CHECK(warning.find(dbPath.path()) != std::string::npos);
    CHECK(warning.find("version 11") != std::string::npos);
    CHECK(warning.find("persistence is disabled") != std::string::npos);
    CHECK(warning.find("move this database") != std::string::npos);
    app.shutdown();
}

TEST_CASE("AppController applies persisted startup preferences through StartupManager", "[app][startup]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), true, true);

    auto startupState = std::make_shared<FakeStartupHooksState>();

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setStartupManagerTestHooks(makeStartupHooks(startupState));

    REQUIRE(app.init());

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    CHECK(viewModel.preferences.startupEnabled);
    CHECK(viewModel.preferences.startupStartInBackground);

    REQUIRE_FALSE(startupState->writeAttempts.empty());
    CHECK(startupState->writeAttempts.back().find(L"--background") != std::wstring::npos);

    app.shutdown();
}

TEST_CASE("AppController rewrites an enabled startup entry when persisted background mode changes", "[app][startup]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), true, true);

    auto startupState = std::make_shared<FakeStartupHooksState>();
    startupState->registryValue = L"\"C:\\Program Files\\JiStats\\JiStats.exe\"";

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setStartupManagerTestHooks(makeStartupHooks(startupState));

    REQUIRE(app.init());

    REQUIRE(startupState->writeAttempts.size() == 1);
    CHECK(startupState->writeAttempts.back() == L"\"C:\\Program Files\\JiStats\\JiStats.exe\" --background");
    CHECK(startupState->registryValue.find(L"--background") != std::wstring::npos);

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    CHECK(viewModel.preferences.startupEnabled);
    CHECK(viewModel.preferences.startupStartInBackground);

    app.shutdown();
}

TEST_CASE("AppController keeps registry startup background state when rewrite fails", "[app][startup]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), true, true);

    auto startupState = std::make_shared<FakeStartupHooksState>();
    startupState->registryValue = L"\"C:\\Program Files\\JiStats\\JiStats.exe\"";
    startupState->failWrite = true;
    startupState->writeError = "Rewrite failed";

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setStartupManagerTestHooks(makeStartupHooks(startupState));

    REQUIRE(app.init());

    REQUIRE(startupState->writeAttempts.size() == 1);
    CHECK(startupState->registryValue == L"\"C:\\Program Files\\JiStats\\JiStats.exe\"");

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    CHECK(viewModel.preferences.startupEnabled);
    CHECK_FALSE(viewModel.preferences.startupStartInBackground);

    const DashboardPreferences storedPreferences = loadStartupPreferences(dbPath.path());
    CHECK(storedPreferences.startupEnabled);
    CHECK_FALSE(storedPreferences.startupStartInBackground);

    app.shutdown();
}

TEST_CASE("AppController preserves requested startup enable preference when enable fails", "[app][startup]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), true, true);

    auto startupState = std::make_shared<FakeStartupHooksState>();
    startupState->registryValue.clear();
    startupState->failWrite = true;
    startupState->writeError = "Enable failed";

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setStartupManagerTestHooks(makeStartupHooks(startupState));

    REQUIRE(app.init());

    REQUIRE(startupState->writeAttempts.size() == 1);
    CHECK(startupState->registryValue.empty());

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    CHECK(viewModel.preferences.startupEnabled);
    CHECK(viewModel.preferences.startupStartInBackground);

    const DashboardPreferences storedPreferences = loadStartupPreferences(dbPath.path());
    CHECK(storedPreferences.startupEnabled);
    CHECK(storedPreferences.startupStartInBackground);

    app.shutdown();
}

TEST_CASE("AppController preserves requested startup disable preference when disable fails", "[app][startup]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false);

    auto startupState = std::make_shared<FakeStartupHooksState>();
    startupState->registryValue = L"\"C:\\Program Files\\JiStats\\JiStats.exe\"";
    startupState->failWrite = true;
    startupState->writeError = "Disable failed";

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setStartupManagerTestHooks(makeStartupHooks(startupState));

    REQUIRE(app.init());

    REQUIRE(startupState->writeAttempts.size() == 1);
    CHECK(startupState->registryValue == L"\"C:\\Program Files\\JiStats\\JiStats.exe\"");

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    CHECK_FALSE(viewModel.preferences.startupEnabled);
    CHECK_FALSE(viewModel.preferences.startupStartInBackground);

    const DashboardPreferences storedPreferences = loadStartupPreferences(dbPath.path());
    CHECK_FALSE(storedPreferences.startupEnabled);
    CHECK_FALSE(storedPreferences.startupStartInBackground);

    app.shutdown();
}

TEST_CASE("AppController disables startup without a background rewrite when the Run entry is mismatched", "[app][startup]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, true);

    auto startupState = std::make_shared<FakeStartupHooksState>();
    startupState->registryValue = L"\"C:\\Program Files\\JiStats\\JiStats.exe\"";

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setStartupManagerTestHooks(makeStartupHooks(startupState));

    REQUIRE(app.init());

    REQUIRE(startupState->writeAttempts.size() == 1);
    CHECK(startupState->writeAttempts.front().empty());
    CHECK(startupState->registryValue.empty());

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    CHECK_FALSE(viewModel.preferences.startupEnabled);
    CHECK(viewModel.preferences.startupStartInBackground);

    const DashboardPreferences storedPreferences = loadStartupPreferences(dbPath.path());
    CHECK_FALSE(storedPreferences.startupEnabled);
    CHECK(storedPreferences.startupStartInBackground);

    app.shutdown();
}

TEST_CASE("AppController falls back to a visible dashboard when background tray init fails", "[app][tray]") {
    auto providerManager = std::make_shared<ProviderManager>();
    ScopedTrayTestHandler handler([](TrayController::TestOperation operation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string& error) -> std::optional<bool> {
        switch (operation) {
        case TrayController::TestOperation::CreateMessageWindow:
            return true;
        case TrayController::TestOperation::AddTrayIcon:
            error = "test seam tray init failure";
            return false;
        case TrayController::TestOperation::StopMessagePump:
            return true;
        default:
            return true;
        }
    });

    TempTestDatabase dbPath;
    AppController app;
    app.setDatabasePathForTesting(dbPath.path());
    app.setDisableTaskbarForTesting(true);
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init(true));
    CHECK(app.isDashboardVisibleForTesting());

    app.shutdown();
}

TEST_CASE("AppController tray show dashboard action does not toggle visibility off", "[app][tray]") {
    auto providerManager = std::make_shared<ProviderManager>();
    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    TempTestDatabase dbPath;
    AppController app;
    app.setDatabasePathForTesting(dbPath.path());
    app.setDisableTaskbarForTesting(true);
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init(true));
    CHECK_FALSE(app.isDashboardVisibleForTesting());

    REQUIRE(app.dispatchTrayEventForTesting(TrayController::TestEvent::MenuShowDashboard));
    CHECK(app.isDashboardVisibleForTesting());

    REQUIRE(app.dispatchTrayEventForTesting(TrayController::TestEvent::MenuShowDashboard));
    CHECK(app.isDashboardVisibleForTesting());

    app.shutdown();
}

TEST_CASE("AppController tray navigation stays responsive during a runtime refresh", "[app][tray][navigation]") {
    auto providerManager = std::make_shared<ProviderManager>();
    ScopedTrayTestHandler handler([](TrayController::TestOperation, TrayStatus, const std::string&,
                                     std::string&) -> std::optional<bool> { return true; });

    TempTestDatabase dbPath;
    AppController app;
    app.setDatabasePathForTesting(dbPath.path());
    app.setDisableTaskbarForTesting(true);
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init(true));

    std::promise<void> reachedPublication;
    auto publicationReached = reachedPublication.get_future();
    std::promise<void> releasePublication;
    auto publicationReleased = releasePublication.get_future().share();
    app.setBeforeRuntimePublicationForTesting([&reachedPublication, publicationReleased]() {
        reachedPublication.set_value();
        publicationReleased.wait();
    });

    auto refresh = std::async(std::launch::async, [&app]() { app.refreshRuntimeForTesting(); });
    const bool refreshBlocked = publicationReached.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    auto openDashboard = std::async(std::launch::async, [&app]() {
        return app.dispatchTrayEventForTesting(TrayController::TestEvent::MenuShowDashboard);
    });
    const bool trayResponsive = openDashboard.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    const bool helpOpenedDuringRefresh =
        app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::HelpViewHelp) &&
        waitForCondition([&app]() { return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Help); });

    releasePublication.set_value();
    refresh.get();
    CHECK(openDashboard.get());
    CHECK(refreshBlocked);
    CHECK(trayResponsive);
    CHECK(helpOpenedDuringRefresh);
    CHECK(app.isDashboardVisibleForTesting());
    app.shutdown();
}

TEST_CASE("AppController applies a custom Analysis edit alongside a Settings change after an older provider refresh",
          "[app][analysis][navigation]") {
    requireSqlite();
    TempTestDatabase dbPath;
    const auto editedStart = parseUtcIsoForTest("2026-04-01T00:00:00Z");
    REQUIRE(editedStart.has_value());
    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        SettingsService settings(storage);
        REQUIRE(settings.setBool("ui.taskbar_overlay_enabled", true));
        REQUIRE(settings.setString("ui.analysis_date_range_preset", "custom"));
        REQUIRE(settings.setString("ui.analysis_custom_range_start_utc", "2026-04-02T00:00:00Z"));
        REQUIRE(settings.setString("ui.analysis_custom_range_end_utc", "2026-04-05T00:00:00Z"));
    }

    ScopedTrayTestHandler tray([](TrayController::TestOperation, TrayStatus, const std::string&,
                                  std::string&) -> std::optional<bool> { return true; });
    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(std::make_shared<ProviderManager>());
    REQUIRE(app.init());

    const HWND dashboard = FindWindowW(L"JiStatsDashboardWindow", nullptr);
    REQUIRE(dashboard != nullptr);
    const HWND history = FindWindowExW(dashboard, nullptr, L"BUTTON", L"&History...");
    REQUIRE(history != nullptr);
    REQUIRE(PostMessageW(history, BM_CLICK, 0, 0));
    HWND startDate = nullptr;
    REQUIRE(waitForCondition(
        [&]() {
            startDate = GetDlgItem(FindWindowW(L"JiStatsAnalysisWindow", nullptr), 2104);
            return startDate != nullptr && IsWindowVisible(startDate) && IsWindowEnabled(startDate);
        },
        std::chrono::seconds(5)));

    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));
    HWND overlay = nullptr;
    REQUIRE(waitForCondition([&]() {
        overlay = GetDlgItem(settingsPage(FindWindowW(L"JiStatsPreferencesWindow", nullptr)), 1101);
        return overlay != nullptr;
    }));

    std::promise<void> reachedPublication;
    auto publicationReached = reachedPublication.get_future();
    std::promise<void> releasePublication;
    auto publicationReleased = releasePublication.get_future().share();
    app.setBeforeRuntimePublicationForTesting([&reachedPublication, publicationReleased]() {
        if (publicationReleased.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            reachedPublication.set_value();
            publicationReleased.wait();
        }
    });

    auto refresh = std::async(std::launch::async, [&app]() { app.refreshRuntimeForTesting(); });
    const bool refreshPaused = publicationReached.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    const bool editQueued = SetWindowTextW(startDate, L"2026-04-01") != FALSE &&
                            waitForCondition([&]() { return !IsWindowEnabled(startDate); });

    SendMessageW(overlay, BM_SETCHECK, BST_UNCHECKED, 0);
    SendMessageW(GetParent(overlay), WM_COMMAND, MAKEWPARAM(1101, BN_CLICKED), reinterpret_cast<LPARAM>(overlay));
    releasePublication.set_value();
    refresh.get();

    CHECK(refreshPaused);
    CHECK(editQueued);
    REQUIRE(waitForCondition(
        [&]() {
            const auto model = app.getDashboardViewModelForTesting();
            return !model.preferences.taskbarOverlayEnabled &&
                   model.analysis.scope.customRangeStartUtc == *editedStart && IsWindowEnabled(startDate);
        },
        std::chrono::seconds(3)));
    CHECK(app.getDashboardViewModelForTesting().analysis.scope.dateRangePreset == AnalysisDateRangePreset::Custom);
    app.shutdown();

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    SettingsService settings(storage);
    CHECK(settings.getBool("ui.taskbar_overlay_enabled") == false);
    CHECK(settings.getString("ui.analysis_custom_range_start_utc") == "2026-04-01T00:00:00Z");
}

TEST_CASE("AppController keeps Settings edits through a stale provider refresh", "[app][shell][preferences]") {
    requireSqlite();
    TempTestDatabase dbPath;
    TempTestDirectory exportDirectory("jistats-settings-draft");
    seedStartupPreferences(dbPath.path(), false, false, true, false, false, false, true, 1440,
                           exportDirectory.path().string());
    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        SettingsService settings(storage);
        REQUIRE(settings.setBool("ui.taskbar_overlay_enabled", true));
    }
    const auto reportPath = exportDirectory.path() / "usage.html";
    const auto provider = std::make_shared<ControlledQuotaProviderAdapter>(
        "openai", "OpenAI",
        makeQuotaResponse(std::time(nullptr), 20, 100, "interval", "openai_subscription_codex_local"));
    auto providers = std::make_shared<ProviderManager>();
    providers->addProvider(provider);

    ScopedTrayTestHandler tray([](TrayController::TestOperation, TrayStatus, const std::string&,
                                  std::string&) -> std::optional<bool> { return true; });
    std::promise<void> settingsDequeued;
    auto dequeued = settingsDequeued.get_future();
    std::promise<void> releaseSettings;
    auto released = releaseSettings.get_future().share();
    std::atomic<bool> firstEdit{true};
    AppController app;
    app.setAfterSettingsDequeueForTesting([&]() {
        if (firstEdit.exchange(false)) {
            settingsDequeued.set_value();
            released.wait_for(std::chrono::seconds(6));
        }
    });
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providers);
    REQUIRE(app.init());
    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));

    HWND settingsWindow = nullptr;
    HWND overlay = nullptr;
    HWND exportPath = nullptr;
    REQUIRE(waitForCondition([&]() {
        settingsWindow = FindWindowW(L"JiStatsPreferencesWindow", nullptr);
        overlay = GetDlgItem(settingsPage(settingsWindow), 1101);
        exportPath = GetDlgItem(settingsPage(settingsWindow), 1115);
        return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences) && overlay != nullptr &&
               SendMessageW(overlay, BM_GETCHECK, 0, 0) == BST_CHECKED && exportPath != nullptr &&
               IsWindowEnabled(exportPath);
    }));

    SendMessageW(overlay, BM_CLICK, 0, 0);
    const bool queued = dequeued.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    SendMessageW(exportPath, EM_SETSEL, 0, -1);
    SendMessageW(exportPath, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(reportPath.c_str()));

    // This refresh publishes the old persisted prefs while the Settings worker is paused.
    app.refreshRuntimeForTesting();
    const int callsAfterExplicitRefresh = provider->getQuotaFetchCount();
    const bool pendingChoicePreserved = !app.getDashboardViewModelForTesting().preferences.taskbarOverlayEnabled;
    // This posted selection follows the presenter's posted stale sync on the same UI thread.
    const bool selectionPosted = PostMessageW(exportPath, EM_SETSEL, 1, 2) != FALSE;
    const bool staleSyncProcessed = selectionPosted && waitForCondition([&]() {
                                        return SendMessageW(exportPath, EM_GETSEL, 0, 0) == MAKELONG(1, 2);
                                    });
    const std::wstring draftAfterRefresh = readControlText(exportPath);
    SendMessageW(settingsWindow, WM_COMMAND, MAKEWPARAM(1115, EN_KILLFOCUS), reinterpret_cast<LPARAM>(exportPath));
    releaseSettings.set_value();
    app.shutdown();

    CHECK(queued);
    CHECK(pendingChoicePreserved);
    CHECK(staleSyncProcessed);
    CHECK(draftAfterRefresh == reportPath.wstring());
    CHECK(provider->getQuotaFetchCount() == callsAfterExplicitRefresh);
    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    SettingsService settings(storage);
    CHECK(settings.getBool("ui.taskbar_overlay_enabled") == false);
    CHECK(settings.getString("reporting.scheduled_export_path") == reportPath.string());
}

TEST_CASE("AppController reports and retries a rejected Settings save while keeping tracking paused",
          "[app][shell][preferences]") {
    requireSqlite();
    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true);
    const auto provider = std::make_shared<ControlledQuotaProviderAdapter>(
        "openai", "OpenAI",
        makeQuotaResponse(std::time(nullptr), 20, 100, "interval", "openai_subscription_codex_local"));
    auto providers = std::make_shared<ProviderManager>();
    providers->addProvider(provider);
    ScopedTrayTestHandler tray([](TrayController::TestOperation, TrayStatus, const std::string&,
                                  std::string&) -> std::optional<bool> { return true; });

    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providers);
    REQUIRE(app.init());
    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    SettingsService settings(storage);
    REQUIRE(settings.remove("ui.taskbar_overlay_enabled"));
    REQUIRE(storage
                .execute("CREATE TRIGGER reject_provider_opt_out BEFORE INSERT ON settings "
                         "WHEN new.key='runtime.openai_subscription_tracking_enabled' AND new.value='false' "
                         "BEGIN SELECT RAISE(FAIL, 'settings write rejected'); END;")
                .success());

    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));
    REQUIRE(waitForCondition(
        [&app]() { return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences); }));
    REQUIRE(app.selectDashboardPreferencesTabForTesting(1));
    const HWND window = FindWindowW(L"JiStatsPreferencesWindow", nullptr);
    const HWND tracking = GetDlgItem(settingsPage(window), 1102);
    const HWND saveStatus = GetDlgItem(window, 1122);
    const HWND retry = GetDlgItem(window, 1123);
    REQUIRE(tracking != nullptr);
    REQUIRE(saveStatus != nullptr);
    REQUIRE(retry != nullptr);
    REQUIRE(SendMessageW(tracking, BM_GETCHECK, 0, 0) == BST_CHECKED);

    SendMessageW(tracking, BM_CLICK, 0, 0);
    REQUIRE(waitForCondition([&]() { return readControlText(saveStatus) == L"Could not save changes."; }));
    CHECK(IsWindowVisible(retry) != FALSE);
    CHECK(settings.getBool("runtime.openai_subscription_tracking_enabled") == true);
    CHECK_FALSE(settings.exists("ui.taskbar_overlay_enabled"));

    const int callsAfterFailure = provider->getQuotaFetchCount();
    app.refreshRuntimeForTesting();
    CHECK(provider->getQuotaFetchCount() == callsAfterFailure);
    CHECK_FALSE(provider->isEnabled());
    CHECK(SendMessageW(tracking, BM_GETCHECK, 0, 0) == BST_UNCHECKED);

    REQUIRE(storage.execute("DROP TRIGGER reject_provider_opt_out;").success());
    SendMessageW(retry, BM_CLICK, 0, 0);
    REQUIRE(waitForCondition([&]() {
        return settings.getBool("runtime.openai_subscription_tracking_enabled") == false &&
               readControlText(saveStatus).empty() && IsWindowVisible(retry) == FALSE;
    }));
    CHECK_FALSE(provider->isEnabled());
    app.shutdown();
}

TEST_CASE("AppController schedules exports only after an accepted Settings save", "[app][shell][preferences]") {
    requireSqlite();
    TempTestDatabase dbPath;
    TempTestDirectory exportDirectory("jistats-rejected-schedule");
    seedStartupPreferences(dbPath.path(), false, false, false, false, false, false, false, 1440,
                           exportDirectory.path().string());
    ScopedTrayTestHandler tray([](TrayController::TestOperation, TrayStatus, const std::string&,
                                  std::string&) -> std::optional<bool> { return true; });
    std::promise<void> firstEditDequeued;
    auto dequeued = firstEditDequeued.get_future();
    std::promise<void> releaseFirstEdit;
    auto released = releaseFirstEdit.get_future().share();
    std::atomic<bool> firstEdit{true};
    AppController app;
    app.setAfterSettingsDequeueForTesting([&]() {
        if (firstEdit.exchange(false)) {
            firstEditDequeued.set_value();
            released.wait_for(std::chrono::seconds(6));
        }
    });
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(std::make_shared<ProviderManager>());
    REQUIRE(app.init());

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    SettingsService settings(storage);
    REQUIRE(storage
                .execute("CREATE TRIGGER reject_schedule BEFORE INSERT ON settings "
                         "WHEN new.key='reporting.scheduled_export_enabled' AND new.value='true' "
                         "BEGIN SELECT RAISE(FAIL, 'schedule write rejected'); END;")
                .success());
    const auto attempts = [&]() {
        const auto result = storage.execute("SELECT COUNT(*) FROM export_runs WHERE run_kind = 'scheduled_html'");
        REQUIRE(result.success());
        return result.getInt(0, 0);
    };

    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));
    REQUIRE(waitForCondition(
        [&]() { return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences); }));
    const HWND window = FindWindowW(L"JiStatsPreferencesWindow", nullptr);
    const HWND overlay = GetDlgItem(settingsPage(window), 1101);
    const HWND schedule = GetDlgItem(settingsPage(window), 1108);
    const HWND saveStatus = GetDlgItem(window, 1122);
    const HWND retry = GetDlgItem(window, 1123);
    REQUIRE(overlay != nullptr);
    REQUIRE(schedule != nullptr);
    REQUIRE(saveStatus != nullptr);
    REQUIRE(retry != nullptr);

    SendMessageW(overlay, BM_CLICK, 0, 0);
    const bool paused = dequeued.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    SendMessageW(schedule, BM_CLICK, 0, 0);
    releaseFirstEdit.set_value();

    CHECK(paused);
    REQUIRE(waitForCondition([&]() { return readControlText(saveStatus) == L"Could not save changes."; },
                             std::chrono::seconds(5)));
    CHECK(settings.getBool("reporting.scheduled_export_enabled") == false);
    CHECK(attempts() == 0);
    CHECK(std::filesystem::is_empty(exportDirectory.path()));

    REQUIRE(storage.execute("DROP TRIGGER reject_schedule;").success());
    SendMessageW(retry, BM_CLICK, 0, 0);
    REQUIRE(waitForCondition([&]() { return attempts() > 0; }, std::chrono::seconds(5)));
    CHECK(settings.getBool("reporting.scheduled_export_enabled") == true);
    CHECK_FALSE(std::filesystem::is_empty(exportDirectory.path()));
    app.shutdown();
}

TEST_CASE("AppController restores quota after queued provider tracking is turned off and back on",
          "[app][shell][preferences]") {
    requireSqlite();
    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true);
    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        SettingsService settings(storage);
        REQUIRE(settings.setBool("ui.taskbar_overlay_enabled", true));
    }
    auto providers = makeProviderManager({makeCurrentQuotaProvider("openai", "OpenAI", 20, 100, std::time(nullptr))});
    ScopedTrayTestHandler tray([](TrayController::TestOperation, TrayStatus, const std::string&,
                                  std::string&) -> std::optional<bool> { return true; });
    std::promise<void> settingsDequeued;
    auto dequeued = settingsDequeued.get_future();
    std::promise<void> releaseSettings;
    auto released = releaseSettings.get_future().share();
    std::atomic<bool> firstEdit{true};
    AppController app;
    app.setAfterSettingsDequeueForTesting([&]() {
        if (firstEdit.exchange(false)) {
            settingsDequeued.set_value();
            released.wait_for(std::chrono::seconds(6));
        }
    });
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providers);
    REQUIRE(app.init());
    const auto showsOpenAI = [&]() {
        const auto view = app.getDashboardViewModelForTesting();
        return std::any_of(view.providers.begin(), view.providers.end(), [](const auto& provider) {
            return provider.providerKey == "openai" && !provider.quotas.empty();
        });
    };
    REQUIRE(showsOpenAI());
    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));

    HWND settings = nullptr;
    HWND overlay = nullptr;
    HWND tracking = nullptr;
    REQUIRE(waitForCondition([&]() {
        settings = FindWindowW(L"JiStatsPreferencesWindow", nullptr);
        overlay = GetDlgItem(settingsPage(settings), 1101);
        tracking = GetDlgItem(settingsPage(settings), 1102);
        return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences) && overlay != nullptr &&
               SendMessageW(overlay, BM_GETCHECK, 0, 0) == BST_CHECKED && tracking != nullptr &&
               SendMessageW(tracking, BM_GETCHECK, 0, 0) == BST_CHECKED;
    }));

    SendMessageW(overlay, BM_CLICK, 0, 0);
    const bool queued = dequeued.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    const bool switchedToProviderTab = app.selectDashboardPreferencesTabForTesting(1);
    const bool trackingVisible = waitForCondition([&]() { return IsWindowVisible(tracking) != FALSE; });
    SendMessageW(tracking, BM_CLICK, 0, 0);
    app.refreshRuntimeForTesting();
    const bool removedDuringOptOut = !showsOpenAI();
    SendMessageW(tracking, BM_CLICK, 0, 0);
    const bool requestedReenable = app.getDashboardViewModelForTesting().preferences.openaiSubscriptionTrackingEnabled;
    releaseSettings.set_value();

    CHECK(queued);
    CHECK(switchedToProviderTab);
    CHECK(trackingVisible);
    CHECK(removedDuringOptOut);
    CHECK(requestedReenable);
    CHECK(waitForCondition(showsOpenAI, std::chrono::seconds(5)));
    app.shutdown();
}

TEST_CASE("AppController skips new quota requests after Settings dequeues an opt-out", "[app][runtime][polling]") {
    requireSqlite();
    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true, false, true);
    TempTestDirectory emptyProviderHome("jistats-opt-out-provider-home");
    ScopedEnvironmentVariable codexHome("CODEX_HOME", emptyProviderHome.path().string());
    ScopedEnvironmentVariable claudeHome("CLAUDE_CONFIG_DIR", emptyProviderHome.path().string());

    const auto now = std::time(nullptr);
    std::promise<void> releaseFirst;
    auto first = std::make_shared<ControlledQuotaProviderAdapter>(
        "claude_code", "Claude Code", makeQuotaResponse(now, 0, 100, "local", "claude_code_local"),
        releaseFirst.get_future().share(), 2);
    auto openai = std::make_shared<ControlledQuotaProviderAdapter>(
        "openai", "OpenAI", makeQuotaResponse(now, 20, 100, "interval", "openai_subscription_codex_local"));
    auto providers = std::make_shared<ProviderManager>();
    providers->addProvider(first);
    providers->addProvider(openai);

    ScopedTrayTestHandler tray([](TrayController::TestOperation, TrayStatus, const std::string&,
                                  std::string&) -> std::optional<bool> { return true; });
    std::promise<void> settingsDequeued;
    auto dequeued = settingsDequeued.get_future();
    std::promise<void> releaseSettings;
    auto settingsReleased = releaseSettings.get_future();
    AppController app;
    app.setAfterSettingsDequeueForTesting([&]() {
        settingsDequeued.set_value();
        settingsReleased.wait_for(std::chrono::seconds(15));
    });
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providers);
    REQUIRE(app.init());
    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));

    HWND checkbox = nullptr;
    REQUIRE(waitForCondition([&]() {
        checkbox = GetDlgItem(settingsPage(FindWindowW(L"JiStatsPreferencesWindow", nullptr)), 1102);
        return checkbox != nullptr && SendMessageW(checkbox, BM_GETCHECK, 0, 0) == BST_CHECKED;
    }));
    const int fetchedBeforeOptOut = openai->getQuotaFetchCount();
    REQUIRE(fetchedBeforeOptOut > 0);

    auto underway = std::async(std::launch::async, [&]() { app.refreshRuntimeForTesting(); });
    const bool heldBeforeOpenAI =
        waitForCondition([&]() { return first->getQuotaFetchCount() > first->getCompletedQuotaFetchCount(); });

    SendMessageW(checkbox, BM_SETCHECK, BST_UNCHECKED, 0);
    SendMessageW(GetParent(checkbox), WM_COMMAND, MAKEWPARAM(1102, BN_CLICKED), reinterpret_cast<LPARAM>(checkbox));
    const bool optOutDequeued = dequeued.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    auto competing = std::async(std::launch::async, [&]() { app.refreshRuntimeForTesting(); });
    releaseFirst.set_value();
    underway.get();
    competing.get();

    // Both refreshes finished while the opt-out was active and the old setting was still persisted.
    const int fetchedBeforeSettingsSave = openai->getQuotaFetchCount();
    StorageService storage;
    const bool opened = storage.init(dbPath.path());
    SettingsService settings(storage);
    const auto optedInBeforeSettingsSave =
        opened ? settings.getBool("runtime.openai_subscription_tracking_enabled") : std::nullopt;
    releaseSettings.set_value();
    app.shutdown();

    CHECK(heldBeforeOpenAI);
    CHECK(optOutDequeued);
    CHECK(fetchedBeforeSettingsSave == fetchedBeforeOptOut);
    CHECK(optedInBeforeSettingsSave == true);
    REQUIRE(opened);
    CHECK(settings.getBool("runtime.openai_subscription_tracking_enabled") == false);
}

TEST_CASE("An opt-out during a direct Codex read discards the pending result", "[app][polling][inflight_quota]") {
    requireSqlite();
    TempTestDatabase db;
    seedStartupPreferences(db.path(), false, false, true);
    TempTestDirectory home("codex-inflight");
    ScopedEnvironmentVariable codexHome("CODEX_HOME", home.path().string());
    const auto now = std::time(nullptr);
    std::promise<void> release;
    auto adapter = std::make_shared<ControlledQuotaProviderAdapter>(
        "openai", "OpenAI", makeQuotaResponse(now, 23, 100, "interval", "openai_subscription_codex_account"),
        release.get_future().share());
    adapter->setDirectQuotaApiConfigured(true);
    auto manager = std::make_shared<ProviderManager>();
    manager->addProvider(adapter);
    ScopedTrayTestHandler tray([](TrayController::TestOperation, TrayStatus, const std::string&,
                                  std::string&) -> std::optional<bool> { return true; });
    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(db.path());
    app.setProviderManagerForTesting(manager);
    REQUIRE(app.init());
    REQUIRE(waitForCondition([&] { return adapter->getQuotaFetchCount() == 1; }));
    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));
    HWND checkbox = nullptr;
    REQUIRE(waitForCondition([&] {
        checkbox = GetDlgItem(settingsPage(FindWindowW(L"JiStatsPreferencesWindow", nullptr)), 1102);
        return checkbox && SendMessageW(checkbox, BM_GETCHECK, 0, 0) == BST_CHECKED;
    }));
    REQUIRE(app.selectDashboardPreferencesTabForTesting(1));
    REQUIRE(waitForCondition([&] { return IsWindowVisible(checkbox) && IsWindowEnabled(checkbox); }));
    // A real click queues the edit synchronously, even while the refresh holds the runtime lock.
    SendMessageW(checkbox, BM_CLICK, 0, 0);
    const bool disabled = !app.getDashboardViewModelForTesting().preferences.openaiSubscriptionTrackingEnabled;
    const bool blocked = adapter->getCompletedQuotaFetchCount() == 0;
    release.set_value();
    REQUIRE(disabled);
    REQUIRE(blocked);
    StorageService storage;
    REQUIRE(storage.init(db.path()));
    REQUIRE(waitForCondition(
        [&] { return SettingsService(storage).getBool("runtime.openai_subscription_tracking_enabled") == false; },
        std::chrono::seconds(5)));
    app.shutdown();
    const auto rows = storage.execute("SELECT COUNT(*) FROM quota_snapshots");
    REQUIRE(rows.success());
    CHECK(rows.getInt(0, 0) == 0);
}

TEST_CASE("AppController dashboard shell menu opens settings help and about windows", "[app][shell]") {
    auto providerManager = std::make_shared<ProviderManager>();
    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    TempTestDatabase dbPath;
    AppController app;
    app.setDatabasePathForTesting(dbPath.path());
    app.setDisableTaskbarForTesting(true);
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());

    REQUIRE(app.dispatchTrayEventForTesting(TrayController::TestEvent::MenuPreferences));
    REQUIRE(waitForCondition([&app]() {
        return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences);
    }));

    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::HelpViewHelp));
    REQUIRE(waitForCondition([&app]() {
        return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Help);
    }));

    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::HelpAbout));
    REQUIRE(waitForCondition([&app]() {
        return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::About);
    }));

    app.shutdown();
}

TEST_CASE("AppController imports OpenAI export history from the dashboard shell", "[app][shell][openai]") {
    requireSqlite();

    TempTestDatabase dbPath;
    auto providerManager = std::make_shared<ProviderManager>();
    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setOpenAIImportPathForTesting(kOpenAIExportFixturePath.string());

    REQUIRE(app.init());
    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileImportOpenAI));

    REQUIRE(waitForCondition([&app]() {
        const std::string status = app.getDashboardStatusTextForTesting();
        return status.find("OpenAI export import completed") != std::string::npos;
    }));

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));

    const QueryResult providerResult = storage.execute(
        "SELECT id FROM providers WHERE provider_key = ? LIMIT 1;",
        {"openai"});
    REQUIRE(providerResult.success());
    REQUIRE(providerResult.rowCount() == 1);
    const int providerId = providerResult.getInt(0, 0);

    const QueryResult accountResult = storage.execute(
        "SELECT id FROM accounts WHERE provider_id = ? AND account_key = ? LIMIT 1;",
        {
            std::to_string(providerId),
            "imported-history:openai_subscription_export_import"
        });
    REQUIRE(accountResult.success());
    REQUIRE(accountResult.rowCount() == 1);
    const int accountId = accountResult.getInt(0, 0);

    const auto syncState = storage.getSyncState(providerId, accountId, OpenAIExportImport::kSyncKind);
    REQUIRE(syncState.has_value());
    CHECK(syncState->cursorValue.find("\"artifact_name\":\"chatgpt-export-redacted\"") != std::string::npos);
    CHECK(syncState->cursorValue.find(OpenAIExportImport::kProviderSurface) != std::string::npos);
    CHECK(syncState->cursorValue.find("\"source_type\":\"chatgpt_export\"") != std::string::npos);

    const auto events = storage.getActivityEvents(providerId, accountId, 0, std::time(nullptr) + 1);
    REQUIRE(events.size() == 3);
    for (const auto& event : events) {
        CHECK(event.activity.providerSurface == OpenAIExportImport::kProviderSurface);
        CHECK(event.activity.sourceType == "imported");
    }

    storage.close();
    app.shutdown();
}

TEST_CASE("AppController About dialog reflects the current about-content contract", "[app][shell]") {
    auto providerManager = std::make_shared<ProviderManager>();
    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    TempTestDatabase dbPath;
    AppController app;
    app.setDatabasePathForTesting(dbPath.path());
    app.setDisableTaskbarForTesting(true);
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());
    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::HelpAbout));
    REQUIRE(waitForCondition([&app]() {
        return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::About);
    }));

    const std::string aboutBody =
        app.getDashboardShellDialogBodyTextForTesting(DashboardShellDialog::About);
    CHECK(aboutBody.find("Version:") != std::string::npos);
    CHECK(aboutBody.find("subscription limits") != std::string::npos);
    CHECK(aboutBody.find("Settings") != std::string::npos);
    CHECK(aboutBody.find("Early implementation") == std::string::npos);
    CHECK(aboutBody.find("License:") != std::string::npos);
    CHECK(aboutBody.find("Primary goal:") == std::string::npos);
    CHECK(aboutBody.find("Platform:") == std::string::npos);
    CHECK(aboutBody.find("Stack:") == std::string::npos);
    CHECK(aboutBody.find("Storage:") == std::string::npos);
    CHECK(aboutBody.find("Secret storage:") == std::string::npos);
    CHECK(aboutBody.find("Local docs:") == std::string::npos);
    CHECK(aboutBody.find("AGENTS.md") == std::string::npos);
    CHECK(aboutBody.find("docs/plan.md") == std::string::npos);
    CHECK(aboutBody.find("docs/progress.md") == std::string::npos);
    CHECK(aboutBody.find("LICENSE") != std::string::npos);
    CHECK(aboutBody.find("THIRD_PARTY_NOTICES.md") != std::string::npos);

    app.shutdown();
}

TEST_CASE("AppController dashboard File Exit command requests shutdown with shell dialogs open", "[app][shell]") {
    auto providerManager = std::make_shared<ProviderManager>();
    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    TempTestDatabase dbPath;
    AppController app;
    app.setDatabasePathForTesting(dbPath.path());
    app.setDisableTaskbarForTesting(true);
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());
    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::HelpViewHelp));
    REQUIRE(waitForCondition([&app]() {
        return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Help);
    }));
    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::HelpAbout));
    REQUIRE(waitForCondition([&app]() {
        return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::About);
    }));

    auto runFuture = std::async(std::launch::async, [&app]() {
        return app.run();
    });

    REQUIRE(waitForCondition([&app]() {
        return app.getState() == "ui-active";
    }));

    auto exitFuture = std::async(std::launch::async, [&app]() {
        return app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileExit);
    });

    CHECK(exitFuture.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    REQUIRE(exitFuture.get());

    CHECK(runFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(runFuture.get() == 0);
    CHECK_FALSE(app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Help));
    CHECK_FALSE(app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::About));

    app.shutdown();
}

TEST_CASE("AppController saves MiniMax credentials from the settings shell and persists only metadata", "[app][shell][minimax]") {
    TempTestDatabase dbPath;
    auto backend = makeFakeCredentialBackend();
    auto store = std::make_shared<WindowsCredentialStore>(backend);
    auto providerManager = std::make_shared<ProviderManager>();
    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setMiniMaxCredentialStoreForTesting(store);

    REQUIRE(app.init());
    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));
    REQUIRE(waitForCondition([&app]() {
        return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences);
    }));

    DashboardMiniMaxCredentialRequest request;
    request.action = DashboardMiniMaxCredentialAction::Save;
    request.planKey = "coding_plan";
    request.accountDisplayName = "Work Coding Plan";
    request.secret = "sk-cp-shell-save";
    REQUIRE(app.submitMiniMaxCredentialActionForTesting(request));
    REQUIRE(waitForCondition([&app]() {
        const auto summary = findMiniMaxSummary(app.getDashboardViewModelForTesting(), "coding_plan");
        return summary.has_value() &&
            summary->hasPersistedProfile &&
            summary->accountDisplayName == "Work Coding Plan";
    }));

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    const auto summary = findMiniMaxSummary(viewModel, "coding_plan");
    REQUIRE(summary.has_value());
    CHECK(summary->validationState == "pending");
    CHECK(summary->accountDisplayName == "Work Coding Plan");
    CHECK(summary->secretRef == "JiStats/minimax/subscription/coding_plan/coding_plan.default");
    CHECK(summary->lastValidationError.empty());
    REQUIRE(backend->peek(summary->secretRef).has_value());
    CHECK(backend->peek(summary->secretRef).value() == "sk-cp-shell-save");

    if (sqliteAvailable()) {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        const auto accountResult = storage.execute(
            "SELECT display_name FROM accounts WHERE account_key = ? LIMIT 1;",
            {"coding_plan.default"});
        REQUIRE(accountResult.success());
        REQUIRE(accountResult.rowCount() == 1);
        CHECK(accountResult.getString(0, 0) == "Work Coding Plan");

        const auto profileResult = storage.execute(
            "SELECT secret_ref, credential_type FROM credential_profiles WHERE profile_name = ? LIMIT 1;",
            {"MiniMax Coding Plan"});
        REQUIRE(profileResult.success());
        REQUIRE(profileResult.rowCount() == 1);
        CHECK(profileResult.getString(0, 0) == "JiStats/minimax/subscription/coding_plan/coding_plan.default");
        CHECK(profileResult.getString(0, 1) == "subscription_key");
        storage.close();
    }

    app.shutdown();
}

TEST_CASE("AppController updates an existing MiniMax credential profile from the settings shell", "[app][shell][minimax]") {
    TempTestDatabase dbPath;
    auto backend = makeFakeCredentialBackend();
    auto store = std::make_shared<WindowsCredentialStore>(backend);
    auto providerManager = std::make_shared<ProviderManager>();
    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setMiniMaxCredentialStoreForTesting(store);
    REQUIRE(app.init());
    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));
    REQUIRE(waitForCondition([&app]() {
        return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences);
    }));

    DashboardMiniMaxCredentialRequest request;
    request.action = DashboardMiniMaxCredentialAction::Save;
    request.planKey = "coding_plan";
    request.accountDisplayName = "Work Coding Plan";
    request.secret = "sk-cp-shell-save";
    REQUIRE(app.submitMiniMaxCredentialActionForTesting(request));
    REQUIRE(waitForCondition([&app]() {
        const auto summary = findMiniMaxSummary(app.getDashboardViewModelForTesting(), "coding_plan");
        return summary.has_value() && summary->accountDisplayName == "Work Coding Plan" &&
               app.getDashboardStatusTextForTesting() == "Stored MiniMax Coding Plan credential.";
    }, std::chrono::milliseconds(4000)));

    request.accountDisplayName = "Renamed Coding Plan";
    request.secret = "sk-cp-updated";
    REQUIRE(app.submitMiniMaxCredentialActionForTesting(request));
    REQUIRE(waitForCondition([&app]() {
        const auto summary = findMiniMaxSummary(app.getDashboardViewModelForTesting(), "coding_plan");
        return summary.has_value() && summary->accountDisplayName == "Renamed Coding Plan";
    }, std::chrono::milliseconds(4000)));

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    const auto summary = findMiniMaxSummary(viewModel, "coding_plan");
    REQUIRE(summary.has_value());
    CHECK(summary->validationState == "pending");
    REQUIRE(backend->peek(summary->secretRef).has_value());
    CHECK(backend->peek(summary->secretRef).value() == "sk-cp-updated");

    if (sqliteAvailable()) {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        const auto accountResult = storage.execute(
            "SELECT display_name FROM accounts WHERE account_key = ? LIMIT 1;",
            {"coding_plan.default"});
        REQUIRE(accountResult.success());
        REQUIRE(accountResult.rowCount() == 1);
        CHECK(accountResult.getString(0, 0) == "Renamed Coding Plan");
        storage.close();
    }

    app.shutdown();
}

TEST_CASE("AppController shows the accepted MiniMax account name after saving a blank draft", "[app][shell][minimax]") {
    requireSqlite();
    TempTestDatabase dbPath;
    seedMiniMaxCredentialMetadata(dbPath.path(), "coding_plan", "Retained Coding Plan");
    auto store = std::make_shared<WindowsCredentialStore>(makeFakeCredentialBackend());
    ScopedTrayTestHandler tray([](TrayController::TestOperation, TrayStatus, const std::string&,
                                  std::string&) -> std::optional<bool> { return true; });

    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(std::make_shared<ProviderManager>());
    app.setMiniMaxCredentialStoreForTesting(store);
    REQUIRE(app.init());
    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));
    REQUIRE(waitForCondition(
        [&app]() { return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences); }));
    REQUIRE(app.selectDashboardPreferencesTabForTesting(2));
    const HWND window = FindWindowW(L"JiStatsPreferencesWindow", nullptr);
    const HWND name = GetDlgItem(settingsPage(window), 1111);
    const HWND secret = GetDlgItem(settingsPage(window), 1112);
    const HWND save = GetDlgItem(settingsPage(window), 1113);
    REQUIRE(name != nullptr);
    REQUIRE(secret != nullptr);
    REQUIRE(save != nullptr);
    REQUIRE(readControlText(name) == L"Retained Coding Plan");
    SendMessageW(name, EM_SETSEL, 0, -1);
    SendMessageW(name, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L""));
    REQUIRE(readControlText(name).empty());
    REQUIRE(SendMessageW(name, EM_GETMODIFY, 0, 0) != FALSE);
    REQUIRE(SetWindowTextW(secret, L"sk-cp-test"));
    SendMessageW(save, BM_CLICK, 0, 0);

    REQUIRE(waitForCondition([&]() { return readControlText(name) == L"Retained Coding Plan"; }));
    CHECK(SendMessageW(name, EM_GETMODIFY, 0, 0) == FALSE);
    app.shutdown();
}

TEST_CASE("AppController restores the last completed MiniMax validation after restart", "[app][shell][minimax]") {
    requireSqlite();
    const std::string expectedState = GENERATE("invalid", "unreachable", "valid");
    CAPTURE(expectedState);
    TempTestDatabase dbPath;
    auto backend = makeFakeCredentialBackend();
    auto store = std::make_shared<WindowsCredentialStore>(backend);
    auto providerManager = std::make_shared<ProviderManager>();
    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setMiniMaxCredentialStoreForTesting(store);
    std::string expectedStoredError;
    if (expectedState == "invalid") {
        app.setMiniMaxValidationResponseForTesting(false, 403, "", "forbidden");
        expectedStoredError = "MiniMax subscription key rejected";
    } else if (expectedState == "unreachable") {
        app.setMiniMaxValidationResponseForTesting(false, 0, "", "Synthetic private transport detail");
        expectedStoredError = "Could not reach MiniMax to validate this credential";
    } else {
        app.setMiniMaxValidationResponseForTesting(true, 200, R"({"base_resp":{"status_code":0}})", "");
    }
    REQUIRE(app.init());
    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));
    REQUIRE(waitForCondition([&app]() {
        return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences);
    }));

    DashboardMiniMaxCredentialRequest save;
    save.action = DashboardMiniMaxCredentialAction::Save;
    save.planKey = "token_plan";
    save.accountDisplayName = "Token Plan";
    save.secret = "sk-tp-shell-save";
    REQUIRE(app.submitMiniMaxCredentialActionForTesting(save));
    REQUIRE(waitForCondition([&app]() {
        const auto summary = findMiniMaxSummary(app.getDashboardViewModelForTesting(), "token_plan");
        // The profile can be published before the presenter processes Save completion.
        return summary.has_value() && summary->hasPersistedProfile &&
               app.getDashboardStatusTextForTesting() == "Stored MiniMax Token Plan credential.";
    }));

    DashboardMiniMaxCredentialRequest validate;
    validate.action = DashboardMiniMaxCredentialAction::Validate;
    validate.planKey = "token_plan";
    REQUIRE(app.submitMiniMaxCredentialActionForTesting(validate));
    REQUIRE(waitForCondition(
        [&app, &expectedState]() {
            return app.getMiniMaxValidationStateForTesting("token_plan") == std::optional<std::string>(expectedState);
        },
        std::chrono::milliseconds(4000)));

    app.refreshRuntimeForTesting();

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    const auto summary = findMiniMaxSummary(viewModel, "token_plan");
    REQUIRE(summary.has_value());
    CHECK(summary->validationState == expectedState);
    if (expectedState == "invalid") {
        CHECK(summary->lastValidationError == "MiniMax subscription key rejected");
    }
    CHECK(summary->lastValidatedAtLabel.find("UTC") != std::string::npos);
    app.shutdown();

    AppController restarted;
    restarted.setDisableTaskbarForTesting(true);
    restarted.setDatabasePathForTesting(dbPath.path());
    restarted.setProviderManagerForTesting(std::make_shared<ProviderManager>());
    restarted.setMiniMaxCredentialStoreForTesting(store);
    REQUIRE(restarted.init());
    const auto restored = findMiniMaxSummary(restarted.getDashboardViewModelForTesting(), "token_plan");
    REQUIRE(restored.has_value());
    CHECK(restored->hasPersistedProfile);
    CHECK(restored->validationState == expectedState);
    CHECK(restored->lastValidationError == expectedStoredError);
    CHECK(restored->lastValidatedAtLabel == summary->lastValidatedAtLabel);

    if (expectedState == "invalid") {
        REQUIRE(restarted.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));
        REQUIRE(waitForCondition([&restarted]() {
            return restarted.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences);
        }));
        save.secret = "sk-tp-replacement";
        REQUIRE(restarted.submitMiniMaxCredentialActionForTesting(save));
        REQUIRE(waitForCondition([&restarted]() {
            return restarted.getDashboardStatusTextForTesting() == "Stored MiniMax Token Plan credential.";
        }));
    }
    restarted.shutdown();

    if (expectedState == "invalid") {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        const auto record = storage.execute("SELECT validation_state, last_validation_error, "
                                            "last_validated_at_utc IS NULL FROM credential_profiles;");
        REQUIRE(record.success());
        REQUIRE(record.rowCount() == 1);
        CHECK(record.getString(0, 0) == "unknown");
        CHECK(record.getString(0, 1).empty());
        CHECK(record.getBool(0, 2));
    }
}

TEST_CASE("AppController restores validation only for the MiniMax key that was checked", "[app][shell][minimax]") {
    requireSqlite();
    const auto action = GENERATE(DashboardMiniMaxCredentialAction::Save, DashboardMiniMaxCredentialAction::Validate);
    const std::string failure = GENERATE("clear", "metadata", "shared rollback", "reject key", "key changed");
    CAPTURE(static_cast<int>(action), failure);
    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false);
    seedMiniMaxCredentialMetadata(dbPath.path(), "token_plan", "Original Token Plan");
    StorageService seed;
    REQUIRE(seed.init(dbPath.path()));
    REQUIRE(seed.execute("UPDATE credential_profiles SET validation_state = 'invalid', "
                         "last_validation_error = 'MiniMax subscription key rejected';")
                .success());
    // The rename trigger affects only the final save. Clearing validation leaves the account name alone.
    REQUIRE(seed.execute(failure == "clear" ? R"sql(
        CREATE TRIGGER reject_profile_invalidation BEFORE UPDATE ON credential_profiles
        BEGIN SELECT RAISE(ABORT, 'Fixture rejects credential invalidation'); END;
    )sql"
                                            : R"sql(
        CREATE TRIGGER reject_profile_rename BEFORE UPDATE OF display_name ON accounts
        WHEN NEW.display_name = 'Renamed Token Plan'
        BEGIN SELECT RAISE(ABORT, 'Fixture rejects credential metadata update'); END;
    )sql")
                .success());
    seed.close();

    const std::string target = "JiStats/minimax/subscription/token_plan/token_plan.default";
    auto backend = makeFakeCredentialBackend();
    auto store = std::make_shared<WindowsCredentialStore>(backend);
    REQUIRE(store->writeGenericCredential({target, "sk-tp-original", "MiniMax Token Plan", ""}));
    if (failure == "reject key") {
        backend->writeFailure = FakeWindowsCredentialBackend::WriteFailure::Reject;
    } else if (failure == "key changed") {
        backend->writeFailure = FakeWindowsCredentialBackend::WriteFailure::AfterWrite;
    }

    AppController app;
    app.setHeadlessForTesting(true);
    app.setRuntimeWorkersEnabledForTesting(failure != "shared rollback");
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(std::make_shared<ProviderManager>());
    app.setMiniMaxCredentialStoreForTesting(store);
    REQUIRE(app.init());
    const auto original = findMiniMaxSummary(app.getDashboardViewModelForTesting(), "token_plan");
    REQUIRE(original.has_value());
    REQUIRE(original->validationState == "invalid");
    REQUIRE_FALSE(original->lastValidatedAtLabel.empty());

    DashboardMiniMaxCredentialRequest request;
    request.action = action;
    request.planKey = "token_plan";
    request.accountDisplayName = "Renamed Token Plan";
    request.secret = "sk-tp-new-unchecked";
    if (failure == "shared rollback") {
        bool cleared = false;
        app.setAfterMiniMaxValidationClearForTesting([&cleared]() { cleared = true; });
        CHECK(app.submitMiniMaxCredentialActionWithStorageRollbackForTesting(request) == std::optional<bool>(false));
        CHECK(cleared);
        app.setAfterMiniMaxValidationClearForTesting({});
    } else {
        CHECK_FALSE(app.submitMiniMaxCredentialActionForTesting(request));
    }
    const bool originalKeyRemains = failure == "clear" || failure == "reject key";
    CHECK(backend->peek(target) ==
          std::optional<std::string>(originalKeyRemains ? "sk-tp-original" : "sk-tp-new-unchecked"));
    app.shutdown();

    AppController restarted;
    restarted.setHeadlessForTesting(true);
    restarted.setDatabasePathForTesting(dbPath.path());
    restarted.setProviderManagerForTesting(std::make_shared<ProviderManager>());
    restarted.setMiniMaxCredentialStoreForTesting(store);
    REQUIRE(restarted.init());
    const auto restored = findMiniMaxSummary(restarted.getDashboardViewModelForTesting(), "token_plan");
    REQUIRE(restored.has_value());
    CHECK(restored->hasPersistedProfile);
    CHECK(restored->accountDisplayName == "Original Token Plan");
    CHECK(restored->validationState == (originalKeyRemains ? "invalid" : "unknown"));
    CHECK(restored->lastValidatedAtLabel == (originalKeyRemains ? original->lastValidatedAtLabel : ""));
    CHECK(restored->lastValidationError == (originalKeyRemains ? original->lastValidationError : ""));
    restarted.shutdown();
}

TEST_CASE("AppController coordinates MiniMax credential changes across instances", "[app][minimax]") {
    requireSqlite();
    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false);
    const auto now = std::time(nullptr);
    seedRuntimeState(dbPath.path(), now, now);
    seedMiniMaxCredentialMetadata(dbPath.path(), "token_plan", "Original Token Plan");

    StorageService check;
    REQUIRE(check.init(dbPath.path()));
    REQUIRE(SettingsService(check).setString("retention.last_run_utc", toUtcIso(now)));
    REQUIRE(check.execute("UPDATE credential_profiles SET validation_state = 'valid';").success());
    check.close();

    const std::string target = "JiStats/minimax/subscription/token_plan/token_plan.default";
    auto backend = makeFakeCredentialBackend();
    auto store = std::make_shared<WindowsCredentialStore>(backend);
    REQUIRE(store->writeGenericCredential({target, "sk-tp-original", "MiniMax Token Plan", ""}));

    AppController first;
    AppController peer;
    for (auto* controller : {&first, &peer}) {
        controller->setHeadlessForTesting(true);
        controller->setDatabasePathForTesting(dbPath.path());
        controller->setProviderManagerForTesting(std::make_shared<ProviderManager>());
        controller->setMiniMaxCredentialStoreForTesting(store);
        REQUIRE(controller->init());
    }

    DashboardMiniMaxCredentialRequest replacement;
    replacement.action = DashboardMiniMaxCredentialAction::Save;
    replacement.planKey = "token_plan";
    replacement.secret = "sk-tp-peer";

    SECTION("A peer cannot replace the key after the clear and before a rejected write") {
        auto rejected = replacement;
        rejected.secret = "sk-tp-rejected";
        std::promise<void> cleared;
        std::promise<void> release;
        auto clearedResult = cleared.get_future();
        auto released = release.get_future();
        first.setAfterMiniMaxValidationClearForTesting([&]() {
            cleared.set_value();
            released.wait();
        });
        auto firstResult =
            std::async(std::launch::async, [&]() { return first.submitMiniMaxCredentialActionForTesting(rejected); });

        const bool firstCleared = clearedResult.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        const bool peerSavedWhileCleared = firstCleared && peer.submitMiniMaxCredentialActionForTesting(replacement);
        backend->writeFailure = FakeWindowsCredentialBackend::WriteFailure::Reject;
        release.set_value();
        CHECK_FALSE(firstResult.get());
        REQUIRE(firstCleared);
        CHECK_FALSE(peerSavedWhileCleared);
        CHECK(backend->peek(target) == std::optional<std::string>("sk-tp-original"));
        REQUIRE(check.init(dbPath.path()));
        const auto restored = check.execute("SELECT validation_state FROM credential_profiles;");
        REQUIRE(restored.success());
        CHECK(restored.getString(0, 0) == "valid");
        check.close();

        backend->writeFailure = FakeWindowsCredentialBackend::WriteFailure::None;
        REQUIRE(peer.submitMiniMaxCredentialActionForTesting(replacement));
    }

    SECTION("A late validation cannot publish after a peer replaces the key") {
        std::promise<void> release;
        first.setMiniMaxValidationReleaseForTesting(release.get_future().share());
        first.setMiniMaxValidationResponseForTesting(false, 403, "", "forbidden");

        DashboardMiniMaxCredentialRequest validate;
        validate.action = DashboardMiniMaxCredentialAction::Validate;
        validate.planKey = "token_plan";
        REQUIRE(first.submitMiniMaxCredentialActionForTesting(validate));
        const bool peerSaved = peer.submitMiniMaxCredentialActionForTesting(replacement);
        release.set_value();
        first.waitForMiniMaxValidationForTesting();
        REQUIRE(peerSaved);
    }

    SECTION("A busy profile shows why the validation needs to be retried") {
        std::promise<void> releaseValidation;
        first.setMiniMaxValidationReleaseForTesting(releaseValidation.get_future().share());
        first.setMiniMaxValidationResponseForTesting(false, 403, "", "forbidden");
        DashboardMiniMaxCredentialRequest validate;
        validate.action = DashboardMiniMaxCredentialAction::Validate;
        validate.planKey = "token_plan";
        REQUIRE(first.submitMiniMaxCredentialActionForTesting(validate));

        std::promise<void> peerCleared;
        std::promise<void> releasePeer;
        auto cleared = peerCleared.get_future();
        auto released = releasePeer.get_future();
        peer.setAfterMiniMaxValidationClearForTesting([&]() {
            peerCleared.set_value();
            released.wait();
        });
        backend->writeFailure = FakeWindowsCredentialBackend::WriteFailure::Reject;
        auto peerResult =
            std::async(std::launch::async, [&]() { return peer.submitMiniMaxCredentialActionForTesting(replacement); });

        const bool peerHeldLock = cleared.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        releaseValidation.set_value();
        first.waitForMiniMaxValidationForTesting();
        const auto retry = findMiniMaxSummary(first.getDashboardViewModelForTesting(), "token_plan");
        releasePeer.set_value();
        CHECK_FALSE(peerResult.get());
        REQUIRE(peerHeldLock);
        REQUIRE(retry.has_value());
        CHECK(retry->validationState == "unreachable");
        CHECK(retry->lastValidatedAtLabel.empty());
        CHECK(retry->lastValidationError == "Profile busy. Retry validation.");

        REQUIRE(check.init(dbPath.path()));
        const auto stored = check.execute("SELECT validation_state FROM credential_profiles;");
        REQUIRE(stored.success());
        CHECK(stored.getString(0, 0) == "valid");
        check.close();
        peer.setAfterMiniMaxValidationClearForTesting({});
        backend->writeFailure = FakeWindowsCredentialBackend::WriteFailure::None;
        REQUIRE(peer.submitMiniMaxCredentialActionForTesting(replacement));
    }

    first.shutdown();
    peer.shutdown();
    CHECK(backend->peek(target) == std::optional<std::string>("sk-tp-peer"));
    REQUIRE(check.init(dbPath.path()));
    const auto stored = check.execute(
        "SELECT validation_state, last_validated_at_utc IS NULL, last_validation_error FROM credential_profiles;");
    REQUIRE(stored.success());
    REQUIRE(stored.rowCount() == 1);
    CHECK(stored.getString(0, 0) == "unknown");
    CHECK(stored.getBool(0, 1));
    CHECK(stored.getString(0, 2).empty());
}

TEST_CASE("AppController keeps MiniMax validation asynchronous and preserves the masked secret field", "[app][shell][minimax]") {
    requireSqlite();
    TempTestDatabase dbPath;
    auto backend = makeFakeCredentialBackend();
    auto store = std::make_shared<WindowsCredentialStore>(backend);
    auto providerManager = std::make_shared<ProviderManager>();
    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    AppController app;
    std::promise<void> releaseValidation;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setMiniMaxCredentialStoreForTesting(store);
    app.setMiniMaxValidationResponseForTesting(true, 200, R"({"base_resp":{"status_code":0},"model_remains":[]})", "");
    app.setMiniMaxValidationReleaseForTesting(releaseValidation.get_future().share());
    REQUIRE(app.init());
    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));
    REQUIRE(waitForCondition([&app]() {
        return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences);
    }));

    DashboardMiniMaxCredentialRequest validate;
    validate.action = DashboardMiniMaxCredentialAction::Validate;
    validate.planKey = "coding_plan";
    validate.accountDisplayName = "Async Coding Plan";
    validate.secret = "sk-cp-async";

    REQUIRE(app.submitMiniMaxCredentialActionForTesting(validate));

    REQUIRE(waitForCondition([&app]() {
        const auto summary = findMiniMaxSummary(app.getDashboardViewModelForTesting(), "coding_plan");
        return summary.has_value() && summary->validationState == "pending";
    }, std::chrono::seconds(5)));
    CHECK(app.getMiniMaxSecretFieldTextForTesting() == "sk-cp-async");

    releaseValidation.set_value();
    REQUIRE(waitForCondition([&app]() {
        const auto summary = findMiniMaxSummary(app.getDashboardViewModelForTesting(), "coding_plan");
        return summary.has_value() && summary->validationState == "valid";
    }, std::chrono::seconds(5)));

    const auto summary = findMiniMaxSummary(app.getDashboardViewModelForTesting(), "coding_plan");
    REQUIRE(summary.has_value());
    CHECK(summary->accountDisplayName == "Async Coding Plan");
    CHECK(summary->lastValidationError.empty());
    CHECK(app.getMiniMaxSecretFieldTextForTesting() == "sk-cp-async");

    app.shutdown();
}

TEST_CASE("AppController binds MiniMax validation to the submitted credential", "[app][minimax]") {
    requireSqlite();
    const bool replaceSamePlan = GENERATE(false, true);
    const std::string replacementPlan = replaceSamePlan ? "coding_plan" : "token_plan";
    TempTestDatabase dbPath;
    auto backend = makeFakeCredentialBackend();
    auto adapter = std::make_shared<MiniMaxAdapter>();
    auto providerManager = std::make_shared<ProviderManager>();
    providerManager->addProvider(adapter);

    std::string submittedUrl;
    std::string submittedToken;
    adapter->setMockValidationTransport([&](const std::string& url, const std::string& token) {
        submittedUrl = url;
        submittedToken = token;
        return HttpResponse{false, 403, "", "forbidden"};
    });
    AppController app;
    std::promise<void> releaseValidation;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setMiniMaxCredentialStoreForTesting(std::make_shared<WindowsCredentialStore>(backend));
    app.setMiniMaxValidationReleaseForTesting(releaseValidation.get_future().share());
    REQUIRE(app.init());

    DashboardMiniMaxCredentialRequest validate;
    validate.action = DashboardMiniMaxCredentialAction::Validate;
    validate.planKey = "coding_plan";
    validate.accountDisplayName = "Original Coding Plan";
    validate.secret = "synthetic-old";
    REQUIRE(app.submitMiniMaxCredentialActionForTesting(validate));

    DashboardMiniMaxCredentialRequest save;
    save.action = DashboardMiniMaxCredentialAction::Save;
    save.planKey = replacementPlan;
    save.accountDisplayName = "New credential";
    save.secret = "synthetic-new";
    REQUIRE(app.submitMiniMaxCredentialActionForTesting(save));

    releaseValidation.set_value();
    app.waitForMiniMaxValidationForTesting();
    CHECK(submittedUrl == "https://api.minimax.io/v1/api/openplatform/coding_plan/remains");
    CHECK(submittedToken == "synthetic-old");
    const auto viewModel = app.getDashboardViewModelForTesting();
    const auto original = findMiniMaxSummary(viewModel, "coding_plan");
    const auto replacement = findMiniMaxSummary(viewModel, replacementPlan);
    REQUIRE(original.has_value());
    REQUIRE(replacement.has_value());
    CHECK(original->validationState == (replaceSamePlan ? "pending" : "invalid"));
    CHECK(replacement->validationState == "pending");
    CHECK(replacement->lastValidationError.empty());
    CHECK(replacement->lastValidatedAtLabel.empty());
    CHECK(replacement->accountDisplayName == "New credential");
    CHECK(adapter->getSubscriptionCredentialProfile().planKey == replacementPlan);
    CHECK(backend->peek(replacement->secretRef) == std::optional<std::string>("synthetic-new"));
    app.shutdown();

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const auto profiles = storage.execute("SELECT a.display_name, c.last_validated_at_utc FROM credential_profiles c "
                                          "JOIN accounts a ON a.id = c.account_id WHERE c.secret_ref = ?;",
                                          {replacement->secretRef});
    REQUIRE(profiles.success());
    REQUIRE(profiles.rowCount() == 1);
    CHECK(profiles.getString(0, 0) == "New credential");
    CHECK(profiles.getString(0, 1).empty());
}

TEST_CASE("AppController restores separate MiniMax results after reverse completion", "[app][minimax]") {
    requireSqlite();
    TempTestDatabase dbPath;
    auto store = std::make_shared<WindowsCredentialStore>(makeFakeCredentialBackend());
    auto providerManager = std::make_shared<ProviderManager>();
    providerManager->addProvider(std::make_shared<MiniMaxAdapter>());

    AppController app;
    std::promise<void> releaseCodingPlan;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setMiniMaxCredentialStoreForTesting(store);
    app.setMiniMaxValidationResponseForTesting(false, 403, "", "forbidden");
    app.setMiniMaxValidationReleaseForTesting(releaseCodingPlan.get_future().share());
    REQUIRE(app.init());

    DashboardMiniMaxCredentialRequest coding;
    coding.action = DashboardMiniMaxCredentialAction::Validate;
    coding.planKey = "coding_plan";
    coding.secret = "synthetic-coding";
    REQUIRE(app.submitMiniMaxCredentialActionForTesting(coding));

    app.setMiniMaxValidationResponseForTesting(true, 200, R"({"base_resp":{"status_code":0}})", "");
    app.setMiniMaxValidationReleaseForTesting({});
    auto token = coding;
    token.planKey = "token_plan";
    token.secret = "synthetic-token";
    REQUIRE(app.submitMiniMaxCredentialActionForTesting(token));
    REQUIRE(waitForCondition([&app]() {
        return app.getMiniMaxValidationStateForTesting("token_plan") == std::optional<std::string>("valid");
    }));
    CHECK(app.getMiniMaxValidationStateForTesting("coding_plan") == std::optional<std::string>("pending"));
    releaseCodingPlan.set_value();
    app.waitForMiniMaxValidationForTesting();
    CHECK(app.getMiniMaxValidationStateForTesting("coding_plan") == std::optional<std::string>("invalid"));
    app.shutdown();

    AppController restarted;
    restarted.setHeadlessForTesting(true);
    restarted.setDatabasePathForTesting(dbPath.path());
    restarted.setProviderManagerForTesting(std::make_shared<ProviderManager>());
    restarted.setMiniMaxCredentialStoreForTesting(store);
    REQUIRE(restarted.init());
    const auto dashboard = restarted.getDashboardViewModelForTesting();
    const auto restoredCoding = findMiniMaxSummary(dashboard, "coding_plan");
    const auto restoredToken = findMiniMaxSummary(dashboard, "token_plan");
    REQUIRE(restoredCoding.has_value());
    REQUIRE(restoredToken.has_value());
    CHECK(restoredCoding->validationState == "invalid");
    CHECK(restoredCoding->lastValidationError == "MiniMax subscription key rejected");
    CHECK(restoredToken->validationState == "valid");
    CHECK(restoredToken->lastValidationError.empty());
    CHECK_FALSE(restoredCoding->lastValidatedAtLabel.empty());
    CHECK_FALSE(restoredToken->lastValidatedAtLabel.empty());
    restarted.shutdown();
}

TEST_CASE("AppController reports missing MiniMax secrets from hydrated metadata in the settings shell", "[app][shell][minimax]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedMiniMaxCredentialMetadata(dbPath.path(), "coding_plan", "Hydrated Coding Plan");

    auto backend = makeFakeCredentialBackend();
    auto store = std::make_shared<WindowsCredentialStore>(backend);
    auto providerManager = std::make_shared<ProviderManager>();
    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setMiniMaxCredentialStoreForTesting(store);
    REQUIRE(app.init());

    const auto hydrated = findMiniMaxSummary(app.getDashboardViewModelForTesting(), "coding_plan");
    REQUIRE(hydrated.has_value());
    CHECK(hydrated->hasPersistedProfile);
    CHECK(hydrated->validationState == "unknown");
    CHECK(hydrated->accountDisplayName == "Hydrated Coding Plan");

    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));
    REQUIRE(waitForCondition([&app]() {
        return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences);
    }));

    DashboardMiniMaxCredentialRequest validate;
    validate.action = DashboardMiniMaxCredentialAction::Validate;
    validate.planKey = "coding_plan";
    REQUIRE(app.submitMiniMaxCredentialActionForTesting(validate));
    REQUIRE(waitForCondition([&app]() {
        const auto summary = findMiniMaxSummary(app.getDashboardViewModelForTesting(), "coding_plan");
        return summary.has_value() && summary->validationState == "invalid";
    }));

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    const auto summary = findMiniMaxSummary(viewModel, "coding_plan");
    REQUIRE(summary.has_value());
    CHECK(summary->lastValidationError ==
        "Stored MiniMax credential is missing from Windows Credential Manager");

    app.shutdown();
}

TEST_CASE("AppController testing MiniMax action helper returns the direct fallback result", "[app][shell][minimax]") {
    TempTestDatabase dbPath;
    auto backend = makeFakeCredentialBackend();
    auto store = std::make_shared<WindowsCredentialStore>(backend);
    auto providerManager = std::make_shared<ProviderManager>();
    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setMiniMaxCredentialStoreForTesting(store);
    REQUIRE(app.init());

    DashboardMiniMaxCredentialRequest request;
    request.action = DashboardMiniMaxCredentialAction::Save;
    request.planKey = "coding_plan";
    request.accountDisplayName = "Fallback Save";
    request.secret.clear();

    CHECK_FALSE(app.submitMiniMaxCredentialActionForTesting(request));

    const auto summary = findMiniMaxSummary(app.getDashboardViewModelForTesting(), "coding_plan");
    REQUIRE(summary.has_value());
    CHECK(summary->validationState == "invalid");
    CHECK_FALSE(summary->lastValidationError.empty());

    app.shutdown();
}

TEST_CASE("AppController keeps dashboard, tray, taskbar, and offline notice in sync", "[app][runtime]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true, true, false, false);
    const std::time_t now = std::time(nullptr);
    auto liveProvider = makeCurrentQuotaProvider("openai", "OpenAI", 1305, 1500, now, "monthly");
    auto offlineProvider = makeOfflineQuotaProvider("minimax", "MiniMax");
    auto providerManager = makeProviderManager({liveProvider, offlineProvider});

    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    AppController app;
    app.setTaskbarTestModeForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    CHECK(viewModel.runtimeState == RuntimeState::Offline);
    CHECK_FALSE(viewModel.isOnline);
    CHECK(app.isDashboardOfflineNoticeVisibleForTesting());
    CHECK(app.getDashboardOfflineNoticeTextForTesting().find("Provider connectivity is unavailable") != std::string::npos);

    const auto trayState = app.getTrayStateForTesting();
    CHECK(trayState.status == TrayStatus::Offline);
    CHECK(trayState.tooltip.find("Offline") != std::string::npos);

    const auto offlineNotice = app.getActiveNoticeForTesting(NoticeType::Offline);
    REQUIRE(offlineNotice.has_value());
    CHECK(offlineNotice->title == NotificationService::getDefaultTitle(NoticeType::Offline));

    const std::vector<TaskbarMetrics> taskbarMetrics = app.getTaskbarMetricsForTesting();
    const TaskbarMetrics* openaiMetric = findTaskbarMetric(taskbarMetrics, "openai");
    REQUIRE(openaiMetric != nullptr);
    CHECK(openaiMetric->kind == TaskbarMetricKind::QuotaUsage);
    CHECK(findTaskbarMetric(taskbarMetrics, "minimax") == nullptr);

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));

    const int openaiProviderId = requireProviderId(storage, "openai");
    const int minimaxProviderId = requireProviderId(storage, "minimax");
    const int openaiRuntimeAccountId =
        requireAccountId(storage, openaiProviderId, "openai.runtime_status");
    const int minimaxRuntimeAccountId =
        requireAccountId(storage, minimaxProviderId, "minimax.runtime_status");

    const auto openaiConnectivity =
        storage.getConnectivityState(openaiProviderId, openaiRuntimeAccountId);
    REQUIRE(openaiConnectivity.has_value());
    CHECK(openaiConnectivity->status == "online");
    CHECK(openaiConnectivity->failureCategory.empty());
    CHECK(openaiConnectivity->nextRetryAt == 0);

    const auto minimaxConnectivity =
        storage.getConnectivityState(minimaxProviderId, minimaxRuntimeAccountId);
    REQUIRE(minimaxConnectivity.has_value());
    CHECK(minimaxConnectivity->status == "offline");
    CHECK(minimaxConnectivity->failureCategory == "provider_unreachable");
    CHECK(minimaxConnectivity->nextRetryAt > now);

    const auto openaiRefreshSync =
        storage.getSyncState(openaiProviderId, openaiRuntimeAccountId, "runtime_refresh");
    REQUIRE(openaiRefreshSync.has_value());
    CHECK(openaiRefreshSync->lastAttemptAt > 0);
    CHECK(openaiRefreshSync->lastSuccessAt > 0);
    CHECK(openaiRefreshSync->lastFailureAt == 0);
    CHECK(openaiRefreshSync->lastFailureCategory.empty());

    const auto minimaxRefreshSync =
        storage.getSyncState(minimaxProviderId, minimaxRuntimeAccountId, "runtime_refresh");
    REQUIRE(minimaxRefreshSync.has_value());
    CHECK(minimaxRefreshSync->lastAttemptAt > 0);
    CHECK(minimaxRefreshSync->lastSuccessAt == 0);
    CHECK(minimaxRefreshSync->lastFailureAt > 0);
    CHECK(minimaxRefreshSync->lastFailureCategory == "provider_unreachable");

    const auto runtimeState = storage.getRuntimeState();
    REQUIRE(runtimeState.has_value());
    CHECK(runtimeState->lastLaunchAt > 0);
    CHECK(runtimeState->lastSuccessfulSyncAt == 0);
    CHECK_FALSE(runtimeState->recoveryMarker.empty());

    storage.close();

    app.shutdown();
}

TEST_CASE("AppController surfaces stale provider runtime state for taskbar validation", "[app][runtime]") {
    TempTestDatabase dbPath;
    const std::time_t now = std::time(nullptr);
    auto staleProvider = makeStaleQuotaProvider("openai", "OpenAI", 1305, 1500, now, "monthly");
    auto providerManager = makeProviderManager({staleProvider});

    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    AppController app;
    app.setTaskbarTestModeForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());
    enableAllProviderTracking(app);

    const DashboardViewModel initialViewModel = app.getDashboardViewModelForTesting();
    CHECK((
        initialViewModel.runtimeState == RuntimeState::CatchingUp ||
        initialViewModel.runtimeState == RuntimeState::Stale));

    REQUIRE(waitForCondition([&]() {
        const auto runtimeState = app.getPersistedRuntimeStateForTesting();
        if (!runtimeState.has_value() || !runtimeState->recoveryMarker.empty()) {
            return false;
        }

        const DashboardViewModel settledViewModel = app.getDashboardViewModelForTesting();
        return settledViewModel.runtimeState == RuntimeState::Stale;
    }, std::chrono::milliseconds(4000)));

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    CHECK(viewModel.runtimeState == RuntimeState::Stale);
    CHECK(viewModel.isOnline);

    const auto trayState = app.getTrayStateForTesting();
    CHECK(trayState.status == TrayStatus::Warning);
    CHECK(trayState.tooltip.find("Stale") != std::string::npos);
    CHECK_FALSE(app.getActiveNoticeForTesting(NoticeType::Offline).has_value());

    const std::vector<TaskbarMetrics> taskbarMetrics = app.getTaskbarMetricsForTesting();
    REQUIRE(taskbarMetrics.size() == 1);
    CHECK(taskbarMetrics.front().providerKey == "openai");
    CHECK(taskbarMetrics.front().statusIcon == "\xE2\x96\xB2");
    CHECK_FALSE(taskbarMetrics.front().primaryMetric.empty());

    app.shutdown();
}

TEST_CASE("AppController persists offline retry metadata and recovery markers for runtime refreshes", "[app][runtime][recovery]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    auto offlineProvider = makeOfflineQuotaProvider("minimax", "MiniMax");
    auto providerManager = makeProviderManager({offlineProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());

    const auto connectivity = app.getConnectivityStateForTesting("minimax");
    REQUIRE(connectivity.has_value());
    CHECK(connectivity->status == "offline");
    CHECK(connectivity->failureCategory == "provider_unreachable");
    CHECK(connectivity->nextRetryAt > connectivity->lastCheckedAt);

    const auto syncState = app.getSyncStateForTesting("minimax");
    REQUIRE(syncState.has_value());
    CHECK(syncState->lastAttemptAt > 0);
    CHECK(syncState->lastFailureAt > 0);
    CHECK(syncState->lastFailureCategory == "provider_unreachable");

    const auto runtimeState = app.getPersistedRuntimeStateForTesting();
    REQUIRE(runtimeState.has_value());
    CHECK(runtimeState->lastLaunchAt > 0);
    CHECK_FALSE(runtimeState->recoveryMarker.empty());

    app.shutdown();
}

TEST_CASE("AppController runs catch-up recovery and records runtime gap markers after a launch gap", "[app][runtime][recovery]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);
    seedRuntimeState(
        dbPath.path(),
        now - (3 * 3600),
        now - (3 * 3600));

    auto liveProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    auto providerManager = makeProviderManager({liveProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());

    const DashboardViewModel initialViewModel = app.getDashboardViewModelForTesting();
    const ProviderStatus* openaiStatus = findProviderStatus(initialViewModel, "openai");
    REQUIRE(openaiStatus != nullptr);
    CHECK((
        initialViewModel.runtimeState == RuntimeState::CatchingUp ||
        initialViewModel.runtimeState == RuntimeState::Current));
    if (initialViewModel.runtimeState == RuntimeState::CatchingUp) {
        CHECK((
            initialViewModel.recoveryStatusSummary == "Checking for missed history" ||
            initialViewModel.recoveryStatusSummary == "Unknown gaps in 1 provider"));
        CHECK(initialViewModel.recoveryStatusDetail.find("Current shared sync state: Catching Up") != std::string::npos);
        CHECK(openaiStatus->state == ProviderState::Syncing);
    } else {
        CHECK(openaiStatus->state == ProviderState::Live);
    }

    REQUIRE(waitForCondition([&]() {
        const auto runtimeState = app.getPersistedRuntimeStateForTesting();
        return runtimeState.has_value() && runtimeState->recoveryMarker.empty();
    }, std::chrono::milliseconds(1500)));

    const auto refreshedRuntimeState = app.getPersistedRuntimeStateForTesting();
    REQUIRE(refreshedRuntimeState.has_value());
    CHECK(refreshedRuntimeState->lastSuccessfulSyncAt > 0);
    CHECK(refreshedRuntimeState->recoveryMarker.empty());

    const DashboardViewModel settledViewModel = app.getDashboardViewModelForTesting();
    CHECK(settledViewModel.runtimeState == RuntimeState::Current);
    const ProviderStatus* settledOpenAIStatus = findProviderStatus(settledViewModel, "openai");
    REQUIRE(settledOpenAIStatus != nullptr);
    CHECK(settledOpenAIStatus->state == ProviderState::Live);

    const auto connectivity = app.getConnectivityStateForTesting("openai");
    REQUIRE(connectivity.has_value());
    CHECK(connectivity->status == "online");
    CHECK(connectivity->nextRetryAt == 0);

    const auto syncState = app.getSyncStateForTesting("openai");
    REQUIRE(syncState.has_value());
    CHECK(syncState->lastAttemptAt > 0);
    CHECK(syncState->lastSuccessAt > 0);
    CHECK(syncState->lastFailureCategory.empty());

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const int openaiProviderId = requireProviderId(storage, "openai");
    const int openaiRuntimeAccountId =
        requireAccountId(storage, openaiProviderId, "openai.runtime_status");

    const auto backfillCheckpoint =
        storage.getLatestRecoveryCheckpoint(openaiProviderId, openaiRuntimeAccountId, "runtime_backfill");
    REQUIRE(backfillCheckpoint.has_value());
    CHECK(backfillCheckpoint->attemptAt > 0);
    CHECK(backfillCheckpoint->outcome == "no_data");
    CHECK(backfillCheckpoint->fetchedEventCount == 0);
    CHECK(backfillCheckpoint->comparisonResult == "no_local_evidence");
    CHECK(backfillCheckpoint->failureCategory.empty());
    storage.close();

    const auto gapMarkers = app.getGapMarkersForTesting(
        "openai",
        now - (4 * 3600),
        std::time(nullptr));
    REQUIRE(gapMarkers.size() == 1);
    CHECK(gapMarkers.front().classification == GapClassification::Unknown);
    CHECK(gapMarkers.front().sourceKind == "runtime_recovery");

    REQUIRE(waitForCondition([&app]() {
        return app.getDashboardViewModelForTesting().runtimeState == RuntimeState::Current;
    }, std::chrono::milliseconds(1500)));

    const DashboardViewModel recoveredViewModel = app.getDashboardViewModelForTesting();
    const ProviderStatus* recoveredOpenAI = findProviderStatus(recoveredViewModel, "openai");
    REQUIRE(recoveredOpenAI != nullptr);
    REQUIRE(recoveredOpenAI->quotas.size() == 1);
    CHECK(recoveredOpenAI->quotas.front().hasUnknownGaps);
    CHECK(recoveredViewModel.recoveryStatusSummary == "Unknown gaps in 1 provider");
    CHECK(
        recoveredViewModel.recoveryStatusDetail.find("Provider returned no recovery history") != std::string::npos);

    app.shutdown();
}

TEST_CASE("AppController retries a failed recovery completion without leaving partial gap markers",
          "[app][runtime][recovery][recovery_persistence]") {
    requireSqlite();
    const bool rejectGap = GENERATE(true, false);
    CAPTURE(rejectGap);

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true);
    const auto now = std::time(nullptr);
    const auto recoveryStart = now - 3 * 3600;
    const auto retryTime = now + 120;
    const std::string marker = "catchup:" + std::to_string(recoveryStart);
    seedRuntimeState(dbPath.path(), recoveryStart, recoveryStart, marker);

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const char* fault = rejectGap ? "CREATE TRIGGER reject_recovery_completion BEFORE INSERT ON gap_markers "
                                    "BEGIN SELECT RAISE(ABORT, 'gap marker write rejected'); END;"
                                  : "CREATE TRIGGER reject_recovery_completion BEFORE UPDATE ON runtime_state "
                                    "WHEN OLD.recovery_marker IS NOT NULL AND NEW.recovery_marker IS NULL "
                                    "BEGIN SELECT RAISE(ABORT, 'runtime state write rejected'); END;";
    REQUIRE(storage.execute(fault).success());
    storage.close();

    {
        AppController app;
        app.setHeadlessForTesting(true);
        app.setDatabasePathForTesting(dbPath.path());
        app.setCurrentTimeForTesting(now);
        app.setProviderManagerForTesting(
            makeProviderManager({makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now)}));
        REQUIRE(app.init());
        CHECK(app.getDashboardViewModelForTesting().runtimeState == RuntimeState::CatchingUp);
        app.shutdown();
    }

    REQUIRE(storage.init(dbPath.path()));
    const auto pending = storage.getRuntimeState();
    REQUIRE(pending.has_value());
    CHECK(pending->recoveryMarker == marker);
    CHECK(pending->lastSuccessfulSyncAt == recoveryStart);
    const auto partial = storage.execute("SELECT id FROM gap_markers;");
    REQUIRE(partial.success());
    CHECK(partial.rowCount() == 0);
    REQUIRE(storage.execute("DROP TRIGGER reject_recovery_completion;").success());

    {
        AppController app;
        app.setHeadlessForTesting(true);
        app.setDatabasePathForTesting(dbPath.path());
        app.setCurrentTimeForTesting(retryTime);
        app.setProviderManagerForTesting(
            makeProviderManager({makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, retryTime)}));
        REQUIRE(app.init());
        REQUIRE(waitForCondition([&]() {
            const auto state = storage.getRuntimeState();
            return state.has_value() && state->recoveryMarker.empty();
        }));
        app.shutdown();
    }

    storage.close();
    REQUIRE(storage.init(dbPath.path()));
    const auto completed = storage.getRuntimeState();
    REQUIRE(completed.has_value());
    CHECK(completed->recoveryMarker.empty());
    CHECK(completed->lastSuccessfulSyncAt == retryTime);

    const auto providerId = requireProviderId(storage, "openai");
    const auto accountId = requireAccountId(storage, providerId, "openai.runtime_status");
    const auto gaps = storage.getGapMarkers(providerId, accountId, recoveryStart, retryTime);
    REQUIRE(gaps.size() == 1);
    CHECK(gaps.front().periodStart == recoveryStart);
    CHECK(gaps.front().periodEnd == retryTime);
    CHECK(gaps.front().classification == GapClassification::Unknown);
}

TEST_CASE("AppController leaves recovery coverage unknown for unsupported provider history",
          "[app][runtime][recovery][unsupported_history]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);
    const std::time_t recoveryStart = now - (3 * 3600);
    seedRuntimeState(dbPath.path(), recoveryStart, recoveryStart);

    TempTestDirectory codexHome("jistats_codex_recovery");
    ScopedEnvironmentVariable codexHomeEnv("CODEX_HOME", codexHome.path().string());
    writeCodexRolloutFile(codexHome.path() / "sessions" / "rollout-recovery.jsonl", 25.0, now, now + 3600);

    auto miniMax = std::make_shared<MiniMaxAdapter>("synthetic-key");
    miniMax->setMockQuotaResponse(R"json({"model_remains":[{"start_time":1735689600000,"end_time":1735707600000,
        "remains_time":4500000,"current_interval_total_count":240,"current_interval_usage_count":223,
        "model_name":"MiniMax-M*"}]})json");
    auto providers = std::make_shared<ProviderManager>();
    providers->addProvider(std::make_shared<OpenAIAdapter>());
    providers->addProvider(miniMax);

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providers);
    REQUIRE(app.init());
    REQUIRE(waitForCondition(
        [&]() {
            const auto state = app.getPersistedRuntimeStateForTesting();
            return state && state->recoveryMarker.empty();
        },
        std::chrono::milliseconds(1500)));

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const std::time_t legacyEnd = recoveryStart - 86400;
    for (const std::string providerKey : {"openai", "minimax"}) {
        CAPTURE(providerKey);
        const int providerId = requireProviderId(storage, providerKey);
        const int accountId = requireAccountId(storage, providerId, providerKey + ".runtime_status");
        CHECK_FALSE(storage.getLatestRecoveryCheckpoint(providerId, accountId, "runtime_backfill").has_value());
        const auto gaps = storage.getGapMarkers(providerId, accountId, recoveryStart, std::time(nullptr));
        REQUIRE(gaps.size() == 1);
        CHECK(gaps.front().classification == GapClassification::Unknown);
        CHECK(gaps.front().sourceKind == "runtime_recovery");
        CHECK(gaps.front().basisSummary == "JiStats was not fully observing provider state during the recovery window");

        PersistedRecoveryCheckpoint legacy;
        legacy.providerId = providerId;
        legacy.accountId = accountId;
        legacy.syncKind = "runtime_backfill";
        legacy.recoveryStart = legacyEnd - 1800;
        legacy.recoveryEnd = legacyEnd;
        legacy.attemptAt = legacyEnd;
        legacy.outcome = providerKey == "openai" ? "no_data" : "fetch_failed";
        legacy.comparisonResult = providerKey == "openai" ? "mismatch" : "not_available";
        REQUIRE(storage.insertRecoveryCheckpoint(legacy));

        PersistedGapMarker legacyGap = gaps.front();
        legacyGap.periodStart = legacy.recoveryStart;
        legacyGap.periodEnd = legacy.recoveryEnd;
        legacyGap.basisSummary = providerKey == "openai"
                                     ? "Provider backfill returned no history, but JiStats has local quantified "
                                       "evidence for the same recovery window"
                                     : "JiStats could not retrieve provider backfill during the recovery window";
        REQUIRE(storage.upsertGapMarker(legacyGap));
    }
    app.refreshRuntimeForTesting();
    const auto dashboard = app.getDashboardViewModelForTesting();
    CHECK(dashboard.recoveryStatusSummary == "Unknown gaps in 2 providers");
    CHECK(dashboard.recoveryStatusDetail.find("Last recovery outcome:") == std::string::npos);

    PersistedRecoveryCheckpoint supported;
    supported.accountId = ensureRuntimeAccountId(storage, "claude_code", "Claude Code");
    supported.providerId = requireProviderId(storage, "claude_code");
    supported.syncKind = "runtime_backfill";
    supported.recoveryStart = legacyEnd - 1800;
    supported.recoveryEnd = legacyEnd;
    supported.attemptAt = legacyEnd;
    supported.outcome = "imported";
    supported.fetchedEventCount = 1;
    REQUIRE(storage.insertRecoveryCheckpoint(supported));

    AnalysisQueryEngine engine(storage);
    DashboardPreferences analysisScope = dashboard.preferences;
    analysisScope.analysisSelectedProviderId.clear();
    analysisScope.analysisSelectedAccountId.clear();
    analysisScope.analysisDateRangePreset = AnalysisDateRangePreset::Last7Days;
    const auto allProviders = engine.buildViewModel(dashboard, analysisScope, now);
    CHECK(allProviders.dataQualityNote.find("Recovery checkpoints: 1 imported, 0 mismatch, 0 failed.") !=
          std::string::npos);
    for (const std::string providerKey : {"openai", "minimax"}) {
        CAPTURE(providerKey);
        analysisScope.analysisSelectedProviderId = providerKey;
        const auto analysis = engine.buildViewModel(dashboard, analysisScope, now);
        const auto legacyDay = findAnalysisDailySummary(analysis.dailySummaries, toUtcIso(legacyEnd).substr(0, 10));
        REQUIRE(legacyDay.has_value());
        CHECK(legacyDay->gapDetail.classification == AnalysisGapClassification::Unknown);
        CHECK(legacyDay->gapDetail.basisSummary ==
              "JiStats was not fully observing provider state during the recovery window");
    }
    storage.close();

    TempTestDirectory exportDir("jistats_unsupported_history_report");
    const auto outputPath = exportDir.path() / "coverage.html";
    REQUIRE(app.exportHtmlReportForTesting(outputPath.string()).success);
    std::ifstream report(outputPath);
    REQUIRE(report.is_open());
    const std::string html((std::istreambuf_iterator<char>(report)), std::istreambuf_iterator<char>());
    CHECK(html.find("unknown gap marker") != std::string::npos);
    CHECK(html.find("imported-versus-local mismatches") == std::string::npos);
    CHECK(html.find("recovery fetch failure") == std::string::npos);
    app.shutdown();
}

TEST_CASE("AppController persists imported recovery backfill checkpoints per provider", "[app][runtime][recovery]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);
    seedRuntimeState(
        dbPath.path(),
        now - (3 * 3600),
        now - (3 * 3600));

    auto liveProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    liveProvider->setUsageResponse(makeBackfillUsageResponseWithOneEvent(now - 1800));
    auto providerManager = makeProviderManager({liveProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());

    REQUIRE(waitForCondition([&]() {
        const auto runtimeState = app.getPersistedRuntimeStateForTesting();
        return runtimeState.has_value() && runtimeState->recoveryMarker.empty();
    }, std::chrono::milliseconds(1500)));

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const int openaiProviderId = requireProviderId(storage, "openai");
    const int openaiRuntimeAccountId =
        requireAccountId(storage, openaiProviderId, "openai.runtime_status");

    const auto checkpoints = storage.getRecoveryCheckpoints(
        openaiProviderId,
        openaiRuntimeAccountId,
        "runtime_backfill",
        now - (4 * 3600),
        now + 60);
    REQUIRE(checkpoints.size() == 1);
    CHECK(checkpoints.front().attemptAt > 0);
    CHECK(checkpoints.front().outcome == "imported");
    CHECK(checkpoints.front().fetchedEventCount == 1);
    CHECK(checkpoints.front().comparisonResult == "no_local_evidence");
    CHECK(checkpoints.front().failureCategory.empty());

    const auto usageEvents = storage.getUsageEvents(
        openaiProviderId,
        openaiRuntimeAccountId,
        now - (4 * 3600),
        now);
    REQUIRE(usageEvents.size() == 1);
    CHECK(usageEvents.front().isBackfilled);
    CHECK(usageEvents.front().sourceType == "provider_backfill");
    storage.close();

    app.shutdown();
}

TEST_CASE("AppController persists no-mismatch recovery summaries when provider backfill matches local evidence", "[app][runtime][recovery]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);
    seedRuntimeState(
        dbPath.path(),
        now - (3 * 3600),
        now - (3 * 3600));
    seedRuntimeUsageEvent(
        dbPath.path(),
        "openai",
        "OpenAI",
        now - 1800,
        200,
        15);

    auto liveProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    liveProvider->setUsageResponse(makeBackfillUsageResponseWithOneEvent(now - 1800));
    auto providerManager = makeProviderManager({liveProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());

    REQUIRE(waitForCondition([&]() {
        const auto runtimeState = app.getPersistedRuntimeStateForTesting();
        return runtimeState.has_value() && runtimeState->recoveryMarker.empty();
    }, std::chrono::milliseconds(1500)));

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const int openaiProviderId = requireProviderId(storage, "openai");
    const int openaiRuntimeAccountId =
        requireAccountId(storage, openaiProviderId, "openai.runtime_status");

    const auto backfillCheckpoint =
        storage.getLatestRecoveryCheckpoint(openaiProviderId, openaiRuntimeAccountId, "runtime_backfill");
    REQUIRE(backfillCheckpoint.has_value());
    CHECK(backfillCheckpoint->outcome == "imported");
    CHECK(backfillCheckpoint->comparisonResult == "matched_local_evidence");
    CHECK(backfillCheckpoint->localEventCount == 1);
    CHECK(backfillCheckpoint->localTotalTokens == 200);
    CHECK(backfillCheckpoint->importedTotalTokens == 200);
    storage.close();

    const auto gapMarkers = app.getGapMarkersForTesting(
        "openai",
        now - (4 * 3600),
        std::time(nullptr));
    REQUIRE(gapMarkers.size() == 1);
    CHECK(gapMarkers.front().classification == GapClassification::Reconstructed);
    CHECK(gapMarkers.front().basisSummary.find("matched local quantified evidence") != std::string::npos);

    app.shutdown();
}

TEST_CASE("AppController persists mismatch recovery summaries when provider backfill differs from local evidence", "[app][runtime][recovery]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);
    seedRuntimeState(
        dbPath.path(),
        now - (3 * 3600),
        now - (3 * 3600));
    seedRuntimeUsageEvent(
        dbPath.path(),
        "openai",
        "OpenAI",
        now - 1800,
        120,
        5);

    auto liveProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    liveProvider->setUsageResponse(makeBackfillUsageResponseWithOneEvent(now - 1800));
    auto providerManager = makeProviderManager({liveProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());

    REQUIRE(waitForCondition([&]() {
        const auto runtimeState = app.getPersistedRuntimeStateForTesting();
        return runtimeState.has_value() && runtimeState->recoveryMarker.empty();
    }, std::chrono::milliseconds(1500)));

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const int openaiProviderId = requireProviderId(storage, "openai");
    const int openaiRuntimeAccountId =
        requireAccountId(storage, openaiProviderId, "openai.runtime_status");

    const auto backfillCheckpoint =
        storage.getLatestRecoveryCheckpoint(openaiProviderId, openaiRuntimeAccountId, "runtime_backfill");
    REQUIRE(backfillCheckpoint.has_value());
    CHECK(backfillCheckpoint->outcome == "imported");
    CHECK(backfillCheckpoint->comparisonResult == "mismatch");
    CHECK(backfillCheckpoint->localEventCount == 1);
    CHECK(backfillCheckpoint->localTotalTokens == 120);
    CHECK(backfillCheckpoint->importedTotalTokens == 200);
    storage.close();

    const auto gapMarkers = app.getGapMarkersForTesting(
        "openai",
        now - (4 * 3600),
        std::time(nullptr));
    REQUIRE(gapMarkers.size() == 1);
    CHECK(gapMarkers.front().classification == GapClassification::Reconstructed);
    CHECK(gapMarkers.front().basisSummary.find("differs from local quantified evidence") != std::string::npos);

    app.shutdown();
}

TEST_CASE("AppController persists failed recovery backfill checkpoints and leaves the gap marked unknown", "[app][runtime][recovery]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);
    seedRuntimeState(
        dbPath.path(),
        now - (3 * 3600),
        now - (3 * 3600));

    auto liveProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    UsageResponse failedBackfill;
    failedBackfill.success = false;
    failedBackfill.error = "network unreachable";
    liveProvider->setUsageResponse(failedBackfill);
    class TestKimiQuota : public KimiAdapter {
        QuotaResponse fetchQuota() override {
            return makeQuotaResponse(std::time(nullptr), 25, 100, "interval", "kimi_subscription_api");
        }
    };
    class TestSubscriptionQuota : public SubscriptionQuotaAdapter {
      public:
        using SubscriptionQuotaAdapter::SubscriptionQuotaAdapter;

        QuotaResponse fetchQuota() override {
            return makeQuotaResponse(std::time(nullptr), 25, 100, "weekly", getProviderKey() + "_subscription_api");
        }
    };
    auto providerManager = makeProviderManager({liveProvider});
    providerManager->addProvider(std::make_shared<TestKimiQuota>());
    providerManager->addProvider(std::make_shared<TestSubscriptionQuota>(SubscriptionProvider::Grok));
    providerManager->addProvider(std::make_shared<TestSubscriptionQuota>(SubscriptionProvider::Cursor));
    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        SettingsService settings(storage);
        REQUIRE(settings.setBool("runtime.grok_subscription_tracking_enabled", true));
        REQUIRE(settings.setBool("runtime.cursor_subscription_tracking_enabled", true));
    }

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const int openaiProviderId = requireProviderId(storage, "openai");
    const int openaiRuntimeAccountId =
        requireAccountId(storage, openaiProviderId, "openai.runtime_status");

    const auto backfillCheckpoint =
        storage.getLatestRecoveryCheckpoint(openaiProviderId, openaiRuntimeAccountId, "runtime_backfill");
    REQUIRE(backfillCheckpoint.has_value());
    CHECK(backfillCheckpoint->attemptAt > 0);
    CHECK(backfillCheckpoint->outcome == "fetch_failed");
    CHECK(backfillCheckpoint->fetchedEventCount == 0);
    CHECK(backfillCheckpoint->comparisonResult == "not_available");
    CHECK(backfillCheckpoint->failureCategory == "provider_backfill_fetch_failed");
    for (const auto* key : {"kimi", "grok", "cursor"}) {
        const auto providerId = requireProviderId(storage, key);
        const auto account = requireAccountId(storage, providerId, std::string(key) + ".runtime_status");
        CHECK_FALSE(storage.getLatestRecoveryCheckpoint(providerId, account, "runtime_backfill").has_value());
        const auto gaps = app.getGapMarkersForTesting(key, now - 4 * 3600, std::time(nullptr));
        REQUIRE(gaps.size() == 1);
        CHECK(gaps.front().classification == GapClassification::Unknown);
    }
    storage.close();

    const auto runtimeState = app.getPersistedRuntimeStateForTesting();
    REQUIRE(runtimeState.has_value());
    CHECK(runtimeState->recoveryMarker.empty());

    const auto gapMarkers = app.getGapMarkersForTesting(
        "openai",
        now - (4 * 3600),
        std::time(nullptr));
    REQUIRE(gapMarkers.size() == 1);
    CHECK(gapMarkers.front().classification == GapClassification::Unknown);
    CHECK(gapMarkers.front().sourceKind == "runtime_recovery");

    app.shutdown();
}

TEST_CASE("AppController handles long-gap mixed provider recovery outcomes without duplicating imported backfill on repeat runs", "[app][runtime][recovery]") {
    requireSqlite();

    const std::time_t providerNow = std::time(nullptr);
    const auto makeMixedOutcomeProviderManager = [](std::time_t now) {
        auto openaiProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
        openaiProvider->setUsageResponse(makeBackfillUsageResponseWithOneEvent(now - 1800));

        auto minimaxProvider = makeCurrentQuotaProvider(
            "minimax",
            "MiniMax",
            300,
            1000,
            now,
            "interval",
            "minimax_subscription_coding_plan");

        auto kimiProvider = makeCurrentQuotaProvider("kimi", "Kimi Code", 10, 100, now);
        UsageResponse failedBackfill;
        failedBackfill.success = false;
        failedBackfill.error = "temporary upstream failure";
        kimiProvider->setUsageResponse(failedBackfill);

        return makeProviderManager({openaiProvider, minimaxProvider, kimiProvider});
    };

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true, true, false, true);
    const std::time_t recoveryStart = std::time(nullptr) - (5 * 24 * 3600);
    seedRuntimeState(
        dbPath.path(),
        recoveryStart,
        recoveryStart);
    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        (void)ensureRuntimeAccountId(storage, "kimi", "Kimi Code");
        storage.close();
    }

    {
        AppController app;
        app.setHeadlessForTesting(true);
        app.setDatabasePathForTesting(dbPath.path());
        app.setProviderManagerForTesting(makeMixedOutcomeProviderManager(providerNow));

        REQUIRE(app.init());

        REQUIRE(waitForCondition([&]() {
            const auto runtimeState = app.getPersistedRuntimeStateForTesting();
            return runtimeState.has_value() && runtimeState->recoveryMarker.empty();
        }, std::chrono::milliseconds(1500)));

        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));

        const int openaiProviderId = requireProviderId(storage, "openai");
        const int openaiRuntimeAccountId =
            requireAccountId(storage, openaiProviderId, "openai.runtime_status");
        const auto openaiBackfill =
            storage.getLatestRecoveryCheckpoint(openaiProviderId, openaiRuntimeAccountId, "runtime_backfill");
        REQUIRE(openaiBackfill.has_value());
        CHECK(openaiBackfill->outcome == "imported");
        CHECK(openaiBackfill->comparisonResult == "no_local_evidence");

        const int minimaxProviderId = requireProviderId(storage, "minimax");
        const int minimaxRuntimeAccountId =
            requireAccountId(storage, minimaxProviderId, "minimax.runtime_status");
        const auto minimaxBackfill =
            storage.getLatestRecoveryCheckpoint(minimaxProviderId, minimaxRuntimeAccountId, "runtime_backfill");
        REQUIRE(minimaxBackfill.has_value());
        CHECK(minimaxBackfill->outcome == "no_data");
        CHECK(minimaxBackfill->comparisonResult == "no_local_evidence");

        const int kimiProviderId = requireProviderId(storage, "kimi");
        const int kimiRuntimeAccountId =
            requireAccountId(storage, kimiProviderId, "kimi.runtime_status");
        const auto kimiBackfill =
            storage.getLatestRecoveryCheckpoint(kimiProviderId, kimiRuntimeAccountId, "runtime_backfill");
        REQUIRE(kimiBackfill.has_value());
        CHECK(kimiBackfill->outcome == "fetch_failed");
        CHECK(kimiBackfill->comparisonResult == "not_available");

        const auto openaiUsageEvents = storage.getUsageEvents(
            openaiProviderId,
            openaiRuntimeAccountId,
            recoveryStart,
            std::time(nullptr));
        REQUIRE(openaiUsageEvents.size() == 1);
        CHECK(openaiUsageEvents.front().isBackfilled);
        storage.close();

        app.shutdown();
    }

    seedRuntimeState(
        dbPath.path(),
        recoveryStart,
        recoveryStart);

    {
        AppController repeatedApp;
        repeatedApp.setHeadlessForTesting(true);
        repeatedApp.setDatabasePathForTesting(dbPath.path());
        repeatedApp.setProviderManagerForTesting(makeMixedOutcomeProviderManager(providerNow));

        REQUIRE(repeatedApp.init());

        REQUIRE(waitForCondition([&]() {
            const auto runtimeState = repeatedApp.getPersistedRuntimeStateForTesting();
            return runtimeState.has_value() && runtimeState->recoveryMarker.empty();
        }, std::chrono::milliseconds(1500)));

        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        const int openaiProviderId = requireProviderId(storage, "openai");
        const int openaiRuntimeAccountId =
            requireAccountId(storage, openaiProviderId, "openai.runtime_status");
        const auto openaiUsageEvents = storage.getUsageEvents(
            openaiProviderId,
            openaiRuntimeAccountId,
            recoveryStart,
            std::time(nullptr));
        CHECK(openaiUsageEvents.size() == 1);

        const auto openaiGapMarkers = repeatedApp.getGapMarkersForTesting(
            "openai",
            recoveryStart,
            std::time(nullptr));
        CHECK(std::any_of(
            openaiGapMarkers.begin(),
            openaiGapMarkers.end(),
            [](const PersistedGapMarker& marker) {
                return marker.classification == GapClassification::Reconstructed;
            }));

        const auto minimaxGapMarkers = repeatedApp.getGapMarkersForTesting(
            "minimax",
            recoveryStart,
            std::time(nullptr));
        CHECK(std::any_of(
            minimaxGapMarkers.begin(),
            minimaxGapMarkers.end(),
            [](const PersistedGapMarker& marker) {
                return marker.classification == GapClassification::Unknown;
            }));

        const auto kimiGapMarkers = repeatedApp.getGapMarkersForTesting(
            "kimi",
            recoveryStart,
            std::time(nullptr));
        CHECK(std::any_of(
            kimiGapMarkers.begin(),
            kimiGapMarkers.end(),
            [](const PersistedGapMarker& marker) {
                return marker.classification == GapClassification::Unknown;
            }));

        storage.close();
        repeatedApp.shutdown();
    }
}

TEST_CASE("AppController catch-up preserves usage rollups outside complete raw history",
          "[app][runtime][recovery][retention]") {
    requireSqlite();

    constexpr std::time_t hour = 3600;
    constexpr std::time_t day = 24 * hour;
    const std::time_t cutoffOffset = GENERATE(0, 12 * 3600, 12 * 3600 + 30 * 60);
    const bool clockRolledBack = GENERATE(false, true);
    CAPTURE(cutoffOffset, clockRolledBack);
    const std::time_t wallClock = std::time(nullptr);
    const std::time_t retentionDay = wallClock - wallClock % day + day;
    const std::time_t retentionRun = retentionDay + cutoffOffset;
    const std::time_t now = retentionRun - (clockRolledBack ? 2 * day : 0);
    const std::time_t cutoffDay = retentionDay - 90 * day;
    const std::time_t cutoff = cutoffDay + cutoffOffset;
    const std::time_t cutoffHour = cutoff - cutoff % hour;
    const std::time_t retainedDay = retentionDay - 100 * day;
    const std::time_t recentDay = retentionDay - 3 * day;

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true);
    seedRuntimeState(dbPath.path(), retainedDay, retainedDay);

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    REQUIRE(SettingsService(storage).setString("retention.last_run_utc", toUtcIso(retentionRun)));

    const int providerId = requireProviderId(storage, "openai");
    const int accountId = ensureRuntimeAccountId(storage, "openai", "OpenAI");
    const auto seed = [&](std::time_t eventTime, int tokens) {
        insertUsageEvent(storage, providerId, accountId, toUtcIso(eventTime), "gpt-5", tokens, 0);
    };
    seed(retainedDay + 300, 700);
    seed(cutoff - 300, 50);
    seed(cutoff, 11);
    seed(recentDay + 300, 3);
    REQUIRE(storage.rebuildUsageRollups(UsageRollupResolution::Daily, providerId, accountId, retainedDay, now));
    REQUIRE(storage.rebuildUsageRollups(UsageRollupResolution::Hourly, providerId, accountId, retainedDay, now));
    REQUIRE(storage.deleteUsageEventsOlderThan(cutoff));
    CHECK(storage.getUsageEvents(providerId, accountId, retainedDay, cutoff - 1).empty());
    seed(cutoff + 300, 23);
    seed(recentDay + 600, 7);
    storage.close();

    AppController app;
    app.setHeadlessForTesting(true);
    app.setCurrentTimeForTesting(now);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(makeProviderManager({makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now)}));
    REQUIRE(app.init());
    REQUIRE(waitForCondition([&]() {
        const auto runtime = app.getPersistedRuntimeStateForTesting();
        return runtime && runtime->recoveryMarker.empty();
    }));
    app.shutdown();

    REQUIRE(storage.init(dbPath.path()));
    const auto bucketTokens = [&](UsageRollupResolution resolution, std::time_t bucketStart) {
        const auto rollups = storage.getUsageRollups(resolution, providerId, accountId, bucketStart, bucketStart);
        CHECK(rollups.size() == 1);
        return rollups.empty() ? 0LL : rollups.front().totalTokens;
    };
    CHECK(bucketTokens(UsageRollupResolution::Daily, retainedDay) == 700);
    CHECK(bucketTokens(UsageRollupResolution::Daily, cutoffDay) == (cutoff == cutoffDay ? 34 : 61));
    CHECK(bucketTokens(UsageRollupResolution::Hourly, cutoffHour) == (cutoff == cutoffHour ? 34 : 61));
    CHECK(bucketTokens(UsageRollupResolution::Daily, recentDay) == 10);
    CHECK(bucketTokens(UsageRollupResolution::Hourly, recentDay) == 10);
}

TEST_CASE("AppController refreshes OpenAI Codex quotas when the local rollout snapshot changes",
          "[app][runtime][openai][codex]") {
    requireSqlite();

    TempTestDatabase dbPath;
    TempTestDirectory userProfileRoot("jistats_codex_refresh");
    const bool fallback = GENERATE(false, true);
    const auto rolloutPath = userProfileRoot.path() / ".codex" / "sessions" / "2026" / "04" / "19" /
                             (fallback ? "rollout-a.jsonl" : "rollout-live.jsonl");
    const std::time_t now = std::time(nullptr);

    if (GENERATE(true, false)) {
        writeCodexRolloutFile(rolloutPath, 25.0, now, now + (5 * 3600));
    }
    ScopedEnvironmentVariable codexHome("CODEX_HOME", fallback ? "" : (userProfileRoot.path() / ".codex").string());
    ScopedEnvironmentVariable profile("USERPROFILE", "");
    ScopedEnvironmentVariable home("HOME", userProfileRoot.path().string());

    auto openaiProvider = std::make_shared<ControlledQuotaProviderAdapter>(
        "openai", "OpenAI", makeQuotaResponse(now, 25, 100, "interval", "openai_subscription_codex_local"));
    auto providerManager = std::make_shared<ProviderManager>();
    providerManager->addProvider(openaiProvider);
    std::atomic<int> rolloutSamples{0};

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setOpenAICodexRefreshPollIntervalForTesting(25);
    app.setBeforeCodexRolloutSampleForTesting([&]() { ++rolloutSamples; });

    REQUIRE(app.init());
    REQUIRE_FALSE(app.getDashboardViewModelForTesting().preferences.openaiSubscriptionTrackingEnabled);
    CHECK(openaiProvider->getQuotaFetchCount() == 0);
    CHECK(rolloutSamples.load() == 0);

    auto preferences = app.getDashboardViewModelForTesting().preferences;
    preferences.openaiSubscriptionTrackingEnabled = true;
    app.applyDashboardPreferencesForTesting(preferences);

    auto hasQuota = [&app](long long used) {
        const auto model = app.getDashboardViewModelForTesting();
        const auto* provider = findProviderStatus(model, "openai");
        return provider && !provider->quotas.empty() && provider->quotas.front().used == used;
    };
    REQUIRE(hasQuota(25));
    REQUIRE(waitForCondition([&]() { return rolloutSamples.load() >= 3; }));
    CHECK(openaiProvider->getQuotaFetchCount() == 1);
    const auto refreshQuota = [&](const std::filesystem::path& changedPath, long long used, int offsetSeconds) {
        openaiProvider->setQuotaResponse(
            makeQuotaResponse(now + offsetSeconds, used, 100, "interval", "openai_subscription_codex_local"));
        writeCodexRolloutFile(changedPath, static_cast<double>(used), now + offsetSeconds, now + (5 * 3600));
        std::error_code error;
        std::filesystem::last_write_time(
            changedPath, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(offsetSeconds), error);
        REQUIRE_FALSE(error);
        REQUIRE(waitForCondition([&]() { return hasQuota(used); }, std::chrono::milliseconds(1500)));
    };
    refreshQuota(rolloutPath, 40, 60);
    refreshQuota(rolloutPath.parent_path().parent_path() / "20" / "rollout-new.jsonl", 65, 120);

    app.shutdown();
}

TEST_CASE("An empty Codex folder changes from setup to offline only after observing quota",
          "[app][openai][quota_freshness]") {
    requireSqlite();
    TempTestDatabase db;
    seedStartupPreferences(db.path(), false, false, true);
    TempTestDirectory home("jistats_codex_setup");
    ScopedEnvironmentVariable codexHome("CODEX_HOME", home.path().string());
    ScopedEnvironmentVariable localOnly("JISTATS_CODEX_EXE", "");
    auto manager = std::make_shared<ProviderManager>();
    manager->addProvider(std::make_shared<OpenAIAdapter>());
    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(db.path());
    app.setProviderManagerForTesting(manager);
    REQUIRE(app.init());
    const auto read = [&]() {
        app.refreshRuntimeForTesting();
        const auto dashboard = app.getDashboardViewModelForTesting();
        const auto* provider = findProviderStatus(dashboard, "openai");
        REQUIRE(provider);
        return *provider;
    };
    const auto setup = read();
    CHECK(setup.state == ProviderState::Sample);
    CHECK_FALSE(setup.lastKnownQuota.has_value());
    const auto path = home.path() / "sessions" / "rollout-local.jsonl";
    const auto now = std::time(nullptr);
    writeCodexRolloutFile(path, 20.0, now, now + 3600);
    CHECK(read().state == ProviderState::Live);
    const bool toggle = GENERATE(false, true);
    auto preferences = app.getDashboardViewModelForTesting().preferences;
    if (toggle) {
        preferences.openaiSubscriptionTrackingEnabled = false;
        app.applyDashboardPreferencesForTesting(preferences);
        CHECK_FALSE(findProviderStatus(app.getDashboardViewModelForTesting(), "openai"));
    }
    REQUIRE(std::filesystem::remove(path));
    if (toggle) {
        preferences.openaiSubscriptionTrackingEnabled = true;
        app.applyDashboardPreferencesForTesting(preferences);
    }
    const auto missing = read();
    CHECK(missing.state == ProviderState::Offline);
    REQUIRE(missing.lastKnownQuota.has_value());
    REQUIRE(missing.lastKnownQuota->quotas.size() == 1);
    CHECK(missing.lastKnownQuota->quotas.front().remaining == 80);
    app.shutdown();
}

TEST_CASE("AppController classifies Codex quota freshness from the rollout observation time",
          "[app][runtime][openai][codex][quota_freshness]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true, true);
    TempTestDirectory codexHome("jistats_codex_freshness");
    ScopedEnvironmentVariable codexHomeEnv("CODEX_HOME", codexHome.path().string());

    const std::time_t now = std::time(nullptr);
    const int ageSeconds = GENERATE(-1, 60, 7200);
    const bool undated = ageSeconds < 0;
    const std::time_t eventTime = undated ? 0 : now - ageSeconds;
    const auto rolloutPath = codexHome.path() / "sessions" / "rollout-freshness.jsonl";
    writeCodexRolloutFile(rolloutPath, 25.0, eventTime, now + 3600);

    auto adapter = std::make_shared<OpenAIAdapter>();
    auto providers = std::make_shared<ProviderManager>();
    providers->addProvider(adapter);
    ScopedTrayTestHandler trayHandler(
        [](TrayController::TestOperation, TrayStatus, const std::string&, std::string&) { return true; });
    AppController app;
    app.setCurrentTimeForTesting(now);
    app.setTaskbarTestModeForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providers);
    REQUIRE(app.init());

    const char* expected = undated ? "Unknown" : (ageSeconds < 3600 ? "Live" : "Stale");
    for (int read = 0; read < 2; ++read) {
        const auto quota = adapter->fetchQuota();
        REQUIRE(quota.success);
        CHECK(quota.snapshotTime == eventTime);
        app.refreshRuntimeForTesting();
        const auto dashboard = app.getDashboardViewModelForTesting();
        const auto* openai = findProviderStatus(dashboard, "openai");
        REQUIRE(openai != nullptr);
        CHECK(providerStateLabel(openai->state) == expected);
        CHECK(parseRuntimeTimestamp(openai->lastSyncTime) == eventTime);
        REQUIRE(openai->quotas.size() == 1);
        CHECK(openai->quotas.front().remaining == 75);
    }
    if (undated) {
        const auto trayState = app.getTrayStateForTesting();
        CHECK(trayState.status == TrayStatus::Warning);
        CHECK(trayState.tooltip.find("Unknown") != std::string::npos);
        REQUIRE(std::filesystem::remove(rolloutPath));
        for (int read = 0; read < 2; ++read) {
            app.refreshRuntimeForTesting();
            const auto dashboard = app.getDashboardViewModelForTesting();
            const auto* openai = findProviderStatus(dashboard, "openai");
            REQUIRE(openai != nullptr);
            CHECK(openai->state == ProviderState::Offline);
            REQUIRE(openai->lastKnownQuota.has_value());
            CHECK(openai->lastKnownQuota->lastSyncTime.empty());
            REQUIRE(openai->lastKnownQuota->quotas.size() == 1);
            CHECK(openai->lastKnownQuota->quotas.front().remaining == 75);
        }
    }
    app.shutdown();

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const auto snapshots = storage.execute("SELECT snapshot_time_utc FROM quota_snapshots;");
    REQUIRE(snapshots.success());
    if (undated) {
        CHECK(snapshots.rowCount() == 0);
    } else {
        REQUIRE(snapshots.rowCount() > 0);
        CHECK(parseRuntimeTimestamp(snapshots.getString(0, 0)) == eventTime);
    }
}

TEST_CASE("AppController applies taskbar overlay preference toggles without leaving stale taskbar metrics", "[app][runtime]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);
    auto liveProvider = makeCurrentQuotaProvider("openai", "OpenAI", 1305, 1500, now, "monthly");
    auto providerManager = makeProviderManager({liveProvider});

    AppController app;
    app.setTaskbarTestModeForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());

    DashboardPreferences preferences = app.getDashboardViewModelForTesting().preferences;
    REQUIRE(preferences.taskbarOverlayEnabled);
    REQUIRE_FALSE(app.getTaskbarMetricsForTesting().empty());

    preferences.taskbarOverlayEnabled = false;
    app.applyDashboardPreferencesForTesting(preferences);

    const DashboardViewModel disabledViewModel = app.getDashboardViewModelForTesting();
    CHECK_FALSE(disabledViewModel.preferences.taskbarOverlayEnabled);
    CHECK(app.getTaskbarMetricsForTesting().empty());

    preferences.taskbarOverlayEnabled = true;
    app.applyDashboardPreferencesForTesting(preferences);

    const DashboardViewModel reenabledViewModel = app.getDashboardViewModelForTesting();
    CHECK(reenabledViewModel.preferences.taskbarOverlayEnabled);
    const std::vector<TaskbarMetrics> taskbarMetrics = app.getTaskbarMetricsForTesting();
    REQUIRE_FALSE(taskbarMetrics.empty());
    CHECK(taskbarMetrics.front().providerKey == "openai");

    app.shutdown();
}

TEST_CASE("AppController displays and saves one Codex allowance per observed window",
          "[app][runtime][openai][codex][quota_windows]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true, true);
    TempTestDirectory codexHome("jistats_codex_windows");
    ScopedEnvironmentVariable codexHomeEnv("CODEX_HOME", codexHome.path().string());
    std::filesystem::create_directories(codexHome.path() / "sessions");
    const std::time_t now = std::time(nullptr);
    enum class QuotaWindowCase { WeeklyOnly, Paired, LegacyPlaceholder };
    const auto windowCase =
        GENERATE(QuotaWindowCase::WeeklyOnly, QuotaWindowCase::Paired, QuotaWindowCase::LegacyPlaceholder);
    const bool paired = windowCase != QuotaWindowCase::WeeklyOnly;
    const std::time_t primaryReset = now;
    const std::time_t weeklyReset = now + 86400;
    const std::string primary =
        paired ? R"json({"used_percent":6,"window_minutes":300,"resets_at":)json" + std::to_string(primaryReset) + "}"
               : "null";
    std::ofstream rollout(codexHome.path() / "sessions" / "rollout-windows.jsonl");
    REQUIRE(rollout.is_open());
    rollout << R"json({"type":"event_msg","timestamp":")json" << toUtcIso(now)
            << R"json(","payload":{"type":"token_count","rate_limits":{"primary":)json" << primary
            << R"json(,"secondary":{"used_percent":6,"window_minutes":10080,"resets_at":)json" << weeklyReset << "}}}}";
    rollout.close();
    REQUIRE(rollout.good());

    auto adapter = std::make_shared<OpenAIAdapter>();
    const QuotaResponse quota = adapter->fetchQuota();
    REQUIRE(quota.success);
    CHECK(quota.windowType == (paired ? "interval" : "weekly"));
    CHECK(quota.remaining == 94);
    CHECK(quota.secondaryLimit == (paired ? 100 : 0));
    if (paired) {
        CHECK(quota.secondaryWindowType == "weekly");
        CHECK(quota.secondaryRemaining == 94);
    }

    auto providers = std::make_shared<ProviderManager>();
    providers->addProvider(adapter);
    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providers);
    REQUIRE(app.init());

    const auto summaries = app.getDashboardUsageProgressSummariesForTesting();
    const auto isCodexSummary = [](const DashboardSummaryItem& item) { return item.label == "ChatGPT / Codex"; };
    REQUIRE(std::count_if(summaries.begin(), summaries.end(), isCodexSummary) == 1);
    const auto summary = std::find_if(summaries.begin(), summaries.end(), isCodexSummary);
    CHECK(summary->badge == (paired ? "5-hour: 94% last reading" : "7-day: 94% remaining"));
    CHECK(summary->secondaryBadge == (paired ? "7-day: 94% remaining" : ""));
    app.shutdown();

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const auto snapshots =
        storage.execute("SELECT plans.quota_window, quota_snapshots.remaining_value FROM quota_snapshots "
                        "JOIN plans ON plans.id = quota_snapshots.plan_id ORDER BY plans.quota_window;");
    REQUIRE(snapshots.success());
    REQUIRE(snapshots.rowCount() == (paired ? 2 : 1));
    if (paired) {
        CHECK(snapshots.getString(0, 0) == "interval");
        CHECK(snapshots.getInt64(0, 1) == 94);
    }
    CHECK(snapshots.getString(snapshots.rowCount() - 1, 0) == "weekly");
    CHECK(snapshots.getInt64(snapshots.rowCount() - 1, 1) == 94);

    if (windowCase == QuotaWindowCase::LegacyPlaceholder) {
        REQUIRE(storage
                    .execute("UPDATE quota_snapshots SET window_start_utc = snapshot_time_utc, "
                             "window_end_utc = snapshot_time_utc "
                             "WHERE plan_id IN (SELECT id FROM plans WHERE plan_key = "
                             "'openai_subscription_codex_local:interval');")
                    .success());
    }

    if (!paired) {
        REQUIRE(
            storage
                .execute("INSERT INTO plans (account_id, plan_key, plan_type, display_name, quota_window, limit_value) "
                         "SELECT account_id, 'openai_subscription_codex_local:interval', plan_type, display_name, "
                         "'interval', limit_value "
                         "FROM plans WHERE plan_key = 'openai_subscription_codex_local:weekly';")
                .success());
    }
    // Replay both observed windows and, for the weekly-only case, mimic the old interval copy.
    REQUIRE(
        storage
            .execute(
                "INSERT INTO quota_snapshots (provider_id, account_id, plan_id, snapshot_time_utc, window_start_utc, "
                "window_end_utc, used_value, limit_value, confidence_tier, basis_summary, quota_dimension, "
                "remaining_value, "
                "is_reconciled) "
                "SELECT qs.provider_id, qs.account_id, copy.id, qs.snapshot_time_utc, qs.window_start_utc, "
                "qs.window_end_utc, "
                "qs.used_value, qs.limit_value, qs.confidence_tier, qs.basis_summary, qs.quota_dimension, "
                "qs.remaining_value, "
                "qs.is_reconciled FROM quota_snapshots qs JOIN plans original ON original.id = qs.plan_id "
                "JOIN plans copy ON copy.account_id = qs.account_id "
                "WHERE original.plan_key GLOB 'openai_subscription_codex_local:*' "
                "AND (copy.plan_key = original.plan_key OR ? = 'legacy');",
                {paired ? "paired" : "legacy"})
            .success());
    storage.close();

    AppController restarted;
    // Declare the promise after the controller so a failed assertion releases the worker before shutdown joins it.
    std::promise<void> releasePublication;
    const auto publicationReleased = releasePublication.get_future().share();
    restarted.setBeforeRuntimePublicationForTesting([publicationReleased]() { publicationReleased.wait(); });
    restarted.setHeadlessForTesting(true);
    restarted.setDatabasePathForTesting(dbPath.path());
    restarted.setProviderManagerForTesting(providers);
    REQUIRE(restarted.init());
    const auto startup = restarted.getDashboardViewModelForTesting();
    const auto* openai = findProviderStatus(startup, "openai");
    REQUIRE(openai != nullptr);
    REQUIRE(openai->quotas.size() == (paired ? 2 : 1));
    const auto expectedPrimaryReset = windowCase == QuotaWindowCase::LegacyPlaceholder ? 0 : primaryReset;
    for (const auto& cachedQuota : openai->quotas) {
        CAPTURE(cachedQuota.windowType);
        CHECK(cachedQuota.providerSurface == quota.providerSurface);
        CHECK(cachedQuota.windowResetAt == (cachedQuota.windowType == "weekly" ? weeklyReset : expectedPrimaryReset));
    }
    const auto startupBars = restarted.getDashboardUsageProgressSummariesForTesting();
    CHECK(std::count_if(startupBars.begin(), startupBars.end(),
                        [](const DashboardSummaryItem& item) { return item.badge == "7-day: 94% remaining"; }) == 1);
    releasePublication.set_value();
    restarted.shutdown();
}

TEST_CASE("AppController records each dated Codex percentage observation once",
          "[app][runtime][codex][quota_history]") {
    requireSqlite();
    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true, true);
    const std::time_t now = std::time(nullptr);
    const std::time_t first = now - 120;
    const bool windowKnown = GENERATE(false, true);
    CAPTURE(windowKnown);
    auto quota = makeQuotaResponse(first, 25, 100, "interval", "openai_subscription_codex_local");
    quota.windowStart = windowKnown ? first - 3600 : 0;
    quota.windowEnd = windowKnown ? first + 3600 : 0;
    auto codex = std::make_shared<ControlledQuotaProviderAdapter>("openai", "OpenAI", quota);
    auto countBased =
        makeCurrentQuotaProvider("minimax", "MiniMax", 41, 120, now, "interval", "minimax_subscription_coding_plan");
    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    auto providers = std::make_shared<ProviderManager>();
    providers->addProvider(codex);
    providers->addProvider(countBased);
    app.setProviderManagerForTesting(providers);
    REQUIRE(app.init());
    app.refreshRuntimeForTesting();
    app.refreshRuntimeForTesting();

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    auto snapshots = storage.execute(
        "SELECT qs.quota_dimension, qs.remaining_value FROM quota_snapshots qs "
        "JOIN plans pl ON pl.id = qs.plan_id WHERE pl.plan_key = 'openai_subscription_codex_local:interval';");
    REQUIRE(snapshots.success());
    CHECK(snapshots.rowCount() == 1);
    CHECK(snapshots.getString(0, 0) == "percent");
    CHECK(snapshots.getInt64(0, 1) == 75);
    auto countUnits = storage.execute(
        "SELECT DISTINCT qs.quota_dimension FROM quota_snapshots qs JOIN providers p ON p.id = qs.provider_id "
        "WHERE p.provider_key = 'minimax';");
    REQUIRE(countUnits.success());
    REQUIRE(countUnits.rowCount() == 1);
    CHECK(countUnits.getString(0, 0) == "requests");

    const int providerId = requireProviderId(storage, "openai");
    const int accountId = requireAccountId(storage, providerId, "openai.runtime_status");
    REQUIRE(storage
                .execute("UPDATE quota_snapshots SET quota_dimension = 'requests', "
                         "window_start_utc = COALESCE(NULLIF(window_start_utc, ''), snapshot_time_utc), "
                         "window_end_utc = COALESCE(NULLIF(window_end_utc, ''), snapshot_time_utc) "
                         "WHERE account_id = ?;",
                         {std::to_string(accountId)})
                .success());
    app.refreshRuntimeForTesting();

    ++quota.snapshotTime;
    codex->setQuotaResponse(quota);
    app.refreshRuntimeForTesting();
    quota.used = 40;
    quota.remaining = 60;
    codex->setQuotaResponse(quota);
    app.refreshRuntimeForTesting();
    app.refreshRuntimeForTesting();
    snapshots = storage.execute(
        "SELECT qs.quota_dimension, qs.remaining_value FROM quota_snapshots qs "
        "JOIN plans pl ON pl.id = qs.plan_id WHERE pl.plan_key = 'openai_subscription_codex_local:interval' "
        "ORDER BY qs.id;");
    REQUIRE(snapshots.success());
    REQUIRE(snapshots.rowCount() == 3);
    CHECK(snapshots.getInt64(0, 1) == 75);
    CHECK(snapshots.getInt64(1, 1) == 75);
    CHECK(snapshots.getInt64(2, 1) == 60);

    const auto dashboard = app.getDashboardViewModelForTesting();
    app.shutdown();
    // Simulate a second identical history row already present before this fix.
    REQUIRE(storage
                .execute("INSERT INTO quota_snapshots (provider_id, account_id, plan_id, snapshot_time_utc, "
                         "window_start_utc, window_end_utc, used_value, limit_value, remaining_value, "
                         "confidence_tier, quota_dimension) "
                         "SELECT provider_id, account_id, plan_id, snapshot_time_utc, window_start_utc, "
                         "window_end_utc, used_value, limit_value, remaining_value, confidence_tier, quota_dimension "
                         "FROM quota_snapshots WHERE account_id = ? ORDER BY id LIMIT 1;",
                         {std::to_string(accountId)})
                .success());

    auto scope = dashboard.preferences;
    scope.analysisSelectedProviderId = "openai";
    scope.analysisSelectedAccountId = "openai.runtime_status";
    scope.analysisDateRangePreset = AnalysisDateRangePreset::Last7Days;
    AnalysisQueryEngine engine(storage);
    const auto analysis = engine.buildViewModel(dashboard, scope, now);
    REQUIRE(analysis.quotaTrendSeries.size() == 1);
    CHECK(analysis.quotaTrendSeries.front().quotaDimension == "percent");
    CHECK(analysis.quotaTrendSeries.front().points.size() == 3);
    CHECK(analysis.quotaTrendSeries.front().latestRemainingValue == 60);

    REQUIRE(storage.rebuildQuotaSnapshotRollups(providerId, accountId, first, now));
    REQUIRE(storage
                .execute("UPDATE quota_snapshot_rollups_daily SET quota_dimension = 'requests' "
                         "WHERE account_id = ?;",
                         {std::to_string(accountId)})
                .success());
    REQUIRE(
        storage.execute("DELETE FROM quota_snapshots WHERE account_id = ?;", {std::to_string(accountId)}).success());
    scope.analysisDateRangePreset = AnalysisDateRangePreset::Custom;
    scope.analysisCustomRangeStartUtc = now - 30 * 86400;
    scope.analysisCustomRangeEndUtc = now;
    const auto retained = engine.buildViewModel(dashboard, scope, now);
    REQUIRE(retained.quotaTrendSeries.size() == 1);
    CHECK(retained.quotaTrendSeries.front().quotaDimension == "percent");
    REQUIRE_FALSE(retained.quotaTrendSeries.front().points.empty());
    CHECK(retained.quotaTrendSeries.front().points.back().dailyRollup);
}

TEST_CASE("AppController preserves the latest same-second Codex balance across replay and restart",
          "[app][runtime][codex][quota_history]") {
    requireSqlite();
    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true);
    TempTestDirectory codexHome("jistats_codex_quota_replay");
    ScopedEnvironmentVariable codexHomeEnv("CODEX_HOME", codexHome.path().string());
    const auto rolloutPath = codexHome.path() / "sessions" / "rollout-balance.jsonl";
    std::filesystem::create_directories(rolloutPath.parent_path());
    const std::time_t capturedAt = std::time(nullptr) - 60;
    const auto writeReading = [&](int used, const char* fraction, int padding) {
        std::string payload = makeCodexRolloutPayload(used, capturedAt, capturedAt + 3600);
        payload.insert(payload.find("Z"), fraction);
        std::ofstream rollout(rolloutPath, std::ios::trunc);
        REQUIRE(rollout.is_open());
        rollout << std::string(padding, ' ') << payload;
        rollout.close();
        REQUIRE(rollout.good());
    };
    enum class ReplayCase { Fractional, WholeSecond, SameTimestamp, Legacy };
    auto replayCase = ReplayCase::Fractional;
    SECTION("Fractional readings preserve a return to an earlier balance") {}
    SECTION("Whole-second reading replays after a fractional reading") {
        replayCase = ReplayCase::WholeSecond;
    }
    SECTION("Two balances at an identical timestamp replay without changing their order") {
        replayCase = ReplayCase::SameTimestamp;
    }
    SECTION("A precise replay upgrades legacy copies before an earlier reading arrives") {
        replayCase = ReplayCase::Legacy;
    }

    const bool wholeSecond = replayCase == ReplayCase::WholeSecond;
    const bool sameTimestamp = replayCase == ReplayCase::SameTimestamp;
    const bool startsAtZero = wholeSecond || sameTimestamp;
    const auto expectedLatest = startsAtZero ? 60 : 75;
    writeReading(25, wholeSecond ? "" : (sameTimestamp ? ".000" : ".100"), 1);
    auto providers = std::make_shared<ProviderManager>();
    providers->addProvider(std::make_shared<OpenAIAdapter>());
    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providers);
    REQUIRE(app.init());
    if (replayCase == ReplayCase::Legacy) {
        StorageService legacyStorage;
        REQUIRE(legacyStorage.init(dbPath.path()));
        REQUIRE(
            legacyStorage
                .execute("UPDATE quota_snapshots SET snapshot_subsecond_ns = NULL, quota_dimension = 'requests';"
                         "INSERT INTO quota_snapshots (provider_id, account_id, plan_id, snapshot_time_utc, "
                         "window_start_utc, window_end_utc, used_value, limit_value, remaining_value, "
                         "confidence_tier, quota_dimension) "
                         "SELECT provider_id, account_id, plan_id, snapshot_time_utc, window_start_utc, "
                         "window_end_utc, used_value, limit_value, remaining_value, confidence_tier, quota_dimension "
                         "FROM quota_snapshots;")
                .success());
        legacyStorage.close();
        writeReading(25, ".100", 2);
        app.refreshRuntimeForTesting();
        writeReading(40, ".050", 3);
        app.refreshRuntimeForTesting();
    } else {
        writeReading(40, sameTimestamp ? "" : ".200", 3);
        app.refreshRuntimeForTesting();
        if (sameTimestamp) {
            writeReading(25, ".000", 7);
            app.refreshRuntimeForTesting();
            writeReading(40, "", 8);
            app.refreshRuntimeForTesting();
            writeReading(25, ".000", 9);
            app.refreshRuntimeForTesting();
        } else if (wholeSecond) {
            writeReading(25, "", 9);
            app.refreshRuntimeForTesting();
            app.refreshRuntimeForTesting();
        } else {
            writeReading(25, ".300", 4);
            app.refreshRuntimeForTesting();
            app.refreshRuntimeForTesting();
            writeReading(40, ".200", 5);
            app.refreshRuntimeForTesting();
            writeReading(25, ".100", 6);
            app.refreshRuntimeForTesting();
        }
    }
    const auto dashboard = app.getDashboardViewModelForTesting();
    app.shutdown();

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const auto snapshots =
        storage.execute("SELECT remaining_value, snapshot_subsecond_ns FROM quota_snapshots ORDER BY id;");
    REQUIRE(snapshots.success());
    CHECK(snapshots.rowCount() == (startsAtZero ? 2 : 3));
    CHECK(snapshots.getString(0, 1) == (startsAtZero ? "0" : "100000000"));
    if (sameTimestamp) {
        CHECK(snapshots.getString(1, 1) == "0");
        CHECK(snapshots.getInt(0, 0) == 75);
        CHECK(snapshots.getInt(1, 0) == 60);
    }
    if (replayCase == ReplayCase::Legacy) {
        CHECK(snapshots.getString(1, 1) == "100000000");
    }

    auto scope = dashboard.preferences;
    scope.analysisSelectedProviderId = "openai";
    scope.analysisSelectedAccountId = "openai.runtime_status";
    AnalysisQueryEngine engine(storage);
    const auto history = engine.buildViewModel(dashboard, scope, capturedAt + 60);
    REQUIRE(history.quotaTrendSeries.size() == 1);
    CHECK(history.quotaTrendSeries.front().points.size() == (replayCase == ReplayCase::Fractional ? 3 : 2));
    CHECK(history.quotaTrendSeries.front().latestRemainingValue == expectedLatest);
    const int providerId = requireProviderId(storage, "openai");
    const int accountId = requireAccountId(storage, providerId, "openai.runtime_status");
    REQUIRE(storage.rebuildQuotaSnapshotRollups(providerId, accountId, capturedAt, capturedAt));
    const auto rollup =
        storage.execute("SELECT latest_remaining_value, sample_count FROM quota_snapshot_rollups_daily;");
    REQUIRE(rollup.success());
    REQUIRE(rollup.rowCount() == 1);
    CHECK(rollup.getInt(0, 0) == expectedLatest);
    CHECK(rollup.getInt(0, 1) == (replayCase == ReplayCase::Fractional ? 3 : 2));
    storage.close();

    AppController restarted;
    std::promise<void> releasePublication;
    const auto ready = releasePublication.get_future().share();
    restarted.setBeforeRuntimePublicationForTesting([ready]() { ready.wait(); });
    restarted.setHeadlessForTesting(true);
    restarted.setDatabasePathForTesting(dbPath.path());
    restarted.setProviderManagerForTesting(providers);
    REQUIRE(restarted.init());
    const auto cached = restarted.getDashboardViewModelForTesting();
    const auto* openai = findProviderStatus(cached, "openai");
    REQUIRE(openai != nullptr);
    REQUIRE(openai->quotas.size() == 1);
    CHECK(openai->quotas.front().remaining == expectedLatest);
    releasePublication.set_value();
    restarted.shutdown();
}

TEST_CASE("Cursor quota history keeps one allowance across a database upgrade",
          "[app][runtime][quota_history][cursor]") {
    requireSqlite();
    TempTestDatabase dbPath;
    const std::time_t now = std::time(nullptr);
    const std::time_t legacyTime = now - 86400;
    const std::time_t reset = now + 86400;
    seedStartupPreferences(dbPath.path(), false, false);
    seedPersistedQuotaSnapshot(dbPath.path(), "cursor", "cursor.runtime_status", "Cursor",
                               "cursor_subscription_api:monthly", "Subscription", "monthly", legacyTime, 22, 100, 78);
    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        REQUIRE(SettingsService(storage).setBool("runtime.cursor_subscription_tracking_enabled", true));
        REQUIRE(storage
                    .execute("UPDATE quota_snapshots SET quota_dimension = 'percent', window_start_utc = '', "
                             "window_end_utc = ?;",
                             {formatTimeUtcIsoForTest(reset)})
                    .success());
        REQUIRE(
            storage
                .execute("INSERT INTO quota_snapshots (provider_id, account_id, plan_id, snapshot_time_utc, "
                         "window_start_utc, "
                         "window_end_utc, used_value, limit_value, remaining_value, confidence_tier, quota_dimension) "
                         "SELECT provider_id, account_id, plan_id, ?, ?, window_end_utc, 40, 100, 60, confidence_tier, "
                         "quota_dimension FROM quota_snapshots;",
                         {formatTimeUtcIsoForTest(legacyTime - 1), formatTimeUtcIsoForTest(reset - 30 * 86400)})
                .success());
        const int providerId = requireProviderId(storage, "cursor");
        const int accountId = requireAccountId(storage, providerId, "cursor.runtime_status");
        REQUIRE(storage.rebuildQuotaSnapshotRollups(providerId, accountId, legacyTime - 1, legacyTime));
        REQUIRE(storage.execute("DELETE FROM schema_version WHERE version > 19;").success());
    }

    auto fresh = SubscriptionQuotaAdapter::parseQuotaResponse(
        SubscriptionProvider::Cursor, HttpResponse{true, 200, R"({"planUsage":{"totalPercentUsed":30}})", {}}, now);
    REQUIRE(fresh.success);
    std::promise<void> releaseQuota;
    auto provider = std::make_shared<ControlledQuotaProviderAdapter>("cursor", "Cursor", std::move(fresh),
                                                                     releaseQuota.get_future().share());
    auto providerManager = std::make_shared<ProviderManager>();
    providerManager->addProvider(provider);
    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());
    const auto cached = app.getDashboardViewModelForTesting();
    const int completedFetches = provider->getCompletedQuotaFetchCount();
    releaseQuota.set_value();
    CHECK(completedFetches == 0);
    const auto* cursor = findProviderStatus(cached, "cursor");
    REQUIRE(cursor != nullptr);
    REQUIRE(cursor->quotas.size() == 1);
    CHECK(cursor->quotas.front().windowType == "subscription");
    CHECK(cursor->quotas.front().remaining == 78);
    CHECK(cursor->quotas.front().windowResetAt == reset);
    REQUIRE(waitForCondition(
        [&app]() {
            const auto model = app.getDashboardViewModelForTesting();
            const auto* live = findProviderStatus(model, "cursor");
            return live && !live->quotas.empty() && live->quotas.front().remaining == 70;
        },
        std::chrono::seconds(5)));
    const auto dashboard = app.getDashboardViewModelForTesting();
    app.shutdown();

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    auto scope = dashboard.preferences;
    scope.analysisSelectedProviderId = "cursor";
    scope.analysisSelectedAccountId = "cursor.runtime_status";
    AnalysisQueryEngine engine(storage);
    scope.analysisCustomRangeStartUtc = now - 30 * 86400;
    scope.analysisCustomRangeEndUtc = now;
    for (const auto preset : {AnalysisDateRangePreset::Last7Days, AnalysisDateRangePreset::Custom}) {
        CAPTURE(static_cast<int>(preset));
        scope.analysisDateRangePreset = preset;
        const auto history = engine.buildViewModel(dashboard, scope, now);
        REQUIRE(history.quotaTrendSeries.size() == 2);
        const auto neutral = std::find_if(history.quotaTrendSeries.begin(), history.quotaTrendSeries.end(),
                                          [](const auto& series) { return series.windowLabel == "subscription"; });
        REQUIRE(neutral != history.quotaTrendSeries.end());
        REQUIRE(neutral->points.size() == 2);
        CHECK(neutral->points[0].snapshotTime == legacyTime);
        CHECK(neutral->points[0].remainingValue == 78);
        CHECK(neutral->points[1].snapshotTime == now);
        CHECK(neutral->points[1].remainingValue == 70);
        const auto monthly = std::find_if(history.quotaTrendSeries.begin(), history.quotaTrendSeries.end(),
                                          [](const auto& series) { return series.windowLabel == "30d"; });
        REQUIRE(monthly != history.quotaTrendSeries.end());
        REQUIRE(monthly->points.size() == 1);
        CHECK(monthly->points.front().remainingValue == 60);
    }
}

TEST_CASE("Codex startup keeps matching windows in separate accounts and retains an unexpired sibling",
          "[app][codex][quota_windows]") {
    requireSqlite();
    TempTestDatabase db;
    const bool expired = GENERATE(false, true);
    const auto now = std::time(nullptr);
    const auto reset = now + (expired ? -10 : 3600);
    const auto older = toUtcIso(now - 600);
    for (auto key : {"openai.runtime_status", "other", "legacy"}) {
        seedPersistedQuotaSnapshot(db.path(), "openai", key, "Codex", "openai_subscription_codex_local:interval",
                                   "Codex", "interval", now - 60, 30, 100, 70);
    }
    {
        StorageService storage;
        REQUIRE(storage.init(db.path()));
        REQUIRE(SettingsService(storage).setBool("runtime.openai_subscription_tracking_enabled", true));
        // Identical interval rows exercise the seen set. The third account's interval spans a week
        // and matches the first account's weekly values, but has no weekly copy of its own.
        REQUIRE(storage
                    .execute("UPDATE quota_snapshots SET window_start_utc=?,window_end_utc=? WHERE account_id IN "
                             "(SELECT id FROM accounts WHERE account_key='legacy')",
                             {toUtcIso(reset - 7 * 86400), toUtcIso(reset)})
                    .success());
        REQUIRE(storage
                    .execute("INSERT INTO plans(account_id,plan_key,plan_type,display_name,quota_window,limit_value) "
                             "SELECT id, 'openai_subscription_codex_local:weekly','subscription','Codex','weekly',100 "
                             "FROM accounts WHERE account_key='openai.runtime_status'")
                    .success());
        REQUIRE(
            storage
                .execute(
                    "INSERT INTO quota_snapshots(provider_id,account_id,plan_id,snapshot_time_utc,"
                    "window_start_utc,window_end_utc,used_value,limit_value,remaining_value,confidence_tier,"
                    "basis_summary,quota_dimension,is_reconciled) "
                    "SELECT a.provider_id,a.id,p.id,?,?,?,30,100,70,'high','Codex','percent',0 FROM plans p "
                    "JOIN accounts a ON p.account_id=a.id WHERE p.plan_key='openai_subscription_codex_local:weekly'",
                    {older, toUtcIso(reset - 7 * 86400), toUtcIso(reset)})
                .success());
    }
    AppController app;
    std::promise<void> release;
    const auto ready = release.get_future().share();
    app.setBeforeRuntimePublicationForTesting([ready] { ready.wait(); });
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(db.path());
    app.setProviderManagerForTesting(makeProviderManager(
        {makeCurrentQuotaProvider("openai", "OpenAI", 45, 100, now, "interval", "openai_subscription_codex_local")}));
    REQUIRE(app.init());
    const auto cached = app.getDashboardViewModelForTesting();
    REQUIRE(cached.providers.size() == 3);
    for (const auto& provider : cached.providers) {
        CAPTURE(provider.accountId);
        const bool hasWeek = !expired && provider.accountId == "openai.runtime_status";
        REQUIRE(provider.quotas.size() == (hasWeek ? 2 : 1));
        CHECK(provider.quotas.front().windowType == "interval");
        if (hasWeek) {
            CHECK(provider.quotas.back().observationTime == older);
            CHECK(provider.quotas.back().windowResetAt == reset);
        }
    }
    release.set_value();
    REQUIRE(waitForCondition([&] {
        const auto live = app.getDashboardViewModelForTesting();
        return live.providers.size() == 1 && !live.providers.front().quotas.empty() &&
               live.providers.front().quotas.front().used == 45;
    }));
    const auto live = app.getDashboardViewModelForTesting();
    REQUIRE(live.providers.front().quotas.size() == (expired ? 1 : 2));
    if (!expired)
        CHECK(live.providers.front().quotas.back().observationTime == older);
    app.shutdown();
}

TEST_CASE("Startup and partial refresh keep only compatible subscription windows", "[app][quota_history][staggered]") {
    requireSqlite();
    const bool cursor = GENERATE(false, true);
    const std::string scenario = GENERATE("open", "expired", "replaced");
    CAPTURE(cursor, scenario);
    const std::string provider = cursor ? "cursor" : "kimi";
    const std::string surface = provider + "_subscription_api";
    const std::string primary = cursor ? (scenario == "replaced" ? "monthly" : "auto") : "interval";
    const std::string other = cursor ? "api" : "weekly";
    const auto now = std::time(nullptr);
    const auto reset = now + 7200;
    const auto previous = now - 600;
    TempTestDatabase db;
    seedPersistedQuotaSnapshot(db.path(), provider, provider + ".runtime_status", provider, surface + ":" + primary,
                               "Subscription", primary, now - 60, 20, 100, 80);
    {
        StorageService storage;
        REQUIRE(storage.init(db.path()));
        REQUIRE(SettingsService(storage).setBool(
            cursor ? "runtime.cursor_subscription_tracking_enabled" : "runtime.kimi_code_enabled", true));
        REQUIRE(storage.execute("UPDATE quota_snapshots SET window_end_utc=?", {toUtcIso(reset)}).success());
        REQUIRE(storage
                    .execute("INSERT INTO plans(account_id,plan_key,plan_type,display_name,quota_window,limit_value) "
                             "SELECT account_id,?,'subscription','Subscription',?,100 FROM plans WHERE plan_key=?",
                             {surface + ":" + other, other, surface + ":" + primary})
                    .success());
        const auto addOther = [&](std::time_t capture, std::time_t end) {
            REQUIRE(
                storage
                    .execute("INSERT INTO quota_snapshots(provider_id,account_id,plan_id,snapshot_time_utc,"
                             "window_start_utc,window_end_utc,used_value,limit_value,remaining_value,confidence_tier) "
                             "SELECT a.provider_id,a.id,p.id,?,?,?,65,100,35,'high' FROM plans p "
                             "JOIN accounts a ON a.id=p.account_id WHERE p.plan_key=?",
                             {toUtcIso(capture), toUtcIso(now - 3600), toUtcIso(end), surface + ":" + other})
                    .success());
        };
        addOther(previous, scenario == "expired" ? now - 1 : reset);
        if (scenario == "replaced" && !cursor)
            addOther(now - 120, now - 1);
    }
    auto response = makeQuotaResponse(now, 25, 100, primary, surface);
    response.windowEnd = reset;
    std::promise<void> release;
    auto adapter =
        std::make_shared<ControlledQuotaProviderAdapter>(provider, provider, response, release.get_future().share());
    auto manager = std::make_shared<ProviderManager>();
    manager->addProvider(adapter);
    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(db.path());
    app.setProviderManagerForTesting(manager);
    REQUIRE(app.init());
    const auto startup = app.getDashboardViewModelForTesting();
    release.set_value();
    app.refreshRuntimeForTesting();
    const auto live = app.getDashboardViewModelForTesting();
    for (auto* model : {&startup, &live}) {
        const auto* status = findProviderStatus(*model, provider);
        REQUIRE(status);
        CHECK(status->quotas.size() == (scenario == "open" ? 2 : 1));
        REQUIRE_FALSE(status->quotas.empty());
        CHECK(status->quotas.front().remaining == (model == &startup ? 80 : 75));
        if (status->quotas.size() == 2) {
            CHECK(status->quotas.back().windowType == other);
            CHECK(status->quotas.back().remaining == 35);
            CHECK(parseRuntimeTimestamp(status->quotas.back().observationTime) == previous);
        }
    }
    app.shutdown();
}

TEST_CASE("AppController keeps Cursor Auto ahead of API in cached quota", "[app][runtime][quota_history]") {
    requireSqlite();
    TempTestDatabase dbPath;
    const std::time_t now = std::time(nullptr);
    seedPersistedQuotaSnapshot(dbPath.path(), "cursor", "cursor.runtime_status", "Cursor",
                               "cursor_subscription_api:auto", "Cursor Subscription", "auto", now - 60, 20, 100, 80);
    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        REQUIRE(SettingsService(storage).setBool("runtime.cursor_subscription_tracking_enabled", true));
        REQUIRE(
            storage
                .execute(
                    "INSERT INTO plans (account_id, plan_key, plan_type, display_name, quota_window, limit_value) "
                    "SELECT account_id, 'cursor_subscription_api:api', plan_type, display_name, 'api', limit_value "
                    "FROM plans "
                    "WHERE plan_key = 'cursor_subscription_api:auto';"
                    "INSERT INTO quota_snapshots (provider_id, account_id, plan_id, snapshot_time_utc, "
                    "window_start_utc, "
                    "window_end_utc, used_value, limit_value, remaining_value, confidence_tier) "
                    "SELECT qs.provider_id, qs.account_id, pl.id, qs.snapshot_time_utc, qs.window_start_utc, "
                    "qs.window_end_utc, "
                    "65, 100, 35, qs.confidence_tier FROM quota_snapshots qs "
                    "JOIN plans pl ON pl.account_id = qs.account_id AND pl.plan_key = 'cursor_subscription_api:api';")
                .success());
    }
    seedPersistedQuotaSnapshot(dbPath.path(), "cursor", "cursor.other", "Earlier account",
                               "cursor_subscription_api:auto", "Cursor Subscription", "auto", now - 120, 55, 100, 45);
    AppController app;
    std::promise<void> releasePublication;
    const auto ready = releasePublication.get_future().share();
    app.setBeforeRuntimePublicationForTesting([ready]() { ready.wait(); });
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(makeProviderManager(
        {makeCurrentQuotaProvider("cursor", "Cursor", 25, 100, now, "auto", "cursor_subscription_api")}));
    REQUIRE(app.init());

    const auto cached = app.getDashboardViewModelForTesting();
    const auto* cursor = findProviderStatus(cached, "cursor");
    REQUIRE(cursor != nullptr);
    REQUIRE(cursor->quotas.size() == 2);
    CHECK(cursor->quotas.front().windowType == "auto");
    CHECK(cursor->quotas.front().remaining == 80);
    CHECK(cursor->quotas.back().windowType == "api");
    CHECK(cursor->quotas.back().remaining == 35);
    REQUIRE(cached.providers.size() == 2);
    CHECK(cursor->accountId == "cursor.runtime_status");
    const auto& earlier = cached.providers.back();
    CHECK(earlier.accountId == "cursor.other");
    CHECK(earlier.lastSyncTime != cursor->lastSyncTime);
    REQUIRE(earlier.quotas.size() == 1);
    CHECK(earlier.quotas.front().remaining == 45);
    releasePublication.set_value();
    app.shutdown();
}

TEST_CASE("AppController labels Codex-local quota rows without generic API wording", "[app][runtime]") {
    const std::time_t now = std::time(nullptr);
    auto codexProvider = makeCurrentQuotaProvider(
        "openai",
        "OpenAI",
        25,
        100,
        now,
        "interval",
        "openai_subscription_codex_local");
    auto providerManager = makeProviderManager({codexProvider});

    TempTestDatabase dbPath;
    AppController app;
    app.setDatabasePathForTesting(dbPath.path());
    app.setHeadlessForTesting(true);
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());
    enableAllProviderTracking(app);

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    REQUIRE(viewModel.providers.size() == 1);
    REQUIRE(viewModel.providers.front().quotas.size() == 1);
    CHECK(viewModel.providers.front().quotas.front().planName == "Subscription");
    CHECK(viewModel.providers.front().quotas.front().providerSurface == "openai_subscription_codex_local");

    app.shutdown();
}

TEST_CASE("AppController retains successful Dashboard quota readings through an offline refresh",
          "[app][runtime][quota_retention]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true, true);
    const std::time_t now = std::time(nullptr);
    auto reading = makeQuotaResponse(now - 60, 25, 100, "interval", "openai_subscription_codex_local");
    reading.windowEnd = now + 3600;
    reading.secondaryWindowType = "weekly";
    reading.secondaryWindowEnd = now + 7 * 86400;
    reading.secondaryUsed = 38;
    reading.secondaryLimit = 100;
    reading.secondaryRemaining = 62;

    auto openai = std::make_shared<ControlledQuotaProviderAdapter>("openai", "OpenAI", reading);
    auto minimax = std::make_shared<ControlledQuotaProviderAdapter>(
        "minimax", "MiniMax", makeQuotaResponse(now, 20, 100, "interval", "minimax_subscription_coding_plan"));
    auto manager = std::make_shared<ProviderManager>();
    manager->addProvider(openai);
    manager->addProvider(minimax);

    AppController app;
    app.setHeadlessForTesting(true);
    app.setTaskbarTestModeForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(manager);
    REQUIRE(app.init());
    const auto original = app.getDashboardViewModelForTesting();
    const auto* originalProvider = findProviderStatus(original, "openai");
    REQUIRE(originalProvider != nullptr);
    REQUIRE(originalProvider->state == ProviderState::Live);
    REQUIRE(parseRuntimeTimestamp(originalProvider->lastSyncTime) == reading.snapshotTime);
    CHECK_FALSE(originalProvider->lastKnownQuota.has_value());
    const auto originalMetrics = app.getTaskbarMetricsForTesting();
    REQUIRE(findTaskbarMetric(originalMetrics, "openai") != nullptr);

    openai->setQuotaResponse(makeFailedQuotaResponse("network unreachable"));
    for (int attempt = 0; attempt < 2; ++attempt) {
        app.refreshRuntimeForTesting();
        const auto offline = app.getDashboardViewModelForTesting();
        const auto* offlineProvider = findProviderStatus(offline, "openai");
        REQUIRE(offlineProvider != nullptr);
        CHECK(offline.runtimeState == RuntimeState::Offline);
        CHECK(offlineProvider->state == ProviderState::Offline);
        CHECK(offlineProvider->accountId == originalProvider->accountId);
        CHECK(offlineProvider->quotas.empty());
        REQUIRE(offlineProvider->lastKnownQuota.has_value());
        const auto& retained = *offlineProvider->lastKnownQuota;
        CHECK(retained.lastSyncTime == originalProvider->lastSyncTime);
        REQUIRE(retained.quotas.size() == 1);
        const auto& quota = retained.quotas.front();
        CHECK(quota.remainingPercentage == Catch::Approx(75.0));
        CHECK(quota.windowResetAt == reading.windowEnd);
        CHECK(quota.secondaryRemainingPercentage == Catch::Approx(62.0));
        CHECK(quota.secondaryWindowResetAt == reading.secondaryWindowEnd);
        CHECK(quota.providerSurface == reading.providerSurface);

        const auto summaries = app.getDashboardUsageProgressSummariesForTesting();
        const auto summary = findUsageSummary(summaries, "ChatGPT / Codex");
        REQUIRE(summary.has_value());
        CHECK(summary->percentage == 75);
        CHECK(summary->secondaryPercentage == 62);
        CHECK(findTaskbarMetric(app.getTaskbarMetricsForTesting(), "openai") == nullptr);
    }

    auto failedMiniMax = makeFailedQuotaResponse("network unreachable");
    failedMiniMax.providerSurface = "minimax_subscription_coding_plan";
    minimax->setQuotaResponse(failedMiniMax);
    app.refreshRuntimeForTesting();
    const auto samePlan = app.getDashboardViewModelForTesting();
    const auto* sameMiniMax = findProviderStatus(samePlan, "minimax");
    REQUIRE(sameMiniMax != nullptr);
    REQUIRE(sameMiniMax->lastKnownQuota.has_value());
    CHECK(sameMiniMax->lastKnownQuota->quotas.front().providerSurface == failedMiniMax.providerSurface);

    failedMiniMax.providerSurface = "minimax_subscription_token_plan";
    minimax->setQuotaResponse(failedMiniMax);
    app.refreshRuntimeForTesting();
    const auto switchedPlan = app.getDashboardViewModelForTesting();
    const auto* switchedMiniMax = findProviderStatus(switchedPlan, "minimax");
    REQUIRE(switchedMiniMax != nullptr);
    CHECK(switchedMiniMax->state == ProviderState::Offline);
    CHECK(switchedMiniMax->quotas.empty());
    CHECK_FALSE(switchedMiniMax->lastKnownQuota.has_value());

    auto preferences = original.preferences;
    preferences.openaiSubscriptionTrackingEnabled = false;
    app.applyDashboardPreferencesForTesting(preferences);
    const auto disabled = app.getDashboardViewModelForTesting();
    CHECK(findProviderStatus(disabled, "openai") == nullptr);

    preferences.openaiSubscriptionTrackingEnabled = true;
    app.applyDashboardPreferencesForTesting(preferences);
    const auto reenabled = app.getDashboardViewModelForTesting();
    const auto* unavailable = findProviderStatus(reenabled, "openai");
    REQUIRE(unavailable != nullptr);
    CHECK(unavailable->state == ProviderState::Offline);
    CHECK(unavailable->quotas.empty());
    CHECK_FALSE(unavailable->lastKnownQuota.has_value());
    app.shutdown();
}

TEST_CASE("AppController keeps OpenAI API-platform imported quota rows distinct from subscription wording", "[app][runtime]") {
    const std::time_t now = std::time(nullptr);
    auto apiImportProvider = makeCurrentQuotaProvider(
        "openai",
        "OpenAI",
        25,
        100,
        now,
        "daily",
        "openai_api_import");
    auto providerManager = makeProviderManager({apiImportProvider});

    TempTestDatabase dbPath;
    AppController app;
    app.setDatabasePathForTesting(dbPath.path());
    app.setHeadlessForTesting(true);
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());
    enableAllProviderTracking(app);

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    REQUIRE(viewModel.providers.size() == 1);
    REQUIRE(viewModel.providers.front().quotas.size() == 1);
    CHECK(viewModel.providers.front().quotas.front().planName == "API Platform Import");
    CHECK(viewModel.providers.front().quotas.front().providerSurface == "openai_api_import");

    app.shutdown();
}

TEST_CASE("AppController suppresses Kimi local-only quota snapshots and relies on activity surfaces instead", "[app][runtime][kimi]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);
    QuotaResponse kimiQuota = makeQuotaResponse(
        now,
        42,
        0,
        "interval",
        "kimi_code_local");
    kimiQuota.secondaryWindowType = "weekly";
    kimiQuota.secondaryWindowEnd = now;
    kimiQuota.secondaryUsed = 84;
    auto kimiProvider = makeQuotaProvider("kimi", "Kimi Code", kimiQuota, now);
    auto providerManager = makeProviderManager({kimiProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setTaskbarTestModeForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    REQUIRE(viewModel.providers.size() == 1);
    const ProviderStatus* kimiStatus = findProviderStatus(viewModel, "kimi");
    REQUIRE(kimiStatus != nullptr);
    CHECK(kimiStatus->state == ProviderState::Sample);
    CHECK(kimiStatus->quotas.empty());

    const std::vector<TaskbarMetrics> metrics = app.getTaskbarMetricsForTesting();
    CHECK(findTaskbarMetric(metrics, "kimi") == nullptr);

    app.shutdown();
}

TEST_CASE("AppController only displays and stores measured Kimi weekly balances", "[app][runtime][kimi]") {
    requireSqlite();

    std::string payload;
    std::optional<long long> expectedRemaining;
    SECTION("a weekly allowance alone leaves the balance unknown") {
        payload = R"({"usage":{"limit":"100"}})";
    }
    SECTION("an explicit zero weekly balance shows exhaustion") {
        payload = R"({"usage":{"limit":"100","remaining":"0"}})";
        expectedRemaining = 0;
    }
    SECTION("a measured used value establishes the weekly balance") {
        payload = R"({"usage":{"limit":"100","used":"18"}})";
        expectedRemaining = 82;
    }
    SECTION("a malformed remaining field leaves measured usage authoritative") {
        payload = R"({"usage":{"limit":"100","used":"18","remaining":"0%"}})";
        expectedRemaining = 82;
    }
    SECTION("a partial five-hour reading leaves weekly exhaustion visible") {
        payload =
            R"({"usage":{"limit":"100","remaining":"0"},"limits":[{"window":{"duration":300},"detail":{"used":"1"}}]})";
        expectedRemaining = 0;
    }

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const auto quota = KimiAdapter::parseUsagesResponseForTesting(payload);
    REQUIRE(quota.success);
    auto kimiProvider = makeQuotaProvider("kimi", "Kimi Code", quota, quota.snapshotTime);

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(makeProviderManager({kimiProvider}));
    REQUIRE(app.init());

    const auto dashboard = app.getDashboardViewModelForTesting();
    const auto* status = findProviderStatus(dashboard, "kimi");
    REQUIRE(status != nullptr);
    const auto summary = findUsageSummary(app.getDashboardUsageProgressSummariesForTesting(), "Kimi Subscription");
    app.shutdown();

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const auto snapshots = storage.execute("SELECT p.quota_window, q.used_value, q.limit_value, q.remaining_value "
                                           "FROM quota_snapshots q JOIN plans p ON q.plan_id = p.id "
                                           "WHERE q.provider_id = ?;",
                                           {std::to_string(requireProviderId(storage, "kimi"))});
    REQUIRE(snapshots.success());

    if (expectedRemaining) {
        REQUIRE(summary.has_value());
        CHECK(summary->percentage == *expectedRemaining);
        CHECK(summary->detail.find(std::to_string(*expectedRemaining) + "% remaining") != std::string::npos);
        REQUIRE(status->quotas.size() == 1);
        CHECK(status->quotas.front().windowType == "weekly");
        CHECK(status->quotas.front().remaining == *expectedRemaining);
        REQUIRE(snapshots.rowCount() == 1);
        CHECK(snapshots.getString(0, 0) == "weekly");
        CHECK(snapshots.getInt64(0, 1) == 100 - *expectedRemaining);
        CHECK(snapshots.getInt64(0, 2) == 100);
        CHECK(snapshots.getInt64(0, 3) == *expectedRemaining);
    } else {
        CHECK(status->quotas.empty());
        CHECK_FALSE(summary.has_value());
        CHECK(snapshots.rowCount() == 0);
    }
}

TEST_CASE("AppController surfaces Kimi provider-exact quota windows as remaining-first taskbar metrics", "[app][runtime][kimi]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);

    const QuotaResponse kimiQuota = KimiAdapter::parseUsagesResponseForTesting(R"({
        "usage":{"limit":"100","used":"28","remaining":"72"},
        "limits":[{"window":{"duration":300},"detail":{"limit":"100","remaining":"36%"}}]
    })");
    REQUIRE(kimiQuota.success);
    auto kimiProvider = makeQuotaProvider("kimi", "Kimi Code", kimiQuota, now);
    auto providerManager = makeProviderManager({kimiProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setTaskbarTestModeForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    const ProviderStatus* kimiStatus = findProviderStatus(viewModel, "kimi");
    REQUIRE(kimiStatus != nullptr);
    REQUIRE(kimiStatus->quotas.size() == 2);
    CHECK_FALSE(kimiStatus->lastSyncTime.empty());
    CHECK(kimiStatus->quotas.front().planName == "Subscription");
    CHECK(kimiStatus->quotas.front().providerSurface == "kimi_subscription_api");
    CHECK(kimiStatus->quotas.front().used == 64);
    CHECK(kimiStatus->quotas.front().remaining == 36);
    CHECK(kimiStatus->quotas.front().secondaryRemainingPercentage == Catch::Approx(72.0));
    CHECK(kimiStatus->quotas[1].windowType == "weekly");
    CHECK(kimiStatus->quotas[1].used == 28);
    CHECK(kimiStatus->quotas[1].remaining == 72);

    const auto kimiSummary =
        findUsageSummary(app.getDashboardUsageProgressSummariesForTesting(), "Kimi Subscription");
    REQUIRE(kimiSummary.has_value());
    CHECK(kimiSummary->detail.find("36% remaining") != std::string::npos);
    CHECK(kimiSummary->detail.find("Weekly 72% remaining") != std::string::npos);

    const std::vector<TaskbarMetrics> metrics = app.getTaskbarMetricsForTesting();
    const TaskbarMetrics* kimiMetric = findTaskbarMetric(metrics, "kimi");
    REQUIRE(kimiMetric != nullptr);
    CHECK(kimiMetric->providerSurface == "kimi_subscription_api");
    CHECK(kimiMetric->primaryMetric == "36%");
    CHECK(kimiMetric->secondaryPrimaryMetric == "72%");
    CHECK(kimiMetric->secondaryMetric == "36 left");

    app.shutdown();

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const auto interval = storage.execute("SELECT q.used_value, q.remaining_value "
                                          "FROM quota_snapshots q JOIN plans p ON q.plan_id = p.id "
                                          "WHERE q.provider_id = ? AND p.quota_window = 'interval';",
                                          {std::to_string(requireProviderId(storage, "kimi"))});
    REQUIRE(interval.success());
    REQUIRE(interval.rowCount() == 1);
    CHECK(interval.getInt64(0, 0) == 64);
    CHECK(interval.getInt64(0, 1) == 36);
}

TEST_CASE("Codex startup restores only the configured source even when a different source is still open",
          "[app][codex][quota_windows]") {
    requireSqlite();
    TempTestDatabase db;
    const bool direct = GENERATE(false, true);
    const int inactiveAge = GENERATE(30, 60, 90);
    const std::string local = "openai_subscription_codex_local";
    const std::string account = "openai_subscription_codex_account";
    const auto& active = direct ? account : local;
    const auto& inactive = direct ? local : account;
    const auto now = std::time(nullptr);
    seedPersistedQuotaSnapshot(db.path(), "openai", "openai.runtime_status", "Codex", active + ":interval", "Codex",
                               "interval", now - 60, 30, 100, 70);
    {
        StorageService storage;
        REQUIRE(storage.init(db.path()));
        REQUIRE(SettingsService(storage).setBool("runtime.openai_subscription_tracking_enabled", true));
        REQUIRE(storage
                    .execute("INSERT INTO plans(account_id,plan_key,plan_type,display_name,quota_window,limit_value) "
                             "SELECT id,?,'subscription','Codex','weekly',100 FROM accounts WHERE "
                             "account_key='openai.runtime_status'",
                             {inactive + ":weekly"})
                    .success());
        REQUIRE(storage
                    .execute(
                        "INSERT INTO quota_snapshots(provider_id,account_id,plan_id,snapshot_time_utc,"
                        "window_start_utc,window_end_utc,used_value,limit_value,remaining_value,confidence_tier) "
                        "SELECT a.provider_id,a.id,p.id,?,?,?,65,100,35,'high' FROM plans p "
                        "JOIN accounts a ON p.account_id=a.id WHERE p.plan_key=?",
                        {toUtcIso(now - inactiveAge), toUtcIso(now - 7200), toUtcIso(now + 3600), inactive + ":weekly"})
                    .success());
    }
    AppController app;
    std::promise<void> release;
    const auto ready = release.get_future().share();
    app.setBeforeRuntimePublicationForTesting([ready] { ready.wait(); });
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(db.path());
    auto adapter = makeCurrentQuotaProvider("openai", "OpenAI", 45, 100, now, "interval", active);
    adapter->setDirectQuotaApiConfigured(direct, "openai");
    app.setProviderManagerForTesting(makeProviderManager({adapter}));
    const auto initialized = app.init();
    const auto cached = app.getDashboardViewModelForTesting();
    release.set_value();
    REQUIRE(initialized);
    REQUIRE(cached.providers.size() == 1);
    REQUIRE(cached.providers.front().quotas.size() == 1);
    CHECK(cached.providers.front().quotas.front().providerSurface == active);
    CHECK(cached.providers.front().quotas.front().remaining == 70);
    app.shutdown();
}

TEST_CASE("A partial Codex refresh retains only the open complement of a previous pair",
          "[app][quota_windows][pair_refresh]") {
    requireSqlite();
    TempTestDatabase db;
    seedStartupPreferences(db.path(), false, false, true);
    const bool weekly = GENERATE(false, true);
    const auto now = std::time(nullptr);
    const std::string surface = "openai_subscription_codex_local";
    auto pair = makeQuotaResponse(now, 10, 100, "interval", surface);
    pair.windowEnd = now + 3600;
    pair.secondaryWindowType = "weekly";
    pair.secondaryWindowEnd = now + 7200;
    pair.secondaryLimit = 100;
    pair.secondaryUsed = 40;
    pair.secondaryRemaining = 60;
    auto adapter = std::make_shared<ControlledQuotaProviderAdapter>("openai", "OpenAI", pair);
    auto manager = std::make_shared<ProviderManager>();
    manager->addProvider(adapter);
    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(db.path());
    app.setProviderManagerForTesting(manager);
    REQUIRE(app.init());
    app.refreshRuntimeForTesting();
    auto partial = makeQuotaResponse(now + 1, 20, 100, weekly ? "weekly" : "interval", surface);
    partial.windowEnd = weekly ? pair.secondaryWindowEnd : pair.windowEnd;
    adapter->setQuotaResponse(partial);
    for (int repeat = 0; repeat < 2; ++repeat) {
        app.refreshRuntimeForTesting();
        const auto dashboard = app.getDashboardViewModelForTesting();
        const auto* provider = findProviderStatus(dashboard, "openai");
        REQUIRE(provider);
        REQUIRE(provider->quotas.size() == 2);
        CHECK(provider->quotas[0].windowType == partial.windowType);
        CHECK(provider->quotas[0].remaining == 80);
        const auto& saved = provider->quotas[1];
        CHECK(saved.windowType == (weekly ? "interval" : "weekly"));
        CHECK(saved.remaining == (weekly ? 90 : 60));
        CHECK(saved.secondaryRemainingPercentage == -1);
        CHECK(saved.secondaryWindowType.empty());
        CHECK(saved.secondaryWindowResetAt == 0);
        CHECK(saved.secondaryWindowStart == 0);
    }
    app.shutdown();
}

TEST_CASE("Codex direct reads share the subscription budget and refresh once at a reset", "[app][codex][polling]") {
    requireSqlite();
    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true);
    const auto now = std::time(nullptr);
    auto response = makeQuotaResponse(now, 12, 100, "interval", "openai_subscription_codex_account");
    response.windowEnd = now + 60;
    auto provider = makeQuotaProvider("openai", "OpenAI", response, now);
    provider->setDirectQuotaApiConfigured(true, "openai");
    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(makeProviderManager({provider}));
    app.setCurrentTimeForTesting(now);
    REQUIRE(app.init());
    app.refreshRuntimeForTesting();
    const auto first = provider->getQuotaFetchCount();
    REQUIRE(first > 0);
    app.setCurrentTimeForTesting(now + 59);
    app.refreshRuntimeForTesting();
    CHECK(provider->getQuotaFetchCount() == first);
    app.setCurrentTimeForTesting(now + 60);
    app.refreshRuntimeForTesting();
    CHECK(provider->getQuotaFetchCount() == first + 1);
    app.setCurrentTimeForTesting(now + 61);
    app.refreshRuntimeForTesting();
    CHECK(provider->getQuotaFetchCount() == first + 1);
    app.shutdown();
    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const auto rows = storage.execute("SELECT DISTINCT plan_key, basis_summary, quota_dimension FROM quota_snapshots q "
                                      "JOIN plans p ON p.id = q.plan_id");
    REQUIRE(rows.success());
    REQUIRE(rows.rowCount() == 1);
    CHECK(rows.getString(0, 0) == "openai_subscription_codex_account:interval");
    CHECK(rows.getString(0, 1) == "Runtime quota snapshot captured from OpenAI Codex account");
    CHECK(rows.getString(0, 2) == "percent");
}

TEST_CASE("AppController throttles direct quota APIs per API surface with adaptive polling windows", "[app][runtime][polling]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, false, true, false, true);

    const std::time_t baseNow = std::time(nullptr);
    auto minimaxProvider = makeCurrentQuotaProvider(
        "minimax",
        "MiniMax",
        300,
        1000,
        baseNow,
        "interval",
        "minimax_subscription_coding_plan");
    minimaxProvider->setDirectQuotaApiConfigured(true, "minimax:coding_plan_remains");

    QuotaResponse kimiQuota = makeQuotaResponse(
        baseNow,
        64,
        100,
        "interval",
        "kimi_subscription_api");
    kimiQuota.secondaryWindowType = "weekly";
    kimiQuota.secondaryWindowEnd = baseNow;
    kimiQuota.secondaryUsed = 28;
    kimiQuota.secondaryLimit = 100;
    kimiQuota.secondaryRemaining = 72;
    auto kimiProvider = makeQuotaProvider("kimi", "Kimi Code", kimiQuota, baseNow);
    kimiProvider->setDirectQuotaApiConfigured(true, "kimi:/usages");

    auto providerManager = makeProviderManager({minimaxProvider, kimiProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    const std::time_t base = std::time(nullptr);
    const int initialMiniMaxFetches = minimaxProvider->getQuotaFetchCount();
    const int initialKimiFetches = kimiProvider->getQuotaFetchCount();
    REQUIRE(initialMiniMaxFetches >= 1);
    REQUIRE(initialKimiFetches >= 1);

    app.setCurrentTimeForTesting(base + 60);
    app.refreshRuntimeForTesting();
    CHECK(minimaxProvider->getQuotaFetchCount() == initialMiniMaxFetches);
    CHECK(kimiProvider->getQuotaFetchCount() == initialKimiFetches);

    app.setCurrentTimeForTesting(base + 301);
    app.refreshRuntimeForTesting();
    CHECK(minimaxProvider->getQuotaFetchCount() == initialMiniMaxFetches + 1);
    CHECK(kimiProvider->getQuotaFetchCount() == initialKimiFetches + 1);

    app.setCurrentTimeForTesting(base + 1801);
    app.refreshRuntimeForTesting();
    CHECK(minimaxProvider->getQuotaFetchCount() == initialMiniMaxFetches + 1);
    CHECK(kimiProvider->getQuotaFetchCount() == initialKimiFetches + 1);

    app.setCurrentTimeForTesting(base + 2105);
    app.refreshRuntimeForTesting();
    CHECK(minimaxProvider->getQuotaFetchCount() == initialMiniMaxFetches + 2);
    CHECK(kimiProvider->getQuotaFetchCount() == initialKimiFetches + 2);

    QuotaResponse changedKimiQuota = kimiQuota;
    changedKimiQuota.snapshotTime = base + 3906;
    changedKimiQuota.windowEnd = base + 3906;
    changedKimiQuota.windowStart = changedKimiQuota.windowEnd - kDefaultQuotaWindowSeconds;
    changedKimiQuota.used = 65;
    changedKimiQuota.remaining = 35;
    kimiProvider->setQuotaResponse(changedKimiQuota);

    app.setCurrentTimeForTesting(base + 3906);
    app.refreshRuntimeForTesting();
    CHECK(minimaxProvider->getQuotaFetchCount() == initialMiniMaxFetches + 3);
    CHECK(kimiProvider->getQuotaFetchCount() == initialKimiFetches + 3);

    app.setCurrentTimeForTesting(base + 4207);
    app.refreshRuntimeForTesting();
    CHECK(minimaxProvider->getQuotaFetchCount() == initialMiniMaxFetches + 3);
    CHECK(kimiProvider->getQuotaFetchCount() == initialKimiFetches + 4);

    app.clearCurrentTimeForTesting();
    app.shutdown();
}

TEST_CASE("AppController local-provider watcher does not drag MiniMax direct API quota fetches onto the local refresh cadence", "[app][runtime][polling]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, false, true, false, true);

    const std::time_t now = std::time(nullptr);
    auto minimaxProvider = makeCurrentQuotaProvider(
        "minimax",
        "MiniMax",
        300,
        1000,
        now,
        "interval",
        "minimax_subscription_coding_plan");
    minimaxProvider->setDirectQuotaApiConfigured(true, "minimax:coding_plan_remains");

    auto providerManager = makeProviderManager({minimaxProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setLocalProviderRefreshPollIntervalForTesting(50);
    REQUIRE(app.init());

    const int initialFetchCount = minimaxProvider->getQuotaFetchCount();
    REQUIRE(initialFetchCount >= 1);

    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    CHECK(minimaxProvider->getQuotaFetchCount() == initialFetchCount);

    app.shutdown();
}

TEST_CASE("AppController local-provider watcher stays idle until Claude or Kimi local artifacts actually change", "[app][runtime][polling]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, false, false, false, true);
    TempTestDirectory homeRoot("jistats_kimi_quiet_watch_home");
    TempTestDirectory emptyUserRoot("jistats_kimi_quiet_watch_empty_user");
    writeInstalledButIdleKimiFixture(homeRoot.path());

    ScopedEnvironmentVariable kimiHome("KIMI_HOME", homeRoot.path().string());
    ScopedEnvironmentVariable userProfile("USERPROFILE", emptyUserRoot.path().string());
    ScopedEnvironmentVariable home("HOME", emptyUserRoot.path().string());

    const std::time_t now = std::time(nullptr);
    auto kimiProvider = makeCurrentQuotaProvider(
        "kimi",
        "Kimi Code",
        64,
        100,
        now,
        "interval",
        "kimi_subscription_api");
    auto providerManager = makeProviderManager({kimiProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setLocalProviderRefreshPollIntervalForTesting(50);
    REQUIRE(app.init());

    const int initialFetchCount = kimiProvider->getQuotaFetchCount();
    REQUIRE(initialFetchCount >= 1);

    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    CHECK(kimiProvider->getQuotaFetchCount() == initialFetchCount);

    app.shutdown();
}

#ifdef JISTATS_ENABLE_TEST_HOOKS
TEST_CASE("AppController background watchers switch to a dormant interval when their lane is inactive", "[app][runtime][polling]") {
    const auto dormantInterval = JiStats::dormantRefreshWatcherIntervalForTesting();

    CHECK(
        JiStats::adaptiveWatcherIntervalOrDormantForTesting(false, 2000, 30000, 0) ==
        dormantInterval);
    CHECK(
        JiStats::adaptiveWatcherIntervalOrDormantForTesting(false, 15000, 60000, 9) ==
        dormantInterval);

    CHECK(
        JiStats::adaptiveWatcherIntervalOrDormantForTesting(true, 2000, 30000, 0) ==
        std::chrono::milliseconds(2000));
    CHECK(
        JiStats::adaptiveWatcherIntervalOrDormantForTesting(true, 2000, 30000, 3) ==
        std::chrono::milliseconds(4000));
}
#endif

TEST_CASE("AppController imports Kimi local runtime snapshots into persisted runtime summaries", "[app][runtime][kimi]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    TempTestDirectory homeRoot("jistats_kimi_home");
    TempTestDirectory emptyUserRoot("jistats_kimi_empty_user");
    const std::time_t now = std::time(nullptr);
    writeRecentKimiFixture(homeRoot.path(), now);

    ScopedEnvironmentVariable kimiHome("KIMI_HOME", homeRoot.path().string());
    ScopedEnvironmentVariable userProfile("USERPROFILE", emptyUserRoot.path().string());
    ScopedEnvironmentVariable home("HOME", emptyUserRoot.path().string());

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    REQUIRE(app.init());

    const auto persisted = app.getPersistedActivitiesForTesting(
        "kimi",
        "kimi_local_runtime",
        now - 300,
        now + 60);
    REQUIRE_FALSE(persisted.empty());
    CHECK(std::all_of(
        persisted.begin(),
        persisted.end(),
        [](const PersistedActivityEvent& event) {
            return event.activity.providerKey == "kimi" &&
                   event.activity.providerSurface == "kimi_local_runtime" &&
                   event.activity.sourceType == "local";
        }));

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    REQUIRE_FALSE(viewModel.runtimeSummaries.empty());
    CHECK(std::any_of(
        viewModel.runtimeSummaries.begin(),
        viewModel.runtimeSummaries.end(),
        [](const DashboardSummaryItem& item) {
            return item.badge == "Local" && item.percentage > 0;
        }));

    app.shutdown();
}

TEST_CASE("AppController shows an enabled Kimi account without OAuth quota credentials", "[app][runtime][kimi]") {
    requireSqlite();

    const bool withLiveProvider = GENERATE(false, true);
    CAPTURE(withLiveProvider);
    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, withLiveProvider, false, false, true);
    TempTestDirectory homeRoot("jistats_kimi_idle_home");
    TempTestDirectory emptyUserRoot("jistats_kimi_idle_empty_user");
    writeInstalledButIdleKimiFixture(homeRoot.path());

    ScopedEnvironmentVariable kimiHome("KIMI_HOME", homeRoot.path().string());
    ScopedEnvironmentVariable userProfile("USERPROFILE", emptyUserRoot.path().string());
    ScopedEnvironmentVariable home("HOME", emptyUserRoot.path().string());

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setTaskbarTestModeForTesting(true);
    auto providerManager = std::make_shared<ProviderManager>();
    providerManager->addProvider(std::make_shared<KimiAdapter>(homeRoot.path().string()));
    if (withLiveProvider) {
        providerManager->addProvider(makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, std::time(nullptr)));
    }
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    CHECK(viewModel.kimiCodeLocallyDetected);
    CHECK(viewModel.kimiCodeDetectionMessage.find("Detected at ~/.kimi") != std::string::npos);
    const auto* kimi = findProviderStatus(viewModel, "kimi");
    REQUIRE(kimi != nullptr);
    CHECK(kimi->isEnabled);
    CHECK(kimi->accountId == "kimi.runtime_status");
    CHECK(kimi->state == ProviderState::Sample);
    CHECK_FALSE(kimi->contributesToRuntimeState);
    CHECK(kimi->quotas.empty());
    CHECK_FALSE(kimi->lastKnownQuota.has_value());
    CHECK(findTaskbarMetric(app.getTaskbarMetricsForTesting(), "kimi") == nullptr);
    if (withLiveProvider) {
        const auto* openai = findProviderStatus(viewModel, "openai");
        REQUIRE(openai != nullptr);
        CHECK(openai->state == ProviderState::Live);
    }
    CHECK(viewModel.runtimeState == (withLiveProvider ? RuntimeState::Current : RuntimeState::Unknown));
    CHECK(viewModel.isOnline == withLiveProvider);
    CHECK_FALSE(viewModel.offlineNoticeVisible);

    TempTestDirectory exportDir("jistats_kimi_idle_report");
    const auto outputPath = exportDir.path() / "freshness.html";
    REQUIRE(app.exportHtmlReportForTesting(outputPath.string()).success);
    std::ifstream report(outputPath);
    REQUIRE(report.is_open());
    const std::string html((std::istreambuf_iterator<char>(report)), std::istreambuf_iterator<char>());
    const auto freshnessStart = html.find("Data Freshness</div>");
    REQUIRE(freshnessStart != std::string::npos);
    const auto freshnessEnd = html.find("</span>", freshnessStart);
    REQUIRE(freshnessEnd != std::string::npos);
    const auto badge = html.substr(freshnessStart, freshnessEnd - freshnessStart);
    CAPTURE(badge);
    CHECK(badge.find(withLiveProvider ? "badge-fresh\">Current" : "badge-unknown\">Unknown") != std::string::npos);

    app.shutdown();
}

TEST_CASE("AppController enabling Kimi after startup imports nested local runtime activity and shows live Kimi data", "[app][runtime][kimi]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, false, false, false, false);
    TempTestDirectory homeRoot("jistats_kimi_nested_home");
    TempTestDirectory emptyUserRoot("jistats_kimi_nested_empty_user");
    const std::time_t now = std::time(nullptr);
    writeNestedRecentKimiFixture(homeRoot.path(), now);

    ScopedEnvironmentVariable kimiHome("KIMI_HOME", homeRoot.path().string());
    ScopedEnvironmentVariable userProfile("USERPROFILE", emptyUserRoot.path().string());
    ScopedEnvironmentVariable home("HOME", emptyUserRoot.path().string());

    AppController app;
    app.setHeadlessForTesting(true);
    app.setTaskbarTestModeForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    auto providerManager = std::make_shared<ProviderManager>();
    providerManager->addProvider(std::make_shared<KimiAdapter>(homeRoot.path().string()));
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    DashboardViewModel initialViewModel = app.getDashboardViewModelForTesting();
    CHECK_FALSE(initialViewModel.preferences.kimiCodeEnabled);
    CHECK(findProviderStatus(initialViewModel, "kimi") == nullptr);

    DashboardPreferences preferences = initialViewModel.preferences;
    preferences.kimiCodeEnabled = true;
    app.applyDashboardPreferencesForTesting(preferences);

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    CHECK(viewModel.preferences.kimiCodeEnabled);
    CHECK(viewModel.kimiCodeLocallyDetected);
    const auto* kimi = findProviderStatus(viewModel, "kimi");
    REQUIRE(kimi != nullptr);
    CHECK(kimi->state == ProviderState::Sample);
    CHECK(kimi->quotas.empty());

    const auto persisted = app.getPersistedActivitiesForTesting(
        "kimi",
        "kimi_local_runtime",
        now - 600,
        now + 60);
    REQUIRE_FALSE(persisted.empty());

    const std::vector<TaskbarMetrics> metrics = app.getTaskbarMetricsForTesting();
    CHECK(findTaskbarMetric(metrics, "kimi") == nullptr);

    app.shutdown();
}

TEST_CASE("AppController local-provider watcher refreshes Kimi activity after local files change", "[app][runtime][kimi]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, false, false, false, true);
    TempTestDirectory homeRoot("jistats_kimi_watch_home");
    TempTestDirectory emptyUserRoot("jistats_kimi_watch_empty_user");
    writeInstalledButIdleKimiFixture(homeRoot.path());

    ScopedEnvironmentVariable kimiHome("KIMI_HOME", homeRoot.path().string());
    ScopedEnvironmentVariable userProfile("USERPROFILE", emptyUserRoot.path().string());
    ScopedEnvironmentVariable home("HOME", emptyUserRoot.path().string());

    AppController app;
    app.setHeadlessForTesting(true);
    app.setTaskbarTestModeForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setLocalProviderRefreshPollIntervalForTesting(50);
    auto providerManager = std::make_shared<ProviderManager>();
    providerManager->addProvider(std::make_shared<KimiAdapter>(homeRoot.path().string()));
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    const DashboardViewModel initialViewModel = app.getDashboardViewModelForTesting();
    CHECK(initialViewModel.kimiCodeLocallyDetected);
    const auto* initialKimi = findProviderStatus(initialViewModel, "kimi");
    REQUIRE(initialKimi != nullptr);
    CHECK(initialKimi->state == ProviderState::Sample);
    CHECK(initialKimi->quotas.empty());

    const std::time_t now = std::time(nullptr);
    writeNestedRecentKimiFixture(homeRoot.path(), now);

    REQUIRE(waitForCondition([&app, now]() {
        const auto persisted = app.getPersistedActivitiesForTesting(
            "kimi",
            "kimi_local_runtime",
            now - 600,
            now + 60);
        return !persisted.empty();
    }, std::chrono::milliseconds(2500)));

    const DashboardViewModel refreshedViewModel = app.getDashboardViewModelForTesting();
    const auto* refreshedKimi = findProviderStatus(refreshedViewModel, "kimi");
    REQUIRE(refreshedKimi != nullptr);
    CHECK(refreshedKimi->state == ProviderState::Sample);
    CHECK(refreshedKimi->quotas.empty());

    const std::vector<TaskbarMetrics> metrics = app.getTaskbarMetricsForTesting();
    CHECK(findTaskbarMetric(metrics, "kimi") == nullptr);

    app.shutdown();
}

TEST_CASE("AppController normalizes quota fields and dashboard summaries to remaining semantics", "[app][runtime]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);
    auto codex = makeQuotaResponse(now, 25, 100, "interval", "openai_subscription_codex_local");
    auto minimax = makeQuotaResponse(now, 42000, 100000, "interval", "minimax_subscription_coding_plan");
    codex.windowEnd = minimax.windowEnd = now + 3600;
    auto openaiProvider = makeQuotaProvider("openai", "OpenAI", codex, now);
    auto minimaxProvider = makeQuotaProvider("minimax", "MiniMax", minimax, now);
    auto providerManager = makeProviderManager({openaiProvider, minimaxProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    REQUIRE(viewModel.providers.size() == 2);

    const ProviderStatus* openaiStatus = findProviderStatus(viewModel, "openai");
    REQUIRE(openaiStatus != nullptr);
    REQUIRE(openaiStatus->quotas.size() == 1);
    const auto& openaiQuota = openaiStatus->quotas.front();
    CHECK(openaiQuota.planName == "Subscription");
    CHECK(openaiQuota.used == 25);
    CHECK(openaiQuota.remaining == 75);
    CHECK(openaiQuota.usedPercentage == Catch::Approx(25.0));
    CHECK(openaiQuota.remainingPercentage == Catch::Approx(75.0));

    const ProviderStatus* minimaxStatus = findProviderStatus(viewModel, "minimax");
    REQUIRE(minimaxStatus != nullptr);
    REQUIRE(minimaxStatus->quotas.size() == 1);
    const auto& minimaxQuota = minimaxStatus->quotas.front();
    CHECK(minimaxQuota.planName == "Coding Plan");
    CHECK(minimaxQuota.used == 42000);
    CHECK(minimaxQuota.remaining == 58000);
    CHECK(minimaxQuota.usedPercentage == Catch::Approx(42.0));
    CHECK(minimaxQuota.remainingPercentage == Catch::Approx(58.0));

    const std::vector<DashboardSummaryItem> summaries =
        app.getDashboardUsageProgressSummariesForTesting();
    const auto openaiSummary = findUsageSummary(summaries, "ChatGPT / Codex");
    REQUIRE(openaiSummary.has_value());
    CHECK(openaiSummary->detail.find("75% remaining") != std::string::npos);
    CHECK(openaiSummary->detail.find("75 of 100 left") == std::string::npos);
    CHECK(openaiSummary->percentage == 75);

    const auto minimaxSummary = findUsageSummary(summaries, "MiniMax - Coding Plan");
    REQUIRE(minimaxSummary.has_value());
    CHECK(minimaxSummary->detail.find("58% remaining") != std::string::npos);
    CHECK(minimaxSummary->detail.find("58,000 of 100,000 prompts left") != std::string::npos);
    CHECK(minimaxSummary->percentage == 58);

    app.shutdown();
}

TEST_CASE("AppController startup hydration shows persisted quota state while live refresh is blocked", "[app][runtime]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true, false, false, false);
    const std::time_t snapshotTime = std::time(nullptr) - 300;
    seedPersistedQuotaSnapshot(
        dbPath.path(),
        "openai",
        "acct-openai-startup",
        "OpenAI Startup Account",
        "openai_subscription",
        "OpenAI Subscription",
        "interval",
        snapshotTime,
        60,
        100,
        40);

    std::atomic<bool> sampling{false};
    std::promise<void> releaseSample;
    auto released = releaseSample.get_future().share();
    AppController app;
    std::promise<void> releaseQuota;
    auto provider = std::make_shared<ControlledQuotaProviderAdapter>(
        "openai",
        "OpenAI",
        makeQuotaResponse(std::time(nullptr), 25, 100, "interval", "openai_subscription_codex_local"),
        releaseQuota.get_future().share());
    auto providerManager = std::make_shared<ProviderManager>();
    providerManager->addProvider(provider);

    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);

    app.setBeforeCodexRolloutSampleForTesting([&]() {
        if (!sampling.exchange(true)) {
            released.wait_for(std::chrono::seconds(5));
        }
    });

    auto startup = std::async(std::launch::async, [&]() { return app.init(); });
    const bool sampleHeld = waitForCondition([&]() { return sampling.load(); }, std::chrono::seconds(2));
    const bool initFinished = startup.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    const auto beforeSampling = app.getDashboardViewModelForTesting();
    const int fetchesBeforeSample = provider->getQuotaFetchCount();
    releaseSample.set_value();

    REQUIRE(startup.get());
    CHECK(sampleHeld);
    CHECK(initFinished);
    CHECK(fetchesBeforeSample == 0);
    const auto* cached = findProviderStatus(beforeSampling, "openai");
    REQUIRE(cached != nullptr);
    REQUIRE_FALSE(cached->quotas.empty());
    CHECK(cached->quotas.front().used == 60);
    REQUIRE(waitForCondition([&provider]() {
        return provider->getQuotaFetchCount() > 0;
    }, std::chrono::seconds(5)));
    REQUIRE(provider->getCompletedQuotaFetchCount() == 0);

    const DashboardViewModel hydratedViewModel = app.getDashboardViewModelForTesting();
    REQUIRE(hydratedViewModel.providers.size() == 1);
    REQUIRE(hydratedViewModel.providers.front().quotas.size() == 1);
    CHECK(hydratedViewModel.providers.front().quotas.front().planName == "Subscription");
    CHECK(hydratedViewModel.providers.front().quotas.front().used == 60);
    CHECK(hydratedViewModel.providers.front().quotas.front().remaining == 40);

    const auto hydratedSummary =
        findUsageSummary(app.getDashboardUsageProgressSummariesForTesting(), "ChatGPT / Codex");
    REQUIRE(hydratedSummary.has_value());
    CHECK(hydratedSummary->detail.find("40% remaining") != std::string::npos);

    releaseQuota.set_value();
    REQUIRE(waitForCondition([&app]() {
        const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
        const ProviderStatus* openaiStatus = findProviderStatus(viewModel, "openai");
        return openaiStatus != nullptr &&
               !openaiStatus->quotas.empty() &&
               openaiStatus->quotas.front().remaining == 75;
    }, std::chrono::seconds(5)));

    const DashboardViewModel refreshedViewModel = app.getDashboardViewModelForTesting();
    const ProviderStatus* refreshedOpenAI = findProviderStatus(refreshedViewModel, "openai");
    REQUIRE(refreshedOpenAI != nullptr);
    REQUIRE(refreshedOpenAI->quotas.size() == 1);
    CHECK(refreshedOpenAI->quotas.front().used == 25);
    CHECK(refreshedOpenAI->quotas.front().remaining == 75);
    CHECK(provider->getCompletedQuotaFetchCount() >= 1);

    app.shutdown();
}

TEST_CASE("AppController uses persisted MiniMax quota at startup until an explicit refresh", "[app][runtime]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, false, true, false, false);
    const std::time_t snapshotTime = std::time(nullptr) - 180;
    seedPersistedQuotaSnapshot(
        dbPath.path(),
        "minimax",
        "acct-minimax-startup",
        "MiniMax Startup Account",
        "coding_plan",
        "Coding Plan",
        "interval",
        snapshotTime,
        420,
        1000,
        580);

    QuotaResponse liveQuota = makeQuotaResponse(
        std::time(nullptr),
        150,
        1000,
        "interval",
        "minimax_subscription_coding_plan");
    liveQuota.remaining = 850;
    auto provider = std::make_shared<ControlledQuotaProviderAdapter>("minimax", "MiniMax", liveQuota);
    auto providerManager = std::make_shared<ProviderManager>();
    providerManager->addProvider(provider);

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());
    CHECK(provider->getQuotaFetchCount() == 0);

    const DashboardViewModel hydratedViewModel = app.getDashboardViewModelForTesting();
    REQUIRE(hydratedViewModel.providers.size() == 1);
    REQUIRE(hydratedViewModel.providers.front().quotas.size() == 1);
    CHECK(hydratedViewModel.providers.front().quotas.front().used == 420);
    CHECK(hydratedViewModel.providers.front().quotas.front().remaining == 580);

    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    CHECK(provider->getQuotaFetchCount() == 0);

    app.refreshRuntimeForTesting();
    REQUIRE(waitForCondition([&app]() {
        const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
        const ProviderStatus* minimaxStatus = findProviderStatus(viewModel, "minimax");
        return minimaxStatus != nullptr &&
               !minimaxStatus->quotas.empty() &&
               minimaxStatus->quotas.front().remaining == 850;
    }, std::chrono::milliseconds(1500)));

    app.shutdown();
}

TEST_CASE("AppController retains only matching MiniMax quota after a failed startup refresh",
          "[app][runtime][quota_retention]") {
    requireSqlite();
    const std::string plan =
        GENERATE("minimax_subscription_coding_plan:interval", "minimax_subscription_token_plan:interval", "minimax");
    CAPTURE(plan);
    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, false, true, false, false);
    const auto snapshotTime = std::time(nullptr) - 180;
    seedPersistedQuotaSnapshot(dbPath.path(), "minimax", "minimax.runtime_status", "MiniMax Startup Account", plan,
                               "MiniMax", "interval", snapshotTime, 420, 1000, 580);

    auto failure = makeFailedQuotaResponse("network unreachable");
    failure.providerSurface = "minimax_subscription_coding_plan";
    auto provider = std::make_shared<ControlledQuotaProviderAdapter>("minimax", "MiniMax", failure);
    auto manager = std::make_shared<ProviderManager>();
    manager->addProvider(provider);

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(manager);
    REQUIRE(app.init());
    CHECK(provider->getQuotaFetchCount() == 0);

    app.refreshRuntimeForTesting();
    const auto refreshed = app.getDashboardViewModelForTesting();
    const auto* status = findProviderStatus(refreshed, "minimax");
    REQUIRE(status != nullptr);
    CHECK(status->state == ProviderState::Offline);
    CHECK(status->quotas.empty());
    if (plan == "minimax_subscription_coding_plan:interval") {
        REQUIRE(status->lastKnownQuota.has_value());
        CHECK(parseRuntimeTimestamp(status->lastKnownQuota->lastSyncTime) == snapshotTime);
        REQUIRE(status->lastKnownQuota->quotas.size() == 1);
        CHECK(status->lastKnownQuota->quotas.front().remaining == 580);
        CHECK(status->lastKnownQuota->quotas.front().providerSurface == failure.providerSurface);
    } else {
        CHECK_FALSE(status->lastKnownQuota.has_value());
    }
    app.shutdown();
}

TEST_CASE("AppController defers provider discovery until Settings opens after hydrated startup", "[app][shell][startup]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true, false, true, false);
    const std::time_t snapshotTime = std::time(nullptr) - 180;
    seedPersistedQuotaSnapshot(
        dbPath.path(),
        "openai",
        "acct-openai-startup",
        "OpenAI Startup Account",
        "openai_subscription",
        "OpenAI Subscription",
        "interval",
        snapshotTime,
        60,
        100,
        40);

    auto claudeProvider = std::make_shared<CountingDetectionProviderAdapter>(
        "claude_code",
        "Claude Code",
        true);
    auto providerManager = std::make_shared<ProviderManager>();
    providerManager->addProvider(claudeProvider);

    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    AppController app;
    app.setDisableTaskbarForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());
    CHECK(claudeProvider->getValidateCredentialsCount() == 0);

    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));
    REQUIRE(waitForCondition([&app]() {
        return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences);
    }));
    REQUIRE(waitForCondition([&claudeProvider]() {
        return claudeProvider->getValidateCredentialsCount() >= 1;
    }, std::chrono::milliseconds(1500)));

    app.shutdown();
}

TEST_CASE("AppController uses quantified usage rollups for dashboard fallback and tray tooltip", "[app][runtime][rollups]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = utcDayStartForTest(std::time(nullptr) - 12 * 3600) + 12 * 3600;
    const std::time_t rollupFrom = now - (6 * 60 * 60);

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));

    const auto openaiIds = seedUsageProviderAccount(
        storage,
        "openai",
        "acct-openai-rollup",
        "OpenAI Rollup Account");
    const auto minimaxIds = seedUsageProviderAccount(
        storage,
        "minimax",
        "acct-minimax-rollup",
        "MiniMax Rollup Account");

    insertUsageEvent(
        storage,
        openaiIds.providerId,
        openaiIds.accountId,
        toUtcIso(now - (70 * 60)),
        "gpt-4o",
        200,
        20);
    insertUsageEvent(
        storage,
        openaiIds.providerId,
        openaiIds.accountId,
        toUtcIso(now - (12 * 60)),
        "gpt-4o",
        240,
        24);
    insertUsageEvent(
        storage,
        openaiIds.providerId,
        openaiIds.accountId,
        toUtcIso(now - (2 * 60)),
        "gpt-4o",
        120,
        12);
    insertUsageEvent(
        storage,
        minimaxIds.providerId,
        minimaxIds.accountId,
        toUtcIso(now - (20 * 60)),
        "MiniMax-M1",
        500,
        50);

    REQUIRE(storage.rebuildUsageRollups(
        UsageRollupResolution::Hourly,
        openaiIds.providerId,
        openaiIds.accountId,
        rollupFrom,
        now));
    REQUIRE(storage.rebuildUsageRollups(
        UsageRollupResolution::Hourly,
        minimaxIds.providerId,
        minimaxIds.accountId,
        rollupFrom,
        now));
    storage.close();

    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    AppController app;
    app.setTaskbarTestModeForTesting(true);
    app.setCurrentTimeForTesting(now);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(std::make_shared<ProviderManager>());

    REQUIRE(app.init());

    const std::vector<DashboardSummaryItem> summaries =
        app.getDashboardUsageProgressSummariesForTesting();
    REQUIRE(summaries.size() == 4);

    const auto lastFiveMinutes = findUsageSummary(summaries, "Last 5 Minutes");
    REQUIRE(lastFiveMinutes.has_value());
    CHECK(lastFiveMinutes->detail == "1 request, 120 tokens");
    CHECK(lastFiveMinutes->percentage == 25);

    const auto lastThirtyMinutes = findUsageSummary(summaries, "Last 30 Minutes");
    REQUIRE(lastThirtyMinutes.has_value());
    CHECK(lastThirtyMinutes->detail == "3 requests, 860 tokens across 2 providers");
    CHECK(lastThirtyMinutes->percentage == 75);

    const auto lastFiveHours = findUsageSummary(summaries, "Last 5 Hours");
    REQUIRE(lastFiveHours.has_value());
    CHECK(lastFiveHours->detail == "4 requests, 1060 tokens across 2 providers");
    CHECK(lastFiveHours->percentage == 100);

    const auto today = findUsageSummary(summaries, "Today");
    REQUIRE(today.has_value());
    CHECK(today->detail == "4 requests, 1060 tokens across 2 providers");

    const auto trayState = app.getTrayStateForTesting();
    CHECK(trayState.tooltip.find("3 req / 860 tok in 30m") != std::string::npos);

    app.shutdown();
}

TEST_CASE("AppController keeps raw quantified usage for providers missing hourly rollups", "[app][runtime][rollups]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);
    const std::time_t rollupFrom = now - (6 * 60 * 60);

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));

    const auto openaiIds = seedUsageProviderAccount(
        storage,
        "openai",
        "acct-openai-partial-rollup",
        "OpenAI Partial Rollup Account");
    const auto minimaxIds = seedUsageProviderAccount(
        storage,
        "minimax",
        "acct-minimax-partial-rollup",
        "MiniMax Partial Rollup Account");

    insertUsageEvent(
        storage,
        openaiIds.providerId,
        openaiIds.accountId,
        toUtcIso(now - (3 * 60 * 60)),
        "gpt-4o",
        180,
        18);
    insertUsageEvent(
        storage,
        minimaxIds.providerId,
        minimaxIds.accountId,
        toUtcIso(now - (2 * 60 * 60)),
        "MiniMax-M1",
        270,
        27);

    REQUIRE(storage.rebuildUsageRollups(
        UsageRollupResolution::Hourly,
        openaiIds.providerId,
        openaiIds.accountId,
        rollupFrom,
        now));
    storage.close();

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(std::make_shared<ProviderManager>());

    REQUIRE(app.init());

    const auto lastFiveHours =
        findUsageSummary(app.getDashboardUsageProgressSummariesForTesting(), "Last 5 Hours");
    REQUIRE(lastFiveHours.has_value());
    CHECK(lastFiveHours->detail == "2 requests, 450 tokens across 2 providers");

    app.shutdown();
}

TEST_CASE("AppController counts providers from hourly rollups after raw usage retention", "[app][runtime][rollups]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);
    const std::time_t rollupFrom = now - (6 * 60 * 60);

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));

    const auto openaiIds = seedUsageProviderAccount(
        storage,
        "openai",
        "acct-openai-retained-rollup",
        "OpenAI Retained Rollup Account");
    const auto minimaxIds = seedUsageProviderAccount(
        storage,
        "minimax",
        "acct-minimax-retained-rollup",
        "MiniMax Retained Rollup Account");

    insertUsageEvent(
        storage,
        openaiIds.providerId,
        openaiIds.accountId,
        toUtcIso(now - (4 * 60 * 60)),
        "gpt-4o",
        160,
        16);
    insertUsageEvent(
        storage,
        minimaxIds.providerId,
        minimaxIds.accountId,
        toUtcIso(now - (2 * 60 * 60)),
        "MiniMax-M1",
        290,
        29);

    REQUIRE(storage.rebuildUsageRollups(
        UsageRollupResolution::Hourly,
        openaiIds.providerId,
        openaiIds.accountId,
        rollupFrom,
        now));
    REQUIRE(storage.rebuildUsageRollups(
        UsageRollupResolution::Hourly,
        minimaxIds.providerId,
        minimaxIds.accountId,
        rollupFrom,
        now));
    REQUIRE(storage.execute("DELETE FROM usage_events;").success());
    storage.close();

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(std::make_shared<ProviderManager>());

    REQUIRE(app.init());

    const auto lastFiveHours =
        findUsageSummary(app.getDashboardUsageProgressSummariesForTesting(), "Last 5 Hours");
    REQUIRE(lastFiveHours.has_value());
    CHECK(lastFiveHours->detail == "2 requests, 450 tokens across 2 providers");

    app.shutdown();
}

TEST_CASE("AppController excludes Codex SQLite model deltas from general usage", "[app][runtime][rollups][codex]") {
    requireSqlite();

    TempTestDatabase dbPath;
    TempTestDirectory exportDir("jistats_codex_usage_export");
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = utcDayStartForTest(std::time(nullptr) - 12 * 3600) + 12 * 3600 + 15 * 60;

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const auto codex =
        seedUsageProviderAccount(storage, "openai", "openai.codex_local_sqlite", "Codex Model Attribution");
    const auto billable = seedUsageProviderAccount(storage, "minimax", "billable", "Billable Account");

    // The recent event uses the raw path and the older event falls in an hour without a rollup.
    for (const auto eventTime : {now - 60, now - 2 * 3600}) {
        PersistedUsageEvent delta;
        delta.providerId = codex.providerId;
        delta.accountId = codex.accountId;
        delta.eventTime = eventTime;
        delta.sourceType = "codex_local_sqlite";
        delta.modelKey = "codex-test-model";
        delta.requestType = "codex_thread_delta";
        delta.totalTokens = 321;
        delta.rawReference = "codex-state:example:" + std::to_string(eventTime);
        REQUIRE(storage.insertUsageEvents({delta}));
        insertUsageEvent(storage, billable.providerId, billable.accountId, toUtcIso(eventTime), "billable-test-model",
                         125, 5);
    }
    storage.close();

    AppController app;
    app.setHeadlessForTesting(true);
    app.setCurrentTimeForTesting(now);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(std::make_shared<ProviderManager>());
    REQUIRE(app.init());

    const auto summaries = app.getDashboardUsageProgressSummariesForTesting();
    const auto lastFiveMinutes = findUsageSummary(summaries, "Last 5 Minutes");
    const auto lastFiveHours = findUsageSummary(summaries, "Last 5 Hours");
    REQUIRE(lastFiveMinutes.has_value());
    REQUIRE(lastFiveHours.has_value());
    CHECK(lastFiveMinutes->detail == "1 request, 125 tokens");
    CHECK(lastFiveHours->detail == "2 requests, 250 tokens");

    const auto path = exportDir.path() / "codex-usage.html";
    REQUIRE(app.exportHtmlReportForTesting(path.string()).success);
    std::ifstream report(path);
    REQUIRE(report.is_open());
    const std::string html((std::istreambuf_iterator<char>(report)), std::istreambuf_iterator<char>());
    CHECK(html.find("billable-test-model</td><td>2</td><td>250</td>") != std::string::npos);
    CHECK(html.find("codex-test-model") == std::string::npos);
}

TEST_CASE("Saved Codex attribution accounts do not widen scheduled HTML exports",
          "[app][analysis][reporting][scheduled][codex]") {
    requireSqlite();
    const bool rawAttributionPruned = GENERATE(false, true);
    CAPTURE(rawAttributionPruned);
    TempTestDatabase dbPath;
    TempTestDirectory exportDir("jistats_codex_scope_export");
    const std::time_t now = std::time(nullptr);
    const std::time_t reportDay = now - 86400;
    const std::string timestamp = toUtcIso(reportDay);
    const std::string codexAccount = "openai.codex_local_sqlite";
    seedStartupPreferences(dbPath.path(), false, false, true, false, false, false, true, 60, exportDir.path().string(),
                           "", "", "openai", codexAccount, "custom", timestamp, timestamp);
    seedRuntimeUsageEvent(dbPath.path(), "openai", "OpenAI", reportDay, 777, 10, "unrelated-runtime-model");
    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const auto codex = seedUsageProviderAccount(storage, "openai", codexAccount, "OpenAI Codex Local");
    PersistedUsageEvent delta;
    delta.providerId = codex.providerId;
    delta.accountId = codex.accountId;
    delta.eventTime = reportDay;
    delta.sourceType = "codex_local_sqlite";
    delta.requestType = "codex_thread_delta";
    delta.modelKey = "codex-test-model";
    delta.totalTokens = 321;
    REQUIRE(storage
                .execute("UPDATE accounts SET scope_type = 'local_codex_sqlite' WHERE id = ?;",
                         {std::to_string(codex.accountId)})
                .success());
    if (!rawAttributionPruned) {
        REQUIRE(storage.insertUsageEvents({delta}));
    }
    storage.close();

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(makeProviderManager({}));
    app.setScheduledExportPollIntervalForTesting(50);
    REQUIRE(app.init());
    REQUIRE(
        waitForCondition([&]() { return !app.getDashboardViewModelForTesting().scheduledExportLastRunTime.empty(); },
                         std::chrono::milliseconds(4000)));

    REQUIRE(storage.init(dbPath.path()));
    const auto exported = storage.getLatestExportRun("scheduled_html");
    REQUIRE(exported.has_value());
    REQUIRE(exported->success);
    CHECK(exported->providerFilterCsv == "openai");
    CHECK(exported->accountFilterCsv == codexAccount);
    std::ifstream report(exported->outputPath);
    REQUIRE(report.is_open());
    const std::string html((std::istreambuf_iterator<char>(report)), std::istreambuf_iterator<char>());
    CHECK(html.find("unrelated-runtime-model") == std::string::npos);
    CHECK(html.find("codex-test-model") == std::string::npos);
}

TEST_CASE("AppController keeps taskbar overlay on subscription quota when Codex local usage exists", "[app][runtime][taskbar][codex]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const auto openaiIds = seedUsageProviderAccount(
        storage,
        "openai",
        "openai.codex_local_sqlite",
        "OpenAI Codex Local");
    PersistedUsageEvent codexEvent;
    codexEvent.providerId = openaiIds.providerId;
    codexEvent.accountId = openaiIds.accountId;
    codexEvent.eventTime = now - 60;
    codexEvent.sourceType = "codex_local_sqlite";
    codexEvent.sourceRunId = "codex-state:test-thread";
    codexEvent.modelKey = "gpt-5.5";
    codexEvent.requestType = "codex_thread_delta";
    codexEvent.totalTokens = 2500;
    codexEvent.rawReference = "codex-state:test-thread:0-2500";
    REQUIRE(storage.insertUsageEvents({codexEvent}));
    storage.close();

    auto openaiProvider = makeCurrentQuotaProvider(
        "openai",
        "OpenAI",
        25,
        100,
        now,
        "interval",
        "openai_subscription_codex_local");

    AppController app;
    app.setHeadlessForTesting(true);
    app.setTaskbarTestModeForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(makeProviderManager({openaiProvider}));
    REQUIRE(app.init());

    const std::vector<TaskbarMetrics> taskbarMetrics = app.getTaskbarMetricsForTesting();
    const TaskbarMetrics* openaiMetric = findTaskbarMetric(taskbarMetrics, "openai");
    REQUIRE(openaiMetric != nullptr);
    CHECK(openaiMetric->kind == TaskbarMetricKind::QuotaUsage);
    CHECK(openaiMetric->providerSurface == "openai_subscription_codex_local");
    CHECK(openaiMetric->used == 25);
    CHECK(openaiMetric->limit == 100);
    CHECK(openaiMetric->secondaryMetric.find("tok") == std::string::npos);

    app.shutdown();
}

TEST_CASE("AppController prefers explicit MiniMax remaining values without regressing OpenAI summaries or taskbar metrics", "[app][runtime]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);

    QuotaResponse openaiQuota =
        makeQuotaResponse(now, 25, 100, "interval", "openai_subscription_codex_local");
    openaiQuota.secondaryUsed = 35;
    openaiQuota.secondaryLimit = 100;
    openaiQuota.secondaryRemaining = 65;
    openaiQuota.secondaryWindowType = "weekly";
    auto openaiProvider = makeQuotaProvider("openai", "OpenAI", openaiQuota, now);

    QuotaResponse minimaxQuota =
        makeQuotaResponse(now, 992, 1000, "interval", "minimax_subscription_coding_plan");
    minimaxQuota.windowEnd = now + 3600;
    minimaxQuota.remaining = 992;
    auto minimaxProvider = makeQuotaProvider("minimax", "MiniMax", minimaxQuota, now);

    auto providerManager = makeProviderManager({openaiProvider, minimaxProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setTaskbarTestModeForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    const ProviderStatus* openaiStatus = findProviderStatus(viewModel, "openai");
    REQUIRE(openaiStatus != nullptr);
    REQUIRE(openaiStatus->quotas.size() == 1);
    CHECK(openaiStatus->quotas.front().used == 25);
    CHECK(openaiStatus->quotas.front().remaining == 75);

    const ProviderStatus* minimaxStatus = findProviderStatus(viewModel, "minimax");
    REQUIRE(minimaxStatus != nullptr);
    REQUIRE(minimaxStatus->quotas.size() == 1);
    CHECK(minimaxStatus->quotas.front().used == 8);
    CHECK(minimaxStatus->quotas.front().remaining == 992);
    CHECK(minimaxStatus->quotas.front().remainingPercentage == Catch::Approx(99.2));

    const std::vector<DashboardSummaryItem> summaries =
        app.getDashboardUsageProgressSummariesForTesting();
    const auto openaiSummary = findUsageSummary(summaries, "ChatGPT / Codex");
    REQUIRE(openaiSummary.has_value());
    CHECK(openaiSummary->percentage == 75);

    const auto minimaxSummary = findUsageSummary(summaries, "MiniMax - Coding Plan");
    REQUIRE(minimaxSummary.has_value());
    CHECK(minimaxSummary->percentage == 99);
    CHECK(minimaxSummary->detail.find("99% remaining") != std::string::npos);
    CHECK(minimaxSummary->detail.find("992 of 1,000 prompts left") != std::string::npos);

    const std::vector<TaskbarMetrics> taskbarMetrics = app.getTaskbarMetricsForTesting();
    const TaskbarMetrics* openaiMetric = findTaskbarMetric(taskbarMetrics, "openai");
    REQUIRE(openaiMetric != nullptr);
    CHECK(openaiMetric->usagePercentage == Catch::Approx(25.0));
    CHECK(openaiMetric->remainingPercentage == Catch::Approx(75.0));
    CHECK(openaiMetric->primaryMetric == "75%");
    CHECK(openaiMetric->secondaryRemainingPercentage == Catch::Approx(65.0));
    CHECK(openaiMetric->secondaryPrimaryMetric == "65%");
    CHECK(openaiMetric->secondaryMetric == "75 left");
    CHECK(openaiMetric->statusIcon.empty());
    CHECK(openaiMetric->pressureBand == TaskbarPressureBand::Green);
    CHECK(openaiMetric->secondaryPressureBand == TaskbarPressureBand::Green);

    const TaskbarMetrics* minimaxMetric = findTaskbarMetric(taskbarMetrics, "minimax");
    REQUIRE(minimaxMetric != nullptr);
    CHECK(minimaxMetric->usagePercentage == Catch::Approx(0.8));
    CHECK(minimaxMetric->remainingPercentage == Catch::Approx(99.2));
    CHECK(minimaxMetric->primaryMetric == "99%");
    CHECK(minimaxMetric->secondaryMetric == "992 left");
    CHECK(minimaxMetric->statusIcon.empty());
    CHECK(minimaxMetric->pressureBand == TaskbarPressureBand::Blue);

    app.shutdown();
}

TEST_CASE("AppController defaults all shipped provider tracking to disabled on a fresh install", "[app][runtime]") {
    requireSqlite();

    TempTestDatabase dbPath;
    const std::time_t now = std::time(nullptr);
    auto openaiProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    auto minimaxProvider = makeCurrentQuotaProvider(
        "minimax",
        "MiniMax",
        42000,
        100000,
        now,
        "interval",
        "minimax_subscription_coding_plan");
    auto claudeProvider = makeCurrentQuotaProvider("claude_code", "Claude Code", 12, 0, now);
    auto kimiProvider = makeCurrentQuotaProvider("kimi", "Kimi Code", 7, 0, now);
    auto providerManager = makeProviderManager({openaiProvider, minimaxProvider, claudeProvider, kimiProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    CHECK_FALSE(viewModel.preferences.openaiSubscriptionTrackingEnabled);
    CHECK_FALSE(viewModel.preferences.miniMaxSubscriptionTrackingEnabled);
    CHECK_FALSE(viewModel.preferences.claudeCodeEnabled);
    CHECK_FALSE(viewModel.preferences.kimiCodeEnabled);
    CHECK(viewModel.providers.empty());

    const DashboardPreferences storedPreferences = loadStartupPreferences(dbPath.path());
    CHECK_FALSE(storedPreferences.openaiSubscriptionTrackingEnabled);
    CHECK_FALSE(storedPreferences.miniMaxSubscriptionTrackingEnabled);
    CHECK_FALSE(storedPreferences.claudeCodeEnabled);
    CHECK_FALSE(storedPreferences.kimiCodeEnabled);

    app.shutdown();
}

namespace {

constexpr const char* kCodexAttributionSetting = "runtime.codex_model_attribution_generation";

class CodexAttributionTestProfile {
  public:
    CodexAttributionTestProfile() {
        REQUIRE(source.init((codexHome.path() / "state_5.sqlite").string()));
        // Each fixture update appends a WAL frame even when the main file timestamp is unchanged.
        const auto journal = source.execute("PRAGMA journal_mode = WAL;");
        REQUIRE(journal.success());
        REQUIRE(journal.getString(0, 0) == "wal");
        REQUIRE(
            source
                .execute("CREATE TABLE threads (id TEXT PRIMARY KEY, model_provider TEXT, model TEXT, "
                         "reasoning_effort TEXT, tokens_used INTEGER, created_at_ms INTEGER, updated_at_ms INTEGER);")
                .success());
        const std::string createdAtMs = std::to_string((std::time(nullptr) - 60) * 1000LL);
        REQUIRE(source
                    .execute("INSERT INTO threads VALUES ('thread-1', 'hicap-ai', 'gpt-test', 'high', 100, ?, ?);",
                             {createdAtMs, createdAtMs})
                    .success());
        REQUIRE(storage.init(database.path()));
    }

    int generation() {
        return SettingsService(storage).getInt(kCodexAttributionSetting).value_or(0);
    }

    int sourceCount() {
        const auto result = storage.execute("SELECT COUNT(*) FROM codex_local_sources;");
        REQUIRE(result.success());
        return result.getInt(0, 0);
    }

    long long tokens() {
        const auto result = storage.execute("SELECT COALESCE(SUM(total_tokens), 0) FROM usage_events "
                                            "WHERE source_type = 'codex_local_sqlite';");
        REQUIRE(result.success());
        return result.getInt64(0, 0);
    }

    void updateSource(int tokens) {
        REQUIRE(source
                    .execute("UPDATE threads SET tokens_used = ?, updated_at_ms = updated_at_ms + 1000 "
                             "WHERE id = 'thread-1';",
                             {std::to_string(tokens)})
                    .success());
    }

    void startController(AppController& app, bool headless = true) {
        app.setHeadlessForTesting(headless);
        app.setDisableTaskbarForTesting(true);
        app.setDatabasePathForTesting(database.path());
        REQUIRE(app.init());
    }

    TempTestDatabase database;
    StorageService storage;

  private:
    TempTestDirectory codexHome{"jistats_codex_attribution"};
    ScopedEnvironmentVariable codexHomeVariable{"CODEX_HOME", codexHome.path().string()};
    StorageService source;
};

} // namespace

TEST_CASE("AppController requires explicit consent to read Codex SQLite model attribution", "[app][runtime][codex]") {
    requireSqlite();

    CodexAttributionTestProfile profile;
    seedStartupPreferences(profile.database.path(), false, false, true);

    AppController app;
    profile.startController(app);
    DashboardPreferences preferences = app.getDashboardViewModelForTesting().preferences;
    REQUIRE(preferences.openaiSubscriptionTrackingEnabled);
    CHECK_FALSE(preferences.codexModelAttributionEnabled);
    CHECK(profile.sourceCount() == 0);

    profile.updateSource(200);
    app.refreshRuntimeForTesting();
    CHECK(profile.sourceCount() == 0);
    CHECK(profile.tokens() == 0);

    preferences.openaiSubscriptionTrackingEnabled = false;
    preferences.codexModelAttributionEnabled = true;
    app.applyDashboardPreferencesForTesting(preferences);
    REQUIRE(app.getDashboardViewModelForTesting().preferences.codexModelAttributionEnabled);
    REQUIRE(profile.sourceCount() == 1);
    CHECK(profile.tokens() == 0);

    profile.updateSource(250);
    app.refreshRuntimeForTesting();
    CHECK(profile.tokens() == 50);
    app.shutdown();

    profile.updateSource(300);
    AppController restarted;
    profile.startController(restarted);
    preferences = restarted.getDashboardViewModelForTesting().preferences;
    CHECK_FALSE(preferences.openaiSubscriptionTrackingEnabled);
    REQUIRE(preferences.codexModelAttributionEnabled);
    CHECK(profile.sourceCount() == 1);
    CHECK(profile.tokens() == 100);

    AppController peer;
    profile.startController(peer);
    REQUIRE(peer.getDashboardViewModelForTesting().preferences.codexModelAttributionEnabled);

    preferences.codexModelAttributionEnabled = false;
    restarted.applyDashboardPreferencesForTesting(preferences);
    CHECK_FALSE(restarted.getDashboardViewModelForTesting().preferences.codexModelAttributionEnabled);
    profile.updateSource(900);
    restarted.refreshRuntimeForTesting();
    peer.refreshRuntimeForTesting();
    CHECK_FALSE(peer.getDashboardViewModelForTesting().preferences.codexModelAttributionEnabled);
    CHECK(profile.tokens() == 100);
    peer.shutdown();
    restarted.shutdown();

    AppController disabled;
    profile.startController(disabled);
    preferences = disabled.getDashboardViewModelForTesting().preferences;
    REQUIRE_FALSE(preferences.codexModelAttributionEnabled);
    CHECK(profile.tokens() == 100);

    preferences.codexModelAttributionEnabled = true;
    disabled.applyDashboardPreferencesForTesting(preferences);
    REQUIRE(profile.sourceCount() == 2);
    CHECK(profile.tokens() == 100);
    profile.updateSource(950);
    disabled.refreshRuntimeForTesting();
    CHECK(profile.tokens() == 150);
}

TEST_CASE("AppController serializes a peer Codex scan with profile revocation", "[app][runtime][codex]") {
    requireSqlite();

    CodexAttributionTestProfile profile;
    REQUIRE(SettingsService(profile.storage).setInt(kCodexAttributionSetting, 1));
    AppController revoking;
    profile.startController(revoking);
    AppController scanning;
    profile.startController(scanning);
    REQUIRE(profile.sourceCount() == 1);

    std::promise<void> aboutToRead;
    auto sourceReadReached = aboutToRead.get_future();
    std::promise<void> releaseRead;
    auto sourceReadReleased = releaseRead.get_future();
    scanning.setBeforeCodexSourceReadForTesting([&]() {
        aboutToRead.set_value();
        sourceReadReleased.wait_for(std::chrono::seconds(5));
    });
    profile.updateSource(150);
    auto peerScan = std::async(std::launch::async, [&]() { scanning.refreshRuntimeForTesting(); });
    REQUIRE(sourceReadReached.wait_for(std::chrono::seconds(5)) == std::future_status::ready);

    auto preferences = revoking.getDashboardViewModelForTesting().preferences;
    preferences.codexModelAttributionEnabled = false;
    std::promise<void> attemptOff;
    auto offStarted = attemptOff.get_future();
    auto peerRevocation = std::async(std::launch::async, [&]() {
        attemptOff.set_value();
        revoking.applyDashboardPreferencesForTesting(preferences);
    });
    REQUIRE(offStarted.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    const bool savedBeforeRead =
        waitForCondition([&]() { return profile.generation() == -1; }, std::chrono::milliseconds(600));
    CHECK_FALSE(savedBeforeRead);
    if (savedBeforeRead) {
        // Reproduce a new counter arriving after a durable Off while the old scan is paused.
        profile.updateSource(250);
    }
    releaseRead.set_value();
    peerScan.get();
    peerRevocation.get();
    scanning.setBeforeCodexSourceReadForTesting({});

    REQUIRE(profile.generation() == -1);
    CHECK(profile.tokens() == 50);
    profile.updateSource(300);
    scanning.refreshRuntimeForTesting();
    CHECK(profile.tokens() == 50);
    CHECK_FALSE(scanning.getDashboardViewModelForTesting().preferences.codexModelAttributionEnabled);
}

TEST_CASE("AppController revokes Codex consent with restricted profile mutex access", "[app][runtime][codex]") {
    requireSqlite();

    CodexAttributionTestProfile profile;
    REQUIRE(SettingsService(profile.storage).setInt(kCodexAttributionSetting, 1));
    AppController app;
    profile.startController(app);
    REQUIRE(profile.sourceCount() == 1);

    const auto path = std::filesystem::path(profile.database.path()).wstring();
    const HANDLE database =
        CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(database != INVALID_HANDLE_VALUE);
    BY_HANDLE_FILE_INFORMATION identity{};
    const bool identified = GetFileInformationByHandle(database, &identity) != FALSE;
    CloseHandle(database);
    REQUIRE(identified);
    const std::wstring name = L"Global\\JiStats.CodexAttribution." + std::to_wstring(identity.dwVolumeSerialNumber) +
                              L"." + std::to_wstring(identity.nFileIndexHigh) + L"." +
                              std::to_wstring(identity.nFileIndexLow);

    // Model a peer that can use the lock but cannot request all access.
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    REQUIRE(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(D;;SD;;;WD)(A;;0x00100001;;;WD)",
                                                                 SDDL_REVISION_1, &descriptor, nullptr));
    const std::unique_ptr<void, decltype(&LocalFree)> security(descriptor, LocalFree);
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), security.get(), FALSE};
    const std::unique_ptr<void, decltype(&CloseHandle)> held(
        CreateMutexExW(&attributes, name.c_str(), CREATE_MUTEX_INITIAL_OWNER, SYNCHRONIZE | MUTEX_MODIFY_STATE),
        CloseHandle);
    const DWORD creationStatus = GetLastError();
    REQUIRE(held);
    REQUIRE(creationStatus != ERROR_ALREADY_EXISTS);

    const std::unique_ptr<void, decltype(&CloseHandle)> fullAccess(OpenMutexW(MUTEX_ALL_ACCESS, FALSE, name.c_str()),
                                                                   CloseHandle);
    const DWORD accessStatus = GetLastError();
    REQUIRE_FALSE(fullAccess);
    REQUIRE(accessStatus == ERROR_ACCESS_DENIED);

    auto preferences = app.getDashboardViewModelForTesting().preferences;
    preferences.codexModelAttributionEnabled = false;
    std::promise<void> attemptingOff;
    auto offStarted = attemptingOff.get_future();
    auto off = std::async(std::launch::async, [&]() {
        attemptingOff.set_value();
        app.applyDashboardPreferencesForTesting(preferences);
    });
    CHECK(offStarted.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK_FALSE(waitForCondition([&]() { return profile.generation() == -1; }, std::chrono::milliseconds(200)));
    REQUIRE(ReleaseMutex(held.get()));
    off.get();

    CHECK(profile.generation() == -1);
    CHECK_FALSE(app.getDashboardViewModelForTesting().preferences.codexModelAttributionEnabled);
    const DWORD wait = WaitForSingleObject(held.get(), 0);
    CHECK(wait == WAIT_OBJECT_0);
    if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) {
        CHECK(ReleaseMutex(held.get()));
    }
}

TEST_CASE("AppController preserves queued Codex revocation and retries a failed save", "[app][runtime][codex]") {
    requireSqlite();

    CodexAttributionTestProfile profile;
    REQUIRE(SettingsService(profile.storage).setInt(kCodexAttributionSetting, 1));
    ScopedTrayTestHandler tray([](TrayController::TestOperation, TrayStatus, const std::string&,
                                  std::string&) -> std::optional<bool> { return true; });
    std::promise<void> settingsDequeued;
    auto dequeued = settingsDequeued.get_future();
    std::promise<void> releaseSettings;
    const auto settingsReleased = releaseSettings.get_future();

    AppController app;
    app.setStartupManagerTestHooks(makeStartupHooks(std::make_shared<FakeStartupHooksState>()));
    app.setAfterSettingsDequeueForTesting([&]() {
        settingsDequeued.set_value();
        settingsReleased.wait_for(std::chrono::seconds(15));
    });
    profile.startController(app, false);
    REQUIRE(profile.sourceCount() == 1);
    REQUIRE(app.dispatchDashboardShellCommandForTesting(DashboardShellCommand::FileSettings));
    REQUIRE(waitForCondition(
        [&app]() { return app.isDashboardShellDialogOpenForTesting(DashboardShellDialog::Preferences); }));
    const HWND settings = FindWindowW(L"JiStatsPreferencesWindow", nullptr);
    REQUIRE(settings != nullptr);
    const HWND startup = FindWindowExW(settingsPage(settings), nullptr, L"Button", L"Start with Windows");
    REQUIRE(startup != nullptr);

    const auto selectAttributionTab = [&]() {
        REQUIRE(app.selectDashboardPreferencesTabForTesting(1));
        const HWND checkbox =
            FindWindowExW(settingsPage(settings), nullptr, L"Button", L"Enable Codex model attribution");
        REQUIRE(checkbox != nullptr);
        REQUIRE(waitForCondition([checkbox]() { return IsWindowVisible(checkbox) != FALSE; }));
        return checkbox;
    };

    SECTION("Off and On are queued while the interaction worker is busy") {
        SendMessageW(startup, BM_CLICK, 0, 0);
        REQUIRE(dequeued.wait_for(std::chrono::seconds(5)) == std::future_status::ready);

        const HWND checkbox = selectAttributionTab();
        REQUIRE(SendMessageW(checkbox, BM_GETCHECK, 0, 0) == BST_CHECKED);
        SendMessageW(checkbox, BM_CLICK, 0, 0);
        // Redraw Settings while the worker is still blocked and the saved choice is still On.
        REQUIRE(app.selectDashboardPreferencesTabForTesting(1));
        CHECK(SendMessageW(checkbox, BM_GETCHECK, 0, 0) == BST_UNCHECKED);
        SendMessageW(checkbox, BM_CLICK, 0, 0);

        profile.updateSource(900);
        app.refreshRuntimeForTesting();
        CHECK(profile.generation() == 1);
        CHECK(profile.tokens() == 0);
        releaseSettings.set_value();

        const bool newBaseline = waitForCondition(
            [&]() { return profile.generation() == 2 && profile.sourceCount() == 2; }, std::chrono::seconds(5));
        INFO("Saved generation: " << profile.generation() << ", sources: " << profile.sourceCount());
        REQUIRE(newBaseline);
        CHECK(profile.tokens() == 0);
        profile.updateSource(950);
        app.refreshRuntimeForTesting();
        CHECK(profile.tokens() == 50);
    }

    SECTION("SQLite rejects the Off write and an explicit retry persists it") {
        const HWND checkbox = selectAttributionTab();
        REQUIRE(
            profile.storage
                .execute(
                    "CREATE TRIGGER fail_codex_revocation_insert BEFORE INSERT ON settings "
                    "WHEN NEW.key = 'runtime.codex_model_attribution_generation' AND CAST(NEW.value AS INTEGER) < 0 "
                    "BEGIN SELECT RAISE(ABORT, 'test revocation write failure'); END;"
                    "CREATE TRIGGER fail_codex_revocation_update BEFORE UPDATE ON settings "
                    "WHEN NEW.key = 'runtime.codex_model_attribution_generation' AND CAST(NEW.value AS INTEGER) < 0 "
                    "BEGIN SELECT RAISE(ABORT, 'test revocation write failure'); END;")
                .success());
        SendMessageW(checkbox, BM_CLICK, 0, 0);
        REQUIRE(waitForCondition([&]() {
            return app.getDashboardViewModelForTesting().codexAttributionSaveError ==
                   CodexAttributionSaveError::Revocation;
        }));
        CHECK(profile.generation() == 1);
        CHECK(app.getDashboardViewModelForTesting().preferences.codexModelAttributionEnabled);
        profile.updateSource(1200);
        app.refreshRuntimeForTesting();
        CHECK(profile.tokens() == 0);

        REQUIRE(profile.storage
                    .execute("DROP TRIGGER fail_codex_revocation_insert; DROP TRIGGER fail_codex_revocation_update;")
                    .success());
        REQUIRE(waitForCondition([&]() { return SendMessageW(checkbox, BM_GETCHECK, 0, 0) == BST_CHECKED; }));
        SendMessageW(checkbox, BM_CLICK, 0, 0);
        REQUIRE(waitForCondition([&]() { return profile.generation() == -1; }));
        app.shutdown();

        AppController restarted;
        profile.startController(restarted);
        CHECK_FALSE(restarted.getDashboardViewModelForTesting().preferences.codexModelAttributionEnabled);
        CHECK(profile.tokens() == 0);
    }
}

TEST_CASE("AppController rehydrates persisted provider tracking preferences", "[app][runtime]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, false, true);

    const std::time_t now = std::time(nullptr);
    auto openaiProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    auto minimaxProvider = makeCurrentQuotaProvider(
        "minimax",
        "MiniMax",
        42000,
        100000,
        now,
        "interval",
        "minimax_subscription_coding_plan");
    auto providerManager = makeProviderManager({openaiProvider, minimaxProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    const DashboardViewModel viewModel = app.getDashboardViewModelForTesting();
    CHECK_FALSE(viewModel.preferences.openaiSubscriptionTrackingEnabled);
    CHECK(viewModel.preferences.miniMaxSubscriptionTrackingEnabled);
    REQUIRE(viewModel.providers.size() == 1);
    CHECK(viewModel.providers.front().providerKey == "minimax");
    CHECK(openaiProvider->getQuotaFetchCount() == 0);

    const DashboardPreferences storedPreferences = loadStartupPreferences(dbPath.path());
    CHECK_FALSE(storedPreferences.openaiSubscriptionTrackingEnabled);
    CHECK(storedPreferences.miniMaxSubscriptionTrackingEnabled);

    app.shutdown();
}

TEST_CASE("AppController toggles OpenAI subscription tracking at runtime", "[app][runtime]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true, true);
    const std::time_t now = std::time(nullptr);
    auto openaiProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    auto minimaxProvider = makeCurrentQuotaProvider(
        "minimax",
        "MiniMax",
        42000,
        100000,
        now,
        "interval",
        "minimax_subscription_coding_plan");
    auto providerManager = makeProviderManager({openaiProvider, minimaxProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    DashboardPreferences preferences = app.getDashboardViewModelForTesting().preferences;
    REQUIRE(preferences.openaiSubscriptionTrackingEnabled);
    REQUIRE(preferences.miniMaxSubscriptionTrackingEnabled);

    preferences.openaiSubscriptionTrackingEnabled = false;
    app.applyDashboardPreferencesForTesting(preferences);

    DashboardViewModel disabledViewModel = app.getDashboardViewModelForTesting();
    CHECK_FALSE(disabledViewModel.preferences.openaiSubscriptionTrackingEnabled);
    REQUIRE(disabledViewModel.providers.size() == 1);
    CHECK(disabledViewModel.providers.front().providerKey == "minimax");

    preferences.openaiSubscriptionTrackingEnabled = true;
    app.applyDashboardPreferencesForTesting(preferences);

    DashboardViewModel reenabledViewModel = app.getDashboardViewModelForTesting();
    CHECK(reenabledViewModel.preferences.openaiSubscriptionTrackingEnabled);
    REQUIRE(reenabledViewModel.providers.size() == 2);
    CHECK(findProviderStatus(reenabledViewModel, "openai") != nullptr);
    CHECK(findProviderStatus(reenabledViewModel, "minimax") != nullptr);

    app.shutdown();
}

TEST_CASE("AppController persists and rehydrates the last selected provider scope", "[app][runtime][selection]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedAllProviderTrackingEnabled(dbPath.path());
    const std::time_t now = std::time(nullptr);
    auto openaiProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    auto minimaxProvider = makeCurrentQuotaProvider(
        "minimax",
        "MiniMax",
        300,
        1000,
        now,
        "interval",
        "minimax_subscription_coding_plan");
    auto providerManager = makeProviderManager({openaiProvider, minimaxProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    DashboardPreferences preferences = app.getDashboardViewModelForTesting().preferences;
    preferences.lastSelectedProviderId = "minimax";
    preferences.lastSelectedAccountId = "minimax.runtime_status";
    app.applyDashboardPreferencesForTesting(preferences);

    const auto selectedSummary =
        findUsageSummary(app.getDashboardUsageProgressSummariesForTesting(), "MiniMax - Coding Plan");
    REQUIRE(selectedSummary.has_value());
    CHECK(findUsageSummary(app.getDashboardUsageProgressSummariesForTesting(), "ChatGPT / Codex").has_value());

    const DashboardPreferences storedPreferences = loadStartupPreferences(dbPath.path());
    CHECK(storedPreferences.lastSelectedProviderId == "minimax");
    CHECK(storedPreferences.lastSelectedAccountId == "minimax.runtime_status");

    app.shutdown();

    AppController rehydratedApp;
    rehydratedApp.setHeadlessForTesting(true);
    rehydratedApp.setDatabasePathForTesting(dbPath.path());
    rehydratedApp.setProviderManagerForTesting(providerManager);
    REQUIRE(rehydratedApp.init());

    const DashboardViewModel rehydratedViewModel = rehydratedApp.getDashboardViewModelForTesting();
    CHECK(rehydratedViewModel.preferences.lastSelectedProviderId == "minimax");
    CHECK(rehydratedViewModel.preferences.lastSelectedAccountId == "minimax.runtime_status");
    CHECK(
        findUsageSummary(rehydratedApp.getDashboardUsageProgressSummariesForTesting(), "ChatGPT / Codex").has_value());

    rehydratedApp.shutdown();
}

TEST_CASE("AppController persists and rehydrates analysis scope preferences", "[app][analysis][preferences]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true, true, false, false);
    const std::time_t now = std::time(nullptr);
    auto openaiProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    auto minimaxProvider = makeCurrentQuotaProvider(
        "minimax",
        "MiniMax",
        300,
        1000,
        now,
        "interval",
        "minimax_subscription_coding_plan");
    auto providerManager = makeProviderManager({openaiProvider, minimaxProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    DashboardPreferences preferences = app.getDashboardViewModelForTesting().preferences;
    preferences.analysisSelectedProviderId = "openai";
    preferences.analysisSelectedAccountId = "openai.runtime_status";
    preferences.analysisDateRangePreset = AnalysisDateRangePreset::Custom;
    preferences.analysisCustomRangeStartUtc = now - (3 * 24 * 3600);
    preferences.analysisCustomRangeEndUtc = now - (2 * 24 * 3600);
    app.applyDashboardPreferencesForTesting(preferences);

    const DashboardPreferences storedPreferences = loadStartupPreferences(dbPath.path());
    CHECK(storedPreferences.analysisSelectedProviderId == "openai");
    CHECK(storedPreferences.analysisSelectedAccountId == "openai.runtime_status");
    CHECK(storedPreferences.analysisDateRangePreset == AnalysisDateRangePreset::Custom);
    CHECK(storedPreferences.analysisCustomRangeStartUtc == preferences.analysisCustomRangeStartUtc);
    CHECK(storedPreferences.analysisCustomRangeEndUtc == preferences.analysisCustomRangeEndUtc);

    app.shutdown();

    AppController rehydratedApp;
    rehydratedApp.setHeadlessForTesting(true);
    rehydratedApp.setDatabasePathForTesting(dbPath.path());
    rehydratedApp.setProviderManagerForTesting(providerManager);
    REQUIRE(rehydratedApp.init());

    const DashboardViewModel rehydrated = rehydratedApp.getDashboardViewModelForTesting();
    CHECK(rehydrated.preferences.analysisSelectedProviderId == "openai");
    CHECK(rehydrated.preferences.analysisSelectedAccountId == "openai.runtime_status");
    CHECK(rehydrated.preferences.analysisDateRangePreset == AnalysisDateRangePreset::Custom);
    CHECK(rehydrated.preferences.analysisCustomRangeStartUtc == preferences.analysisCustomRangeStartUtc);
    CHECK(rehydrated.preferences.analysisCustomRangeEndUtc == preferences.analysisCustomRangeEndUtc);

    rehydratedApp.shutdown();
}

TEST_CASE("AppController builds analysis daily summaries breakdowns and gap messaging from persisted usage", "[app][analysis]") {
    requireSqlite();

    TempTestDatabase dbPath;
    const std::time_t now = std::time(nullptr);
    const std::time_t openaiDayOne = now - (2 * 24 * 3600);
    const std::time_t openaiDayTwo = now - (1 * 24 * 3600);

    seedRuntimeUsageEvent(dbPath.path(), "openai", "OpenAI", openaiDayOne, 240, 18, "gpt-4.1");
    seedRuntimeUsageEvent(dbPath.path(), "openai", "OpenAI", openaiDayTwo, 180, 14, "gpt-4.1");
    seedRuntimeUsageEvent(dbPath.path(), "minimax", "MiniMax", openaiDayTwo, 120, 9, "minimax-m1");

    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        const auto openaiProviderId = loadProviderId(storage, "openai");
        const auto openaiAccountId = loadRuntimeAccountId(storage, "openai");
        const auto minimaxProviderId = loadProviderId(storage, "minimax");
        const auto minimaxAccountId = loadRuntimeAccountId(storage, "minimax");
        REQUIRE(openaiProviderId.has_value());
        REQUIRE(openaiAccountId.has_value());
        REQUIRE(minimaxProviderId.has_value());
        REQUIRE(minimaxAccountId.has_value());
        REQUIRE(storage.rebuildUsageRollups(
            UsageRollupResolution::Daily,
            *openaiProviderId,
            *openaiAccountId,
            openaiDayOne - 86400,
            now));
        REQUIRE(storage.rebuildUsageRollups(
            UsageRollupResolution::Daily,
            *minimaxProviderId,
            *minimaxAccountId,
            openaiDayOne - 86400,
            now));

        PersistedGapMarker gap;
        gap.providerId = *openaiProviderId;
        gap.accountId = *openaiAccountId;
        gap.periodStart = utcDayStartForTest(openaiDayOne);
        gap.periodEnd = utcDayStartForTest(openaiDayOne) + 3600;
        gap.classification = GapClassification::Unknown;
        gap.basisSummary = "analysis test gap";
        gap.sourceKind = "test";
        REQUIRE(storage.upsertGapMarker(gap));
        storage.close();
    }

    auto openaiProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    auto minimaxProvider = makeCurrentQuotaProvider(
        "minimax",
        "MiniMax",
        300,
        1000,
        now,
        "interval",
        "minimax_subscription_coding_plan");
    auto providerManager = makeProviderManager({openaiProvider, minimaxProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    DashboardPreferences preferences = app.getDashboardViewModelForTesting().preferences;
    preferences.analysisSelectedProviderId = "openai";
    preferences.analysisSelectedAccountId = "openai.runtime_status";
    preferences.analysisDateRangePreset = AnalysisDateRangePreset::Last7Days;
    app.applyDashboardPreferencesForTesting(preferences);

    const DashboardViewModel model = app.getDashboardViewModelForTesting();
    const std::string openaiDayOneLabel = formatReportDayLabelForTest(utcDayStartForTest(openaiDayOne));
    const std::string openaiDayTwoLabel = formatReportDayLabelForTest(utcDayStartForTest(openaiDayTwo));
    CHECK_FALSE(model.analysis.scopeLabel.empty());
    CHECK(model.analysis.scopeLabel.find("OpenAI") != std::string::npos);
    CHECK(model.analysis.scopeLabel.find("Last 7 Days") != std::string::npos);
    CHECK(std::any_of(
        model.analysis.availableProviders.begin(),
        model.analysis.availableProviders.end(),
        [](const AnalysisScopeOption& option) { return option.key == "openai"; }));
    CHECK(std::any_of(
        model.analysis.availableAccounts.begin(),
        model.analysis.availableAccounts.end(),
        [](const AnalysisScopeOption& option) { return option.key == "openai.runtime_status"; }));

    const auto openaiDayOneSummary = findAnalysisDailySummary(model.analysis.dailySummaries, openaiDayOneLabel);
    const auto openaiDayTwoSummary = findAnalysisDailySummary(model.analysis.dailySummaries, openaiDayTwoLabel);
    REQUIRE(openaiDayOneSummary.has_value());
    REQUIRE(openaiDayTwoSummary.has_value());
    CHECK(openaiDayOneSummary->activityCount >= 1);
    CHECK(openaiDayTwoSummary->activityCount >= 1);
    CHECK(openaiDayOneSummary->sourceLabel != "Unknown");
    CHECK(openaiDayTwoSummary->sourceLabel != "Unknown");
    CHECK(openaiDayOneSummary->gapDetail.classification != AnalysisGapClassification::None);
    CHECK_FALSE(openaiDayOneSummary->gapDetail.classificationLabel.empty());
    CHECK(openaiDayOneSummary->gapDetail.basisSummary.find("analysis test gap") != std::string::npos);

    const auto openaiProviderRow = findAnalysisBreakdownRow(model.analysis.providerBreakdown, "OpenAI");
    REQUIRE(openaiProviderRow.has_value());
    CHECK(openaiProviderRow->activityCount >= 2);
    CHECK(openaiProviderRow->sourceLabel != "Unknown");

    const auto openaiAccountRow = findAnalysisBreakdownRow(model.analysis.accountBreakdown, "OpenAI Runtime");
    REQUIRE(openaiAccountRow.has_value());
    CHECK(openaiAccountRow->activityCount >= 2);
    CHECK(openaiAccountRow->secondaryLabel == "OpenAI");
    CHECK(openaiAccountRow->sourceLabel != "Unknown");

    const auto openaiDayOneTrend = findAnalysisTrendPoint(model.analysis.trendPoints, openaiDayOneLabel);
    const auto openaiDayTwoTrend = findAnalysisTrendPoint(model.analysis.trendPoints, openaiDayTwoLabel);
    REQUIRE(openaiDayOneTrend.has_value());
    REQUIRE(openaiDayTwoTrend.has_value());
    CHECK(openaiDayOneTrend->activityCount == openaiDayOneSummary->activityCount);
    CHECK(openaiDayTwoTrend->activityCount == openaiDayTwoSummary->activityCount);

    CHECK(model.analysis.gapSummaryCounts.unknownDays >= 1);
    CHECK(model.analysis.dataQualityNote.find("Rollup") != std::string::npos);
    CHECK(model.analysis.dataQualityNote.find("gap") != std::string::npos);

    app.shutdown();
}

TEST_CASE("AppController builds analysis history and provenance messaging from persisted local activity", "[app][analysis]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, false, false, true, false);
    const std::time_t now = std::time(nullptr);
    const std::time_t dayOne = utcDayStartForTest(now) - (2 * 24 * 3600) + 3600;
    const std::time_t dayTwo = utcDayStartForTest(now) - (1 * 24 * 3600) + 7200;

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    REQUIRE(app.init());

    ActivityEvent firstEvent;
    firstEvent.providerKey = "claude_code";
    firstEvent.providerSurface = "claude_code_local_stats";
    firstEvent.activityKind = ActivityKind::SessionActive;
    firstEvent.startedAt = dayOne;
    firstEvent.endedAt = dayOne + 300;
    firstEvent.durationSeconds = 300;
    firstEvent.sourceType = "local";
    firstEvent.sourceRunId = "claude-local-1";
    firstEvent.surfaceKey = "workspace";
    firstEvent.windowTitleHint = "Claude Code";
    firstEvent.confidence = ActivityConfidence::LocalExact;
    firstEvent.rawReference = "local://claude/run-1";
    REQUIRE(app.recordLocalActivityForTesting(firstEvent));

    ActivityEvent secondEvent = firstEvent;
    secondEvent.startedAt = dayTwo;
    secondEvent.endedAt = dayTwo + 420;
    secondEvent.durationSeconds = 420;
    secondEvent.sourceRunId = "claude-local-2";
    secondEvent.rawReference = "local://claude/run-2";
    REQUIRE(app.recordLocalActivityForTesting(secondEvent));

    REQUIRE(waitForCondition([&app, now]() {
        return app.getPersistedActivitiesForTesting(
                   "claude_code",
                   "claude_code_local_stats",
                   now - (4 * 24 * 3600),
                   now + 60)
                   .size() >= 2;
    }));

    DashboardPreferences preferences = app.getDashboardViewModelForTesting().preferences;
    preferences.analysisSelectedProviderId = "claude_code";
    preferences.analysisSelectedAccountId = "claude_code.runtime_status";
    preferences.analysisDateRangePreset = AnalysisDateRangePreset::Last7Days;
    app.applyDashboardPreferencesForTesting(preferences);

    const DashboardViewModel model = app.getDashboardViewModelForTesting();
    const std::string dayOneLabel = formatReportDayLabelForTest(utcDayStartForTest(dayOne));
    const std::string dayTwoLabel = formatReportDayLabelForTest(utcDayStartForTest(dayTwo));
    CHECK(model.analysis.scope.selectedAccountId.empty());
    CHECK(model.analysis.scopeLabel.find("Claude Code") != std::string::npos);
    CHECK(model.analysis.scopeLabel.find("All Accounts") != std::string::npos);
    CHECK(std::any_of(
        model.analysis.availableProviders.begin(),
        model.analysis.availableProviders.end(),
        [](const AnalysisScopeOption& option) { return option.key == "claude_code"; }));
    CHECK(std::any_of(
        model.analysis.availableAccounts.begin(),
        model.analysis.availableAccounts.end(),
        [](const AnalysisScopeOption& option) { return option.label.find("Claude Code /") != std::string::npos; }));

    const auto dayOneSummary = findAnalysisDailySummary(model.analysis.dailySummaries, dayOneLabel);
    const auto dayTwoSummary = findAnalysisDailySummary(model.analysis.dailySummaries, dayTwoLabel);
    REQUIRE(dayOneSummary.has_value());
    REQUIRE(dayTwoSummary.has_value());
    CHECK(dayOneSummary->activityCount >= 1);
    CHECK(dayTwoSummary->activityCount >= 1);
    CHECK(dayOneSummary->sourceLabel != "Unknown");
    CHECK(dayTwoSummary->sourceLabel != "Unknown");
    CHECK(dayOneSummary->gapDetail.classification == AnalysisGapClassification::None);
    CHECK(dayTwoSummary->gapDetail.classification == AnalysisGapClassification::None);

    const auto providerRow = findAnalysisBreakdownRow(model.analysis.providerBreakdown, "Claude Code");
    REQUIRE(providerRow.has_value());
    CHECK(providerRow->activityCount >= 2);
    CHECK(providerRow->sourceLabel != "Unknown");

    const auto accountRow = std::find_if(
        model.analysis.accountBreakdown.begin(),
        model.analysis.accountBreakdown.end(),
        [](const AnalysisBreakdownRow& row) {
            return row.secondaryLabel == "Claude Code" &&
                row.label.find("Local Observation") != std::string::npos;
        });
    REQUIRE(accountRow != model.analysis.accountBreakdown.end());
    CHECK(accountRow->activityCount >= 2);
    CHECK(accountRow->secondaryLabel == "Claude Code");
    CHECK(accountRow->sourceLabel != "Unknown");

    const auto dayOneTrend = findAnalysisTrendPoint(model.analysis.trendPoints, dayOneLabel);
    const auto dayTwoTrend = findAnalysisTrendPoint(model.analysis.trendPoints, dayTwoLabel);
    REQUIRE(dayOneTrend.has_value());
    REQUIRE(dayTwoTrend.has_value());
    CHECK(dayOneTrend->activityCount == dayOneSummary->activityCount);
    CHECK(dayTwoTrend->activityCount == dayTwoSummary->activityCount);

    CHECK(model.analysis.gapSummaryCounts.knownZeroDays == 0);
    CHECK(model.analysis.gapSummaryCounts.reconstructedDays == 0);
    CHECK(model.analysis.gapSummaryCounts.unknownDays == 0);
    CHECK(model.analysis.dataQualityNote.find("local") != std::string::npos);

    app.shutdown();
}

TEST_CASE("AppController analysis scope combines persisted usage and local activity providers into shared summaries", "[app][analysis]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true, false, true, false);
    const std::time_t now = std::time(nullptr);
    const std::time_t openaiDay = utcDayStartForTest(now) - (2 * 24 * 3600) + 3600;
    const std::time_t claudeDay = utcDayStartForTest(now) - (1 * 24 * 3600) + 5400;

    seedRuntimeUsageEvent(dbPath.path(), "openai", "OpenAI", openaiDay, 240, 18, "gpt-4.1");

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    REQUIRE(app.init());

    ActivityEvent claudeEvent;
    claudeEvent.providerKey = "claude_code";
    claudeEvent.providerSurface = "claude_code_local_stats";
    claudeEvent.activityKind = ActivityKind::SessionActive;
    claudeEvent.startedAt = claudeDay;
    claudeEvent.endedAt = claudeDay + 240;
    claudeEvent.durationSeconds = 240;
    claudeEvent.sourceType = "local";
    claudeEvent.sourceRunId = "claude-local-mixed";
    claudeEvent.surfaceKey = "workspace";
    claudeEvent.windowTitleHint = "Claude Code";
    claudeEvent.confidence = ActivityConfidence::LocalExact;
    claudeEvent.rawReference = "local://claude/mixed";
    REQUIRE(app.recordLocalActivityForTesting(claudeEvent));

    REQUIRE(waitForCondition([&app, now]() {
        return !app.getPersistedActivitiesForTesting(
                    "claude_code",
                    "claude_code_local_stats",
                    now - (4 * 24 * 3600),
                    now + 60)
                    .empty();
    }));

    DashboardPreferences preferences = app.getDashboardViewModelForTesting().preferences;
    preferences.analysisDateRangePreset = AnalysisDateRangePreset::Last7Days;
    app.applyDashboardPreferencesForTesting(preferences);

    const DashboardViewModel model = app.getDashboardViewModelForTesting();
    const std::string openaiDayLabel = formatReportDayLabelForTest(utcDayStartForTest(openaiDay));
    const std::string claudeDayLabel = formatReportDayLabelForTest(utcDayStartForTest(claudeDay));
    CHECK(std::any_of(
        model.analysis.availableProviders.begin(),
        model.analysis.availableProviders.end(),
        [](const AnalysisScopeOption& option) { return option.key == "openai"; }));
    CHECK(std::any_of(
        model.analysis.availableProviders.begin(),
        model.analysis.availableProviders.end(),
        [](const AnalysisScopeOption& option) { return option.key == "claude_code"; }));
    CHECK(std::any_of(
        model.analysis.availableAccounts.begin(),
        model.analysis.availableAccounts.end(),
        [](const AnalysisScopeOption& option) { return option.key == "openai.runtime_status"; }));
    CHECK(std::any_of(
        model.analysis.availableAccounts.begin(),
        model.analysis.availableAccounts.end(),
        [](const AnalysisScopeOption& option) { return option.label.find("Claude Code /") != std::string::npos; }));

    const auto openaiSummary = findAnalysisDailySummary(model.analysis.dailySummaries, openaiDayLabel);
    const auto claudeSummary = findAnalysisDailySummary(model.analysis.dailySummaries, claudeDayLabel);
    REQUIRE(openaiSummary.has_value());
    REQUIRE(claudeSummary.has_value());
    CHECK(openaiSummary->activityCount >= 1);
    CHECK(claudeSummary->activityCount >= 1);
    CHECK(openaiSummary->sourceLabel != "Unknown");
    CHECK(claudeSummary->sourceLabel != "Unknown");

    const auto openaiProviderRow = findAnalysisBreakdownRow(model.analysis.providerBreakdown, "OpenAI");
    const auto claudeProviderRow = findAnalysisBreakdownRow(model.analysis.providerBreakdown, "Claude Code");
    REQUIRE(openaiProviderRow.has_value());
    REQUIRE(claudeProviderRow.has_value());
    CHECK(openaiProviderRow->activityCount >= 1);
    CHECK(claudeProviderRow->activityCount >= 1);
    CHECK(openaiProviderRow->sourceLabel != "Unknown");
    CHECK(claudeProviderRow->sourceLabel != "Unknown");

    const auto openaiAccountRow = findAnalysisBreakdownRow(model.analysis.accountBreakdown, "OpenAI Runtime");
    const auto claudeAccountRow = std::find_if(
        model.analysis.accountBreakdown.begin(),
        model.analysis.accountBreakdown.end(),
        [](const AnalysisBreakdownRow& row) {
            return row.secondaryLabel == "Claude Code" &&
                row.label.find("Local Observation") != std::string::npos;
        });
    REQUIRE(openaiAccountRow.has_value());
    REQUIRE(claudeAccountRow != model.analysis.accountBreakdown.end());
    CHECK(openaiAccountRow->secondaryLabel == "OpenAI");
    CHECK(claudeAccountRow->secondaryLabel == "Claude Code");

    const auto openaiTrend = findAnalysisTrendPoint(model.analysis.trendPoints, openaiDayLabel);
    const auto claudeTrend = findAnalysisTrendPoint(model.analysis.trendPoints, claudeDayLabel);
    REQUIRE(openaiTrend.has_value());
    REQUIRE(claudeTrend.has_value());
    CHECK(openaiTrend->activityCount == openaiSummary->activityCount);
    CHECK(claudeTrend->activityCount == claudeSummary->activityCount);

    CHECK((model.analysis.dataQualityNote.find("OpenAI") != std::string::npos ||
           model.analysis.dataQualityNote.find("Claude") != std::string::npos ||
           model.analysis.dataQualityNote.find("local") != std::string::npos));

    app.shutdown();
}

TEST_CASE("AppController manual HTML export uses the current analysis scope", "[app][analysis][reporting]") {
    requireSqlite();

    TempTestDatabase dbPath;
    seedStartupPreferences(dbPath.path(), false, false, true, true, false, false);
    TempTestDirectory exportDir("jistats_analysis_manual_export");
    const std::time_t now = std::time(nullptr);
    const std::time_t openaiOldDay = now - (3 * 24 * 3600);
    const std::time_t openaiScopedDay = now - (1 * 24 * 3600);

    seedRuntimeUsageEvent(dbPath.path(), "openai", "OpenAI", openaiOldDay, 240, 18, "gpt-4.1");
    seedRuntimeUsageEvent(dbPath.path(), "openai", "OpenAI", openaiScopedDay, 180, 14, "gpt-4.1");
    seedRuntimeUsageEvent(dbPath.path(), "minimax", "MiniMax", openaiScopedDay, 500, 40, "minimax-m1");

    auto openaiProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    auto minimaxProvider = makeCurrentQuotaProvider(
        "minimax",
        "MiniMax",
        300,
        1000,
        now,
        "interval",
        "minimax_subscription_coding_plan");
    auto providerManager = makeProviderManager({openaiProvider, minimaxProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    REQUIRE(app.init());

    DashboardPreferences preferences = app.getDashboardViewModelForTesting().preferences;
    preferences.analysisSelectedProviderId = "openai";
    preferences.analysisSelectedAccountId = "openai.runtime_status";
    preferences.analysisDateRangePreset = AnalysisDateRangePreset::Custom;
    preferences.analysisCustomRangeStartUtc = openaiScopedDay;
    preferences.analysisCustomRangeEndUtc = openaiScopedDay;
    app.applyDashboardPreferencesForTesting(preferences);

    const std::filesystem::path outputPath = exportDir.path() / "analysis-scope.html";
    const DashboardHtmlExportResult exportResult = app.exportHtmlReportForTesting(outputPath.string());
    REQUIRE(exportResult.success);
    CHECK(exportResult.outputPath == outputPath.string());

    std::ifstream report(outputPath);
    REQUIRE(report.is_open());
    const std::string reportBody((std::istreambuf_iterator<char>(report)),
                                 std::istreambuf_iterator<char>());
    CHECK(reportBody.find("OpenAI") != std::string::npos);
    CHECK(reportBody.find("MiniMax") == std::string::npos);
    CHECK(reportBody.find("180 tokens") != std::string::npos);
    CHECK(reportBody.find("240 tokens") == std::string::npos);

    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        const auto exportRun = storage.getLatestExportRun("manual_html");
        REQUIRE(exportRun.has_value());
        CHECK(exportRun->success);
        CHECK(exportRun->format == "html");
        CHECK(exportRun->outputPath == outputPath.string());
        CHECK(exportRun->providerFilterCsv == "openai");
        CHECK(exportRun->accountFilterCsv == "openai.runtime_status");
        CHECK(exportRun->rangeStart > openaiOldDay);
        CHECK(exportRun->rangeEnd >= exportRun->rangeStart);
    }

    app.shutdown();
}

TEST_CASE("AppController rejects manual HTML export and defers scheduled export for future Analysis dates",
          "[app][analysis][reporting][scheduled]") {
    requireSqlite();

    TempTestDatabase dbPath;
    TempTestDirectory exportDir("jistats_future_analysis_export");
    seedStartupPreferences(dbPath.path(), false, false, true, true, false, false);
    const std::time_t now = std::time(nullptr);
    seedRuntimeUsageEvent(dbPath.path(), "openai", "OpenAI", now, 777, 10, "current-model");

    AppController app;
    app.setHeadlessForTesting(true);
    app.setCurrentTimeForTesting(now);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(makeProviderManager({}));
    REQUIRE(app.init());

    auto preferences = app.getDashboardViewModelForTesting().preferences;
    preferences.analysisDateRangePreset = AnalysisDateRangePreset::Custom;
    preferences.analysisCustomRangeStartUtc = now + 2 * 86400;
    preferences.analysisCustomRangeEndUtc = now + 4 * 86400;
    preferences.scheduledExportEnabled = true;
    preferences.scheduledExportIntervalMinutes = 60;
    preferences.scheduledExportPath = exportDir.path().string();
    app.applyDashboardPreferencesForTesting(preferences);

    const auto manualPath = exportDir.path() / "future.html";
    const auto result = app.exportHtmlReportForTesting(manualPath.string());
    CHECK_FALSE(result.success);
    CHECK(result.message.find("future") != std::string::npos);
    CHECK(std::filesystem::is_empty(exportDir.path()));

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const auto manualRun = storage.getLatestExportRun("manual_html");
    REQUIRE(manualRun.has_value());
    CHECK_FALSE(manualRun->success);
    CHECK(manualRun->rangeStart > now);
    CHECK_FALSE(storage.getLatestExportRun("scheduled_html").has_value());
    CHECK(app.getDashboardViewModelForTesting().scheduledExportLastRunTime.empty());
}

TEST_CASE("AppController scopes the HTML recovery summary and badges to historical evidence",
          "[app][reporting][recovery]") {
    requireSqlite();

    TempTestDatabase dbPath;
    TempTestDirectory exportDir("jistats_recovery_report");
    const std::time_t day = (std::time(nullptr) / 86400 - 2) * 86400;
    const std::time_t oldDay = day - 120 * 86400;
    const std::string accountKey = "retained-claude-history";

    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        const auto account = seedUsageProviderAccount(storage, "claude_code", accountKey, "Retained Claude history");
        const auto other =
            seedUsageProviderAccount(storage, "claude_code", "other-claude-history", "Other Claude history");

        PersistedGapMarker marker;
        marker.providerId = account.providerId;
        marker.accountId = account.accountId;
        marker.periodStart = day - 60;
        marker.periodEnd = day;
        marker.classification = GapClassification::Unknown;
        REQUIRE(storage.upsertGapMarker(marker));
        marker.classification = GapClassification::Reconstructed;
        marker.periodStart = day + 86400;
        marker.periodEnd = day + 86460;
        REQUIRE(storage.upsertGapMarker(marker));
        marker.accountId = other.accountId;
        marker.periodStart = day;
        marker.periodEnd = day + 60;
        REQUIRE(storage.upsertGapMarker(marker));

        PersistedRecoveryCheckpoint checkpoint;
        checkpoint.providerId = account.providerId;
        checkpoint.accountId = account.accountId;
        checkpoint.syncKind = "runtime_backfill";
        checkpoint.outcome = "fetch_failed";
        checkpoint.recoveryStart = oldDay;
        checkpoint.recoveryEnd = oldDay + 60;
        checkpoint.attemptAt = oldDay + 60;
        REQUIRE(storage.insertRecoveryCheckpoint(checkpoint));
        checkpoint.recoveryStart = day - 60;
        checkpoint.recoveryEnd = day;
        checkpoint.attemptAt = day + 86400;
        REQUIRE(storage.insertRecoveryCheckpoint(checkpoint));
        checkpoint.recoveryStart = day + 86400;
        checkpoint.recoveryEnd = day + 86460;
        checkpoint.attemptAt = day + 86460;
        REQUIRE(storage.insertRecoveryCheckpoint(checkpoint));
        checkpoint.accountId = other.accountId;
        checkpoint.recoveryStart = day;
        checkpoint.recoveryEnd = day + 60;
        checkpoint.attemptAt = day + 60;
        REQUIRE(storage.insertRecoveryCheckpoint(checkpoint));
    }

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(makeProviderManager({}));
    REQUIRE(app.init());

    DashboardPreferences preferences = app.getDashboardViewModelForTesting().preferences;
    preferences.analysisSelectedProviderId = "claude_code";
    preferences.analysisSelectedAccountId = accountKey;
    preferences.analysisDateRangePreset = AnalysisDateRangePreset::Custom;
    preferences.analysisCustomRangeStartUtc = day;
    preferences.analysisCustomRangeEndUtc = day;
    app.applyDashboardPreferencesForTesting(preferences);

    const auto path = exportDir.path() / "historical-coverage.html";
    REQUIRE(app.exportHtmlReportForTesting(path.string()).success);
    std::ifstream report(path);
    REQUIRE(report.is_open());
    const std::string html((std::istreambuf_iterator<char>(report)), std::istreambuf_iterator<char>());
    CHECK(html.find("badge-unknown\">Contains unknown gaps") != std::string::npos);
    CHECK(html.find("Contains backfilled data: No | Contains unknown gaps: Yes") != std::string::npos);
    CHECK(html.find("1 unknown gap marker") != std::string::npos);
    CHECK(html.find("1 recovery fetch failure; 1 unknown gap marker") != std::string::npos);
    CHECK(html.find("reconstructed gap marker") == std::string::npos);
}

TEST_CASE("AppController labels backfilled usage in the HTML report dates", "[app][reporting][recovery]") {
    requireSqlite();
    const bool retainOnlyRollup = GENERATE(false, true);
    CAPTURE(retainOnlyRollup);

    TempTestDatabase dbPath;
    TempTestDirectory exportDir("jistats_backfill_report");
    const std::time_t day = (std::time(nullptr) / 86400 - 2) * 86400;
    const std::time_t backfillDay = day - 86400;
    const std::string accountKey = "recovered-claude-account";

    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        const auto account = seedUsageProviderAccount(storage, "claude_code", accountKey, "Recovered Claude history");
        insertUsageEvent(storage, account.providerId, account.accountId, toUtcIso(backfillDay + 60), "restored", 123,
                         4);
        REQUIRE(storage
                    .execute("UPDATE usage_events SET is_backfilled = 1 WHERE account_id = ?;",
                             {std::to_string(account.accountId)})
                    .success());
        if (retainOnlyRollup) {
            REQUIRE(storage.rebuildUsageRollups(UsageRollupResolution::Daily, account.providerId, account.accountId,
                                                backfillDay, backfillDay));
            REQUIRE(
                storage.execute("DELETE FROM usage_events WHERE account_id = ?;", {std::to_string(account.accountId)})
                    .success());
        }
        PersistedGapMarker marker;
        marker.providerId = account.providerId;
        marker.accountId = account.accountId;
        marker.periodStart = backfillDay;
        marker.periodEnd = day + 3600;
        marker.classification = GapClassification::Reconstructed;
        REQUIRE(storage.upsertGapMarker(marker));
        ++marker.periodStart;
        marker.classification = GapClassification::Unknown;
        REQUIRE(storage.upsertGapMarker(marker));

        PersistedRecoveryCheckpoint checkpoint;
        checkpoint.providerId = account.providerId;
        checkpoint.accountId = account.accountId;
        checkpoint.syncKind = "runtime_backfill";
        checkpoint.outcome = "imported";
        checkpoint.fetchedEventCount = 1;
        checkpoint.recoveryStart = backfillDay;
        checkpoint.recoveryEnd = day + 3600;
        checkpoint.attemptAt = checkpoint.recoveryEnd;
        REQUIRE(storage.insertRecoveryCheckpoint(checkpoint));

        REQUIRE(storage
                    .execute("INSERT INTO quota_snapshots (provider_id, account_id, snapshot_time_utc, "
                             "window_start_utc, window_end_utc, used_value, confidence_tier) "
                             "VALUES (?, ?, ?, ?, ?, 0, 'high');",
                             {std::to_string(account.providerId), std::to_string(account.accountId),
                              toUtcIso(backfillDay + 30), toUtcIso(backfillDay), toUtcIso(backfillDay + 30)})
                    .success());
    }

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(makeProviderManager({}));
    REQUIRE(app.init());

    DashboardPreferences preferences = app.getDashboardViewModelForTesting().preferences;
    preferences.analysisSelectedProviderId = "claude_code";
    preferences.analysisSelectedAccountId = accountKey;

    const auto custom = AnalysisDateRangePreset::Custom;
    const auto quotaWindow = AnalysisDateRangePreset::CurrentQuotaWindow;
    struct ReportCase {
        const char* filename;
        AnalysisDateRangePreset preset;
        std::time_t day;
        bool includesBackfilledUsage;
    };
    const ReportCase reports[] = {
        {"with-usage.html", custom, backfillDay, true},
        {"without-usage.html", custom, day, false},
        {"partial-day.html", quotaWindow, backfillDay, false},
    };

    for (const auto& reportCase : reports) {
        CAPTURE(reportCase.filename);
        preferences.analysisDateRangePreset = reportCase.preset;
        preferences.analysisCustomRangeStartUtc = reportCase.day;
        preferences.analysisCustomRangeEndUtc = reportCase.day;
        app.applyDashboardPreferencesForTesting(preferences);
        const auto path = exportDir.path() / reportCase.filename;
        REQUIRE(app.exportHtmlReportForTesting(path.string()).success);
        std::ifstream report(path);
        REQUIRE(report.is_open());
        const std::string html((std::istreambuf_iterator<char>(report)), std::istreambuf_iterator<char>());
        CHECK(html.find("1 provider recovery checkpoint imported provider history") != std::string::npos);
        CHECK(html.find("1 reconstructed gap marker; 1 unknown gap marker") != std::string::npos);
        if (reportCase.includesBackfilledUsage) {
            CHECK(html.find("badge-unknown\">Contains backfilled data and unknown gaps") != std::string::npos);
            CHECK(html.find("Contains backfilled data: Yes | Contains unknown gaps: Yes") != std::string::npos);
            CHECK(html.find("123 tokens") != std::string::npos);
        } else {
            CHECK(html.find("badge-unknown\">Contains unknown gaps") != std::string::npos);
            CHECK(html.find("Contains backfilled data: No | Contains unknown gaps: Yes") != std::string::npos);
            CHECK(html.find("123 tokens") == std::string::npos);
        }
    }
}

TEST_CASE("AppController excludes usage after the HTML export cutoff at UTC midnight", "[app][reporting]") {
    requireSqlite();
    const bool buildRollup = GENERATE(false, true);
    CAPTURE(buildRollup);

    TempTestDatabase dbPath;
    TempTestDirectory exportDir("jistats_midnight_report");
    const std::time_t midnight = (std::time(nullptr) / 86400 - 1) * 86400;
    const std::string accountKey = "midnight-claude-account";

    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        const auto account = seedUsageProviderAccount(storage, "claude_code", accountKey, "Midnight Claude history");
        insertUsageEvent(storage, account.providerId, account.accountId, toUtcIso(midnight), "in-range-model", 111, 1);
        insertUsageEvent(storage, account.providerId, account.accountId, toUtcIso(midnight + 900), "later-model", 222,
                         2);
        REQUIRE(storage
                    .execute("UPDATE usage_events SET is_backfilled = 1 WHERE account_id = ? AND model_key = ?;",
                             {std::to_string(account.accountId), "later-model"})
                    .success());
        if (buildRollup) {
            REQUIRE(storage.rebuildUsageRollups(UsageRollupResolution::Daily, account.providerId, account.accountId,
                                                midnight, midnight));
        }
    }

    AppController app;
    app.setCurrentTimeForTesting(midnight);
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(makeProviderManager({}));
    REQUIRE(app.init());

    DashboardPreferences preferences = app.getDashboardViewModelForTesting().preferences;
    preferences.analysisSelectedProviderId = "claude_code";
    preferences.analysisSelectedAccountId = accountKey;
    preferences.analysisDateRangePreset = AnalysisDateRangePreset::Today;
    app.applyDashboardPreferencesForTesting(preferences);

    const auto path = exportDir.path() / "midnight.html";
    REQUIRE(app.exportHtmlReportForTesting(path.string()).success);
    std::ifstream report(path);
    REQUIRE(report.is_open());
    const std::string html((std::istreambuf_iterator<char>(report)), std::istreambuf_iterator<char>());
    CHECK(html.find("111 tokens") != std::string::npos);
    CHECK(html.find("in-range-model") != std::string::npos);
    CHECK(html.find("222 tokens") == std::string::npos);
    CHECK(html.find("333 tokens") == std::string::npos);
    CHECK(html.find("later-model") == std::string::npos);
    CHECK(html.find("Contains backfilled data: No") != std::string::npos);

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    const auto attempt = storage.getLatestExportRun("manual_html");
    REQUIRE(attempt.has_value());
    CHECK(attempt->rangeEnd == midnight);
}

TEST_CASE("AppController exports the effective Analysis account when no live row matches",
          "[app][analysis][reporting][scheduled]") {
    requireSqlite();
    const bool accountWasPruned = GENERATE(false, true);
    CAPTURE(accountWasPruned);

    TempTestDatabase dbPath;
    TempTestDirectory exportDir("jistats_historical_account_export");
    const auto scheduledDir = exportDir.path() / "scheduled";
    const std::time_t now = std::time(nullptr);
    const std::time_t reportDay = now - 86400;
    const std::string reportTimestamp = toUtcIso(reportDay);
    const std::string historicalAccount = "imported-history:openai_subscription_export_import";
    seedStartupPreferences(dbPath.path(), false, false, true, false, false, false, true, 60, scheduledDir.string(), "",
                           "", "openai", accountWasPruned ? "pruned-history" : historicalAccount, "custom",
                           reportTimestamp, reportTimestamp);
    seedRuntimeUsageEvent(dbPath.path(), "openai", "OpenAI", reportDay, 777, 10, "unrelated-runtime-model");
    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        const auto ids = seedUsageProviderAccount(storage, "openai", historicalAccount, "Archived ChatGPT");
        insertUsageEvent(storage, ids.providerId, ids.accountId, toUtcIso(reportDay), "archived-model", 123, 4);
        REQUIRE(storage.rebuildUsageRollups(UsageRollupResolution::Daily, ids.providerId, ids.accountId, reportDay,
                                            reportDay));
        REQUIRE(storage.execute("DELETE FROM usage_events WHERE account_id = ?;", {std::to_string(ids.accountId)})
                    .success());
    }

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(makeProviderManager({makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now)}));
    app.setScheduledExportPollIntervalForTesting(50);
    REQUIRE(app.init());
    REQUIRE(
        waitForCondition([&]() { return !app.getDashboardViewModelForTesting().scheduledExportLastRunTime.empty(); },
                         std::chrono::milliseconds(4000)));

    const auto dashboard = app.getDashboardViewModelForTesting();
    REQUIRE(std::none_of(dashboard.providers.begin(), dashboard.providers.end(),
                         [&](const ProviderStatus& status) { return status.accountId == historicalAccount; }));
    const auto manualPath = exportDir.path() / "historical-scope.html";
    REQUIRE(app.exportHtmlReportForTesting(manualPath.string()).success);

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    for (const auto* kind : {"manual_html", "scheduled_html"}) {
        CAPTURE(kind);
        const auto exported = storage.getLatestExportRun(kind);
        REQUIRE(exported.has_value());
        REQUIRE(exported->success);
        CHECK(exported->providerFilterCsv == "openai");
        std::ifstream report(exported->outputPath);
        REQUIRE(report.is_open());
        const std::string html((std::istreambuf_iterator<char>(report)), std::istreambuf_iterator<char>());
        CHECK(html.find("Archived ChatGPT") != std::string::npos);
        CHECK(html.find("<div class=\"value\">openai</div>") != std::string::npos);
        if (accountWasPruned) {
            CHECK(exported->accountFilterCsv.empty());
            CHECK(html.find("<div class=\"value\">All Accounts</div>") != std::string::npos);
            CHECK(html.find("unrelated-runtime-model") != std::string::npos);
        } else {
            CHECK(exported->accountFilterCsv == historicalAccount);
            CHECK(html.find("<div class=\"value\">" + historicalAccount + "</div>") != std::string::npos);
            CHECK(html.find("123 tokens") != std::string::npos);
            CHECK(html.find("unrelated-runtime-model") == std::string::npos);
            CHECK(html.find("777 tokens") == std::string::npos);
        }
    }
}

TEST_CASE("AppController All Providers and All Accounts exports ignore the dashboard selection",
          "[app][analysis][reporting][scheduled]") {
    requireSqlite();

    TempTestDatabase dbPath;
    TempTestDirectory exportDir("jistats_unrestricted_analysis_export");
    const auto scheduledDir = exportDir.path() / "scheduled";
    const std::time_t now = std::time(nullptr);
    seedStartupPreferences(dbPath.path(), false, false, true, false, false, false, true, 60, scheduledDir.string(),
                           "openai", "openai.runtime_status");
    seedRuntimeUsageEvent(dbPath.path(), "openai", "OpenAI", now - 86400, 123, 1, "openai-test-model");
    seedRuntimeUsageEvent(dbPath.path(), "minimax", "MiniMax", now - 86400, 456, 1, "minimax-test-model");

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(makeProviderManager({makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now)}));
    app.setScheduledExportPollIntervalForTesting(50);
    REQUIRE(app.init());
    REQUIRE(
        waitForCondition([&]() { return !app.getDashboardViewModelForTesting().scheduledExportLastRunTime.empty(); },
                         std::chrono::milliseconds(4000)));

    const auto manualPath = exportDir.path() / "manual.html";
    REQUIRE(app.exportHtmlReportForTesting(manualPath.string()).success);

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));
    for (const auto* kind : {"manual_html", "scheduled_html"}) {
        CAPTURE(kind);
        const auto stored = storage.getLatestExportRun(kind);
        REQUIRE(stored.has_value());
        REQUIRE(stored->success);
        CHECK(stored->providerFilterCsv.empty());
        CHECK(stored->accountFilterCsv.empty());
        std::ifstream report(stored->outputPath);
        REQUIRE(report.is_open());
        const std::string html((std::istreambuf_iterator<char>(report)), std::istreambuf_iterator<char>());
        CHECK(html.find("openai-test-model") != std::string::npos);
        CHECK(html.find("minimax-test-model") != std::string::npos);
        CHECK(html.find("<div class=\"value\">All Providers</div>") != std::string::npos);
        CHECK(html.find("<div class=\"value\">All Accounts</div>") != std::string::npos);
    }
}

TEST_CASE("AppController writes a scheduled HTML report when the export seam is enabled", "[app][reporting][scheduled]") {
    requireSqlite();

    TempTestDatabase dbPath;
    TempTestDirectory exportDir("jistats_scheduled_export");
    const std::time_t now = std::time(nullptr);

    seedStartupPreferences(dbPath.path(), false, false, true, false, false, false, true, 60, exportDir.path().string(),
                           "openai", "openai.runtime_status", "openai", "openai.runtime_status");
    seedRuntimeUsageEvent(
        dbPath.path(),
        "openai",
        "OpenAI",
        now - 1800,
        240,
        18,
        "gpt-4.1");

    auto openaiProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    auto minimaxProvider = makeCurrentQuotaProvider(
        "minimax",
        "MiniMax",
        300,
        1000,
        now,
        "interval",
        "minimax_subscription_coding_plan");
    auto providerManager = makeProviderManager({openaiProvider, minimaxProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setScheduledExportPollIntervalForTesting(50);
    REQUIRE(app.init());

    REQUIRE(waitForCondition([&]() {
        return !listHtmlReports(exportDir.path()).empty();
    }, std::chrono::milliseconds(4000)));

    const auto reports = listHtmlReports(exportDir.path());
    REQUIRE(reports.size() == 1);
    CHECK(reports.front().filename().string().find("openai_runtime_status") != std::string::npos);

    std::ifstream report(reports.front());
    REQUIRE(report.is_open());
    const std::string reportBody((std::istreambuf_iterator<char>(report)),
                                 std::istreambuf_iterator<char>());
    CHECK(reportBody.find("OpenAI") != std::string::npos);
    CHECK(reportBody.find("MiniMax") == std::string::npos);
    CHECK(reportBody.find("Daily Summary") != std::string::npos);
    CHECK(reportBody.find("Weekly Summary") != std::string::npos);
    CHECK(reportBody.find("Provider Breakdown") != std::string::npos);
    CHECK(reportBody.find("Account Breakdown") != std::string::npos);
    CHECK(reportBody.find("Model Breakdown") != std::string::npos);
    CHECK(reportBody.find("Recent Trend") != std::string::npos);
    CHECK(reportBody.find("Current Quota Mirror Snapshots") != std::string::npos);
    CHECK(reportBody.find("gpt-4.1") != std::string::npos);

    const DashboardPreferences storedPreferences = loadStartupPreferences(dbPath.path());
    CHECK(storedPreferences.scheduledExportEnabled);
    CHECK(storedPreferences.scheduledExportPath == exportDir.path().string());

    REQUIRE(waitForCondition([&app]() {
        return !app.getDashboardViewModelForTesting().scheduledExportLastRunTime.empty();
    }, std::chrono::milliseconds(4000)));

    const DashboardViewModel scheduledViewModel = app.getDashboardViewModelForTesting();
    CHECK(scheduledViewModel.scheduledExportStatusSummary == "Every 60 mins");
    CHECK(scheduledViewModel.scheduledExportStatusDetail.find(exportDir.path().string()) != std::string::npos);
    CHECK(scheduledViewModel.scheduledExportStatusDetail.find("Latest attempt:") != std::string::npos);

    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        const auto exportRun = storage.getLatestExportRun("scheduled_html");
        REQUIRE(exportRun.has_value());
        CHECK(exportRun->success);
        CHECK(exportRun->format == "html");
        CHECK(exportRun->providerFilterCsv == "openai");
        CHECK(exportRun->accountFilterCsv == "openai.runtime_status");
        CHECK(exportRun->outputPath.find(exportDir.path().string()) != std::string::npos);
        CHECK(exportRun->completedAt >= exportRun->requestedAt);
    }

    app.shutdown();
}

TEST_CASE("AppController scheduled HTML export uses retained daily rollups after raw usage retention", "[app][reporting][scheduled]") {
    requireSqlite();

    TempTestDatabase dbPath;
    TempTestDirectory exportDir("jistats_scheduled_export_rollups");
    const std::time_t now = std::time(nullptr);
    // Match retention, which keeps whole-day rollups after the raw history expires.
    const std::time_t usageDay = (now / 86400 - 100) * 86400;
    const std::string usageDate = toUtcIso(usageDay);

    seedStartupPreferences(dbPath.path(), false, false, true, false, false, false, true, 60, exportDir.path().string(),
                           "openai", "openai.runtime_status", "openai", "openai.runtime_status", "custom", usageDate,
                           usageDate);
    seedRuntimeUsageEvent(dbPath.path(), "openai", "OpenAI", usageDay + 1800, 240, 18, "gpt-4.1");

    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));
        const auto providerId = loadProviderId(storage, "openai");
        const auto accountId = loadRuntimeAccountId(storage, "openai");
        REQUIRE(providerId.has_value());
        REQUIRE(accountId.has_value());
        REQUIRE(storage.rebuildUsageRollups(UsageRollupResolution::Daily, *providerId, *accountId, usageDay, usageDay));
        REQUIRE(storage.execute("DELETE FROM usage_events;").success());
        storage.close();
    }

    auto openaiProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    auto providerManager = makeProviderManager({openaiProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setScheduledExportPollIntervalForTesting(50);
    REQUIRE(app.init());

    REQUIRE(waitForCondition([&]() {
        return !listHtmlReports(exportDir.path()).empty();
    }, std::chrono::milliseconds(4000)));

    const auto reports = listHtmlReports(exportDir.path());
    REQUIRE(reports.size() == 1);

    std::ifstream report(reports.front());
    REQUIRE(report.is_open());
    const std::string reportBody((std::istreambuf_iterator<char>(report)),
                                 std::istreambuf_iterator<char>());
    CHECK(reportBody.find("Daily Summary") != std::string::npos);
    CHECK(reportBody.find("Provider Breakdown") != std::string::npos);
    CHECK(reportBody.find("Model Breakdown") != std::string::npos);
    CHECK(reportBody.find("240 tokens") != std::string::npos);
    CHECK(reportBody.find("gpt-4.1") != std::string::npos);

    app.shutdown();
}

TEST_CASE("AppController surfaces recovery and scheduled export status in the dashboard view model", "[app][runtime][status]") {
    requireSqlite();

    TempTestDatabase dbPath;
    TempTestDirectory exportDir("jistats_dashboard_status");
    const std::time_t now = std::time(nullptr);

    seedStartupPreferences(dbPath.path(), false, false, true, false, false, false, true, 60, exportDir.path().string(),
                           "openai", "openai.runtime_status", "openai", "openai.runtime_status");
    seedRuntimeState(
        dbPath.path(),
        now - (3 * 3600),
        now - (3 * 3600));
    seedRuntimeUsageEvent(
        dbPath.path(),
        "openai",
        "OpenAI",
        now - 1800,
        200,
        15);

    auto liveProvider = makeCurrentQuotaProvider("openai", "OpenAI", 25, 100, now);
    liveProvider->setUsageResponse(makeBackfillUsageResponseWithOneEvent(now - 1800));
    auto providerManager = makeProviderManager({liveProvider});

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(providerManager);
    app.setScheduledExportPollIntervalForTesting(50);
    REQUIRE(app.init());

    REQUIRE(waitForCondition([&]() {
        const DashboardViewModel model = app.getDashboardViewModelForTesting();
        return !model.scheduledExportLastRunTime.empty() &&
               model.recoveryStatusDetail.find("matched 1 local event") != std::string::npos;
    }, std::chrono::milliseconds(4000)));

    const DashboardViewModel model = app.getDashboardViewModelForTesting();
    CHECK(model.recoveryStatusDetail.find("matched 1 local event") != std::string::npos);
    CHECK(model.recoveryStatusDetail.find("matched 1 local event") != std::string::npos);
    CHECK(model.scheduledExportStatusSummary == "Every 60 mins");
    CHECK(model.scheduledExportStatusDetail.find(exportDir.path().string()) != std::string::npos);
    CHECK(model.scheduledExportStatusDetail.find("Latest attempt:") != std::string::npos);

    {
        StorageService storage;
        REQUIRE(storage.init(dbPath.path()));

        const auto openaiProviderId = loadProviderId(storage, "openai");
        const auto openaiAccountId = loadRuntimeAccountId(storage, "openai");
        REQUIRE(openaiProviderId.has_value());
        REQUIRE(openaiAccountId.has_value());

        const auto recovery = storage.getLatestRecoveryCheckpoint(
            *openaiProviderId,
            *openaiAccountId,
            "runtime_backfill");
        REQUIRE(recovery.has_value());
        CHECK(recovery->outcome == "imported");
        CHECK(recovery->comparisonResult == "matched_local_evidence");
        CHECK(recovery->fetchedEventCount == 1);
        CHECK(recovery->localEventCount == 1);

        const auto exportRun = storage.getLatestExportRun("scheduled_html");
        REQUIRE(exportRun.has_value());
        CHECK(exportRun->success);
        CHECK(exportRun->providerFilterCsv == "openai");
        CHECK(exportRun->accountFilterCsv == "openai.runtime_status");
    }

    app.shutdown();
}

TEST_CASE("AppController tray exit requests shutdown without hanging the run loop", "[app][tray]") {
    auto providerManager = std::make_shared<ProviderManager>();
    ScopedTrayTestHandler handler([](TrayController::TestOperation,
                                     TrayStatus,
                                     const std::string&,
                                     std::string&) -> std::optional<bool> {
        return true;
    });

    TempTestDatabase dbPath;
    AppController app;
    app.setDatabasePathForTesting(dbPath.path());
    app.setDisableTaskbarForTesting(true);
    app.setProviderManagerForTesting(providerManager);

    REQUIRE(app.init());

    auto runFuture = std::async(std::launch::async, [&app]() {
        return app.run();
    });

    REQUIRE(waitForCondition([&app]() {
        return app.getState() == "ui-active";
    }));

    auto exitFuture = std::async(std::launch::async, [&app]() {
        return app.dispatchTrayEventForTesting(TrayController::TestEvent::MenuExit);
    });

    CHECK(exitFuture.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    REQUIRE(exitFuture.get());

    CHECK(runFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(runFuture.get() == 0);

    app.shutdown();
}

TEST_CASE("AppController runs retention pass during lifecycle without regressing rollup-backed summaries", "[app][retention]") {
    requireSqlite();

    TempTestDatabase dbPath;
    const std::time_t now = std::time(nullptr);
    constexpr std::time_t kSecondsPerDay = 24 * 3600;
    const std::time_t oldEventTime = now - (120 * kSecondsPerDay);
    const std::time_t recentEventTime = now - (2 * kSecondsPerDay);

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));

    const auto openaiIds = seedUsageProviderAccount(
        storage,
        "openai",
        "acct-openai-retention",
        "OpenAI Retention Account");

    insertUsageEvent(
        storage,
        openaiIds.providerId,
        openaiIds.accountId,
        toUtcIso(oldEventTime),
        "gpt-4o",
        200,
        20);
    insertUsageEvent(
        storage,
        openaiIds.providerId,
        openaiIds.accountId,
        toUtcIso(recentEventTime),
        "gpt-4o",
        300,
        30);

    REQUIRE(storage.rebuildUsageRollups(
        UsageRollupResolution::Hourly,
        openaiIds.providerId,
        openaiIds.accountId,
        oldEventTime - 3600,
        now));
    REQUIRE(storage.rebuildUsageRollups(
        UsageRollupResolution::Daily,
        openaiIds.providerId,
        openaiIds.accountId,
        oldEventTime - kSecondsPerDay,
        now));

    PersistedGapMarker oldGap;
    oldGap.providerId = openaiIds.providerId;
    oldGap.accountId = openaiIds.accountId;
    oldGap.periodStart = oldEventTime - (2 * kSecondsPerDay);
    oldGap.periodEnd = oldEventTime - kSecondsPerDay;
    oldGap.classification = GapClassification::Unknown;
    oldGap.basisSummary = "test old gap";
    oldGap.sourceKind = "test";
    REQUIRE(storage.upsertGapMarker(oldGap));

    PersistedGapMarker recentGap;
    recentGap.providerId = openaiIds.providerId;
    recentGap.accountId = openaiIds.accountId;
    recentGap.periodStart = recentEventTime - 3600;
    recentGap.periodEnd = recentEventTime;
    recentGap.classification = GapClassification::KnownZero;
    recentGap.basisSummary = "test recent gap";
    recentGap.sourceKind = "test";
    REQUIRE(storage.upsertGapMarker(recentGap));

    storage.close();

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(std::make_shared<ProviderManager>());
    app.setRetentionPollIntervalForTesting(50);
    REQUIRE(app.init());

    REQUIRE(waitForCondition([&dbPath]() {
        StorageService check;
        if (!check.init(dbPath.path())) {
            return false;
        }
        SettingsService settings(check);
        const bool ran = settings.getString("retention.last_run_utc").has_value();
        check.close();
        return ran;
    }, std::chrono::milliseconds(4000)));

    {
        StorageService verify;
        REQUIRE(verify.init(dbPath.path()));

        auto oldEvents = verify.execute(
            "SELECT COUNT(*) FROM usage_events WHERE event_time_utc < ?;",
            {toUtcIso(now - (90 * kSecondsPerDay))});
        REQUIRE(oldEvents.success());
        CHECK(oldEvents.getInt(0, 0) == 0);

        auto recentEvents = verify.execute(
            "SELECT COUNT(*) FROM usage_events WHERE event_time_utc >= ?;",
            {toUtcIso(now - (90 * kSecondsPerDay))});
        REQUIRE(recentEvents.success());
        CHECK(recentEvents.getInt(0, 0) >= 1);

        const auto recentGaps = verify.getGapMarkers(
            openaiIds.providerId,
            openaiIds.accountId,
            recentEventTime - 7200,
            recentEventTime + 3600);
        CHECK(recentGaps.size() == 1);

        const auto oldGaps = verify.getGapMarkers(
            openaiIds.providerId,
            openaiIds.accountId,
            oldEventTime - (3 * kSecondsPerDay),
            oldEventTime);
        CHECK(oldGaps.empty());

        verify.close();
    }

    const auto summaries = app.getDashboardUsageProgressSummariesForTesting();
    const auto last24h = findUsageSummary(summaries, "Last 24 Hours");
    if (last24h.has_value()) {
        CHECK_FALSE(last24h->detail.empty());
    }

    app.shutdown();
}

TEST_CASE("AppController retention pass preserves recovery metadata", "[app][retention]") {
    requireSqlite();

    TempTestDatabase dbPath;
    const std::time_t now = std::time(nullptr);
    constexpr std::time_t kSecondsPerDay = 24 * 3600;

    StorageService storage;
    REQUIRE(storage.init(dbPath.path()));

    const auto openaiIds = seedUsageProviderAccount(
        storage,
        "openai",
        "acct-openai-retention-meta",
        "OpenAI Retention Meta Account");

    insertUsageEvent(
        storage,
        openaiIds.providerId,
        openaiIds.accountId,
        toUtcIso(now - (120 * kSecondsPerDay)),
        "gpt-4o",
        400,
        40);

    REQUIRE(storage.rebuildUsageRollups(
        UsageRollupResolution::Daily,
        openaiIds.providerId,
        openaiIds.accountId,
        now - (125 * kSecondsPerDay),
        now));

    PersistedRuntimeState runtimeState;
    runtimeState.lastLaunchAt = now - 3600;
    runtimeState.lastSuccessfulSyncAt = now - 1800;
    runtimeState.lastLocalObservationAt = now - 900;
    runtimeState.recoveryMarker = "test_recovery_marker";
    REQUIRE(storage.upsertRuntimeState(runtimeState));

    storage.close();

    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(dbPath.path());
    app.setProviderManagerForTesting(std::make_shared<ProviderManager>());
    app.setRetentionPollIntervalForTesting(50);
    REQUIRE(app.init());

    REQUIRE(waitForCondition([&dbPath]() {
        StorageService check;
        if (!check.init(dbPath.path())) {
            return false;
        }
        SettingsService settings(check);
        const bool ran = settings.getString("retention.last_run_utc").has_value();
        check.close();
        return ran;
    }, std::chrono::milliseconds(4000)));

    const auto recoveredState = app.getPersistedRuntimeStateForTesting();
    REQUIRE(recoveredState.has_value());
    CHECK(recoveredState->lastLaunchAt > 0);
    CHECK(recoveredState->lastSuccessfulSyncAt > 0);
    CHECK(recoveredState->lastLocalObservationAt > 0);

    {
        StorageService verify;
        REQUIRE(verify.init(dbPath.path()));

        auto oldEvents = verify.execute(
            "SELECT COUNT(*) FROM usage_events WHERE event_time_utc < ?;",
            {toUtcIso(now - (90 * kSecondsPerDay))});
        REQUIRE(oldEvents.success());
        CHECK(oldEvents.getInt(0, 0) == 0);

        const auto dailyRollups = verify.getUsageRollups(
            UsageRollupResolution::Daily,
            openaiIds.providerId,
            openaiIds.accountId,
            now - (365 * kSecondsPerDay),
            now);
        CHECK_FALSE(dailyRollups.empty());

        verify.close();
    }

    app.shutdown();
}

TEST_CASE("Claude status line keeps subscription windows separate from local activity",
          "[app][claude][quota_history]") {
    requireSqlite();
    TempTestDirectory home("jistats_claude_limits");
    ScopedEnvironmentVariable config("CLAUDE_CONFIG_DIR", home.path().string());
    const auto now = std::time(nullptr);
    const std::string week = R"("seven_day":{"used_percentage":80,"resets_at":)" + std::to_string(now + 86400) + "}";
    const auto input = R"({"session_id":"private","rate_limits":{"five_hour":{"used_percentage":0,"resets_at":)" +
                       std::to_string(now + 3600) + "}," + week + "}}";
    const auto savedAt = now - 60;
    const auto first = std::chrono::system_clock::from_time_t(savedAt) + std::chrono::milliseconds(100);
    REQUIRE(ClaudeCodeAdapter::captureStatusLine(input, first) == "5h 100% left | 7d 20% left");
    std::ifstream saved(home.path() / "jistats-limits.json");
    std::string data;
    std::getline(saved, data);
    saved.close();
    CHECK(data.find("private") == std::string::npos);
    const auto writeTime = std::filesystem::last_write_time(home.path() / "jistats-limits.json");
    REQUIRE(ClaudeCodeAdapter::captureStatusLine(input, first + std::chrono::milliseconds(200)) ==
            "5h 100% left | 7d 20% left");
    CHECK(std::filesystem::last_write_time(home.path() / "jistats-limits.json") == writeTime);
    CHECK(ClaudeCodeAdapter().fetchQuota().snapshotTime == savedAt);
    CHECK(ClaudeCodeAdapter().validateCredentials());
    TempTestDatabase db;
    seedStartupPreferences(db.path(), false, false, false, false, true, false);
    auto adapter = std::make_shared<ClaudeCodeAdapter>();
    AppController app;
    app.setHeadlessForTesting(true);
    app.setDatabasePathForTesting(db.path());
    auto providers = std::make_shared<ProviderManager>();
    providers->addProvider(adapter);
    app.setProviderManagerForTesting(providers);
    REQUIRE(app.init());
    app.refreshRuntimeForTesting();
    const auto summary = findUsageSummary(app.getDashboardUsageProgressSummariesForTesting(), "Claude Code");
    REQUIRE(summary.has_value());
    CHECK(summary->percentage == 100);
    CHECK(summary->secondaryPercentage == 20);
    CHECK(app.getDashboardViewModelForTesting().runtimeSummaries.empty());
    const auto metrics = app.getTaskbarMetricsForTesting();
    REQUIRE(metrics.size() == 1);
    CHECK(metrics.front().windowResetAt == now + 3600);
    CHECK(metrics.front().secondaryWindowResetAt == now + 86400);
    const auto session =
        R"({"rate_limits":{"five_hour":{"used_percentage":34,"resets_at":)" + std::to_string(now + 3600) + "}}}";
    CHECK(ClaudeCodeAdapter::captureStatusLine(session, first + std::chrono::milliseconds(100)) == "5h 100% left");
    REQUIRE(ClaudeCodeAdapter::captureStatusLine(session, first + std::chrono::milliseconds(400)) == "5h 66% left");
    CHECK(ClaudeCodeAdapter::captureStatusLine(input, first) == "5h 66% left | 7d 20% left");
    app.refreshRuntimeForTesting();
    app.refreshRuntimeForTesting();
    const auto limits = home.path() / "jistats-limits.json";
    const auto backup = home.path() / "saved.json";
    std::filesystem::rename(limits, backup);
    for (int attempt = 0; attempt < 2; ++attempt) {
        app.refreshRuntimeForTesting();
        const auto view = app.getDashboardViewModelForTesting();
        const auto* offline = findProviderStatus(view, "claude_code");
        REQUIRE(offline);
        CHECK(offline->state == ProviderState::Offline);
        REQUIRE(offline->lastKnownQuota);
        const auto last = findUsageSummary(app.getDashboardUsageProgressSummariesForTesting(), "Claude Code");
        REQUIRE(last);
        CHECK(last->percentage == 66);
        CHECK(last->secondaryPercentage == 20);
    }
    std::filesystem::rename(backup, limits);
    app.shutdown();
    StorageService storage;
    REQUIRE(storage.init(db.path()));
    auto rows = storage.execute(
        "SELECT remaining_value FROM quota_snapshots WHERE quota_dimension='percent' ORDER BY remaining_value");
    REQUIRE(rows.rowCount() == 3);
    CHECK(rows.getInt64(0, 0) == 20);
    CHECK(rows.getInt64(1, 0) == 66);
    CHECK(rows.getInt64(2, 0) == 100);
    REQUIRE(ClaudeCodeAdapter::captureStatusLine(
                R"({"rate_limits":{"five_hour":{"used_percentage":-1,"resets_at":1},)" + week + "}}") == "7d 20% left");
    const auto weekly = adapter->fetchQuota();
    REQUIRE(weekly.success);
    CHECK(weekly.windowType == "interval");
    CHECK(weekly.remaining == 66);
    CHECK(weekly.secondaryRemaining == 20);
    CHECK(weekly.snapshotSubsecondNs == 500000000);
    CHECK(weekly.secondarySnapshotSubsecondNs == 100000000);
    for (const auto* missing : {"{}", R"({"rate_limits":{"five_hour":{"used_percentage":123,"resets_at":1}}})"}) {
        CHECK(ClaudeCodeAdapter::captureStatusLine(missing) == "Claude quota unavailable");
        const auto retained = adapter->fetchQuota();
        REQUIRE(retained.success);
        CHECK(retained.remaining == weekly.remaining);
        CHECK(retained.windowEnd == weekly.windowEnd);
        CHECK(retained.snapshotTime == weekly.snapshotTime);
    }
    std::ofstream(home.path() / "jistats-limits.json")
        << R"({"observed_at":1,"seven_day":{"used_percentage":80,"resets_at":2}})";
    CHECK_FALSE(adapter->fetchQuota().success);
}

TEST_CASE("Claude command writes only while saved tracking is enabled", "[app][claude][preferences]") {
    requireSqlite();
    TempTestDirectory home("jistats_claude_consent");
    ScopedEnvironmentVariable local("LOCALAPPDATA", home.path().string());
    ScopedEnvironmentVariable config("CLAUDE_CONFIG_DIR", home.path().string());
    const auto path = home.path() / "jistats-limits.json";
    const auto input = R"({"rate_limits":{"five_hour":{"used_percentage":37,"resets_at":)" +
                       std::to_string(std::time(nullptr) + 3600) + "}}}";
    CHECK(AppController::captureClaudeStatusLine(input) == "Claude settings unavailable. Retry shortly.");
    CHECK_FALSE(std::filesystem::exists(home.path() / "JiStats"));
    StorageService storage;
    REQUIRE(storage.init());
    SettingsService settings(storage);
    CHECK(AppController::captureClaudeStatusLine(input) == "Claude tracking disabled");
    CHECK_FALSE(std::filesystem::exists(path));
    REQUIRE(settings.setBool("runtime.claude_code_enabled", true));
    CHECK(AppController::captureClaudeStatusLine(input) == "5h 63% left");
    REQUIRE(std::filesystem::remove(path));
    CHECK(AppController::captureClaudeStatusLine(std::string(30000, '[') + std::string(30000, ']')).empty());
    CHECK_FALSE(std::filesystem::exists(path));
    REQUIRE(storage.execute("ALTER TABLE settings RENAME TO unavailable").success());
    CHECK(AppController::captureClaudeStatusLine(input) == "Claude settings unavailable. Retry shortly.");
    CHECK_FALSE(std::filesystem::exists(path));
    REQUIRE(storage.execute("ALTER TABLE unavailable RENAME TO settings").success());
    // A waiting command must read consent after the peer releases the settings commit lock.
    const auto filename = std::filesystem::path(storage.getDbPath());
    const HANDLE database =
        CreateFileW(filename.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(database != INVALID_HANDLE_VALUE);
    BY_HANDLE_FILE_INFORMATION info{};
    const bool identified = GetFileInformationByHandle(database, &info) != FALSE;
    CloseHandle(database);
    REQUIRE(identified);
    const auto name = L"Global\\JiStats.ClaudeStatusLine." + std::to_wstring(info.dwVolumeSerialNumber) + L"." +
                      std::to_wstring(info.nFileIndexHigh) + L"." + std::to_wstring(info.nFileIndexLow);
    const std::unique_ptr<void, decltype(&CloseHandle)> commit(CreateMutexW(nullptr, TRUE, name.c_str()), CloseHandle);
    REQUIRE(commit);
    auto waiting = std::async(std::launch::async, [&] { return AppController::captureClaudeStatusLine(input); });
    CHECK(waiting.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout);
    REQUIRE(settings.setBool("runtime.claude_code_enabled", false));
    REQUIRE(ReleaseMutex(commit.get()));
    CHECK(waiting.get() == "Claude tracking disabled");
    CHECK(AppController::captureClaudeStatusLine(input) == "Claude tracking disabled");
    CHECK_FALSE(std::filesystem::exists(path));
}
