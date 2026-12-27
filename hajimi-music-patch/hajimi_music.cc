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
    };
    for (const char* f : kFrames) {
        if (strcmp(e, f) == 0) return true;
    }
    return false;
}

struct FrameSet { const char* base; const char* frames[16]; int count; int period_ms; };
const FrameSet kFrameSets[] = {
    // v19 standby: stay on ONE neutral face, only a brief blink every
    // ~4.8s (duplicate entries are skipped, no re-decode). Other neutral
    // variants are different expressions -- cycling them looked like the
    // face kept switching while idle. They stay in assets for other states.
    {"neutral", {"neutral", "neutral", "neutral", "neutral", "neutral", "neutral", "neutral", "neutral", "neutral", "neutral", "neutral", "neutral_blink", "neutral", "neutral", "neutral", "neutral"}, 16, 300},
    {"happy", {"happy", "happy_2", "happy_wave", "happy_wave2", "happy_wave", "happy", "happy_shake", "happy_shake2", "happy_shake", "happy", "happy_2", "happy_wave"}, 12, 260},
    {"laughing", {"laughing", "laughing_2", "laughing_shake", "laughing_3", "laughing_shake", "laughing", "laughing_2", "laughing_shake", "funny", "laughing_3"}, 10, 240},
    {"greeting", {"greeting", "greeting_2", "greeting_wave", "greeting_wave2", "greeting_wave", "greeting_wave2", "greeting_wave", "greeting_2", "greeting", "greeting_3", "greeting", "happy"}, 12, 280},
    {"loving", {"loving", "loving_heart", "loving_heart2", "loving_2", "loving_heart2", "loving_heart", "kissy", "loving_heart", "loving_2", "loving"}, 10, 320},
    {"sad", {"sad", "sad_2", "sad_rain", "sad_rain1", "sad_rain2", "sad_rain1", "sad", "sad_2", "melancholy", "melancholy1", "melancholy2", "melancholy1"}, 12, 380},
    {"crying", {"crying", "crying_2", "sad_rain1", "sad_rain2", "crying_3", "crying_2", "sad_rain1", "crying", "crying_3", "sad"}, 10, 320},
    {"melancholy", {"melancholy", "melancholy_3", "melancholy1", "melancholy2", "melancholy1", "melancholy", "melancholy_3", "sad", "melancholy1", "melancholy2"}, 10, 450},
    {"relaxed", {"relaxed", "relaxed_2", "relaxed_note1", "relaxed_note2", "relaxed_note1", "delicious", "relaxed_note2", "relaxed_2", "relaxed", "relaxed_note1"}, 10, 360},
    {"sleepy", {"sleepy", "sleepy_2", "sleepy_zzz", "sleepy_zzz2", "sleepy_zzz", "sleepy", "sleepy_2", "sleepy_zzz", "sleepy_zzz2", "relaxed"}, 10, 500},
    {"thinking", {"thinking", "thinking_2", "thinking_tilt", "thinking_3", "thinking_tilt", "confused", "thinking_2", "thinking", "thinking_3", "thinking_tilt"}, 10, 380},
    {"surprised", {"surprised", "surprised_2", "shocked", "surprised_3", "surprised", "surprised_2", "happy", "surprised_3"}, 8, 280},
    {"shocked", {"shocked", "shocked_2", "surprised", "shocked_3", "shocked", "shocked_2", "confused", "shocked_3"}, 8, 260},
    {"angry", {"angry", "angry_2", "angry_3", "angry_2", "angry", "confused", "angry_3", "angry_2"}, 8, 300},
    {"funny", {"funny", "funny_2", "silly", "funny_3", "funny", "winking", "funny_2", "funny_3"}, 8, 280},
    {"silly", {"silly", "silly_2", "funny", "silly_3", "silly", "winking", "silly_2", "silly_3"}, 8, 280},
    {"cool", {"cool", "cool_2", "winking", "cool_3", "cool", "confident", "cool_2", "cool_3"}, 8, 340},
    {"confident", {"confident", "confident_2", "cool", "confident_3", "confident", "happy", "confident_2", "confident_3"}, 8, 340},
    {"embarrassed", {"embarrassed", "embarrassed_2", "kissy", "embarrassed_3", "embarrassed", "winking", "embarrassed_2", "embarrassed_3"}, 8, 320},
    {"kissy", {"kissy", "kissy_2", "loving", "kissy_3", "kissy", "winking", "kissy_2", "loving_heart"}, 8, 300},
    {"delicious", {"delicious", "delicious_2", "relaxed", "delicious_3", "delicious", "happy", "delicious_2", "delicious_3"}, 8, 320},
    {"confused", {"confused", "confused_2", "thinking", "confused_3", "confused", "surprised", "confused_2", "confused_3"}, 8, 360},
    {"winking", {"winking", "winking_2", "happy", "winking_3", "winking", "neutral", "winking_2", "winking_3"}, 8, 300},
};

