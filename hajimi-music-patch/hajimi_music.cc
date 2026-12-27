// Project HAJIMI local song playback.
// Song slot: assets partition + 0x400000 (Flash 0xC00000), format:
//   "HAJIMI1" (7) + uint32 LE mp3_len + uint32 LE crc32(mp3) +
//   uint16 LE name_len + name (UTF-8) + MP3 (mono 24kHz 64kbps)
// The song is flashed locally; it is never part of the firmware build.
#include "hajimi_music.h"
#include "hajimi_game.h"  // v14 game gating
#include "hajimi_apps.h"  // v15 apps gating

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include <esp_log.h>
#include <esp_partition.h>
#include <esp_timer.h>
#include <esp_rom_crc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"   // Application::GetInstance().GetAudioService()
#include "board.h"         // Board::GetInstance().GetDisplay()  [VERIFY include path]
#include "display.h"       // Display::SetStatus/SetEmotion/SetChatMessage [VERIFY]
#include "mcp_server.h"    // McpServer::AddTool

extern "C" {
#include <esp_audio_dec_default.h>
#include <esp_audio_simple_dec.h>
#include <esp_audio_simple_dec_default.h>
}

#define TAG "HajimiMusic"

namespace hajimi {

void SetWaitingHeadAngle(int angle_tenths);
void SetTransitionMs(int ms);
void SetCharacterMotion(int dy, int scale_permille, int angle_tenths);

namespace {

constexpr size_t kSongSlotOffset = 0x400000;      // inside assets partition
constexpr size_t kSongSlotCapacity = 0x300000;    // 3MB
constexpr int kPcmChunkSamples = 1440;            // 60ms @ 24kHz mono

std::atomic<bool> g_playing{false};
volatile bool g_stop = false;
TaskHandle_t g_task = nullptr;
std::string g_song_name;

uint32_t ReadLe32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

struct SongInfo {
    const esp_partition_t* part = nullptr;
    uint32_t mp3_len = 0;
    uint32_t crc = 0;
    size_t mp3_offset = 0;  // relative to assets partition start
    std::string name;
};

bool ReadSongInfo(SongInfo* info, std::string* err) {
    info->part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                          ESP_PARTITION_SUBTYPE_ANY, "assets");
    if (!info->part) { *err = "assets partition not found"; return false; }
    if (info->part->size < kSongSlotOffset + 17) {
        *err = "assets partition too small for song slot"; return false;
    }
    uint8_t hdr[17];
    if (esp_partition_read(info->part, kSongSlotOffset, hdr, sizeof(hdr)) != ESP_OK) {
        *err = "song header read failed"; return false;
    }
    if (memcmp(hdr, "HAJIMI1", 7) != 0) { *err = "no song installed"; return false; }
    info->mp3_len = ReadLe32(hdr + 7);
    info->crc = ReadLe32(hdr + 11);
    uint16_t name_len = hdr[15] | (hdr[16] << 8);
    if (info->mp3_len == 0 || info->mp3_len > kSongSlotCapacity ||
        name_len > 128) {
        *err = "song header invalid"; return false;
    }
    std::vector<char> name(name_len + 1, 0);
    if (name_len > 0 &&
        esp_partition_read(info->part, kSongSlotOffset + 17, name.data(),
                           name_len) != ESP_OK) {
        *err = "song name read failed"; return false;
    }
    info->name = name.data();
    info->mp3_offset = kSongSlotOffset + 17 + name_len;
    if (info->mp3_offset + info->mp3_len >
        kSongSlotOffset + kSongSlotCapacity + 17 + 128) {
        *err = "song exceeds slot"; return false;
    }
    return true;
}

bool VerifyCrc(const SongInfo& info) {
    std::vector<uint8_t> buf(8192);
    uint32_t crc = 0;
    uint32_t done = 0;
    while (done < info.mp3_len) {
        size_t n = std::min<size_t>(buf.size(), info.mp3_len - done);
        if (esp_partition_read(info.part, info.mp3_offset + done, buf.data(), n) !=
            ESP_OK) return false;
        crc = esp_rom_crc32_le(crc, buf.data(), n);
        done += n;
    }
    return crc == info.crc;
}

void SetDisplay(const char* status, const char* emotion, const char* chat) {
    auto* display = Board::GetInstance().GetDisplay();
    if (!display) return;
    if (status) display->SetStatus(status);
    if (emotion) display->SetEmotion(emotion);
    if (chat) display->SetChatMessage("assistant", chat);
}

// ---- v18 high-frame emotion animator (87 frames, 23 states) -------------
// Base emotion last set by server/stock (via OnServerEmotion) and the
// extra frames to cycle through. Frame list: hajimi-gpt-v18/frame-list.txt
// (87 unique frames = 45 existing + 42 new <state>_2/_3...; melancholy_3
// because melancholy1/melancholy2 already exist). EVERY name below must
// exist in the assets index.json: SetEmotion falls back to neutral for a
// missing frame, which would look like flicker to neutral mid-cycle.
// Sequences are 8-16 steps (repeated entries = dwell / blink rhythm);
// periods 240-500ms, neutral 300ms with one blink per 4.8s cycle.
std::atomic<bool> g_animator_started{false};
std::atomic<bool> g_applying_frame{false};  // suppress self-notification
char g_base_emotion[24] = "neutral";
volatile bool g_base_changed = false;

bool IsFrameName(const char* e) {
    if (!e) return false;
    static const char* const kFrames[] = {
        "neutral_blink", "neutral_tilt", "neutral_tilt2", "neutral_2",
        "neutral_3", "neutral_4", "neutral_5", "happy_wave",
        "happy_wave2", "happy_shake", "happy_shake2", "happy_2",
        "laughing_shake", "laughing_2", "laughing_3", "greeting_wave",
        "greeting_wave2", "greeting_2", "greeting_3", "loving_heart",
        "loving_heart2", "loving_2", "sad_rain", "sad_rain1",
        "sad_rain2", "sad_2", "crying_2", "crying_3",
        "melancholy1", "melancholy2", "melancholy_3", "relaxed_note1",
        "relaxed_note2", "relaxed_2", "sleepy_zzz", "sleepy_zzz2",
        "sleepy_2", "thinking_tilt", "thinking_2", "thinking_3",
        "surprised_2", "surprised_3", "shocked_2", "shocked_3",
        "angry_2", "angry_3", "funny_2", "funny_3",
        "silly_2", "silly_3", "cool_2", "cool_3",
        "confident_2", "confident_3", "embarrassed_2", "embarrassed_3",
        "kissy_2", "kissy_3", "delicious_2", "delicious_3",
        "confused_2", "confused_3", "winking_2", "winking_3",
        "waiting_1", "waiting_2", "waiting_3",
    };
    for (const char* f : kFrames) {
        if (strcmp(e, f) == 0) return true;
    }
    return false;
}

struct FrameSet { const char* base; const char* frames[16]; int count; int period_ms; };
// v21 speaking/music sets: same-family frames ONLY (no cross-emotion
// jumps such as happy->funny), period >=900ms per step. All 50 server
// emotions / 87 asset frames are retained; idle/listening do not use
// these sets at all (single waiting animation in AnimatorTask).
const FrameSet kFrameSets[] = {
    // v26: speaking emotion is held, not cycled fast. Each set is
    // mostly the matching emotion face with one gentle variant,
    // 1600ms per step; neutral/no-emotion stays calm with a blink.
    {"neutral", {"neutral_2", "neutral_2", "neutral_2", "neutral_blink"}, 4, 1600},
    {"happy", {"happy", "happy", "happy_2", "happy"}, 4, 1600},
    {"laughing", {"laughing", "laughing", "laughing_2", "laughing"}, 4, 1600},
    {"greeting", {"greeting_wave", "greeting_wave", "greeting_2", "greeting_wave"}, 4, 1600},
    {"loving", {"loving", "loving", "loving_2", "loving"}, 4, 1600},
    {"sad", {"sad", "sad", "sad_2", "sad"}, 4, 1700},
    {"crying", {"crying", "crying", "crying_2", "crying"}, 4, 1700},
    {"melancholy", {"melancholy", "melancholy", "melancholy_3", "melancholy"}, 4, 1700},
    {"relaxed", {"neutral_2", "neutral_2", "neutral_blink", "neutral_2"}, 4, 1600},
    {"sleepy", {"sleepy", "sleepy", "sleepy_2", "sleepy"}, 4, 1700},
    {"thinking", {"thinking", "thinking", "thinking_2", "thinking"}, 4, 1600},
    {"surprised", {"surprised", "surprised", "surprised_2", "surprised"}, 4, 1600},
    {"shocked", {"shocked", "shocked", "shocked_2", "shocked"}, 4, 1600},
    {"angry", {"angry", "angry", "angry_2", "angry"}, 4, 1600},
    {"funny", {"funny", "funny", "funny_2", "funny"}, 4, 1600},
    {"silly", {"silly", "silly", "silly_2", "silly"}, 4, 1600},
    {"cool", {"cool", "cool", "cool_2", "cool"}, 4, 1600},
    {"confident", {"confident", "confident", "confident_2", "confident"}, 4, 1600},
    {"embarrassed", {"embarrassed", "embarrassed", "embarrassed_2", "embarrassed"}, 4, 1600},
    {"kissy", {"kissy", "kissy", "kissy_2", "kissy"}, 4, 1600},
    {"delicious", {"delicious", "delicious", "delicious_2", "delicious"}, 4, 1600},
    {"confused", {"confused", "confused", "confused_2", "confused"}, 4, 1600},
    {"winking", {"winking", "winking", "winking_2", "winking"}, 4, 1600},
};

// v25 state-separated animator (single animator; apps animator OFF).
// Frame slots repurposed in assets-v25 (same 90 names, new poses):
//   waiting_1 = hands crossed, waiting_2 = left hand on head,
//   waiting_3 = right hand on head, neutral_tilt = hand to ear
//   (listening), neutral_tilt2/neutral_3/neutral_4 = blink of
//   crossed/left/right, neutral_5 = ear-pose blink,
//   greeting_2 = greeting blink, greeting_3 = nod (ear blink, bowed),
//   relaxed_2/relaxed_note2 = guitar + headphones (music only).
// Waiting: 5 poses facing the user, ~30s each, blink every ~4.6s.
// Listening: hand-to-ear held, blink only; on listening->speaking a
// nod+blink plays first. Speaking: server emotion same-family set.
// Music: guitar+headphones frames only. Rest after 5 min idle.
struct PoseStep { const char* pose; const char* blink; };
const PoseStep kWaitPoses[] = {
    {"waiting_1", "neutral_tilt2"},     // hands crossed
    {"greeting_wave", "greeting_2"},    // greeting
    {"waiting_2", "neutral_3"},         // left hand on head
    {"waiting_3", "neutral_4"},         // right hand on head
    {"neutral_2", "neutral_blink"},     // both hands on cheeks
};
constexpr int kWaitPoseCount =
    static_cast<int>(sizeof(kWaitPoses) / sizeof(kWaitPoses[0]));
constexpr int64_t kWaitPoseMs = 30000;
constexpr int64_t kBlinkEveryMs = 4600;
constexpr int64_t kBlinkMs = 400;  // v26: 0.35-0.45s blink

struct TimedFrame { const char* frame; int ms; };
// v26 sleep: ~6 min no interaction -> drowsy (yawn / rub eyes,
// slow); ~7 min -> fully asleep, hands down, head bowed, eyes
// closed, ZZZ floating top-right, and she stays asleep (no
// self-waking cycle). Wake word / any interaction changes device
// state or opens apps, which resets idle_since below; listening,
// speaking, music, menu, game and metronome never fall asleep
// mid-activity because those modes return before this check and
// keep resetting the idle timer.
const TimedFrame kDrowsyCycle[] = {
    {"sleepy", 4000}, {"sleepy_2", 4000},
};
constexpr int kDrowsyCycleCount =
    static_cast<int>(sizeof(kDrowsyCycle) / sizeof(kDrowsyCycle[0]));
const TimedFrame kSleepCycle[] = {
    {"sleepy_zzz", 2800}, {"sleepy_zzz2", 2800},
};
constexpr int kSleepCycleCount =
    static_cast<int>(sizeof(kSleepCycle) / sizeof(kSleepCycle[0]));
constexpr int64_t kDrowsyAfterIdleMs = 360000;  // ~6 minutes
constexpr int64_t kSleepAfterIdleMs = 420000;   // ~7 minutes

const char* FrameAt(const TimedFrame* cycle, int count, int64_t elapsed_ms) {
    int64_t total = 0;
    for (int i = 0; i < count; ++i) total += cycle[i].ms;
    int64_t t = total > 0 ? elapsed_ms % total : 0;
    for (int i = 0; i < count; ++i) {
        if (t < cycle[i].ms) return cycle[i].frame;
        t -= cycle[i].ms;
    }
    return cycle[0].frame;
}

void AnimatorTask(void*) {
    int idx = 0;
    char current[24] = "";
    char last_applied[24] = "";

    int64_t idle_since = esp_timer_get_time() / 1000;
    int64_t wait_since = idle_since;
    int64_t speak_next = 0;
    int64_t transition_start = -100000;
    int64_t transition_ms = 1050;
    int64_t nod_until = 0;   // nod+blink after listening ends
    bool was_listening = false;

    // 0 waiting, 1 rest, 2 speaking, 3 apps/game, 4 listening, 5 music
    int prev_mode = -1;

    auto apply = [&](const char* frame) {
        if (strcmp(frame, last_applied) == 0) return;
        auto* display = Board::GetInstance().GetDisplay();
        if (!display) return;
        // v26 slow soft transitions: blink fast, waiting poses
        // slowest, emotion/state in between.
        {
            auto has = [&](const char* k) {
                return strstr(frame, k) != nullptr;
            };
            int fade_ms = 1050;
            if (has("blink") || strcmp(frame, "neutral_3") == 0 ||
                strcmp(frame, "neutral_4") == 0 ||
                strcmp(frame, "neutral_5") == 0 ||
                strcmp(frame, "greeting_2") == 0 ||
                strcmp(frame, "neutral_tilt2") == 0)
                fade_ms = 200;
            else if (has("waiting_") || has("sleepy_zzz"))
                fade_ms = 1800;
            else if (has("greeting_wave") ||
                     strcmp(frame, "neutral_2") == 0 ||
                     strcmp(frame, "neutral_tilt") == 0)
                fade_ms = 1500;
            SetTransitionMs(fade_ms > 200 ? 200 : fade_ms);
            // Motion interpolation runs the full slow duration
            // (dip/tilt/scale, ease in-out); the bitmap itself
            // switches near the motion peak with <=0.2s fade.
            transition_start = esp_timer_get_time() / 1000;
            transition_ms = fade_ms;
        }
        strncpy(last_applied, frame, sizeof(last_applied) - 1);
        last_applied[sizeof(last_applied) - 1] = '\0';
        g_applying_frame = true;
        display->SetEmotion(frame);
        g_applying_frame = false;
    };

    auto blink_frame = [&](const char* pose, const char* blink,
                           int64_t since) {
        const int64_t t = (esp_timer_get_time() / 1000 - since) %
                          kBlinkEveryMs;
        return t >= kBlinkEveryMs - kBlinkMs ? blink : pose;
    };

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(66));  // v26: 15fps animation
        const int64_t now = esp_timer_get_time() / 1000;

