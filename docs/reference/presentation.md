# Dashboard, tray, and taskbar

## Dashboard and tray

When tracking is off, choose a provider to open its settings or import an extracted ChatGPT history file. Opening settings leaves all tracking choices unchanged.

**Overview** shows remaining allowances first. Each window has its own percentage, bar and countdown. Hover for the exact local reset time, source, confidence and supporting counts. A grey bar marked **last reading** means the reset has passed and the next reading has yet to arrive. Check the account status and update time before relying on a stale or offline reading.

Accounts without usable quota appear below the balances. Use the named settings button to open the corresponding provider page. Checking a connection or opening the page leaves collection preferences unchanged. Local activity remains separate from subscription limits.

The **History** button opens or brings forward the History window. **Settings** opens provider and application preferences. Both stay available while scrolling. **Provider Details** shows used percentages, supporting quota counts, and source information. Selecting a row remembers the account in that table. Use Left and Right to switch views when the tabs have focus. The tray stays available while the dashboard is closed and carries runtime status and offline actions.

Recorded activity, recovery and scheduled export status, and the Codex charts are below the quota rows. Activity appears when a window has recorded sessions or requests. Only charts with data appear. A single model chart uses the full available width. Recorded activity uses observed counts and durations. The **Today (UTC)** row starts at midnight UTC. Scroll with the wheel, scrollbar, or Page Up and Page Down. The OpenAI and HICAP model charts sit side by side when the window is wide enough and stack at narrower sizes. Hover over a chart point for its exact value and time. Model markers match the legend in regular and Windows contrast themes.

**File** contains Settings, **Import ChatGPT history…**, **Export HTML Report…**, and Exit. **Help** contains View Help and About JiStats.

The Dashboard, Settings, and Analysis share a light neutral panel. Each tab uses its native outline, with a white face and amber accent for the selected tab. Editable fields, tables, and chart canvases use the Windows data-surface colors. When a Windows contrast theme is active, the panels and tabs use system colors.

## Quota, freshness, and confidence

Summary bars fill as remaining quota increases. The provider table's **Used** column shows normalized usage percentages for quota rows. Keep supporting counts labeled with their own units. Preserve individual quota windows, with 5-hour and 7-day windows shown together where supported. Include source and freshness and identify stale, backfilled, and unknown periods where applicable.

| Label | Meaning |
| --- | --- |
| `Exact` | Direct, validated provider value |
| `HighConfidence` | Validated behavior with bounded inference |
| `Estimated` | Partial evidence plus inference |
| `Unknown` | Insufficient evidence for a numeric value |
| `LocalExact` | Exact observed local activity or an approved local counter |
| `Imported` | Historical data from a provider or user-export artifact |

Reserve exact quota claims for direct, validated provider values and show their freshness. Label estimates and make their basis visible. Show quota as unknown when the evidence cannot support a number, even if local activity counts are precise. The v1.0 comparison target for authoritative quota values after refresh is within one count unit or one percentage point of the source. Keep source identity, refresh time, basis, and reconciliation context available where the view supports them. The [provider matrix](../capability-matrix.md) describes the available sources.

## Taskbar

The Windows 11 overlay shows subscription-quota rows for enabled providers with eligible data. Each row shows the provider and its primary remaining percentage, with a secondary remaining percentage when available. Status emphasis marks degraded quota rows. The production overlay has no rows when eligible quota is missing. Check the dashboard and tray for runtime status in that case. Keep activity and model usage in the dashboard and Analysis. The OpenAI hover tooltip can add 5-minute and 30-minute Codex throughput context.

The presenter uses blue at 80% remaining and above, then green at 50%, yellow at 25%, orange above 10%, and red with value emphasis at 10% or below. Degraded state can change the color. Use compact, readable text, a transparent or blended background, and placement that clears the clock, notification area, and adjacent taskbar utilities. Preserve hover and context-menu behavior and recovery after Explorer restarts. See the [desktop validation guide](../validation/desktop.md) and [TrafficMonitor research](trafficmonitor-research.md).

Implementation references are [DashboardPresenter](../../src/gui/DashboardPresenter.cpp), [AppController](../../src/app/AppController.cpp), [TrayController](../../src/app/TrayController.cpp), and [TaskbarPresenter](../../src/taskbar/TaskbarPresenter.cpp).
