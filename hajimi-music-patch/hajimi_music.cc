// Project HAJIMI local song playback.
// Song slot: assets partition + 0x400000 (Flash 0xC00000), format:
//   "HAJIMI1" (7) + uint32 LE mp3_len + uint32 LE crc32(mp3) +
//   uint16 LE name_len + name (UTF-8) + MP3 (mono 24kHz 64kbps)
// The song is flashed locally; it is never part of the firmware build.
#include "hajimi_music.h"
#include "hajimi_game.h"  // v14 game gating
#include "hajimi_apps.h"  // v15 apps gating
#include "hajimi_presence.h"  // v41 LD2410D presence on GPIO8

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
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

// ---- emotion animator: v37 full set, 60 expressions / 166 frames ----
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
// v40 perf: set when code outside the animator paints a frame over
// ours; the animator then repaints its current frame exactly once
// (replaces v39's blind 2s periodic SetEmotion refresh).
std::atomic<bool> g_external_frame_dirty{false};
char g_base_emotion[24] = "neutral";
volatile bool g_base_changed = false;

// ---- v36 self-awareness snapshot ------------------------------------
// Written by AnimatorTask (plain assignments only, no animation logic
// change) and read by the self.screen.get_state MCP tool, so she can
// say what she is actually doing on screen right now.
// Mode: 0 waiting, 1 rest/sleep, 2 speaking, 3 app/game, 4 listening,
// 5 music, 6 self-chosen emotion (self.face.set_emotion override).
std::atomic<int> g_snap_mode{0};
std::atomic<int> g_snap_idle_s{0};
const char* volatile g_snap_pose = "双手交叉安静待机，慢慢眨眼";
char g_snap_emotion[24] = "neutral";
// self.face.set_emotion override: shown while idle for a few seconds,
// then falls back to the normal waiting/rest animation. While she is
// speaking the server emotion label wins; the override expiry is
// pushed out so it still shows briefly after the reply ends.
// v39: override is an atomic index into kEmotionDescs (no racy char[]
// shared between the MCP tool thread and AnimatorTask) with a
// millisecond deadline.
std::atomic<int> g_override_idx{-1};
std::atomic<int64_t> g_override_until_ms{0};

