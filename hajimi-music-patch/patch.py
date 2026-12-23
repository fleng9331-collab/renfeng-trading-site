#!/usr/bin/env python3
"""Inject HAJIMI local-music + K-button patch into xiaozhi-esp32 v2.6.0.

Run from the xiaozhi checkout root in GitHub Actions:
    python3 /path/to/hajimi-music-patch/patch.py /path/to/hajimi-music-patch
Idempotent-ish: re-running detects existing markers and skips.
Prints diagnostics for every uncertain upstream API so the compile log
shows exactly what v2.6.0 looks like.
"""
import re
import shutil
import sys
from pathlib import Path

PATCH_DIR = Path(sys.argv[1] if len(sys.argv) > 1 else ".").resolve()
ROOT = Path.cwd()
BOARD = ROOT / "main/boards/bread-compact-wifi-lcd"


def read(p):
    return Path(p).read_text(encoding="utf-8", errors="replace")


def write(p, s):
    Path(p).write_text(s, encoding="utf-8")


def diag(label, text, pattern, ctx=0):
    print(f"\n=== DIAG {label} ===")
    hits = [m.start() for m in re.finditer(pattern, text)]
    if not hits:
        print(f"  (no match for /{pattern}/)")
        return
    lines = text.splitlines()
    for i, line in enumerate(lines):
        if re.search(pattern, line):
            lo, hi = max(0, i - ctx), min(len(lines), i + ctx + 1)
            for j in range(lo, hi):
                print(f"  {j+1}: {lines[j]}")
            if ctx:
                print("  ---")


# ---------------------------------------------------------------- config.h
cfg_path = BOARD / "config.h"
cfg = read(cfg_path)
diag("config.h button/display defines", cfg,
     r"(BOOT_BUTTON|VOLUME_|LAMP_GPIO|AUDIO_OUTPUT_SAMPLE_RATE|DISPLAY_)")

def set_define(s, name, value):
    pat = re.compile(rf"(#define\s+{name}\s+)GPIO_NUM_\w+")
    if pat.search(s):
        return pat.sub(rf"\g<1>{value}", s, count=1), True
    return s, False

# v12 button map (2026-12-23 user spec):
#   K1 up-arrow  GPIO10 = volume up
#   K2 down      GPIO13 = volume down
#   K3 #         GPIO14 = BOOT/interrupt: stop music, then ToggleChatState
#                         (pause speaking / re-open listening)
#   K4 *         GPIO18 = untouched, NO function. Do not assign it.
# NOTE: GPIO18 was LAMP_GPIO in stock config; lamp tool is removed below
# so K4 stays electrically/logically unused.
for name, val in [("BOOT_BUTTON_GPIO", "GPIO_NUM_14"),
                  ("VOLUME_UP_BUTTON_GPIO", "GPIO_NUM_10"),
                  ("VOLUME_DOWN_BUTTON_GPIO", "GPIO_NUM_13")]:
    cfg, ok = set_define(cfg, name, val)
    if not ok:
        cfg += f"\n#define {name} {val}  // HAJIMI K button\n"
        print(f"config.h: {name} not present upstream, appended {val}")
    else:
        print(f"config.h: {name} -> {val}")
write(cfg_path, cfg)

# ------------------------------------------------------- audio_service.h/.cc
ah_path = ROOT / "main/audio/audio_service.h"
ac_path = ROOT / "main/audio/audio_service.cc"
ah, ac = read(ah_path), read(ac_path)
diag("audio_service.h queue/task decls", ah,
     r"(audio_playback_queue_|struct AudioTask|MAX_PLAYBACK|audio_queue_mutex_|audio_queue_cv_|AS_EVENT_)")
diag("audio_service.cc playback push sites", ac,
     r"audio_playback_queue_", ctx=2)

if "PushPcmToPlaybackQueue" not in ah:
    decl = ("    // HAJIMI: enqueue decoded PCM (mono, codec output rate) with\n"
            "    // backpressure. Blocks while the playback queue is full;\n"
            "    // returns false if *stop_flag becomes true.\n"
            "    bool PushPcmToPlaybackQueue(std::vector<int16_t>&& pcm,\n"
            "                                const volatile bool* stop_flag);\n")
    anchor = re.search(r"(void PlaySound\([^)]*\);)", ah)
    if not anchor:
        sys.exit("FATAL: PlaySound decl not found in audio_service.h; see DIAG above")
    ah = ah[:anchor.end()] + "\n" + decl + ah[anchor.end():]
    write(ah_path, ah)
    print("audio_service.h: PushPcmToPlaybackQueue declared")