        char base[24];
        strncpy(base, g_base_emotion, sizeof(base) - 1);
        base[sizeof(base) - 1] = '\0';
        if (g_base_changed || strcmp(base, current) != 0) {
            strncpy(current, base, sizeof(current) - 1);
            current[sizeof(current) - 1] = '\0';
            g_base_changed = false;
            idx = 0;
            speak_next = 0;
        }

        if (IsGameActive() || IsAppsActive()) {
            idle_since = now;
            wait_since = now;
            prev_mode = 3;
            was_listening = false;
            continue;
        }

        const auto state = Application::GetInstance().GetDeviceState();
        const bool idle = state == kDeviceStateIdle ||
                          state == kDeviceStateStarting;
        const bool listening = state == kDeviceStateListening;
        const bool speaking = state == kDeviceStateSpeaking ||
                              state == kDeviceStateNotifying;
        const bool music = g_playing.load();

        if (!idle || music) idle_since = now;

        // v26 continuous motion at 15fps: slow small breathing,
        // gentle head sway, speaking bob, sleep settle. Values are
        // interpolated here every ~66ms, not stored bitmaps.
        {
            const double t = now / 1000.0;
            const double breath = sin(t * 6.2831853 / 3.6);
            int dy = (int)lround(breath * 1.0);
            int scale = 1000 + (int)lround((breath * 0.5 + 0.5) * 10);
            int angle = (int)lround(sin(t * 6.2831853 / 5.2) * 6);
            if (speaking) {
                dy += (int)lround(sin(t * 6.2831853 / 0.9) * 1.0);
                angle = (int)lround(sin(t * 6.2831853 / 2.6) * 8);
            } else if (idle && now - idle_since >= kSleepAfterIdleMs) {
                dy = 2 + (int)lround(breath * 0.6);
                angle = 10;
            } else if (listening) {
                angle = 6 + (int)lround(sin(t * 6.2831853 / 4.4) * 3);
            }
            // Transition motion: sink + shrink + tilt through
            // the change, ease in-out, no ghost overlap.
            {
                const int64_t elapsed = now - transition_start;
                if (elapsed >= 0 && elapsed < transition_ms) {
                    const double u = (double)elapsed / transition_ms;
                    const double e = sin(u * 3.14159265);
                    dy += (int)lround(e * 3);
                    scale -= (int)lround(e * 14);
                    angle += (int)lround(sin(u * 6.2831853) * 7);
                }
            }
            if (!IsGameActive() && !IsAppsActive())
                SetCharacterMotion(dy, scale, angle);
        }