void AnimatorTask(void*) {
    // v20 waiting animation: idle = calm waiting face (same neutral,
    // blink ~every 4.8s, gentle tilt every ~14s), NOT cycling
    // expressions. After 5 min idle -> sleepy/bored slow animation.
    // Listening/speaking/other states keep their expression sets at a
    // slower, smoother pace. 50 expressions / 87 frames retained.
    int idx = 0;
    char current[24] = "";
    char last_applied[24] = "";
    int64_t idle_since = esp_timer_get_time() / 1000;
    int64_t wait_step = 0;
    auto apply = [&](const char* frame) {
        if (strcmp(frame, last_applied) == 0) return;
        auto* display = Board::GetInstance().GetDisplay();
        if (!display) return;
        strncpy(last_applied, frame, sizeof(last_applied) - 1);
        last_applied[sizeof(last_applied) - 1] = '\0';
        g_applying_frame = true;
        display->SetEmotion(frame);
        g_applying_frame = false;
    };
    while (true) {
        char base[24];
        strncpy(base, g_base_emotion, sizeof(base) - 1);
        base[sizeof(base) - 1] = '\0';
        bool base_new = g_base_changed || strcmp(base, current) != 0;
        if (base_new) {
            strncpy(current, base, sizeof(current) - 1);
            current[sizeof(current) - 1] = '\0';
            g_base_changed = false;
            idx = 0;
            strncpy(last_applied, current, sizeof(last_applied) - 1);
            last_applied[sizeof(last_applied) - 1] = '\0';
        }
        if (IsGameActive() || IsAppsActive()) {
            idle_since = esp_timer_get_time() / 1000;
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }
        auto state = Application::GetInstance().GetDeviceState();
        bool idle = state == kDeviceStateIdle ||
                    state == kDeviceStateStarting;
        int64_t now = esp_timer_get_time() / 1000;
        if (!idle) {
            idle_since = now;
            wait_step = 0;
            const FrameSet* set = nullptr;
            for (const auto& s : kFrameSets) {
                if (strcmp(s.base, current) == 0) { set = &s; break; }
            }
            if (!set) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
            // Smoother: 1.6x slower than v18/v19 cycling.
            vTaskDelay(pdMS_TO_TICKS(set->period_ms * 8 / 5));
            if (g_base_changed) continue;
            idx = (idx + 1) % set->count;
            apply(set->frames[idx]);
            continue;
        }
        // Idle waiting: 120ms tick, frame changes are rare and gentle.
        vTaskDelay(pdMS_TO_TICKS(120));
        if (g_base_changed) { idle_since = now; wait_step = 0; continue; }
        ++wait_step;
        int64_t idle_ms = now - idle_since;
        if (idle_ms >= 5 * 60 * 1000) {
            // Resting/bored after 5 minutes: slow sleepy loop.
            static const char* const kRest[] = {
                "sleepy", "sleepy", "sleepy_2", "sleepy",
                "sleepy_zzz", "sleepy_zzz", "sleepy_zzz2", "sleepy"};
            apply(kRest[(wait_step / 25) % 8]);  // ~3s per frame
        } else if (wait_step % 40 == 39) {
            apply("neutral_blink");              // blink ~every 4.8s
        } else if (wait_step % 120 == 60) {
            apply("neutral_tilt");               // gentle tilt ~14s
        } else if (wait_step % 120 == 68) {
            apply("neutral");
        } else if (wait_step % 40 == 0) {
            apply("neutral");
        }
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

    // Let the model's spoken reply finish before music starts.
    for (int i = 0; i < 35 && !g_stop; i++) vTaskDelay(pdMS_TO_TICKS(100));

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
        SetDisplay("播放中", "relaxed", info->name.c_str());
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
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
        }
    } else {
        SetDisplay(nullptr, "neutral", nullptr);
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