if "AudioService::PushPcmToPlaybackQueue" not in ac:
    is_deque = "deque<std::unique_ptr<AudioTask>> audio_playback_queue_" in ah
    is_fixed = "FixedQueue" in ah and "audio_playback_queue_" in ah
    print(f"playback queue kind: deque={is_deque} fixed={is_fixed}")
    if is_deque:
        body = r'''
bool AudioService::PushPcmToPlaybackQueue(std::vector<int16_t>&& pcm,
                                          const volatile bool* stop_flag) {
    auto task = std::make_unique<AudioTask>();
    task->type = kAudioTaskTypeDecodeToPlaybackQueue;
    task->pcm = std::move(pcm);
    task->timestamp = 0;
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    while ((int)audio_playback_queue_.size() >= MAX_PLAYBACK_TASKS_IN_QUEUE) {
        if (stop_flag && *stop_flag) return false;
        // Timed wait: output task may not notify on pop in v2.6.0. [VERIFY]
        audio_queue_cv_.wait_for(lock, std::chrono::milliseconds(20));
    }
    if (stop_flag && *stop_flag) return false;
    audio_playback_queue_.push_back(std::move(task));
    lock.unlock();
    audio_queue_cv_.notify_all();
#ifdef AS_EVENT_PLAYBACK_NOT_EMPTY
    xEventGroupSetBits(event_group_, AS_EVENT_PLAYBACK_NOT_EMPTY);
#endif
    return true;
}
'''
    elif is_fixed:
        # FixedQueue API unverified for v2.6.0: assume size()/push_back()
        # drop-newest semantics; poll size for backpressure. [VERIFY in log]
        body = r'''
bool AudioService::PushPcmToPlaybackQueue(std::vector<int16_t>&& pcm,
                                          const volatile bool* stop_flag) {
    AudioTask task;
    task.type = kAudioTaskTypeDecodeToPlaybackQueue;
    task.pcm = std::move(pcm);
    task.timestamp = 0;
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    while ((int)audio_playback_queue_.size() >= MAX_PLAYBACK_TASKS_IN_QUEUE) {
        if (stop_flag && *stop_flag) return false;
        audio_queue_cv_.wait_for(lock, std::chrono::milliseconds(20));
    }
    if (stop_flag && *stop_flag) return false;
    audio_playback_queue_.push_back(std::move(task));  // [VERIFY FixedQueue API]
    lock.unlock();
    audio_queue_cv_.notify_all();
#ifdef AS_EVENT_PLAYBACK_NOT_EMPTY
    xEventGroupSetBits(event_group_, AS_EVENT_PLAYBACK_NOT_EMPTY);
#endif
    return true;
}
'''
    else:
        sys.exit("FATAL: unknown playback queue type; see DIAG above")
    write(ac_path, ac + "\n" + body)
    print("audio_service.cc: PushPcmToPlaybackQueue defined")

# ------------------------------------------------------------ board .cc
board_cc = BOARD / "compact_wifi_board_lcd.cc"
b = read(board_cc)
diag("board buttons/tools", b, r"(Button |InitializeButtons|InitializeTools|LampController|boot_button_)")

for f in ("hajimi_music.h", "hajimi_music.cc"):
    shutil.copy(PATCH_DIR / f, BOARD / f)
    print(f"copied {f} -> {BOARD}")

if "hajimi_music.h" not in b:
    b = b.replace('#include "lamp_controller.h"',
                  '#include "lamp_controller.h"\n#include "hajimi_music.h"', 1)
    if "hajimi_music.h" not in b:
        b = '#include "hajimi_music.h"\n' + b

# Volume button members + constructor init (stock LCD board has boot only).
if "volume_up_button_" not in b:
    b = b.replace("    Button boot_button_;",
                  "    Button boot_button_;\n"
                  "    Button volume_up_button_;\n"
                  "    Button volume_down_button_;", 1)
    b = re.sub(r"boot_button_\(BOOT_BUTTON_GPIO\)",
               "boot_button_(BOOT_BUTTON_GPIO),\n"
               "        volume_up_button_(VOLUME_UP_BUTTON_GPIO),\n"
               "        volume_down_button_(VOLUME_DOWN_BUTTON_GPIO)",
               b, count=1)
    print("board: volume button members added")
else:
    print("board: volume buttons already present upstream")

# Volume handlers: click only, NO long-press mute (user decision).
if "HAJIMI volume buttons" not in b:
    handlers = r'''
        // HAJIMI v12 volume buttons: K1/GPIO10 vol+, K2/GPIO13 vol-,
        // click only, no mute, no music side-effect. K4/GPIO18 untouched.
        volume_up_button_.OnClick([this]() {
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 10;
            if (volume > 100) volume = 100;
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification("音量 " + std::to_string(volume));
        });
        volume_down_button_.OnClick([this]() {
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 10;
            if (volume < 0) volume = 0;
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification("音量 " + std::to_string(volume));
        });
'''
    m = re.search(r"(void InitializeButtons\(\) \{)", b)
    if not m:
        sys.exit("FATAL: InitializeButtons not found in board cc")
    b = b[:m.end()] + handlers + b[m.end():]
    print("board: volume handlers added")