        // He finished talking: nod + blink before she speaks.
        if (was_listening && !listening && speaking)
            nod_until = now + 650;
        was_listening = listening;

        if (now < nod_until && speaking) {
            // bowed blink, then eyes-open ear pose, then speaking set
            apply(now < nod_until - 300 ? "greeting_3" : "neutral_tilt");
            prev_mode = 2;
            continue;
        }

        // Music: guitar + headphones frames only, slow sway.
        if (music && !speaking) {
            if (prev_mode != 5) { idx = 0; speak_next = 0; }
            prev_mode = 5;
            if (now < speak_next) continue;
            static const char* const kMusic[] = {
                "relaxed_2", "relaxed_note2", "relaxed_2", "relaxed_note2"};
            apply(kMusic[idx % 4]);
            idx = (idx + 1) % 4;
            speak_next = now + 1400;
            continue;
        }

        // Speaking: animation follows the server emotion family.
        if (speaking) {
            if (prev_mode != 2) { idx = 0; speak_next = 0; }
            prev_mode = 2;
            const FrameSet* set = nullptr;
            for (const auto& fs : kFrameSets) {
                if (strcmp(fs.base, current) == 0) { set = &fs; break; }
            }
            if (!set) {  // unknown emotion: calm neutral, no guitar/phones
                apply(blink_frame("neutral_2", "neutral_blink", wait_since));
                continue;
            }
            if (now < speak_next) continue;
            apply(set->frames[idx % set->count]);
            idx = (idx + 1) % set->count;
            speak_next = now + set->period_ms;
            continue;
        }

