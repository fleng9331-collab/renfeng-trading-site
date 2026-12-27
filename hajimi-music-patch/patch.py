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

for f in ("hajimi_music.h", "hajimi_music.cc",
          "hajimi_game.h", "hajimi_game.cc",  # v14 game
          "hajimi_apps.h", "hajimi_apps.cc"):  # v15 menu apps
    shutil.copy(PATCH_DIR / f, BOARD / f)
    print(f"copied {f} -> {BOARD}")

if "hajimi_music.h" not in b:
    b = b.replace('#include "lamp_controller.h"',
                  '#include "lamp_controller.h"\n#include "hajimi_music.h"'
                  '\n#include "hajimi_game.h"\n#include "hajimi_apps.h"', 1)
    if "hajimi_music.h" not in b:
        b = ('#include "hajimi_music.h"\n#include "hajimi_game.h"'
             '\n#include "hajimi_apps.h"\n') + b

# Volume button members + constructor init (stock LCD board has boot only).
if "volume_up_button_" not in b:
    b = b.replace("    Button boot_button_;",
                  "    Button boot_button_;\n"
                  "    Button volume_up_button_;\n"
                  "    Button volume_down_button_;\n"
                  "    Button star_button_;  // HAJIMI v14 * game key", 1)
    b = re.sub(r"boot_button_\(BOOT_BUTTON_GPIO\)",
               "boot_button_(BOOT_BUTTON_GPIO),\n"
               "        volume_up_button_(VOLUME_UP_BUTTON_GPIO),\n"
               "        volume_down_button_(VOLUME_DOWN_BUTTON_GPIO),\n"
               "        star_button_(LAMP_GPIO, false, 600)",  # v15: 600ms long press = menu
               b, count=1)
    print("board: volume button members added")
else:
    print("board: volume buttons already present upstream")

# Volume handlers: click only, NO long-press mute (user decision).
if "HAJIMI v15 buttons" not in b:
    handlers = r'''
        // HAJIMI v15 buttons. Dialogue: K1/GPIO10 vol+, K2/GPIO13 vol-
        // (press-down, no mute), K3#/GPIO14 stop+re-listen (below),
        // K4*/GPIO18 short or long 600ms = app menu (v21).
        // Game: up=left, down=right (held), #=start/pause/restart,
        // *=exit. Apps: up/down/#/* routed to hajimi_apps. App/game
        // keys never touch volume or HajimiResetChat. While a water
        // reminder is pending in dialogue, # = drank, up = snooze.
        hajimi::AppsInit();  // background water-reminder task + NVS
        volume_up_button_.OnPressDown([this]() {
            if (hajimi::IsGameActive()) { hajimi::GameMoveKey(true, true); return; }
            if (hajimi::IsAppsActive()) { hajimi::AppsMoveKey(true, true); return; }
            if (hajimi::WaterReminderPending()) { hajimi::WaterReminderAck(false); return; }
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 10;
            if (volume > 100) volume = 100;
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification("音量 " + std::to_string(volume));
        });
        volume_up_button_.OnPressUp([]() {
            hajimi::GameMoveKey(true, false);
            hajimi::AppsMoveKey(true, false);
        });
        volume_down_button_.OnPressDown([this]() {
            if (hajimi::IsGameActive()) { hajimi::GameMoveKey(false, true); return; }
            if (hajimi::IsAppsActive()) { hajimi::AppsMoveKey(false, true); return; }
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 10;
            if (volume < 0) volume = 0;
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification("音量 " + std::to_string(volume));
        });
        volume_down_button_.OnPressUp([]() {
            hajimi::GameMoveKey(false, false);
            hajimi::AppsMoveKey(false, false);
        });
        star_button_.OnClick([]() {
            // HAJIMI v21: short * opens app menu/workbench; honey game
            // is only reachable from inside the menu, never by a key;
            // in apps * = back, in game * = exit.
            if (hajimi::IsAppsActive()) { hajimi::AppsStarKey(); return; }
            if (hajimi::IsGameActive()) { hajimi::ToggleGame(); return; }
            hajimi::OpenMenu();
        });
        star_button_.OnLongPress([]() {
            if (!hajimi::IsGameActive() && !hajimi::IsAppsActive()) {
                hajimi::OpenMenu();
            }
        });
'''
    m = re.search(r"(void InitializeButtons\(\) \{)", b)
    if not m:
        sys.exit("FATAL: InitializeButtons not found in board cc")
    b = b[:m.end()] + handlers + b[m.end():]
    print("board: v15 button handlers added (volume/game/apps/star)")

# K3 # (boot, GPIO14) v13: force stop music + HajimiResetChat().
# Why not ToggleChatState: stock Toggle in listening state only does
# CloseAudioChannel() (goes idle, does NOT re-open listening), and in
# speaking state only AbortSpeaking(). User expects # = interrupt and
# immediately listen again, incl. recovering a stuck 聆听中 session.
# OnPressDown (not OnClick) so the press registers immediately even if
# the user holds the key; HajimiResetChat debounces repeats.
btn_h = ROOT / "main/boards/common/button.h"
if btn_h.exists():
    diag("button.h callbacks", read(btn_h), r"(OnPressDown|OnPressUp|OnClick|OnLongPress)")
    if "OnPressDown" not in read(btn_h):
        sys.exit("FATAL: Button::OnPressDown not found; check DIAG above")
else:
    print("WARNING: main/boards/common/button.h not found; OnPressDown unverified")
