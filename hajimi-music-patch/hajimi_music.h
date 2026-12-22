#pragma once
#include <string>
namespace hajimi {
// Returns true if playback task started. msg gets human-readable status.
bool PlayLocalSong(std::string* msg);
void StopLocalSong();
bool IsLocalSongPlaying();
// Registers self.music.play_local / self.music.stop_local. Call from InitializeTools().
void RegisterMusicTools();
}  // namespace hajimi