        // Listening: hand to ear, held; blink only, no pose rotation.
        if (listening) {
            if (prev_mode != 4) wait_since = now;
            prev_mode = 4;
            apply(blink_frame("neutral_tilt", "neutral_5", wait_since));
            continue;
        }

        // Drowsy at ~6 min idle, fully asleep from ~7 min, held
        // until interaction (state change / apps) resets idle.
        if (idle && now - idle_since >= kDrowsyAfterIdleMs) {
            if (prev_mode != 1) wait_since = now;
            prev_mode = 1;
            if (now - idle_since >= kSleepAfterIdleMs) {
                apply(FrameAt(kSleepCycle, kSleepCycleCount,
                              now - wait_since));
            } else {
                apply(FrameAt(kDrowsyCycle, kDrowsyCycleCount,
                              now - wait_since));
            }
            continue;
        }

        // Waiting: 5 poses facing the user, ~30s each, slow blink.
        if (prev_mode != 0) wait_since = now;
        prev_mode = 0;
        const int64_t elapsed = now - wait_since;
        const PoseStep& step =
            kWaitPoses[(elapsed / kWaitPoseMs) % kWaitPoseCount];
        apply(blink_frame(step.pose, step.blink, wait_since));
    }
}

void StartAnimatorOnce() {
    if (g_animator_started.exchange(true)) return;
    // Small stack: only SetEmotion calls.
    xTaskCreate(AnimatorTask, "hajimi_emotion", 4096, nullptr, 2, nullptr);
}