if "HAJIMI v13 K3" not in b:
    if "boot_button_.OnClick" not in b:
        sys.exit("FATAL: boot_button_.OnClick not found in board cc")
    b = b.replace("boot_button_.OnClick", "boot_button_.OnPressDown", 1)
    if "app.ToggleChatState();" not in b:
        sys.exit("FATAL: app.ToggleChatState() not found in board cc")
    b = b.replace("app.ToggleChatState();",
                  "if (hajimi::IsGameActive()) { hajimi::GamePrimaryKey(); return; }  // HAJIMI v14 # in game\n"
                  "            if (hajimi::IsAppsActive()) { hajimi::AppsPrimaryKey(); return; }  // HAJIMI v15 # in apps\n"
                  "            if (hajimi::WaterReminderPending()) { hajimi::WaterReminderAck(true); return; }  // v15 water\n"
                  "            if (hajimi::IsLocalSongPlaying()) hajimi::StopLocalSong();  // HAJIMI v13 K3\n"
                  "            app.HajimiResetChat();", 1)
    print("board: K3 # -> OnPressDown + stop music + HajimiResetChat")

# Tools: drop lamp (GPIO18 is K4, untouched), register music tools.
if "RegisterMusicTools" not in b:
    b = re.sub(r"static LampController lamp\(LAMP_GPIO\);",
               "// LampController removed: GPIO18 is K4 (*), left untouched in v12.\n"
               "        hajimi::RegisterMusicTools();", b, count=1)
    if "RegisterMusicTools" not in b:
        sys.exit("FATAL: LampController line not found; register tools manually")
    print("board: music tools registered, lamp removed")
write(board_cc, b)

# ------------------------------------------- application.cc voice stop + v13
# ROOT CAUSE of stuck 聆听中 (v12 regression, fixed in v13):
# v12 forced EnableWakeWordDetection(true) in listening/speaking.
# AudioInputTask feeds mic frames to EITHER the wake-word engine OR the
# audio processor/encoder, never both (main/audio/README). With custom
# MultiNet wake forced on during listening, frames go to MultiNet, the
# server hears nothing, VAD never ends the turn -> stuck 聆听中, and
# ToggleChatState in listening only closes the channel. Stock code
# gates wake-in-listening on IsAfeWakeWord()/CONFIG_WAKE_WORD_DETECTION_
# IN_LISTENING for exactly this reason. v13 restores stock gating:
# offline stop phrases therefore work in idle/speaking (where stock
# feeds the wake engine), NOT while listening; K3 # is the reliable
# stop/reset in every state.
app_path = ROOT / "main/application.cc"
app = read(app_path)
diag("application.cc wake/state handling", app,
     r"(HandleWakeWordDetectedEvent|EnableWakeWordDetection|EnableVoiceProcessing|"
     r"GetDefaultListeningMode|IsAudioChannelOpened|CloseAudioChannel|STANDBY)")
if "HAJIMI v13" not in app:
    for needed in ("EnableVoiceProcessing", "IsAfeWakeWord",
                   "GetDefaultListeningMode", "IsAudioChannelOpened"):
        if needed not in app:
            sys.exit(f"FATAL: {needed} not found in application.cc; see DIAG above")
    app = app.replace('#include "application.h"',
                      '#include "application.h"\n'
                      'namespace hajimi { bool IsLocalSongPlaying(); void StopLocalSong();'
                      ' void OnServerEmotion(const char*); }  // HAJIMI v13',
                      1)
    anchor = "    auto wake_word = audio_service_.GetLastWakeWord();"
    if anchor not in app:
        sys.exit("FATAL: wake_word anchor not found in application.cc")
    stop_block = anchor + r'''
    // HAJIMI v13 voice stop: offline stop phrases stop local music.
    const bool hajimi_stop_phrase =
        wake_word.find("停") != std::string::npos ||
        wake_word.find("别放") != std::string::npos ||
        wake_word.find("关掉音乐") != std::string::npos ||
        wake_word.find("不要放") != std::string::npos;
    if (hajimi_stop_phrase || hajimi::IsLocalSongPlaying()) {
        if (hajimi::IsLocalSongPlaying()) {
            hajimi::StopLocalSong();
            if (hajimi_stop_phrase) {
                HajimiResetChat();  // abort + reopen listening, debounced
                return;
            }
            // Wake word during music: song stopped, fall through to invoke.
        } else if (hajimi_stop_phrase) {
            // 停下 with nothing playing: do not start a chat. Re-arm the
            // wake engine only in idle (standby); never in listening,
            // where it would steal mic frames from the encoder.
            if (GetDeviceState() == kDeviceStateIdle) {
                audio_service_.EnableWakeWordDetection(true);
            }
            return;
        }
    }'''
    app = app.replace(anchor, stop_block, 1)
    # NOTE v13: stock EnableWakeWordDetection(IsAfeWakeWord()) and the
    # CONFIG_WAKE_WORD_DETECTION_IN_LISTENING block are left untouched.
    # v18 standby shows NO text (user request): home page is character
    # animation only. Blank the standby status (was Lang::Strings::STANDBY
    # = 待机) and clear chat text whenever status returns to standby, so
    # residual sentences (server-sent 下一首/暂停, our 播放中/歌名, wake
    # hint) never linger. Listening/speaking status is untouched.
    app, n_clear = re.subn(
        r"(\w+)->SetStatus\(Lang::Strings::STANDBY\);",
        r'\1->SetStatus("");'
        r' \1->SetChatMessage("system", ""); /* HAJIMI v18 standby no-text */',
        app)
    print(f"application.cc: standby no-text inserted x{n_clear}")
    if n_clear == 0:
        print("WARNING: STANDBY status line not found in application.cc; "
              "v18 standby sweep below will try other files/language "
              "sources, standby text may remain")
    # HajimiResetChat definition appended (member fn, private access OK).
    app += r'''

// HAJIMI v13: K3 # robust interrupt/reset. Force-stop speaking, repair
// mic routing (wake engine off unless AFE, voice processing on), drop
// stale uplink packets and re-issue listen-start on the open channel;
// if the channel is closed/stuck-connecting, close it and reopen via
// the stock idle path. Works from listening (stuck 聆听中), speaking,
// idle and connecting. Music is stopped by the board handler first.
void Application::HajimiResetChat() {
    static TickType_t last_tick = 0;
    TickType_t now = xTaskGetTickCount();
    if (now - last_tick < pdMS_TO_TICKS(500)) return;  // debounce
    last_tick = now;
    Schedule([this]() {
        auto display = Board::GetInstance().GetDisplay();
        if (display) display->ShowNotification("重新聆听");
        if (GetDeviceState() == kDeviceStateSpeaking) {
            AbortSpeaking(kAbortReasonNone);
        }
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            while (audio_service_.PopPacketFromSendQueue())
                ;
            // Repair routing even if state does not change (same-state
            // SetListeningMode may not re-run HandleStateChangedEvent).
            audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            audio_service_.EnableVoiceProcessing(true);
            play_popup_on_listening_ = true;
            SetListeningMode(GetDefaultListeningMode());
            return;
        }
        if (GetDeviceState() == kDeviceStateIdle || !protocol_) {
            ToggleChatState();
            return;
        }
        // Connecting/activating with no open channel: tear down, give
        // the close callback a moment, then reopen from idle.
        if (protocol_) protocol_->CloseAudioChannel();
        Schedule([this]() {
            vTaskDelay(pdMS_TO_TICKS(500));
            if (GetDeviceState() != kDeviceStateIdle) {
                SetDeviceState(kDeviceStateIdle);
            }
            ToggleChatState();
        });
    });
}
'''
    write(app_path, app)
    print("application.cc: v13 voice stop (stock wake gating) + HajimiResetChat")