# K3 # (boot, GPIO14) interrupt/pause: stop music first, then
# ToggleChatState re-opens listening for the user's next request.
if "HAJIMI stop music on K3" not in b:
    b = b.replace("app.ToggleChatState();",
                  "if (hajimi::IsLocalSongPlaying()) hajimi::StopLocalSong();  // HAJIMI stop music on K3\n"
                  "            app.ToggleChatState();", 1)

# Tools: drop lamp (GPIO18 is K4, untouched), register music tools.
if "RegisterMusicTools" not in b:
    b = re.sub(r"static LampController lamp\(LAMP_GPIO\);",
               "// LampController removed: GPIO18 is K4 (*), left untouched in v12.\n"
               "        hajimi::RegisterMusicTools();", b, count=1)
    if "RegisterMusicTools" not in b:
        sys.exit("FATAL: LampController line not found; register tools manually")
    print("board: music tools registered, lamp removed")
write(board_cc, b)

# ------------------------------------------- application.cc voice stop
# Offline command words (assets index.json) come through the wake-word
# path with text 停下/停止播放/别放了/关掉音乐. Wake detection must stay
# on while listening/speaking (stock code only enables it for AFE), and
# a stop phrase (or the wake word) during local music stops the song
# immediately instead of relying on cloud ASR hearing over the speaker.
app_path = ROOT / "main/application.cc"
app = read(app_path)
diag("application.cc wake handling", app,
     r"(HandleWakeWordDetectedEvent|ConfigureWakeWordForListening|EnableWakeWordDetection)")
if "HAJIMI voice stop" not in app:
    app = app.replace('#include "application.h"',
                      '#include "application.h"\n'
                      'namespace hajimi { bool IsLocalSongPlaying(); void StopLocalSong(); }  // HAJIMI voice stop',
                      1)
    anchor = "    auto wake_word = audio_service_.GetLastWakeWord();"
    if anchor not in app:
        sys.exit("FATAL: wake_word anchor not found in application.cc")
    stop_block = anchor + r'''
    // HAJIMI voice stop: offline stop phrases stop local music at once.
    const bool hajimi_stop_phrase =
        wake_word.find("停") != std::string::npos ||
        wake_word.find("别放") != std::string::npos ||
        wake_word.find("关掉音乐") != std::string::npos;
    if (hajimi_stop_phrase || hajimi::IsLocalSongPlaying()) {
        if (hajimi::IsLocalSongPlaying()) {
            hajimi::StopLocalSong();
            AbortSpeaking(kAbortReasonWakeWordDetected);
            while (audio_service_.PopPacketFromSendQueue())
                ;
            if (hajimi_stop_phrase) {
                play_popup_on_listening_ = true;
                SetListeningMode(GetDefaultListeningMode());
                return;
            }
            // Wake word during music: song stopped, fall through to invoke.
        } else if (hajimi_stop_phrase) {
            audio_service_.EnableWakeWordDetection(true);
            return;
        }
    }'''
    app = app.replace(anchor, stop_block, 1)
    # Keep offline command detection alive in listening/speaking states.
    app = app.replace("audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());",
                      "audio_service_.EnableWakeWordDetection(true);  // HAJIMI voice stop")
    app = re.sub(r"#ifdef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING.*?#endif",
                 "audio_service_.EnableWakeWordDetection(true);  // HAJIMI voice stop",
                 app, count=1, flags=re.S)
    write(app_path, app)
    print("application.cc: voice stop + wake-in-listening enabled")

# ------------------------------------------------------------- CMake check
cmake = read(ROOT / "main/CMakeLists.txt")
diag("CMakeLists board glob", cmake, r"(GLOB|BOARD_TYPE|boards/)")
if "boards/${BOARD_TYPE}" not in cmake and 'boards/${BOARD_TYPE}' not in cmake:
    print("WARNING: board source glob not confirmed; hajimi_music.cc may not compile. "
          "Check DIAG above and add it to SOURCES if needed.")

# ------------------------------------------------------- sdkconfig hints
print("""
=== sdkconfig / component notes ===
esp_audio_codec is already a dependency (~2.4.1). MP3 simple decoder may
need menuconfig symbols; patch.py does NOT guess them. If link fails with
undefined esp_audio_simple_dec_* / mp3 symbols, check managed_components
esp_audio_codec Kconfig for MP3 decoder enable flags and append to the
board config.json sdkconfig_append, e.g. CONFIG_..._MP3...=y. [VERIFY]
""")
print("HAJIMI patch applied OK")