void PlaybackTask(void* arg) {
    SongInfo* info = static_cast<SongInfo*>(arg);
    g_playing = true;

    // v26: wait until the spoken reply has completely finished,
    // then a clear gap, before any music PCM is queued. The old
    // fixed 3.5s wait overlapped longer replies. Poll device
    // state; require 900ms continuously not speaking/notifying
    // (and at least 1s total), cap 120s so a stuck state cannot
    // wedge playback forever.
    {
        int64_t waited_ms = 0;
        int64_t quiet_ms = 0;
        while (!g_stop && waited_ms < 120000) {
            const auto state =
                Application::GetInstance().GetDeviceState();
            const bool talking =
                state == kDeviceStateSpeaking ||
                state == kDeviceStateNotifying;
            quiet_ms = talking ? 0 : quiet_ms + 100;
            if (waited_ms >= 1000 && quiet_ms >= 900) break;
            vTaskDelay(pdMS_TO_TICKS(100));
            waited_ms += 100;
        }
        if (g_stop) {
            g_playing = false;
            g_task = nullptr;
            delete info;
            vTaskDelete(nullptr);
            return;
        }
    }

    static std::atomic<bool> decoders_registered{false};
    if (!decoders_registered.exchange(true)) {
        esp_audio_dec_register_default();
        esp_audio_simple_dec_register_default();
    }

    esp_audio_simple_dec_cfg_t cfg = {};
    cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    esp_audio_simple_dec_handle_t dec = nullptr;
    if (esp_audio_simple_dec_open(&cfg, &dec) != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "mp3 decoder open failed");
        SetDisplay(nullptr, "sad", "解码器打不开");
        goto done;
    }

    {
        SetDisplay("播放中", "relaxed_2", info->name.c_str());
        OnServerEmotion("relaxed");  // animator cycles relaxed frames (v13)
        auto& audio = Application::GetInstance().GetAudioService();

        std::vector<uint8_t> in(4096);
        uint32_t out_cap = 8192;
        std::vector<uint8_t> out(out_cap);
        std::vector<int16_t> pcm;
        pcm.reserve(kPcmChunkSamples * 2);
        uint32_t read_done = 0;
        int64_t last_emotion_ms = 0;
        bool flip = false;
        bool info_checked = false;

        auto flush_pcm = [&](bool force) -> bool {
            while ((int)pcm.size() >= kPcmChunkSamples ||
                   (force && !pcm.empty())) {
                size_t n = std::min<size_t>(pcm.size(), kPcmChunkSamples);
                std::vector<int16_t> chunk(pcm.begin(), pcm.begin() + n);
                for (auto& v : chunk) v = (int16_t)(v * 0.6f);  // leave headroom for voice stop
                pcm.erase(pcm.begin(), pcm.begin() + n);
                // Added by patch.py: blocks while playback queue is full
                // (backpressure), returns false when stop requested.
                if (!audio.PushPcmToPlaybackQueue(std::move(chunk), &g_stop)) {
                    return false;
                }
            }
            return true;
        };

        while (!g_stop) {
            bool eos = read_done >= info->mp3_len;
            size_t want = eos ? 0 : std::min<size_t>(in.size(),
                                                     info->mp3_len - read_done);
            if (want > 0) {
                if (esp_partition_read(info->part, info->mp3_offset + read_done,
                                       in.data(), want) != ESP_OK) break;
                read_done += want;
            }
            esp_audio_simple_dec_raw_t raw = {};
            raw.buffer = in.data();
            raw.len = (uint32_t)want;
            raw.eos = eos;
            if (eos && want == 0) {
                // One final flush call, then finish.
                esp_audio_simple_dec_out_t frame = {};
                frame.buffer = out.data();
                frame.len = out_cap;
                esp_audio_simple_dec_process(dec, &raw, &frame);
                if (frame.decoded_size > 0) {
                    auto* s = reinterpret_cast<int16_t*>(frame.buffer);
                    pcm.insert(pcm.end(), s, s + frame.decoded_size / 2);
                }
                flush_pcm(true);
                break;
            }
            while (raw.len > 0 && !g_stop) {
                esp_audio_simple_dec_out_t frame = {};
                frame.buffer = out.data();
                frame.len = out_cap;
                esp_audio_err_t e = esp_audio_simple_dec_process(dec, &raw, &frame);
                if (e == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                    out_cap = frame.needed_size;
                    out.resize(out_cap);
                    continue;
                }
                if (e != ESP_AUDIO_ERR_OK) break;  // resync on next chunk
                if (!info_checked && frame.decoded_size > 0) {
                    info_checked = true;
                    esp_audio_simple_dec_info_t di = {};
                    if (esp_audio_simple_dec_get_info(dec, &di) == ESP_AUDIO_ERR_OK) {
                        ESP_LOGI(TAG, "mp3 %lu Hz %u ch %u bit",
                                 (unsigned long)di.sample_rate, di.channel,
                                 di.bits_per_sample);
                        if (di.sample_rate != 24000 || di.channel != 1) {
                            ESP_LOGW(TAG, "expected mono 24kHz; pitch/speed may differ");
                        }
                    }
                }
                if (frame.decoded_size > 0) {
                    auto* s = reinterpret_cast<int16_t*>(frame.buffer);
                    pcm.insert(pcm.end(), s, s + frame.decoded_size / 2);
                    if (!flush_pcm(false)) goto stop;
                }
                if (raw.consumed == 0 && frame.decoded_size == 0) break;
                raw.buffer += raw.consumed;
                raw.len -= raw.consumed;
            }
            // v13: emotion frames are cycled by AnimatorTask, not here.
            (void)last_emotion_ms; (void)flip;
        }
    stop:
        esp_audio_simple_dec_close(dec);
    }