struct EmotionDesc { const char* name; const char* zh; const char* pose; };
// v37: all 60 expressions she can make (23 server labels +
// 37 more she picks herself via self.face.set_emotion).
const EmotionDesc kEmotionDescs[] = {
    {"neutral", "平静", "平静地看着冷风，轻轻歪头眨眼"},
    {"happy", "开心", "开心地真笑，眼睛弯成月牙，还挥手摇晃"},
    {"laughing", "大笑", "咧嘴大笑，笑得直摇晃"},
    {"greeting", "打招呼", "挥手打招呼"},
    {"loving", "喜欢", "冒着爱心，满脸喜欢"},
    {"sad", "难过", "垂着眼难过，像淋了雨"},
    {"crying", "哭", "在哭，眼泪汪汪"},
    {"melancholy", "忧郁", "忧郁地垂着头"},
    {"relaxed", "放松", "放松地轻轻摇晃"},
    {"sleepy", "困", "困得打哈欠，头上冒 ZZZ"},
    {"thinking", "思考", "歪着头思考"},
    {"surprised", "惊讶", "惊讶地睁大眼睛"},
    {"shocked", "震惊", "震惊得瞪大眼睛"},
    {"angry", "生气", "气鼓鼓地生气"},
    {"funny", "好笑", "被逗笑了"},
    {"silly", "傻乐", "傻乎乎地乐"},
    {"cool", "酷", "耍酷的样子"},
    {"confident", "自信", "自信满满的样子"},
    {"embarrassed", "害羞", "害羞得脸红"},
    {"kissy", "亲亲", "嘟嘴亲亲"},
    {"delicious", "好吃", "吃到好吃的，一脸满足"},
    {"confused", "困惑", "困惑地歪头"},
    {"winking", "眨眼", "俏皮地眨一只眼"},
    {"smile", "微笑", "眼睛弯成月牙，真心地微笑，双手轻轻合在下巴前"},
    {"grin", "咧嘴笑", "咧开嘴露齿大笑，双拳开心地举起来"},
    {"fear", "害怕", "眼睛睁得大大的，双手抓紧胸口，缩着肩膀发抖"},
    {"disgust", "嫌弃", "皱着鼻子撇嘴，摆手嫌弃"},
    {"contempt", "不屑", "斜眼瞥人，抬着下巴哼一声，双臂抱胸"},
    {"curious", "好奇", "探着头睁大眼睛，手指点着下巴，头边冒问号"},
    {"bored", "无聊", "托着腮半睁着眼，一脸没劲"},
    {"anxious", "焦虑", "咬着指甲，眼神飘忽，冒冷汗"},
    {"nervous", "紧张", "双手手指绞在一起，冒汗，笑得勉强"},
    {"jealous", "吃醋", "鼓着腮帮子斜眼瞪人，双臂抱胸"},
    {"grateful", "感谢", "双手合十，闭眼温柔地笑，轻轻低头道谢"},
    {"sorry", "道歉", "低着头双手合十，闭紧眼睛说对不起"},
    {"determined", "坚定", "眼神坚定，一只拳头高高举起，咧嘴下决心"},
    {"hopeful", "期待", "双手抱在下巴前，眼睛闪着星星往上看，满是期待"},
    {"disappointed", "失望", "垂着头叹气，呼出一团气"},
    {"lonely", "孤单", "抱着自己的手臂低着头，头上飘着小雨云"},
    {"relieved", "松口气", "擦着额头的汗，闭眼长出一口气"},
    {"excited", "兴奋", "双臂高高举起，眼睛发亮，张嘴欢呼"},
    {"annoyed", "烦躁", "双手抓着自己的头发，咬牙，额头冒青筋"},
    {"worried", "担心", "眉毛拧成八字，双手抓着胸口，眼里含泪"},
    {"proud", "得意", "抬着下巴闭眼得意，一只手摊开显摆"},
    {"playful", "调皮", "吐着舌头眨一只眼，比着剪刀手"},
    {"touched", "感动", "眼里闪着泪光，双手捂着心口，冒着小爱心"},
    {"helpless", "无奈", "双手摊开耸肩，苦笑着冒汗"},
    {"speechless", "无语", "半睁着眼面无表情地盯着，头边冒黑线"},
    {"focused", "专注", "认真地盯着手里的事，咬着笔思考"},
    {"yawning", "打哈欠", "闭紧眼睛张大嘴打哈欠，手捂着嘴，眼角带泪花"},
    {"sneezing", "打喷嚏", "闭紧眼睛张大嘴打喷嚏，拿手帕捂着"},
    {"coughing", "咳嗽", "拳头捂着嘴咳嗽，肩膀缩着"},
    {"blushing", "脸红", "脸颊红透了，双手捂着脸，低着眼"},
    {"sweating", "热出汗", "扇着扇子，汗珠直冒，脸热得发红"},
    {"cold", "冷发抖", "抱紧自己哆嗦，牙齿打颤，脸冻得发青"},
    {"hungry", "饿", "双手摸着肚子，眼睛没力气，肚子咕咕叫"},
    {"thirsty", "渴", "伸着舌头，举着空杯子，眼巴巴地想喝水"},
    {"dizzy", "头晕", "眼睛转成蚊香圈，头边星星直转，手扶着额头"},
    {"sick", "不舒服", "额头贴着退热贴，嘴里含体温计，虚弱地半睁着眼"},
    {"stretching", "伸懒腰", "双臂高高举过头伸懒腰，闭眼舒服地笑"},
};