# ------------------------------------------- application.cc game mode (v14)
# Enter game: abort speaking, close the audio channel, go idle, wake
# word OFF (also gated in the wake handler, since the idle state-change
# handler re-enables wake asynchronously). Exit: wake word back on so
# 你好哈基米 works again; display restore is done by hajimi_game.cc.
diag("application.cc game-mode APIs", app,
     r"(HajimiSetGameMode|HandleWakeWordDetectedEvent|AbortSpeaking|"
     r"EnableWakeWordDetection|CloseAudioChannel)")
if "HAJIMI v14 game" not in app:
    app = app.replace(
        "namespace hajimi { bool IsLocalSongPlaying(); void StopLocalSong();",
        "namespace hajimi { bool IsLocalSongPlaying(); void StopLocalSong();"
        " bool IsGameActive(); bool IsAppsActive();", 1)
    wake_anchor = "void Application::HandleWakeWordDetectedEvent() {"
    if wake_anchor not in app:
        sys.exit("FATAL: HandleWakeWordDetectedEvent not found; see DIAG above")
    app = app.replace(
        wake_anchor,
        wake_anchor + "\n    if (hajimi::IsGameActive() || hajimi::IsAppsActive()) return;"
        "  // HAJIMI v14/v15: wake ignored in game/apps, re-enabled on exit", 1)
    app += r"""

// HAJIMI v14 game: enter = stop conversation cleanly (abort speaking,
// close channel, idle, wake off); exit = wake word back on in idle.
void Application::HajimiSetGameMode(bool enter) {
    Schedule([this, enter]() {
        if (enter) {
            if (GetDeviceState() == kDeviceStateSpeaking) {
                AbortSpeaking(kAbortReasonNone);
            }
            if (protocol_ && protocol_->IsAudioChannelOpened()) {
                protocol_->CloseAudioChannel();
            }
            auto state = GetDeviceState();
            if (state != kDeviceStateIdle &&
                state != kDeviceStateStarting &&
                state != kDeviceStateWifiConfiguring) {
                SetDeviceState(kDeviceStateIdle);
            }
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
        } else if (GetDeviceState() == kDeviceStateIdle) {
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
        }
    });
}
"""
    write(app_path, app)
    print("application.cc: v14 HajimiSetGameMode + wake gate")

# application.h: declare HajimiResetChat next to ToggleChatState.
apph_path = ROOT / "main/application.h"
apph = read(apph_path)
diag("application.h chat methods", apph, r"(ToggleChatState|StartListening|GetDeviceState)")
if "HajimiResetChat" not in apph:
    if "void ToggleChatState();" not in apph:
        sys.exit("FATAL: ToggleChatState decl not found in application.h")
    apph = apph.replace("void ToggleChatState();",
                        "void ToggleChatState();\n    void HajimiResetChat();  // HAJIMI v13\n"
                        "    void HajimiSetGameMode(bool enter);  // HAJIMI v14 game",
                        1)
    write(apph_path, apph)
    print("application.h: HajimiResetChat + HajimiSetGameMode declared")

