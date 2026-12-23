# HAJIMI local song playback patch

Upstream: 78/xiaozhi-esp32 v2.6.0, board `bread-compact-wifi-lcd`,
custom ST7735 portrait (existing workflow). Song never enters the build:
it is flashed locally to Flash `0xC00000` (assets partition + 0x400000).

## Files
- `patch.py` — run inside the xiaozhi checkout in Actions; prints DIAG
  blocks for every uncertain upstream API before patching.
- `hajimi_music.h/.cc` — copied into the board dir by patch.py
  (board sources are globbed, see CMake DIAG in log).
- `workflow-snippet.yml` — steps to insert into hajimi-st7735.yml.
- `pack_song.py` — pack MP3 into `song-slot.bin` (flash at 0xC00000).

## What it does
- Buttons (v12, 2026-12-23): K1↑/GPIO10 = volume+, K2↓/GPIO13 =
  volume-, K3#/GPIO14 = BOOT interrupt/pause (stops music, then
  ToggleChatState re-opens listening), K4*/GPIO18 = untouched, no
  function. Click only, **no mute**. Stock LCD board had boot button
  only, so volume members/handlers are added. LampController removed
  because GPIO18 was LAMP_GPIO (K4 must stay unused).
- Dialogue priority: `self.music.play_local` tool description forbids
  auto-play on wake/greeting/dialogue start; only explicit play
  requests. Persona must match (console change, not in this patch).
- MCP tools `self.music.play_local` / `self.music.stop_local`,
  registered in `InitializeTools()`. Callbacks only start/stop the task.
- Playback task: verify HAJIMI1 header + CRC32, decode MP3 with
  `esp_audio_simple_dec` (esp_audio_codec ~2.4.1 already a dependency),
  feed 60ms/1440-sample PCM chunks into the AudioService playback queue
  via new `PushPcmToPlaybackQueue` (blocks while full = backpressure,
  queue capacity 2). 3.5s delay (v11) so TTS reply finishes first.
- Display: status `播放中`, chat message = song name, emotion alternates
  `relaxed`/`delicious`/`sleepy` cycle every 350ms (headphone Konan), back to
  `neutral` at end.

## Song slot format
`HAJIMI1` + uint32 LE mp3_len + uint32 LE crc32(mp3) +
uint16 LE name_len + name UTF-8 + MP3 mono 24kHz 64kbps (~2.49MB, cap 3MB).

Flash order (preserve WiFi/binding): app-only `0x20000`, Konan assets
`0x800000`, song-slot `0xC00000`. Never merged binary at 0x0.

## Uncertain APIs — verify in first compile log (patch.py prints DIAG)
1. Playback queue type in v2.6.0: `deque<unique_ptr<AudioTask>>` (older
   forks) vs `FixedQueue<AudioTask,2>` (newer). patch.py branches on
   what it finds; FixedQueue `size()/push_back()` is **assumed**, not
   verified. If compile fails there, read `main/audio/fixed_queue.h`
   from the log/checkout and adjust.
2. `AudioTask` fields `{type, pcm, timestamp}` and enum
   `kAudioTaskTypeDecodeToPlaybackQueue` — from fork, verify.
3. Whether AudioOutputTask notifies `audio_queue_cv_` on pop; code uses
   20ms timed wait so it works either way. Event bit
   `AS_EVENT_PLAYBACK_NOT_EMPTY` set only if defined.
4. Include paths `board.h` / `display.h` (board cc uses `wifi_board.h`,
   `display/lcd_display.h`; common include dirs assumed).
5. `Application::GetAudioService()` — seen in forks, verify v2.6.0.
6. `ReturnValue(std::string)` / `ReturnValue(bool)` and
   `PropertyList()` empty — per MCP docs, verify.
7. esp_audio_codec MP3 simple-decoder registration:
   `esp_audio_dec_register_default()` +
   `esp_audio_simple_dec_register_default()` from a working example;
   may need Kconfig symbols to link MP3 decoder in (patch.py does not
   guess them; check managed_components Kconfig if link errors).
   Double-registration with upstream Opus setup is assumed harmless.
8. `esp_rom_crc32_le` signature/header `esp_rom_crc.h`.
9. `codec->output_volume()` / `SetOutputVolume()` / `ShowNotification`
   — standard in other boards, verify. `Lang::Strings::VOLUME` avoided
   on purpose.
10. Playback task stack 12288 — check high-water mark on device.
11. Wake word during playback (no AEC) may false-trigger; K3# stop
    is the fallback. Persona should instruct: 放歌时调用
    self.music.play_local.

## Workflow diff summary
Add checkout of this patch dir + run patch.py after the display patch
step, before build. Keep GitHub workflow's mirror patch **removed**
(v7 portrait). Commit only code to hajimi-build; never the song or a
merged image containing it.
