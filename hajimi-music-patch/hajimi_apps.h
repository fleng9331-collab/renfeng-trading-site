#pragma once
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
}  // namespace hajimi
