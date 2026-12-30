#pragma once
#include <string>
namespace hajimi {
// Returns true if playback task started. msg gets human-readable status.
bool PlayLocalSong(std::string* msg);
void StopLocalSong();
bool IsLocalSongPlaying();
// Registers self.music.play_local / self.music.stop_local, the v36
// self-awareness tools self.screen.get_state / self.face.set_emotion,
// and the v41 self.presence.get_state (also starts presence sensing).
// Call from InitializeTools(). Also starts the emotion animator (v13).
void RegisterMusicTools();
// v13: called (via patch.py) from LcdDisplay::SetEmotion whenever the
// server/stock code sets a base emotion. The animator then cycles the
// extra Konan frames for that emotion (happy -> happy_wave/happy_shake,
// sad -> sad_rain/melancholy, ...) until the next base emotion arrives.
// Frame names themselves are ignored here so the animator never feeds
// back into itself.
void OnServerEmotion(const char* emotion);
}  // namespace hajimi
