#pragma once
#include <string>
namespace hajimi {
// v15 app modes behind the * long-press menu. Dialogue keys unchanged:
// up/down = volume, # = stop + re-listen, * short/long = app menu (v28: honey game removed),
// * long (600ms) = this menu. In app modes up/down/#/* are routed here
// and never touch volume or HajimiResetChat.
bool IsAppsActive();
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
