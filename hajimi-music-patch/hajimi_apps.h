#pragma once
#include <string>
namespace hajimi {
// v15 app modes behind the * long-press menu. Dialogue keys unchanged:
// up/down = volume, # = stop + re-listen, * short/long = app menu (v28: honey game removed),
// * long (600ms) = this menu. In app modes up/down/#/* are routed here
// and never touch volume or HajimiResetChat.
bool IsAppsActive();  // active || open_request || alarm_pending (busy)
// v40: true only while the menu/app screen is really up (active).
// # and the wake word gate on THIS, never on IsAppsActive: a stuck
// open_request/alarm_pending must not swallow them forever.
bool IsAppsVisible();
// v40: alarm popup pending outside apps. Dismiss clears the pending
// flag immediately (even if the apps task is stuck) and asks the task
// to take the popup down; the caller then re-listens as usual.
bool AlarmReminderPending();
void DismissAlarmReminder();
void AppsInit();        // start background task (water reminder), load NVS
void OpenMenu();        // * long press in dialogue
void AppsMoveKey(bool up, bool down);  // up/down press+release in apps
void AppsPrimaryKey();  // # in apps
void AppsStarKey();     // * short press in apps: back / exit
// Water reminder popped while in dialogue: # = drank, up = snooze 10min.
bool WaterReminderPending();
void WaterReminderAck(bool drank);
// v36 self-awareness: human-readable current app / reminder-popup state
// for self.screen.get_state. Empty string when on the home screen with
// no popup. Read-only snapshot; does not touch any animation.
std::string AppsScreenState();
}  // namespace hajimi