const EmotionDesc* FindEmotionDesc(const char* name) {
    if (!name) return nullptr;
    for (const auto& e : kEmotionDescs) {
        if (strcmp(e.name, name) == 0) return &e;
    }
    return nullptr;
}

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
        "smile", "smile_2", "grin", "grin_2", "fear", "fear_2", "disgust", "disgust_2", "contempt", "contempt_2", "curious", "curious_2", "bored", "bored_2", "anxious", "anxious_2", "nervous", "nervous_2", "jealous", "jealous_2", "grateful", "grateful_2", "sorry", "sorry_2", "determined", "determined_2", "hopeful", "hopeful_2", "disappointed", "disappointed_2", "lonely", "lonely_2", "relieved", "relieved_2", "excited", "excited_2", "annoyed", "annoyed_2", "worried", "worried_2", "proud", "proud_2", "playful", "playful_2", "touched", "touched_2", "helpless", "helpless_2", "speechless", "speechless_2", "focused", "focused_2", "yawning", "yawning_2", "sneezing", "sneezing_2", "coughing", "coughing_2", "blushing", "blushing_2", "sweating", "sweating_2", "cold", "cold_2", "hungry", "hungry_2", "thirsty", "thirsty_2", "dizzy", "dizzy_2", "sick", "sick_2", "stretching", "stretching_2", "grin_3", "excited_3",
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
    // Speaking neutral keeps the gentle head tilt (user-confirmed),
    // slowed to 900ms/step so it reads as a soft sway, not flicker.
    {"neutral", {"neutral_2", "neutral", "neutral_2", "neutral", "neutral_2", "neutral"}, 6, 900},
    {"happy", {"smile", "smile_2", "happy", "happy_wave", "grin", "happy_wave2", "happy_shake", "smile", "happy_shake2", "happy"}, 10, 900},
    {"laughing", {"grin", "grin_2", "laughing", "laughing_shake", "grin_3", "laughing_2", "laughing_3", "grin"}, 8, 900},
    {"greeting", {"greeting", "greeting_wave", "greeting_wave2", "greeting_wave", "greeting", "greeting_wave"}, 6, 900},
    {"loving", {"loving", "loving_heart", "loving_heart2", "loving_2", "loving_heart2", "loving_heart", "loving", "loving_2"}, 8, 1000},
    {"sad", {"sad", "sad_2", "sad_rain", "sad_rain1", "sad_rain2", "sad_rain1", "sad", "sad_2"}, 8, 1100},
    {"crying", {"crying", "crying_2", "crying_3", "crying_2", "crying", "crying_2", "crying_3", "crying"}, 8, 1000},
    {"melancholy", {"melancholy", "melancholy_3", "melancholy1", "melancholy2", "melancholy1", "melancholy", "melancholy_3", "melancholy"}, 8, 1100},
    {"relaxed", {"neutral_2", "neutral", "neutral_2", "neutral"}, 4, 1000},
    {"sleepy", {"yawning", "yawning_2", "sleepy", "sleepy_zzz", "sleepy_zzz2", "sleepy_2", "yawning", "sleepy_zzz"}, 8, 1100},
    {"thinking", {"thinking", "thinking_2", "thinking_tilt", "thinking_3", "thinking_tilt", "thinking", "thinking_2", "thinking"}, 8, 1000},
    {"surprised", {"surprised", "surprised_2", "surprised_3", "surprised_2", "surprised", "surprised_3"}, 6, 900},
    {"shocked", {"shocked", "shocked_2", "shocked_3", "shocked_2", "shocked", "shocked_3"}, 6, 900},
    {"angry", {"angry", "angry_2", "angry_3", "angry_2", "angry", "angry_3"}, 6, 900},
    {"funny", {"funny", "funny_2", "funny_3", "funny_2", "funny", "funny_3"}, 6, 900},
    {"silly", {"silly", "silly_2", "silly_3", "silly_2", "silly", "silly_3"}, 6, 900},
    {"cool", {"cool", "cool_2", "cool_3", "cool_2", "cool", "cool_3"}, 6, 1000},
    {"confident", {"confident", "confident_2", "confident_3", "confident_2", "confident", "confident_3"}, 6, 1000},
    {"embarrassed", {"embarrassed", "embarrassed_2", "embarrassed_3", "embarrassed_2", "embarrassed", "embarrassed_3"}, 6, 1000},
    {"kissy", {"kissy", "kissy_2", "kissy_3", "kissy_2", "kissy", "kissy_3"}, 6, 900},
    {"delicious", {"delicious", "delicious_2", "delicious_3", "delicious_2", "delicious", "delicious_3"}, 6, 1000},
    {"confused", {"confused", "confused_2", "confused_3", "confused_2", "confused", "confused_3"}, 6, 1000},
    {"winking", {"winking", "winking_2", "winking_3", "winking_2", "winking", "winking_3"}, 6, 900},
    {"smile", {"smile", "smile_2", "smile", "happy"}, 4, 900},
    {"grin", {"grin", "grin_2", "grin_3", "grin_2", "grin", "smile"}, 6, 750},
    {"fear", {"fear", "fear_2", "fear", "fear_2"}, 4, 900},
    {"disgust", {"disgust", "disgust_2", "disgust", "disgust_2"}, 4, 900},
    {"contempt", {"contempt", "contempt_2", "contempt", "contempt_2"}, 4, 900},
    {"curious", {"curious", "curious_2", "curious", "curious_2"}, 4, 900},
    {"bored", {"bored", "bored_2", "bored", "bored_2"}, 4, 900},
    {"anxious", {"anxious", "anxious_2", "anxious", "anxious_2"}, 4, 900},
    {"nervous", {"nervous", "nervous_2", "nervous", "nervous_2"}, 4, 900},
    {"jealous", {"jealous", "jealous_2", "jealous", "jealous_2"}, 4, 900},
    {"grateful", {"grateful", "grateful_2", "grateful", "grateful_2"}, 4, 900},
    {"sorry", {"sorry", "sorry_2", "sorry", "sorry_2"}, 4, 900},
    {"determined", {"determined", "determined_2", "determined", "determined_2"}, 4, 900},
    {"hopeful", {"hopeful", "hopeful_2", "hopeful", "hopeful_2"}, 4, 900},
    {"disappointed", {"disappointed", "disappointed_2", "disappointed", "disappointed_2"}, 4, 900},
    {"lonely", {"lonely", "lonely_2", "lonely", "lonely_2"}, 4, 900},
    {"relieved", {"relieved", "relieved_2", "relieved", "relieved_2"}, 4, 900},
    {"excited", {"excited", "excited_2", "excited_3", "excited_2", "excited", "excited_3"}, 6, 750},
    {"annoyed", {"annoyed", "annoyed_2", "annoyed", "annoyed_2"}, 4, 900},
    {"worried", {"worried", "worried_2", "worried", "worried_2"}, 4, 900},
    {"proud", {"proud", "proud_2", "proud", "proud_2"}, 4, 900},
    {"playful", {"playful", "playful_2", "playful", "playful_2"}, 4, 900},
    {"touched", {"touched", "touched_2", "touched", "touched_2"}, 4, 900},
    {"helpless", {"helpless", "helpless_2", "helpless", "helpless_2"}, 4, 900},
    {"speechless", {"speechless", "speechless_2", "speechless", "speechless_2"}, 4, 900},
    {"focused", {"focused", "focused_2", "focused", "focused_2"}, 4, 900},
    {"yawning", {"yawning", "yawning_2", "yawning", "sleepy"}, 4, 900},
    {"sneezing", {"sneezing", "sneezing_2", "sneezing", "sneezing_2"}, 4, 750},
    {"coughing", {"coughing", "coughing_2", "coughing", "coughing_2"}, 4, 750},
    {"blushing", {"blushing", "blushing_2", "blushing", "blushing_2"}, 4, 900},
    {"sweating", {"sweating", "sweating_2", "sweating", "sweating_2"}, 4, 900},
    {"cold", {"cold", "cold_2", "cold", "cold_2"}, 4, 900},
    {"hungry", {"hungry", "hungry_2", "hungry", "hungry_2"}, 4, 900},
    {"thirsty", {"thirsty", "thirsty_2", "thirsty", "thirsty_2"}, 4, 900},
    {"dizzy", {"dizzy", "dizzy_2", "dizzy", "dizzy_2"}, 4, 900},
    {"sick", {"sick", "sick_2", "sick", "sick_2"}, 4, 900},
    {"stretching", {"stretching", "stretching_2", "stretching", "stretching_2"}, 4, 900},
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
// v36: human description of each waiting pose, same order as kWaitPoses.
const char* const kWaitPoseDescs[] = {
    "双手交叉安静待机，慢慢眨眼",
    "挥手打招呼的样子待机，慢慢眨眼",
    "左手扶着头待机，慢慢眨眼",
    "右手扶着头待机，慢慢眨眼",
    "双手托腮看着冷风，慢慢眨眼",
};
constexpr int64_t kWaitPoseMs = 30000;
// v39 independent blink: random 2.8-5.5s interval. v42: eyes-closed
// hold lengthened 120-160ms -> 220-280ms. The blink frames in assets
// are fully closed, but with the v40 100ms animator tick the closed
// frame showed for only ~100ms and read as a half-blink on device;
// 220-280ms at the restored 50ms tick keeps the fully-closed frame
// stably on screen for several ticks.
constexpr int64_t kBlinkMinMs = 2800;
constexpr int64_t kBlinkMaxMs = 5500;
constexpr int64_t kBlinkClosedMinMs = 220;
constexpr int64_t kBlinkClosedMaxMs = 280;
constexpr int64_t kModeDebounceMs = 400;  // v39 mode debounce
constexpr int64_t kOverrideAfterSpeakMs = 2500;

