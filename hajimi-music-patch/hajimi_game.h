#pragma once
namespace hajimi {
// v14: * key (GPIO18) toggles the Hajimi honey-catching game.
// Dialogue mode: up/down = volume, # = stop + re-listen (v13, unchanged).
// Game mode: up = move left, down = move right (hold to keep moving),
// # = start/pause/restart, * = exit back to dialogue.
bool IsGameActive();
void ToggleGame();          // * key, both directions
void GameMoveKey(bool left, bool down);  // up/down press+release in game
void GamePrimaryKey();      // # key in game: start/pause/restart
}  // namespace hajimi