# ------------------------------------------- display emotion notify (v13)
# Notify the animator whenever stock/server code sets a base emotion.
lcd_path = ROOT / "main/display/lcd_display.cc"
if lcd_path.exists():
    lcd = read(lcd_path)
    diag("lcd_display.cc SetEmotion", lcd, r"SetEmotion\(const char\*")
    diag("lcd_display.cc LVGL lock (game drawing)", lcd,
         r"(lvgl_port_lock|lvgl_port_unlock|DisplayLockGuard)")
    if "HAJIMI v13 emotion" not in lcd:
        m = re.search(r"((?:bool|void)\s+\w+::SetEmotion\(const char\* emotion\)\s*\{)", lcd)
        if not m:
            sys.exit("FATAL: LcdDisplay::SetEmotion definition not found; see DIAG")
        lcd = ('namespace hajimi { void OnServerEmotion(const char*); }'
               '  // HAJIMI v13 emotion\n') + lcd
        lcd = lcd.replace(m.group(1),
                          m.group(1) + "\n    hajimi::OnServerEmotion(emotion);"
                                       "  // HAJIMI v13 emotion",
                          1)
        write(lcd_path, lcd)
        print("lcd_display.cc: emotion notify inserted")
    # v21 two-line chat layout + hint filter (upstream v2.6.0 verified:
    # default style SetupUI puts emoji_box_ centred and bottom_bar_ at
    # the bottom with FIXED one-line height unless
    # CONFIG_USE_MULTILINE_CHAT_MESSAGE, which defaults off -- that is
    # why line 2 was cut. Character was scaled to 120px over it.)
    # Fix: with chat text, character shrinks to 98px at the top and
    # bottom_bar_ becomes a 42px white two-line wrap area in front;
    # without text the 120px character is centred again. Layout runs
    # from BOTH SetChatMessage and SetEmotion, so either call order
    # keeps line 2 visible. Missing anchors are FATAL with DIAG.
    diag("lcd_display.cc chat layout anchors", lcd,
         r"(bottom_bar_|chat_message_label_|emoji_box_|SetChatMessage)")
    if "HAJIMI v24 fixed character" not in lcd:
        tag_anchor = '#define TAG "LcdDisplay"'
        if tag_anchor not in lcd:
            sys.exit("FATAL v21: TAG anchor not found in lcd_display.cc; see DIAG above")
        helper = r"""
        // HAJIMI v24: fixed character geometry and fixed foreground subtitle.
        static bool hajimi_has_chat_text = false;
        static int hajimi_emoji_img_w = 0;
        // v26 continuous motion (15fps animator): breathing scale,
        // gentle bob and head tilt, interpolated every ~66ms.
        static int hajimi_motion_dy = 0;
        static int hajimi_motion_scale = 1000;  // permille
        static int hajimi_motion_angle = 0;     // 0.1 degree
        static int hajimi_transition_ms = 1050;
        
        static bool HajimiIsHintText(const char* s) {
            if (!s || !s[0]) return false;
            std::string t(s);
            auto has = [&t](const char* k) {
                return t.find(k) != std::string::npos;
            };
            if (has("就能唤醒我") || has("开始对话")) return true;
            if ((has("请说") || has("说「") || has("说“")) &&
                has("哈基米")) return true;
            if (has("暂停") && has("开始") && t.size() < 48) return true;
            if (t == "暂停" || t == "开始" ||
                t == "聆听中..." || t == "聆听中") return true;
            return false;
        }
        
        static void HajimiLayoutChat(lv_obj_t* bottom_bar,
                                     lv_obj_t* label,
                                     lv_obj_t* emoji_box,
                                     lv_obj_t* emoji_image) {
            // v26: character centred horizontally and vertically in
            // the area above the subtitle strip; geometry never
            // depends on whether a subtitle exists, so she never
            // shifts up for text. No box border/background: the
            // default box outline was the seam lines at left/right
            // and across the lower middle.
            if (emoji_box) {
                lv_obj_remove_style_all(emoji_box);
                lv_obj_set_style_bg_opa(emoji_box, LV_OPA_TRANSP, 0);
                lv_obj_set_style_border_width(emoji_box, 0, 0);
                lv_obj_set_style_pad_all(emoji_box, 0, 0);
                lv_obj_clear_flag(emoji_box, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_set_size(emoji_box, 124, 124);
                lv_obj_align(emoji_box, LV_ALIGN_TOP_MID, 0, 6);
                lv_obj_clear_flag(emoji_box, LV_OBJ_FLAG_HIDDEN);
                lv_obj_invalidate(emoji_box);
            }
        
            if (emoji_image && hajimi_emoji_img_w > 0) {
                const int32_t scale =
                    ((124 * 256) / hajimi_emoji_img_w) *
                    hajimi_motion_scale / 1000;
                lv_image_set_scale(emoji_image, scale);
                lv_obj_center(emoji_image);
                lv_obj_set_style_transform_translate_y(
                    emoji_image, hajimi_motion_dy, 0);
                lv_img_set_angle(emoji_image, hajimi_motion_angle);
            }
        
            // v26: bottom single-line scrolling subtitle strip:
            // x=2, y=136, 124x24, below the character, never
            // covering her. No border (seam line source).
            if (bottom_bar) {
                lv_obj_set_size(bottom_bar, 124, 22);
                lv_obj_align(bottom_bar, LV_ALIGN_TOP_MID, 0, 138);
                // v26 speaking UI: no horizontal lines at all --
                // no border, no outline, plain white strip fully
                // inside the screen, below the character.
                lv_obj_set_style_border_width(bottom_bar, 0, 0);
                lv_obj_set_style_outline_width(bottom_bar, 0, 0);
                lv_obj_set_style_shadow_width(bottom_bar, 0, 0);
                lv_obj_set_style_radius(bottom_bar, 0, 0);
                lv_obj_set_style_pad_all(bottom_bar, 1, 0);
                lv_obj_set_style_pad_row(bottom_bar, 0, 0);
                lv_obj_set_style_bg_color(
                    bottom_bar, lv_color_white(), 0);
                lv_obj_set_style_bg_opa(
                    bottom_bar, LV_OPA_COVER, 0);
                lv_obj_set_style_border_width(bottom_bar, 0, 0);
                lv_obj_clear_flag(bottom_bar, LV_OBJ_FLAG_SCROLLABLE);
            }
        
            if (label) {
                lv_obj_set_width(label, 144);
                lv_obj_set_height(label, 18);
                // Smaller subtitle text (0.85x), anchored left so
                // the single scrolling line stays inside the strip.
                lv_obj_set_style_transform_pivot_x(label, 0, 0);
                lv_obj_set_style_transform_pivot_y(label, 9, 0);
                lv_obj_set_style_transform_scale_x(label, 218, 0);
                lv_obj_set_style_transform_scale_y(label, 218, 0);
                // Single line, scrolls left-to-right (circular) so
                // the full text is always shown, nothing cut off.
                lv_label_set_long_mode(
                    label, LV_LABEL_LONG_SCROLL_CIRCULAR);
                lv_obj_set_style_text_align(
                    label, LV_TEXT_ALIGN_LEFT, 0);
                lv_obj_set_style_text_letter_space(label, 0, 0);
                lv_obj_set_style_text_line_space(label, 0, 0);
                lv_obj_set_style_text_color(
                    label, lv_color_hex(0x222222), 0);
                lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
            }
        
            if (bottom_bar) {
                if (hajimi_has_chat_text) {
                    lv_obj_clear_flag(bottom_bar, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_move_foreground(bottom_bar);
                } else {
                    lv_obj_add_flag(bottom_bar, LV_OBJ_FLAG_HIDDEN);
                }
            }
        }
        """
        lcd = lcd.replace(tag_anchor, tag_anchor + "\n" + helper, 1)
        # HAJIMI v24: split the waiting character into clipped head/body layers.
        if "HAJIMI v24 split renderer" not in lcd:
            split_cpp = r"""
        // HAJIMI v24 split renderer: fixed hands/body, independently rotated head.
        static lv_obj_t* hajimi_head_clip = nullptr;
        static lv_obj_t* hajimi_body_clip = nullptr;
        static lv_obj_t* hajimi_head_image = nullptr;
        static lv_obj_t* hajimi_body_image = nullptr;
        static lv_obj_t* hajimi_original_image = nullptr;
        static int hajimi_head_angle = 0;

        // HAJIMI v26: one full image + one fade layer on top.
        // On every frame change the previous frame is copied to the
        // fade layer and cross-faded out with ease-in-out, so pose /
        // emotion / state changes are continuous animation, never a
        // hard jump cut. Durations are set by the animator:
        // blink ~0.2s, emotion/state 0.9-1.2s, waiting pose
        // 1.5-2s, sleep ZZZ ~1.2s.
        static lv_obj_t* hajimi_fade_image = nullptr;
        static const lv_image_dsc_t* hajimi_prev_src = nullptr;

        static void HajimiFadeExec(void* var, int32_t value) {
            auto* obj = static_cast<lv_obj_t*>(var);
            lv_obj_set_style_opa(obj, (lv_opa_t)value, 0);
            if (value <= 0)
                lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
        }

        static void HajimiSplitSync(const lv_image_dsc_t* src) {
            if (hajimi_original_image) {
                lv_obj_clear_flag(hajimi_original_image, LV_OBJ_FLAG_HIDDEN);
                lv_obj_t* parent = lv_obj_get_parent(hajimi_original_image);
                if (parent) lv_obj_invalidate(parent);
                lv_obj_invalidate(hajimi_original_image);
            }
            if (hajimi_fade_image && hajimi_prev_src &&
                src && src != hajimi_prev_src) {
                lv_image_set_src(hajimi_fade_image, hajimi_prev_src);
                if (hajimi_emoji_img_w > 0) {
                    lv_image_set_scale(
                        hajimi_fade_image,
                        ((124 * 256) / hajimi_emoji_img_w) *
                            hajimi_motion_scale / 1000);
                }
                lv_obj_center(hajimi_fade_image);
                lv_obj_set_style_transform_translate_y(
                    hajimi_fade_image, hajimi_motion_dy, 0);
                lv_img_set_angle(hajimi_fade_image, hajimi_motion_angle);
                lv_obj_clear_flag(hajimi_fade_image, LV_OBJ_FLAG_HIDDEN);
                lv_obj_move_foreground(hajimi_fade_image);
                lv_anim_delete(hajimi_fade_image, HajimiFadeExec);
                lv_anim_t anim;
                lv_anim_init(&anim);
                lv_anim_set_var(&anim, hajimi_fade_image);
                lv_anim_set_values(&anim, LV_OPA_COVER, LV_OPA_TRANSP);
                lv_anim_set_duration(&anim, hajimi_transition_ms);
                lv_anim_set_exec_cb(&anim, HajimiFadeExec);
                lv_anim_set_path_cb(&anim, lv_anim_path_ease_in_out);
                lv_anim_start(&anim);
            }
            if (src) hajimi_prev_src = src;
        }

        namespace hajimi {
        void SetWaitingHeadAngle(int angle_tenths) {
            hajimi_motion_angle = angle_tenths < -25 ? -25 :
                                  angle_tenths > 25 ? 25 : angle_tenths;
        }
        void SetTransitionMs(int ms) {
            hajimi_transition_ms = ms < 80 ? 80 : ms > 200 ? 200 : ms;  // v26: no long crossfade ghosting
        }
        // Called every ~66ms (15fps) by the animator with
        // interpolated breathing / bob / head-tilt values.
        void SetCharacterMotion(int dy, int scale_permille,
                                int angle_tenths) {
            hajimi_motion_dy = dy;
            hajimi_motion_scale = scale_permille;
            SetWaitingHeadAngle(angle_tenths);
            if (hajimi_original_image && hajimi_emoji_img_w > 0) {
                lv_image_set_scale(
                    hajimi_original_image,
                    ((124 * 256) / hajimi_emoji_img_w) *
                        scale_permille / 1000);
                lv_obj_set_style_transform_translate_y(
                    hajimi_original_image, dy, 0);
                lv_img_set_angle(hajimi_original_image,
                                 hajimi_motion_angle);
                lv_obj_invalidate(hajimi_original_image);
            }
            if (hajimi_fade_image &&
                !lv_obj_has_flag(hajimi_fade_image, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_set_style_transform_translate_y(
                    hajimi_fade_image, dy, 0);
                lv_img_set_angle(hajimi_fade_image, hajimi_motion_angle);
            }
        }
        }  // namespace hajimi
        """

            tag_anchor = '#define TAG "LcdDisplay"'
            if lcd.count(tag_anchor) != 1:
                sys.exit("FATAL v24: LcdDisplay TAG anchor missing or duplicated")

            lcd = lcd.replace(
                tag_anchor,
                tag_anchor + "\n" + split_cpp,
                1
            )

            # Create two clipping parents in the existing default SetupUI.
            setup_anchor = "    lv_obj_center(emoji_image_);"
            if lcd.count(setup_anchor) != 1:
                sys.exit("FATAL v24: default emoji_image SetupUI anchor mismatch")

            setup_insert = r"""
            // HAJIMI v24 split renderer: 112x112 fixed portrait character.
            hajimi_original_image = emoji_image_;  // v25: original stays visible

            // v26: no split clip layers (their edges were seam
            // lines). One fade layer for crossfade transitions.
            hajimi_fade_image = lv_image_create(emoji_box_);
            lv_obj_remove_style_all(hajimi_fade_image);
            lv_obj_clear_flag(hajimi_fade_image, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_clear_flag(hajimi_fade_image, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(hajimi_fade_image, LV_OBJ_FLAG_HIDDEN);
            lv_obj_center(hajimi_fade_image);
        """
            lcd = lcd.replace(
                setup_anchor,
                setup_anchor + "\n" + setup_insert,
                1
            )

            # Keep the split renderer visible only for image emotions.
            show_anchor = "void LcdDisplay::ShowEmotion() {"
            if lcd.count(show_anchor) != 1:
                sys.exit("FATAL v24: ShowEmotion anchor mismatch")

            show_insert = r"""
            if (hajimi_head_clip) lv_obj_add_flag(hajimi_head_clip, LV_OBJ_FLAG_HIDDEN);
            if (hajimi_body_clip) lv_obj_add_flag(hajimi_body_clip, LV_OBJ_FLAG_HIDDEN);
            if (hajimi_original_image) {
                if (emotion_uses_image_) {
                    lv_obj_clear_flag(hajimi_original_image, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_t* parent = lv_obj_get_parent(hajimi_original_image);
                    if (parent) lv_obj_invalidate(parent);
                } else {
                    lv_obj_add_flag(hajimi_original_image, LV_OBJ_FLAG_HIDDEN);
                }
            }
        """
            lcd = lcd.replace(
                show_anchor,
                show_anchor + "\n" + show_insert,
                1
            )

            # Every normal PNG emotion updates both clipped image layers.
            src_anchor = "        lv_image_set_src(emoji_image_, image->image_dsc());"
            if lcd.count(src_anchor) != 1:
                sys.exit("FATAL v24: SetEmotion image source anchor mismatch")

            lcd = lcd.replace(
                src_anchor,
                src_anchor + "\n"
                "        HajimiSplitSync(image->image_dsc());",
                1
            )

            print("lcd_display.cc: HAJIMI v24 split renderer injected")
        sig = "void LcdDisplay::SetChatMessage(const char* role, const char* content) {"
        n_sig = lcd.count(sig)
        if n_sig != 2:
            sys.exit(f"FATAL v21: SetChatMessage definitions x{n_sig}, expected 2; see DIAG above")
        lcd = lcd.replace(sig, sig + '\n    if (HajimiIsHintText(content)) content = "";'
                                     '  // HAJIMI v21 hint filter')
        anchor = ("    lv_anim_delete(chat_message_label_, nullptr);\n"
                  "    lv_label_set_text(chat_message_label_, content);")
        if anchor not in lcd:
            sys.exit("FATAL v21: default SetChatMessage anchor not found; see DIAG above")
        lcd = lcd.replace(anchor,
            "    hajimi_has_chat_text = content != nullptr && content[0] != '\\0';"
            "  // HAJIMI v21 two-line\n"
            "    HajimiLayoutChat(bottom_bar_, chat_message_label_, emoji_box_, emoji_image_);\n"
            + anchor +
            "\n    {  // HAJIMI v26 readable scroll speed by text length\n"
            "        size_t hajimi_len = content ? strlen(content) : 0;\n"
            "        uint32_t hajimi_dur = 5000 + (uint32_t)hajimi_len * 220;\n"
            "        if (hajimi_dur > 30000) hajimi_dur = 30000;\n"
            "        lv_obj_set_style_anim_duration(chat_message_label_, hajimi_dur, 0);\n"
            "    }", 1)
        anchor = ("    lv_anim_delete(chat_message_label_, nullptr);\n"
                  '    lv_label_set_text(chat_message_label_, "");')
        if anchor not in lcd:
            sys.exit("FATAL v21: RemoveChatMessage anchor not found; see DIAG above")
        lcd = lcd.replace(anchor,
            "    hajimi_has_chat_text = false;  // HAJIMI v21 two-line\n"
            "    HajimiLayoutChat(bottom_bar_, chat_message_label_, emoji_box_, emoji_image_);\n"
            + anchor, 1)
        anchor = ("    if (chat_message_label_ != nullptr) {\n"
                  '        lv_label_set_text(chat_message_label_, "");\n'
                  "    }\n"
                  "    if (bottom_bar_ != nullptr) {")
        if anchor not in lcd:
            sys.exit("FATAL v21: ClearChatMessages anchor not found; see DIAG above")
        lcd = lcd.replace(anchor,
            "    hajimi_has_chat_text = false;  // HAJIMI v21 two-line\n"
            "    HajimiLayoutChat(bottom_bar_, chat_message_label_, emoji_box_, emoji_image_);\n"
            + anchor, 1)
        write(lcd_path, lcd)
        print("lcd_display.cc: v21 two-line chat layout + hint filter")
    if "HAJIMI v21 emotion scale" not in lcd:
        anchor = ("        lv_image_set_src(emoji_image_, image->image_dsc());\n"
                  "        HajimiSplitSync(image->image_dsc());\n"
                  "        emotion_uses_image_ = true;")
        if anchor not in lcd:
            sys.exit("FATAL v21: SetEmotion image anchor not found; see DIAG above")
        lcd = lcd.replace(anchor,
            "        lv_image_set_src(emoji_image_, image->image_dsc());\n"
            "        HajimiSplitSync(image->image_dsc());\n"
            "        { auto hajimi_dsc = image->image_dsc();  // HAJIMI v21 emotion scale\n"
            "          if (hajimi_dsc && hajimi_dsc->header.w > 0)\n"
            "              hajimi_emoji_img_w = hajimi_dsc->header.w; }\n"
            "        HajimiLayoutChat(bottom_bar_, chat_message_label_, emoji_box_, emoji_image_);\n"
            "        emotion_uses_image_ = true;", 1)
        write(lcd_path, lcd)
        print("lcd_display.cc: fixed 112px character + foreground subtitle (v24)")