struct TimedFrame { const char* frame; int ms; };
const TimedFrame kRestCycle[] = {
    {"yawning", 2600}, {"yawning_2", 2400},
    {"sleepy_zzz", 3000}, {"sleepy_zzz2", 3200},
    {"sleepy_2", 2600}, {"melancholy_3", 3000},
    {"melancholy2", 2800}, {"sleepy", 2600},
};
constexpr int kRestCycleCount =
    static_cast<int>(sizeof(kRestCycle) / sizeof(kRestCycle[0]));
constexpr int64_t kRestAfterIdleMs = 300000;  // 5 minutes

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
    int64_t wait_accum_ms = 0;   // v39: pose phase kept across modes
    int64_t last_tick = idle_since;
    int64_t speak_next = 0;
    int64_t nod_until = 0;   // nod+blink after listening ends
    bool was_listening = false;
    bool was_speaking = false;

    // v39 independent blink timer (own timestamps, unrelated to pose
    // rotation phase).
    uint32_t rng = static_cast<uint32_t>(idle_since) ^ 0x9e3779b9u;
    auto rand_ms = [&](int64_t lo, int64_t hi) {
        rng = rng * 1664525u + 1013904223u;
        return lo + static_cast<int64_t>((rng >> 8) %
                                         static_cast<uint32_t>(hi - lo + 1));
    };
    int64_t blink_next = idle_since + rand_ms(kBlinkMinMs, kBlinkMaxMs);
    int64_t blink_until = 0;
    auto blinking = [&](int64_t now) {
        if (now >= blink_next && now >= blink_until) {
            blink_until = now + rand_ms(kBlinkClosedMinMs, kBlinkClosedMaxMs);
            blink_next = blink_until + rand_ms(kBlinkMinMs, kBlinkMaxMs);
        }
        return now < blink_until;
    };

    // v39 mode debounce: a raw input must stay put 400ms before the
    // mode follows it, so state flapping at conversation edges no
    // longer thrashes frames / revives a stale override.
    struct Debounced {
        bool stable = false, pending = false, init = false;
        int64_t since = 0;
        bool Update(bool raw, int64_t now) {
            if (!init) { stable = pending = raw; init = true; return stable; }
            if (raw == stable) { pending = raw; return stable; }
            if (raw != pending) { pending = raw; since = now; return stable; }
            if (now - since >= kModeDebounceMs) stable = raw;
            return stable;
        }
    };
    Debounced d_apps;  // v40: only apps keep the 400ms debounce

    // 0 waiting, 1 rest, 2 speaking, 3 apps/game, 4 listening, 5 music,
    // 6 self-chosen override
    int prev_mode = -1;
    // v39: entering a mode forces re-apply (clears dedup), so a frame
    // overwritten externally via SetEmotion is repainted on re-entry
    // instead of being swallowed by the apply() dedup forever.
    auto enter = [&](int mode) {
        if (prev_mode != mode) {
            prev_mode = mode;
            last_applied[0] = '\0';
            return true;
        }
        return false;
    };

    auto apply = [&](const char* frame, int64_t now) {
        // v40 perf: pure dedup. Same frame => no SetEmotion, no PNG
        // decode, no LVGL layout (v39 re-applied every 2s, stalling
        // chat/status behind decode+layout). Repaint once only if
        // an external SetEmotion overwrote the face.
        if (strcmp(frame, last_applied) == 0 &&
            !g_external_frame_dirty.exchange(false))
            return;
        g_external_frame_dirty.store(false);
        auto* display = Board::GetInstance().GetDisplay();
        if (!display) return;
        strncpy(last_applied, frame, sizeof(last_applied) - 1);
        last_applied[sizeof(last_applied) - 1] = '\0';
        (void)now;
        g_applying_frame = true;
        display->SetEmotion(frame);
        g_applying_frame = false;
    };

    // v36 snapshot: assignment only, never alters frame choice/timing.
    auto snap = [&](int mode, const char* pose, int64_t idle_s) {
        g_snap_mode = mode;
        g_snap_pose = pose;
        g_snap_idle_s = static_cast<int>(idle_s);
    };

    while (true) {
        // v42: animator tick back to 50ms (v40 perf made it 100ms,
        // which quantized the blink closed frame to ~100ms = the
        // half-blink look). Safe against the v40 lag: apply() above
        // is pure dedup (same frame => no SetEmotion / PNG decode /
        // LVGL layout, repaint only if an external SetEmotion
        // overwrote the face), so the extra ticks only re-check
        // timers; listening/speaking never force a redraw.
        vTaskDelay(pdMS_TO_TICKS(50));
        const int64_t now = esp_timer_get_time() / 1000;
        const int64_t dt = now - last_tick;
        last_tick = now;
        if (prev_mode == 0) wait_accum_ms += dt;  // pose phase preserved

        // v39: override expiry is checked before ALL mode branches
        // (was only reached in idle, so it stuck after returning home
        // from apps/speaking/listening).
        int override_idx = g_override_idx.load();
        if (override_idx >= 0 && now >= g_override_until_ms.load()) {
            g_override_idx.store(-1);
            g_override_until_ms.store(0);
            override_idx = -1;
            if (prev_mode == 6) prev_mode = -1;  // force waiting re-entry
        }

        char base[24];
        strncpy(base, g_base_emotion, sizeof(base) - 1);
        base[sizeof(base) - 1] = '\0';
        if (g_base_changed || strcmp(base, current) != 0) {
            strncpy(current, base, sizeof(current) - 1);
            current[sizeof(current) - 1] = '\0';
            g_base_changed = false;
            idx = 0;
            speak_next = 0;
            last_applied[0] = '\0';  // v40 perf: repaint once, not periodic
            if (override_idx < 0) {
                strncpy(g_snap_emotion, current, sizeof(g_snap_emotion) - 1);
                g_snap_emotion[sizeof(g_snap_emotion) - 1] = '\0';
            }
        }

        const auto state = Application::GetInstance().GetDeviceState();
        // v40: listening/speaking/idle/music show immediately (the
        // v39 400ms debounce made 聆听/说话 look unresponsive);
        // only the apps screen keeps the debounce.
        const bool idle =
            state == kDeviceStateIdle || state == kDeviceStateStarting;
        const bool listening = state == kDeviceStateListening;
        const bool speaking =
            state == kDeviceStateSpeaking || state == kDeviceStateNotifying;
        const bool music = g_playing.load();
        const bool raw_apps = IsGameActive() || IsAppsVisible();
        const bool apps = d_apps.Update(raw_apps, now);
        // While an app is opening (debounce pending) freeze the face
        // instead of painting a waiting frame over the app screen.
        if (raw_apps && !apps) continue;

        // v39: speaking->idle renews the override exactly once (+2.5s)
        // so it shows briefly after the reply; it is no longer pushed
        // out every tick while speaking (that revived it forever).
        if (was_speaking && !speaking && override_idx >= 0 &&
            now < g_override_until_ms.load()) {
            g_override_until_ms.store(now + kOverrideAfterSpeakMs);
        }
        was_speaking = speaking;

        if (apps) {
            idle_since = now;
            enter(3);
            was_listening = false;
            snap(3, "在小应用里陪冷风", 0);  // v36; detail via AppsScreenState
            continue;
        }

        if (!idle || music) idle_since = now;

        // He finished talking: nod + blink before she speaks.
        if (was_listening && !listening && speaking)
            nod_until = now + 650;
        was_listening = listening;

        if (now < nod_until && speaking) {
            // bowed blink, then eyes-open ear pose, then speaking set
            enter(2);
            apply(now < nod_until - 300 ? "greeting_3" : "neutral_tilt", now);
            snap(2, "点头眨眼，正要开口说话", 0);  // v36
            continue;
        }

        // Music: guitar + headphones frames only, slow sway.
        if (music && !speaking) {
            if (enter(5)) { idx = 0; speak_next = 0; }
            snap(5, "抱着吉他戴着耳机，摇头享受《圣诞结》", 0);  // v36
            if (now < speak_next) continue;
            static const char* const kMusic[] = {
                "relaxed_2", "relaxed_note2", "relaxed_2", "relaxed_note2"};
            apply(kMusic[idx % 4], now);
            idx = (idx + 1) % 4;
            speak_next = now + 1400;
            continue;
        }

        // Speaking: animation follows the server emotion family.
        if (speaking) {
            if (enter(2)) { idx = 0; speak_next = 0; }
            {
                const EmotionDesc* d = FindEmotionDesc(current);
                snap(2, d ? d->pose : "正在说话", 0);
            }
            const FrameSet* set = nullptr;
            for (const auto& fs : kFrameSets) {
                if (strcmp(fs.base, current) == 0) { set = &fs; break; }
            }
            if (!set) {  // unknown emotion: calm neutral, no guitar/phones
                apply(blinking(now) ? "neutral_blink" : "neutral_2", now);
                continue;
            }
            const bool calm = strcmp(current, "neutral") == 0 ||
                              strcmp(current, "relaxed") == 0;
            if (calm && blinking(now)) {
                apply("neutral_blink", now);  // v39 short blink overlay
                continue;
            }
            if (now < speak_next) continue;
            apply(set->frames[idx % set->count], now);
            idx = (idx + 1) % set->count;
            speak_next = now + set->period_ms;
            continue;
        }

        // Listening: hand to ear, held; blink only, no pose rotation.
        if (listening) {
            enter(4);
            snap(4, "手贴着耳朵认真听冷风说话，只眨眼", 0);  // v36
            apply(blinking(now) ? "neutral_5" : "neutral_tilt", now);
            continue;
        }

        // v36 self-chosen emotion (self.face.set_emotion): only while
        // idle; expiry already handled at the top of the loop (v39).
        if (idle && override_idx >= 0) {
            if (enter(6)) { idx = 0; speak_next = 0; }
            const EmotionDesc& d = kEmotionDescs[override_idx];
            snap(6, d.pose, (now - idle_since) / 1000);
            strncpy(g_snap_emotion, d.name, sizeof(g_snap_emotion) - 1);
            g_snap_emotion[sizeof(g_snap_emotion) - 1] = '\0';
            const bool calm = strcmp(d.name, "neutral") == 0 ||
                              strcmp(d.name, "relaxed") == 0;
            if (calm && blinking(now)) {
                apply("neutral_blink", now);
                continue;
            }
            const FrameSet* set = nullptr;
            for (const auto& fs : kFrameSets) {
                if (strcmp(fs.base, d.name) == 0) { set = &fs; break; }
            }
            if (set && now >= speak_next) {
                apply(set->frames[idx % set->count], now);
                idx = (idx + 1) % set->count;
                speak_next = now + set->period_ms;
            }
            continue;
        }

        // Rest after five minutes idle.
        if (idle && now - idle_since >= kRestAfterIdleMs) {
            static int64_t rest_since = 0;
            if (enter(1)) rest_since = now;
            snap(1, "困了：打哈欠、垂头，头上冒 ZZZ，在休息睡觉",
                 (now - idle_since) / 1000);  // v36
            apply(FrameAt(kRestCycle, kRestCycleCount, now - rest_since), now);
            continue;
        }

        // Waiting: 5 poses facing the user, ~30s each. Pose phase is
        // accumulated only while waiting (v39: returning home resumes
        // the pose instead of restarting at pose 0); blink runs on
        // its own random timer.
        enter(0);
        const int pose_idx = static_cast<int>(
            (wait_accum_ms / kWaitPoseMs) % kWaitPoseCount);
        const PoseStep& step = kWaitPoses[pose_idx];
        snap(0, kWaitPoseDescs[pose_idx],
             idle ? (now - idle_since) / 1000 : 0);  // v36
        apply(blinking(now) ? step.blink : step.pose, now);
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
    // v37: map extra server labels onto the full expression set.
    static const struct { const char* from; const char* to; } kAlias[] = {
        {"fearful", "fear"}, {"disgusted", "disgust"},
        {"joyful", "grin"}, {"smiling", "smile"}, {"tired", "yawning"},
        {"shy", "blushing"}, {"proud", "proud"}, {"bored", "bored"},
    };
    if (emotion) {
        for (const auto& a : kAlias) {
            if (strcmp(emotion, a.from) == 0) { emotion = a.to; break; }
        }
    }
    if (IsGameActive() || IsAppsActive()) return;  // v14/v15 animator paused
    if (!emotion || g_applying_frame.load()) return;
    if (IsFrameName(emotion)) {
        // v40 perf: someone else (exit/stop-song/SetDisplay) painted
        // a frame directly; animator repaints its own frame once.
        g_external_frame_dirty.store(true);
        return;
    }
    if (strcmp(g_base_emotion, emotion) == 0) return;
    strncpy(g_base_emotion, emotion, sizeof(g_base_emotion) - 1);
    g_base_emotion[sizeof(g_base_emotion) - 1] = '\0';
    g_base_changed = true;
    StartAnimatorOnce();
}