done:
    // v13: do not leave 播放中/歌名 (or any residual chat text) on the
    // home page. Only clear status/chat when idle, so an ongoing
    // 聆听中/说话中 conversation display is never erased.
    OnServerEmotion("neutral");
    if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
        auto* display = Board::GetInstance().GetDisplay();
        if (display) {
            display->SetStatus("");  // v18: standby shows no status text
            display->SetEmotion("neutral_2");  // v21 waiting pose
            display->SetChatMessage("system", "");
        }
    } else {
        SetDisplay(nullptr, "neutral_2", nullptr);
    }
    g_playing = false;
    g_task = nullptr;
    delete info;
    vTaskDelete(nullptr);
}

}  // namespace

bool PlayLocalSong(std::string* msg) {
    if (IsGameActive() || IsAppsActive()) { *msg = "game/app active"; return false; }  // v14/v15
    if (g_playing) { *msg = "already playing"; return true; }
    auto* info = new SongInfo();
    std::string err;
    if (!ReadSongInfo(info, &err)) { *msg = err; delete info; return false; }
    if (!VerifyCrc(*info)) { *msg = "song crc mismatch"; delete info; return false; }
    g_song_name = info->name;
    g_stop = false;
    // 12KB stack: MP3 decode + partition reads. [VERIFY stack high-water]
    if (xTaskCreate(PlaybackTask, "hajimi_music", 12288, info, 4, &g_task) != pdPASS) {
        *msg = "task create failed"; delete info; return false;
    }
    *msg = "playing " + g_song_name;
    return true;
}