# ------------------------------------------- standby no-text sweep (v18)
# User request: standby home page shows ONLY the character animation --
# no 待机 status, no 说你好哈基米开始对话 / 开始暂停 style hint text.
# Layers (each independent; a missing anchor prints WARNING, never
# crashes the build):
#   1. application.cc SetStatus(Lang::Strings::STANDBY) -> SetStatus("")
#      + chat clear (done in the v13 block above on a fresh tree; this
#      sweep also fixes trees patched by older patch.py versions).
#   2. Any other main/**/*.cc SetStatus(Lang::Strings::STANDBY) -> "".
#   3. Language sources (locales/*/language.json, lang_config.h, ...):
#      STANDBY value -> "", and any string containing 开始对话 -> ""
#      (that hint may be keyed WAKE_*/HINT_*; keys are printed).
#   4. application.cc SetChatMessage(..., Lang::Strings::*STANDBY/IDLE/
#      HINT/WAKE*) -> empty chat.
# Listening/speaking status strings are deliberately untouched.
# Residual risk: if the hint text is sent by the server as a chat
# message after entering idle, no local patch can blank it in advance;
# the chat-clear on entering standby covers locally-set text. DIAG
# lines below print every SetStatus/SetChatMessage/开始对话 site so the
# workflow log shows exactly where any remaining text comes from.
def apply_v18_standby_no_text(root):
    try:
        app_path = root / "main/application.cc"
        if app_path.exists():
            app = read(app_path)
            diag("application.cc SetStatus/SetChatMessage (v18 standby)",
                 app, r"(SetStatus|SetChatMessage)")
            app, n = re.subn(
                r"(\w+)->SetStatus\(Lang::Strings::STANDBY\);",
                r'\1->SetStatus(""); \1->SetChatMessage("system", "");'
                r" /* HAJIMI v18 standby no-text */", app)
            app, n_chat = re.subn(
                r'(\w+->SetChatMessage\("[^"]*",\s*)'
                r"Lang::Strings::\w*(?:STANDBY|IDLE|HINT|WAKE)\w*(\s*\);)",
                r'\1""\2 /* HAJIMI v18 standby no-text */', app)
            if n or n_chat:
                write(app_path, app)
            print(f"v18 standby: application.cc status x{n}, "
                  f"chat-hint x{n_chat}")
            if not n and "HAJIMI v18 standby" not in app:
                print("WARNING: v18 standby: no STANDBY status anchor in "
                      "application.cc; standby text may remain (see DIAG)")
        else:
            print("WARNING: v18 standby: main/application.cc not found")

        main_dir = root / "main"
        if not main_dir.exists():
            print("WARNING: v18 standby: main/ not found; sweep skipped")
            return
        # Layer 2: other .cc files (skip our own hajimi_* sources).
        for f in sorted(main_dir.rglob("*.cc")):
            if f.name.startswith("hajimi_") or f.name == "application.cc":
                continue
            text = read(f)
            text, n = re.subn(r"(\w+)->SetStatus\(Lang::Strings::STANDBY\);",
                              r'\1->SetStatus("");'
                              r" /* HAJIMI v18 standby no-text */", text)
            if n:
                write(f, text)
                print(f"v18 standby: {f.relative_to(root)} status x{n}")
        # Layer 3: language sources.
        lang_files = set()
        for pat in ("**/language.json", "**/lang_config.h", "**/*lang*.h",
                    "**/locales/**/*.json"):
            lang_files.update(main_dir.rglob(pat))
        blanked = 0
        for f in sorted(lang_files):
            text = read(f)
            orig = text
            keys = []
            # v21: also blank WAKE_WORD_HINT (template "说「%s」就能唤醒我。"
            # -- the actual on-screen prompt; wake word substituted at
            # runtime, so value sweeps for the wake word never matched)
            # and LISTENING (no status text while listening).
            text, n1 = re.subn(
                r'(("((?:STANDBY|WAKE_WORD_HINT|LISTENING))"\s*:\s*))"[^"]*"',
                lambda m: (keys.append(m.group(3)),
                           m.group(1) + '""')[1], text)
            text, n2 = re.subn(
                r'((?:STANDBY|WAKE_WORD_HINT|LISTENING)\s*=\s*)"[^"]*"',
                r'\1""', text)
            text, n3 = re.subn(
                r'(("([A-Za-z0-9_]+)"\s*:\s*))"[^"]*(?:开始对话|就能唤醒我)[^"]*"',
                lambda m: (keys.append(m.group(3)), m.group(1) + '""')[1],
                text)
            text, n4 = re.subn(r'(\w+\s*=\s*)"[^"]*(?:开始对话|就能唤醒我)[^"]*"',
                               r'\1""', text)
            if text != orig:
                write(f, text)
                blanked += n1 + n2 + n3 + n4
                print(f"v18 standby: {f.relative_to(root)} blanked "
                      f"STANDBY x{n1 + n2}, 开始对话 hint x{n3 + n4} "
                      f"keys={keys}")
        if not lang_files:
            print("WARNING: v18 standby: no language source files found "
                  "(language.json/lang_config.h); STANDBY string itself "
                  "not blanked, call sites above still apply")
        elif not blanked:
            print("v18 standby: language sources found but no STANDBY / "
                  "开始对话 value to blank (already empty or keyed "
                  "differently; call-site blanking still applies)")
        # DIAG: any remaining prompt text anywhere under main/ (v21:
        # 开始对话 and the wake word; our own hajimi_* sources and the
        # hint-filter literals are expected and skipped).
        hits = 0
        for f in sorted(main_dir.rglob("*")):
            if f.suffix not in (".cc", ".h", ".json") or not f.is_file():
                continue
            if f.name.startswith("hajimi_"):
                continue
            for i, line in enumerate(read(f).splitlines(), 1):
                if ("开始对话" in line or "你好哈基米" in line) and hits < 20 \
                        and "HajimiIsHintText" not in line and 'has("' not in line:
                    print(f"  DIAG prompt-text {f.relative_to(root)}:{i}: "
                          f"{line.strip()[:160]}")
                    hits += 1
        print(f"v21 standby: remaining 开始对话/你好哈基米 sites shown x{hits} "
              "(wake-word model in assets/srmodels is untouched)")
    except Exception as e:  # never fail the build over standby text
        print(f"WARNING: v18 standby sweep failed ({e!r}); "
              "standby text may remain, build continues")