// v36 self-awareness: compose the human-readable screen state.
std::string ScreenStateText() {
    std::string app = AppsScreenState();
    std::string out;
    if (!app.empty()) {
        out = app;
    } else {
        const char* mode = "待机";
        switch (g_snap_mode.load()) {
            case 0: mode = "待机"; break;
            case 1: mode = "休息睡觉"; break;
            case 2: mode = "说话"; break;
            case 3: mode = "小应用"; break;
            case 4: mode = "聆听"; break;
            case 5: mode = "放歌"; break;
            case 6: mode = "待机（做着自己选的表情）"; break;
            default: mode = "待机"; break;
        }
        out = "模式：";
        out += mode;
        out += "；画面姿势：";
        out += g_snap_pose;
    }
    const EmotionDesc* d = FindEmotionDesc(g_snap_emotion);
    out += "；当前情绪：";
    out += d ? d->zh : g_snap_emotion;
    out += "（";
    out += g_snap_emotion;
    out += "）";
    const int idle_s = g_snap_idle_s.load();
    if (idle_s > 0) {
        char buf[64];
        if (idle_s >= 60) {
            snprintf(buf, sizeof(buf), "；已待机约 %d 分钟", idle_s / 60);
        } else {
            snprintf(buf, sizeof(buf), "；已待机约 %d 秒", idle_s);
        }
        out += buf;
    }
    out += "；你一共会 60 种表情：平静、开心、大笑、打招呼、喜欢、难过、哭、忧郁、放松、困、思考、惊讶、震惊、生气、好笑、傻乐、酷、自信、害羞、亲亲、好吃、困惑、眨眼、微笑、咧嘴笑、害怕、嫌弃、不屑、好奇、无聊、焦虑、紧张、吃醋、感谢、道歉、坚定、期待、失望、孤单、松口气、兴奋、烦躁、担心、得意、调皮、感动、无奈、无语、专注、打哈欠、打喷嚏、咳嗽、脸红、热出汗、冷发抖、饿、渴、头晕、不舒服、伸懒腰。想做哪种就用表情工具选，不要只嘴上说";
    out += "。这是你自己此刻在屏幕上的真实样子，回答时自然带出即可，不要提工具或程序。";
    return out;
}