void StopLocalSong() {
    if (!g_playing) return;
    g_stop = true;
    // Clear already-queued PCM so the song stops now, not seconds later.
    Application::GetInstance().GetAudioService().ResetDecoder();
}
bool IsLocalSongPlaying() { return g_playing.load(); }

void OnServerEmotion(const char* emotion) {
    if (IsGameActive() || IsAppsActive()) return;  // v14/v15 animator paused
    if (!emotion || g_applying_frame.load() || IsFrameName(emotion)) return;
    if (strcmp(g_base_emotion, emotion) == 0) return;
    strncpy(g_base_emotion, emotion, sizeof(g_base_emotion) - 1);
    g_base_emotion[sizeof(g_base_emotion) - 1] = '\0';
    g_base_changed = true;
    StartAnimatorOnce();
}

void RegisterMusicTools() {
    StartAnimatorOnce();  // v13 emotion animator, even before first song
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool("self.music.play_local",
        "播放设备里预装的本地歌曲《陈奕迅 - 圣诞结》。对话优先：只有用户明确要求放歌、播放音乐、听歌时才调用；"
        "开启对话、打招呼、唤醒、闲聊时绝对不要自动调用，不要一开口就放音乐。不要说没有音乐功能。",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            std::string msg;
            bool ok = PlayLocalSong(&msg);
            return ok ? ReturnValue(msg) : ReturnValue(std::string("failed: ") + msg);
        });
    mcp.AddTool("self.music.stop_local",
        "停止播放本地歌曲。用户要求停歌、别放了、关掉音乐时调用。",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            StopLocalSong();
            return true;
        });
}

}  // namespace hajimi