apply_v18_standby_no_text(ROOT)


# ------------------------------------------- v21 waiting face + no prompts
# Idle/connecting/listening show the waiting pose (neutral_2) directly,
# so there is no plain-neutral flash before the animator tick; listening
# status text is blanked; the startup wake hint is skipped when its
# template was blanked by the language sweep. Anchors FATAL + DIAG.
def apply_v21_waiting_and_hints(root):
    app_path = root / "main/application.cc"
    if not app_path.exists():
        sys.exit("FATAL v21: main/application.cc not found")
    app = read(app_path)
    diag("application.cc v21 waiting/hint anchors", app,
         r"(SetStatus\(Lang::Strings::LISTENING\)|WAKE_WORD_HINT|"
         r"SetEmotion\(\s*\"neutral\")")
    if "HAJIMI v21 waiting" in app:
        print("v21 waiting/hints: already applied")
        return
    app, n_listen = re.subn(r"(\w+)->SetStatus\(Lang::Strings::LISTENING\);",
                            r'\1->SetStatus(""); /* HAJIMI v21 waiting: no listening text */',
                            app)
    if n_listen == 0:
        sys.exit("FATAL v21: LISTENING status anchor not found; see DIAG above")
    # Every stock display->SetEmotion("neutral") in application.cc is a
    # waiting-state pose (idle/connecting/listening/alert/robot
    # fallback); server emotions go through a variable, untouched.
    app, n_pose = re.subn(r'display->SetEmotion\(\s*"neutral"\);',
                          'display->SetEmotion("neutral_2");  // HAJIMI v21 waiting pose',
                          app)
    print(f"v21 waiting: listening-status x{n_listen}, waiting-pose x{n_pose}")
    if n_pose < 3:
        sys.exit("FATAL v21: neutral pose anchors missing; see DIAG above")
    anchor = "    std::string message = Lang::Strings::WAKE_WORD_HINT;"
    if anchor not in app:
        sys.exit("FATAL v21: WAKE_WORD_HINT anchor not found; see DIAG above")
    app = app.replace(anchor,
                      "    if (std::string(Lang::Strings::WAKE_WORD_HINT).empty())"
                      " return;  // HAJIMI v21 waiting: no wake hint text\n"
                      + anchor, 1)
    write(app_path, app)
    print("application.cc: v21 waiting pose + no prompt text")