bool SetSelfEmotion(const char* emotion, std::string* msg) {
    const EmotionDesc* d = FindEmotionDesc(emotion);
    if (!d) {
        *msg = "emotion 必须是这 60 种之一：neutral/happy/laughing/greeting/loving/sad/crying/melancholy/relaxed/sleepy/thinking/surprised/shocked/angry/funny/silly/cool/confident/embarrassed/kissy/delicious/confused/winking/smile/grin/fear/disgust/contempt/curious/bored/anxious/nervous/jealous/grateful/sorry/determined/hopeful/disappointed/lonely/relieved/excited/annoyed/worried/proud/playful/touched/helpless/speechless/focused/yawning/sneezing/coughing/blushing/sweating/cold/hungry/thirsty/dizzy/sick/stretching";
        return false;
    }
    if (IsGameActive() || IsAppsActive()) {
        *msg = "现在在小应用里，屏幕上是应用画面，表情先不切；退出应用后再选表情";
        return false;
    }
    g_override_idx.store(static_cast<int>(d - kEmotionDescs));
    g_override_until_ms.store(esp_timer_get_time() / 1000 + 8000);
    StartAnimatorOnce();
    *msg = "好的，你已经选了「";
    *msg += d->zh;
    *msg += "」表情，屏幕上的你正在";
    *msg += d->pose;
    *msg += "，保持几秒后自动恢复。说话时表情以你说话的情绪为准，这个表情会在话说完后接着显示。";
    return true;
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
    // v36 self-awareness tools.
    mcp.AddTool("self.screen.get_state",
        "读取你自己此刻在屏幕上的真实样子：当前模式（待机/休息睡觉/聆听/说话/放歌/小应用名/提醒类型）、"
        "当前情绪、画面姿势（比如双手托腮、手贴耳朵听、抱吉他戴耳机、拿杯喝水、打哈欠冒ZZZ）和待机时长。"
        "被问到你长什么样、你现在在干嘛、屏幕上是什么、你困不困，或话题和你的状态有关时，先调用它看一眼自己再回答，不要编，"
        "也不要说自己没有身体、没有屏幕、看不到自己。不要每轮对话都调用，不要向冷风提工具或程序。",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            return ReturnValue(ScreenStateText());
        });
    mcp.AddTool("self.face.set_emotion",
        "给你自己选一个表情，屏幕上的你会做出这个表情并保持几秒后自动恢复。想表达情绪、做表情时调用，不要只嘴上说。"
        "emotion 必须是这 60 种之一：neutral平静、happy开心、laughing大笑、greeting打招呼、loving喜欢、sad难过、crying哭、melancholy忧郁、relaxed放松、sleepy困、thinking思考、surprised惊讶、shocked震惊、angry生气、funny好笑、silly傻乐、cool酷、confident自信、embarrassed害羞、kissy亲亲、delicious好吃、confused困惑、winking眨眼、smile微笑、grin咧嘴笑、fear害怕、disgust嫌弃、contempt不屑、curious好奇、bored无聊、anxious焦虑、nervous紧张、jealous吃醋、grateful感谢、sorry道歉、determined坚定、hopeful期待、disappointed失望、lonely孤单、relieved松口气、excited兴奋、annoyed烦躁、worried担心、proud得意、playful调皮、touched感动、helpless无奈、speechless无语、focused专注、yawning打哈欠、sneezing打喷嚏、coughing咳嗽、blushing脸红、sweating热出汗、cold冷发抖、hungry饿、thirsty渴、dizzy头晕、sick不舒服、stretching伸懒腰。"
"比如冷风让你笑一个就选 smile/grin/laughing，让你打哈欠就选 yawning，困了选 sleepy，被夸了选 blushing/embarrassed，害怕选 fear，饿了选 hungry。说话时你的表情会自动跟随说话的情绪；这 60 种里服务器标签之外的，靠你自己选。选完你就知道自己在做什么表情，自然说话，不要播报你换了表情。",
        PropertyList({
            Property("emotion", kPropertyTypeString),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            std::string emotion = properties["emotion"].value<std::string>();
            std::string msg;
            bool ok = SetSelfEmotion(emotion.c_str(), &msg);
            return ok ? ReturnValue(msg)
                      : ReturnValue(std::string("failed: ") + msg);
        });
    // v41 human-presence sensing (LD2410D OUT on GPIO8). Sensing +
    // indicator + this read-only tool only; no auto-greeting yet.
    PresenceInit();
    mcp.AddTool("self.presence.get_state",
        "读取你的人体感应结果：现在有没有人在你面前、这个状态持续了多久、感应器此刻的原始信号。"
        "被问到有人吗、你能感应到我吗、我走开你知道吗、你面前有人吗，或话题和有没有人在有关时，先调用它看一眼再回答，不要编。"
        "这是人体存在感应，不是摄像头：只能知道有没有人，不能说看见长相、衣服或具体动作。"
        "不要每轮对话都调用，不要向用户提工具或程序。",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            return ReturnValue(PresenceStateText());
        });
}

}  // namespace hajimi
