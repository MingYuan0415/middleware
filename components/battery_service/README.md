**English** | [简体中文](README_ZH.md)

# battery_service

The service turns power samples, display transitions and foreground app
changes into saver decisions, reminders and local usage history. Hardware
sampling belongs to [power_service](../power_service/README.md).

## Public API

- Initialize `battery_service_init()` after NVS, `app_storage`, time and chore
  services are ready. Stop its producers before `battery_service_deinit()`.
- Pass new hardware results to `battery_service_observe()`. Report foreground,
  display and measured sleep changes through `battery_service_foreground()`,
  `battery_service_display()` and `battery_service_sleep()`.
- `battery_service_configure(prefs, manual_off)` requests an asynchronous
  save. Pass true for `manual_off` only for an explicit saver-off tap.
  `battery_service_status()` and `battery_service_saving()` read live state.
- `battery_service_usage()` selects one day (0 oldest through 6 latest) or
  `BATTERY_ALL_DAYS`. `battery_service_previous_usage()` uses the same indices
  for the separate undated recording recovered at startup, if present.
- `battery_service_clear()` clears both histories after user confirmation
  and keeps preferences. `battery_service_reset_preferences()` restores
  defaults as part of factory reset.
- Call `battery_service_flush(timeout_ms)` from task context for a bounded,
  best-effort save before controlled shutdown.

## Policy and Alerts

Automatic saving defaults to 20%. It starts after two consecutive low
readings while draining. Two charging, full or recovered readings end it.
Recovery is five percentage points above the selected 10%, 15%, 20% or
30% threshold. A manual off request suppresses automatic re-entry during
the current low interval. Manual saving remains on until switched off.

Low alerts at 20% and 5% default on. Full alerts default off and require a
charging interval followed by confirmed full readings. At most one reminder
is pending. Call `battery_service_ack()` only after showing it. After screen
wake, a fresh sample must confirm the current condition.

## Usage History and Persistence

History holds 288 five-minute intervals and seven local calendar days.
Negative levels mark gaps. `BATTERY_NO_POWER` marks unavailable cell power.
App tracking defaults on and measures foreground time while active or dim.
Turning it off clears app times across all windows.

Before clock sync the live window uses uptime. `battery_service_time_changed()`
requests a background clock check. The first trusted clock anchors this boot's
points and daily totals that can be assigned to one date. An undated
checkpoint from an earlier boot stays separate. The next checkpoint saves
the current boot's undated window if needed, alongside existing dated data.

NVS word `battery_v1` stores preferences and pending deletion flags.
Only an absent key selects defaults. If the word is unreadable or invalid,
the worker retries every 30 seconds. Until recovery, policy controls, app
tracking and archive access stay inactive. Cell readings remain available.
The `app_storage` record `battery/usage` has a CRC and an optional undated
tail. The chore worker checks every 30 seconds, saves history every
15 minutes and retries failed saves. A read failure preserves the old
record until a successful retry or an explicit clear.

## Test

From the repository root run

```sh
python3 tools/agent/mt.py test battery-service
```
