# HAJIMI local song playback patch

Upstream: 78/xiaozhi-esp32 v2.6.0, board `bread-compact-wifi-lcd`,
custom ST7735 portrait (existing workflow). Song never enters the build:
it is flashed locally to Flash `0xC00000` (assets partition + 0x400000).

## Files
- `patch.py` — run inside the xiaozhi checkout in Actions; prints DIAG
  blocks for every uncertain upstream API before patching.
- `hajimi_music.h/.cc` — copied into the board dir by patch.py
  (board sources are globbed, see CMake DIAG in log).
- `hajimi_game.h/.cc` — v14 game, also copied by patch.py.
- `hajimi_apps.h/.cc` — v15 * long-press menu apps, also copied by patch.py.
- `workflow-snippet.yml` — steps to insert into hajimi-st7735.yml.
- `pack_song.py` — pack MP3 into `song-slot.bin` (flash at 0xC00000).

## What it does
- Buttons (v15, 2026-12-26; dialogue behaviour = v13/v14): dialogue
  mode K1↑/GPIO10 = volume+, K2↓/GPIO13 = volume- (OnPressDown),
  K3#/GPIO14 = force stop music + `HajimiResetChat()` (OnPressDown,
  500ms debounce, shows 重新聆听), K4*/GPIO18 short press = honey
  game (OnClick), long press 600ms = app menu. **No mute.**
- Menu apps (v15): menu ↑↓ select, # confirm, * back to dialogue.
  Items: 接蜂蜜 (honey game), 番茄钟 (25/5 pomodoro, ↑↓ 5-60min in
  5min steps when paused, # start/pause, popup sound + flash at phase
  change, auto-cycles), 时钟天气 (big HH:MM from synced system time,
  date/weekday, Jiujiang weather via Open-Meteo HTTPS in a side task,
  cached 30min, failure shows 天气暂无 and never blocks), 节拍器
  (40-200 BPM, ↑↓ adjust with hold-repeat, # start/stop, dot+cat nod
  per beat, synthesized PCM click through the song playback queue,
  accent on beat 1), 骰子抽签 (↑↓ switch dice/lots, # roll/draw with
  animation), 打地鼠 (3x3, 30s, ↑↓ move selection cyclically, # whack,
  +10 per hit, mole speeds up with score, # restart), 喝水提醒
  (# toggles, NVS-persisted via Settings "hajimi"/water_on, default
  off; when on, every 45min pops only while idle and not in game/apps,
  re-notices every 20s, # = drank (+45min), ↑ = snooze 10min, auto
  snooze after 10min unacked). All app modes share the v14 gating:
  enter stops song/conversation, wake word off + gated, animator
  paused, ↑↓# never touch volume/reset; exit deletes the overlay,
  restores neutral + cleared text, wake word back on. `v15` mark on
  menu/game HUD. Pairs with cat assets v7 (big round face, 45 frames,
  same names); v6 assets remain flashable.
- Game 《哈基米接蜂蜜》 (v14): * enters (stops song, aborts speaking/
  listening, closes channel, wake word off + gated in the wake
  handler, animator paused, `v15` mark on HUD) and exits (overlay
  deleted, neutral emotion + cleared status/chat, wake word back on).
  Orange cat catches honey jars +10 / fish +20, missing honey costs
  1 of 3 lives, fall speed and spawn rate rise with score. Game keys:
  ↑ hold = left, ↓ hold = right, # = start/pause/restart after game
  over, * = exit. Game-mode ↑↓ never change volume and # never calls
  `HajimiResetChat` (game_active gate in every handler). Drawing runs
  in a dedicated 40ms task under `DisplayLockGuard`
  (= `lvgl_port_lock`, same lock as stock display calls); button
  callbacks only set atomics. Cat/jar/fish are LVGL shapes, no assets
  dependency. Pairs with cat assets v6 (45 frames, same names as v5).
  Stock `ToggleChatState` is NOT used for #: in listening it only
  closes the channel (idle), in speaking it only aborts.
- v13 stuck-聆听中 fix: v12 forced `EnableWakeWordDetection(true)`
  during listening; AudioInputTask feeds mic to wake engine OR
  encoder, never both, so the server heard nothing and the turn
  never ended. Stock wake gating (`IsAfeWakeWord()` /
  `CONFIG_WAKE_WORD_DETECTION_IN_LISTENING`) is restored untouched.
  Offline stop phrases now work in idle/speaking only; # is the
  reliable stop/reset while listening or playing music.
- Home residual text (server 下一首/暂停 sentences, our 播放中/歌名):
  chat text is cleared whenever status returns to standby, and at
  music end when idle. There is no stock 下一首/暂停 UI in this
  board/firmware; it was residual chat/status text.
- Emotion animation (v13, assets v5): `LcdDisplay::SetEmotion` notifies
  `hajimi::OnServerEmotion`; an animator task cycles extra Konan
  frames per base emotion (neutral→neutral_blink/neutral_tilt/tilt2,
  greeting→greeting_wave/wave2, happy→happy_wave/wave2+shake/shake2,
  sad→sad_rain/rain1/rain2→melancholy/1/2, loving→loving_heart/heart2,
  relaxed→relaxed_note1/note2, sleepy→sleepy_zzz/zzz2,
  laughing→laughing_shake, thinking→thinking_tilt, 320-750ms).
  Needs v5 assets (45 emotions: 21 standard + 24 animation frames);
  older assets fall back to neutral. `greeting`/`melancholy` are bases,
  not frames. A new server emotion resets the cycle immediately.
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
- Display: status `播放中`, chat message = song name, emotion base
  `relaxed` (animator cycles its frames), back to `neutral` + cleared
  status/chat at end when idle.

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
