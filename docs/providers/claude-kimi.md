# Claude Code and Kimi Code

Both integrations are opt-in. Use [the local redaction contract](local-redaction.md) to change accepted inputs or prepare fixtures. Keep local activity and provider quota evidence distinct.

## Claude Code

### Subscription limits

Claude Code can send JiStats its [status line](https://code.claude.com/docs/en/statusline) JSON. Open **Settings → Claude Code** and enable tracking. Copy the read-only `statusLine` property into the top-level object of Claude Code's user settings. JiStats uses its current executable path and leaves your settings file untouched. The following example shows the full object for a new file. Keep the escaped double quotes around the path so folders with spaces work. Keep an existing status line by piping the same input to JiStats from your script and discarding its output.

```json
{
  "statusLine": {
    "type": "command",
    "command": "\"C:/Program Files/JiStats/JiStats.exe\" --claude-statusline"
  }
}
```

The command prints remaining percentages and writes only the [approved fields](local-redaction.md#claude-appendix) to `jistats-limits.json` beside the stats cache. The command checks the saved Claude Code toggle each time, even when the dashboard is closed. If tracking is off or the setting cannot be read, the command leaves the file untouched. If the database cannot be read, the command reports a temporary settings error and checks again on the next invocation. Remove the command from Claude Code to stop invoking JiStats. JiStats never edits Claude settings.

Only reported five-hour and seven-day windows qualify. If an update has no usable windows, the dashboard keeps the last reading with its original timestamp until the reported reset. The command prints `Claude quota unavailable` for that update. Each window keeps its own observation time. A partial update preserves the other window until it resets. Repeating a balance and reset does not make that reading newer. Claude Code may reuse earlier data. Use a separate `CLAUDE_CONFIG_DIR` per profile and point both applications at the same directory. The status line does not identify the account. Activity counters remain the fallback when no usable limit is available.

### Local activity

[ClaudeCodeLocalParser](../../src/providers/claude/ClaudeCodeLocalParser.cpp) reads aggregate activity and token data from `~/.claude/stats-cache.json` and bounded metadata from `~/.claude/settings.json`. [ClaudeCodeAdapter](../../src/providers/claude/ClaudeCodeAdapter.cpp) uses these inputs for local activity and usage. Set `CLAUDE_CONFIG_DIR` before starting JiStats to use a different Claude configuration directory. Daily model totals use UTC reporting dates. Recovery uses dated daily totals only. Activity and usage references use an opaque identifier for the stats-cache path. The bundled version 13 upgrade replaces legacy Claude paths in place when JiStats opens the database, even when the cache has changed or is unavailable. The stats cache can support exact local counters. The activity cache alone cannot establish subscription limits, billing mode or reset times.

Existing Claude backfill rows retain their original timestamps. Replaying a day previously saved at local midnight can add a UTC-dated row for the same totals. Reports that include both timestamps can count those tokens twice.

Claude local activity freshness uses the start of the UTC day recorded in `lastComputedDate`. If the cache has no valid source date, the counter is displayed with unknown freshness and omitted from timestamped snapshot history. Startup prefers source-dated snapshots and shows older cached counts with unknown freshness when only polling-time snapshots exist. JiStats records the successful check independently.

Replay the [Claude fixtures](../fixtures/claude/) with [the Claude parser tests](../../tests/test_claude_local_parser.cpp). Keep transcripts, tool payloads, and credentials outside the parser and fixture scope.

An activity day counts once per cache and account across cache revisions.

The local aggregate requires a recorded token or message counter. An explicit zero is a valid measurement. If the token sum is out of range, the adapter uses the recorded message count when available. When neither counter is usable, the aggregate is unavailable.

## Kimi Code

[KimiAdapter](../../src/providers/kimi/KimiAdapter.cpp) reads selected configuration and runtime metadata under `~/.kimi`. An existing root can indicate the client is installed before session activity is available. The local path reports activity from approved session, task, and notification metadata. Those records carry no token usage.

Activity counts each local task once per session or run. Importing a later runtime snapshot updates the stored status and duration. Replaying an unfinished snapshot preserves a stored terminal outcome.

Subscription quota comes from the validated OAuth-backed `/coding/v1/usages` endpoint. The adapter reads the Kimi client's `~/.kimi/credentials/kimi-code.json` file. It can refresh when the access token is unusable or quota returns HTTP 401. The adapter writes and flushes the rotated credentials to a separate file before replacing the original and using them. If saving fails, the previous file remains available and the quota fetch reports the failure. Keep credential contents out of activity ingestion, app storage, logs, and fixtures. Without usable OAuth, quota stays empty. The 5-hour and 7-day percentages describe the returned subscription windows.

The 7-day balance stays unknown until Kimi reports a positive allowance and either used or remaining quota. JiStats displays and records a weekly balance once it has those values, including an explicit zero remaining.

Replay the [Kimi fixtures](../fixtures/kimi/README.md) with [the Kimi adapter tests](../../tests/test_kimi_adapter.cpp). The [dated provider validation](../validation/provider-evidence-2026-04-21.md) records the live OAuth-backed quota check.