apply_v21_waiting_and_hints(ROOT)

# ------------------------------------------- hide top bar wifi/clock (v19)
# User: standby shows ONLY the character -- no WiFi icon, no HH:MM clock
# at the top. WiFi state lives in Settings, time in the Clock app.
# Stock: network/battery/mute are LVGL labels in lcd_display.cc; the
# clock is UpdateStatusBar() strftime("%H:%M") -> SetStatus(time_str).
# Layers, each WARNING-only on missing anchor:
#   1. Hide network_label_/battery_label_/mute_label_ right after creation.
#   2. Blank the HH:MM SetStatus call in display sources.
#   3. DIAG prints the relevant lines so the workflow log shows anchors.
def apply_v20_hide_topbar(root):
    # v19 bug: lcd_display.cc has TWO SetupUI variants (#if/#else) and
    # count=1 hid only the first; the board uses the second, so WiFi
    # stayed. v20 hides top_bar_/status_bar_ containers in ALL
    # variants and fails the build if anchors are missing.
    disp_dir = root / "main/display"
    if not disp_dir.exists():
        sys.exit("FATAL v20 topbar: main/display not found")
    hidden = 0
    for f in sorted(disp_dir.rglob("*.cc")):
        if f.name.startswith("hajimi_"):
            continue
        text = read(f); orig = text
        if "network_label_" in text or "UpdateStatusBar" in text:
            diag(f"{f.name} topbar anchors", text,
                 r"(network_label_|battery_label_|mute_label_|"
                 r"top_bar_|status_bar_|%H:%M|UpdateStatusBar)")
        if "HAJIMI v20 hide topbar" not in text:
            for var in ("top_bar_", "status_bar_", "network_label_",
                        "battery_label_", "mute_label_",
                        "status_label_", "notification_label_"):
                text, n = re.subn(
                    rf"(\b{var}\s*=\s*lv_(?:label|obj)_create\([^;]*;\n)",
                    rf"\1    lv_obj_add_flag({var}, LV_OBJ_FLAG_HIDDEN);"
                    r"  // HAJIMI v20 hide topbar" + "\n", text)
                hidden += n
                if n:
                    print(f"v20 topbar: {f.name} hid {var} x{n}")
        # Clock: blank HH:MM SetStatus in lvgl_display.cc
        text, n = re.subn(
            r"(strftime\([^;]*%H:%M[^;]*;[^}]*?)(SetStatus\()\s*\w+\s*(\);)",
            r'\1\2""\3 /* HAJIMI v20 hide topbar clock */',
            text, flags=re.S)
        if n:
            print(f"v20 topbar: {f.name} blanked HH:MM clock x{n}")
        if text != orig:
            write(f, text)
    print(f"v20 topbar: total hidden anchors x{hidden}")
    if hidden < 4:
        sys.exit(f"FATAL v20 topbar: only {hidden} anchors hidden; "
                 "check DIAG above")


apply_v20_hide_topbar(ROOT)


# ------------------------------------------------------------- CMake check
cmake_path = ROOT / "main/CMakeLists.txt"
cmake = read(cmake_path)
if "esp_http_client" not in cmake:
    if "                        esp_netif\n" not in cmake:
        sys.exit("FATAL: esp_netif PRIV_REQUIRES anchor not found in CMakeLists")
    cmake = cmake.replace("                        esp_netif\n",
                          "                        esp_netif\n"
                          "                        esp_http_client  # HAJIMI v15 weather\n",
                          1)
    write(cmake_path, cmake)
    print("CMakeLists: esp_http_client added to PRIV_REQUIRES")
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
