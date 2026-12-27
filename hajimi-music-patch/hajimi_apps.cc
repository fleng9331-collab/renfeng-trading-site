// hajimi_apps.cc
// v21 / ESP32-S3 / ST7735 128x160 / LVGL 9
// 已验证节拍音 Ogg Opus 解码、节拍计算、城市时区换算及天气请求乱序处理。
// 未在完整目标工程中编译及实机验证。

#include "hajimi_apps.h"
#include "hajimi_game.h"
#include "hajimi_music.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <lvgl.h>
#include <cJSON.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "display.h"
#include "settings.h"

// 沿用原有动画器配置。
// 使用 hajimi_music.cc 原动画任务时，将此宏设为 0。
// 两个动画任务不得同时运行。
// v21: single animator only -- hajimi_music.cc AnimatorTask owns the
// home/listening/speaking face. Apps animator stays OFF so HomeTick
// never fights it for frames (that was the fast expression flicker).
#ifndef HAJIMI_APPS_ANIMATOR
#define HAJIMI_APPS_ANIMATOR 0
#endif

namespace hajimi {
namespace {

constexpr int SW = 128;
constexpr int SH = 160;
constexpr int TICK_MS = 50;
constexpr int HOLD_MS = 400;
constexpr int REPEAT_MS = 145;

constexpr int ITEM_COUNT = 18;
constexpr int PAGE_SIZE = 4;
constexpr int PAGE_COUNT = (ITEM_COUNT + PAGE_SIZE - 1) / PAGE_SIZE;

constexpr int SETTING_COUNT = 9;
constexpr int SETTING_PAGE_COUNT =
    (SETTING_COUNT + PAGE_SIZE - 1) / PAGE_SIZE;

constexpr int64_t MINUTE = 60000LL;
constexpr int64_t WATER_INTERVAL = 45LL * MINUTE;
constexpr int64_t WATER_SNOOZE = 10LL * MINUTE;
constexpr int64_t WIFI_CACHE_MS = 1000LL;

constexpr uint32_t BG       = 0xF6F8FC;
constexpr uint32_t WHITE    = 0xFFFFFF;
constexpr uint32_t INK      = 0x263D56;
constexpr uint32_t MUTED    = 0x59708A;
constexpr uint32_t LINE     = 0xDAE4EF;
constexpr uint32_t BLUE     = 0x438BD5;
constexpr uint32_t SKY      = 0x8CCDF6;
constexpr uint32_t LIGHT    = 0xDCEEFF;
constexpr uint32_t PINK     = 0xE86691;
constexpr uint32_t ROSE     = 0xFFE0EA;
constexpr uint32_t RED      = 0xE9565B;
constexpr uint32_t ORANGE   = 0xEF9940;
constexpr uint32_t GOLD     = 0xFFC64E;
constexpr uint32_t GREEN    = 0x36A285;
constexpr uint32_t MINT     = 0xBDEADB;
constexpr uint32_t PURPLE   = 0x9679D5;
constexpr uint32_t LAVENDER = 0xE8E0FA;
constexpr uint32_t BROWN    = 0x865138;
constexpr uint32_t WOOD     = 0xD99253;
constexpr uint32_t DARK     = 0x26374C;

// v21 metronome: warm cream / rose / coral / gold, matches pink hair.
constexpr uint32_t MET_BG       = 0xFFF6EC;  // cream
constexpr uint32_t MET_PANEL    = 0xFFFDF8;  // near-white cream
constexpr uint32_t MET_EDGE     = 0xE8A0B4;  // thin rose ring
constexpr uint32_t MET_STRONG   = 0xF2784B;  // coral (strong beat)
constexpr uint32_t MET_WEAK     = 0xE9B44C;  // gold (weak beat)
constexpr uint32_t MET_TEXT     = 0x5B3A29;  // deep brown BPM
constexpr uint32_t MET_MUTED    = 0xB08968;  // light brown hints

constexpr double PI = 3.14159265358979323846;

// v21 menu order: honey game moved from first slot into the game
// cluster (after mole, before water); default selection is tomato.
// Enum order == names[] order == menu index; DrawIcon switches on the
// enum names, so icons follow automatically.
enum App {
    TOMATO = 0,
    CLOCK_PAGE,
    WEATHER,
    METRONOME,
    DICE,
    MOLE,
    HONEY,
    WATER,
    STOPWATCH,
    COUNTDOWN,
    BREATH,
    MEMORY,
    SNAKE,
    MOKUGYO,
    ALARM,
    CALENDAR,
    COUNTER,
    SETTINGS_PAGE,
    MENU,
    ABOUT_PAGE,
    REBOOT_PAGE,
    WIFI_DETAIL_PAGE,
    TIMEZONE_PAGE
};

enum Setting {
    SET_VOLUME = 0,
    SET_WATER,
    SET_ALARM,
    SET_MUSIC,
    SET_WIFI,
    SET_TIMEZONE,
    SET_WAKE,
    SET_ABOUT,
    SET_REBOOT
};

enum Notice {
    NOTICE_NONE = 0,
    NOTICE_WATER,
    NOTICE_ALARM,
    NOTICE_TOMATO,
    NOTICE_COUNTDOWN
};

static const char* const names[ITEM_COUNT] = {
    "番茄钟", "时钟", "天气", "节拍器",
    "骰子抽签", "打地鼠", "接蜂蜜", "喝水提醒",
    "秒表", "倒计时", "呼吸放松", "记忆翻牌",
    "贪吃蛇", "敲木鱼", "闹钟", "日历",
    "计数器", "设置"
};

static const char* const setting_names[SETTING_COUNT] = {
    "音量", "喝水提醒", "闹钟", "本地歌",
    "无线网络", "时钟时区", "唤醒词", "关于",
    "重启设备"
};

static const char* const weekday_names[7] = {
    "星期日", "星期一", "星期二", "星期三",
    "星期四", "星期五", "星期六"
};

static int64_t Now() {
    return esp_timer_get_time() / 1000;
}

static int Clamp(int n, int lo, int hi) {
    return n < lo ? lo : (n > hi ? hi : n);
}

static int Wrap(int n, int count) {
    n %= count;
    return n < 0 ? n + count : n;
}

static int Smaller(int a, int b) {
    return a < b ? a : b;
}

static int Larger(int a, int b) {
    return a > b ? a : b;
}

static int Random(int count) {
    return count > 0
        ? static_cast<int>(esp_random() % static_cast<uint32_t>(count))
        : 0;
}

static uint32_t BlendColor(uint32_t a, uint32_t b, int amount) {
    amount = Clamp(amount, 0, 255);

    int inverse = 255 - amount;

    int r = (static_cast<int>((a >> 16) & 255) * inverse +
             static_cast<int>((b >> 16) & 255) * amount) / 255;

    int g = (static_cast<int>((a >> 8) & 255) * inverse +
             static_cast<int>((b >> 8) & 255) * amount) / 255;

    int blue = (static_cast<int>(a & 255) * inverse +
                static_cast<int>(b & 255) * amount) / 255;

    return static_cast<uint32_t>(
        (r << 16) | (g << 8) | blue);
}

// -----------------------------------------------------------------------------
// 时钟时区配置
// 时钟应用继续使用用户选择的固定 UTC 偏移。
// 天气应用独立使用所选城市当地时间。
// 闹钟和日历继续使用系统本地时间。
// -----------------------------------------------------------------------------

struct TimeZoneEntry {
    const char* name;
    int offset_minutes;
};

static const TimeZoneEntry timezones[] = {
    {"北京",    480},
    {"东京",    540},
    {"新加坡",  480},
    {"迪拜",    240},
    {"伦敦",      0},
    {"巴黎",     60},
    {"纽约",   -300},
    {"洛杉矶", -480},
    {"悉尼",    600}
};

constexpr int TIMEZONE_COUNT =
    static_cast<int>(sizeof(timezones) / sizeof(timezones[0]));

constexpr int TIMEZONE_PAGE_COUNT =
    (TIMEZONE_COUNT + PAGE_SIZE - 1) / PAGE_SIZE;

int timezone_cursor = 0;

static void FormatZoneOffset(char* out, size_t size, int minutes) {
    int absolute = minutes < 0 ? -minutes : minutes;
    char sign = minutes < 0 ? '-' : '+';

    if (absolute % 60 == 0) {
        snprintf(out, size, "UTC%c%d", sign, absolute / 60);
    } else {
        snprintf(out, size, "UTC%c%d:%02d",
                 sign, absolute / 60, absolute % 60);
    }
}

// -----------------------------------------------------------------------------
// 按键及任务通信
// -----------------------------------------------------------------------------

std::atomic<bool> started{false};
std::atomic<bool> active{false};
std::atomic<bool> open_request{false};
std::atomic<bool> primary_request{false};
std::atomic<bool> star_request{false};

std::atomic<bool> held[2]{};
std::atomic<bool> pressed[2]{};

std::atomic<bool> water_pending{false};
std::atomic<bool> alarm_pending{false};
std::atomic<int> water_ack{0};

int64_t repeat_at[2]{};

bool inside = false;
bool leaving = false;
bool launch_game = false;
bool sound_request = false;
bool restart_request = false;
bool music_request = false;
bool music_stop_request = false;
bool local_song_started = false;
bool local_song_playing = false;
bool clear_home = true;

Display* display = nullptr;

App current = MENU;
int selected = 0;
int setting_selected = 0;
bool setting_edit = false;

int64_t selection_time = 0;
int64_t music_message_until = 0;
bool music_failed = false;

Notice notice = NOTICE_NONE;
int64_t notice_until = 0;
int64_t notice_next_sound = 0;

// -----------------------------------------------------------------------------
// 持久化设置
// -----------------------------------------------------------------------------

struct Preferences {
    int volume = 50;
    bool water = false;
    bool alarm = false;
    int alarm_hour = 7;
    int alarm_minute = 0;
    bool wake = true;
    int counter = 0;
    int city = 0;
    int timezone_index = 0;
};

Preferences pref;

enum DirtyFlags {
    DIRTY_VOLUME   = 1 << 0,
    DIRTY_WATER    = 1 << 1,
    DIRTY_ALARM    = 1 << 2,
    DIRTY_TIME     = 1 << 3,
    DIRTY_WAKE     = 1 << 4,
    DIRTY_COUNTER  = 1 << 5,
    DIRTY_CITY     = 1 << 6,
    DIRTY_TIMEZONE = 1 << 7
};

unsigned dirty = 0;

static void LoadSettings() {
    Settings s("hajimi", false);

    pref.volume = Clamp(s.GetInt("volume", 50), 0, 100);
    pref.water = s.GetBool("water_on", false);
    pref.alarm = s.GetBool("alarm_on", false);
    pref.alarm_hour = Clamp(s.GetInt("alarm_hour", 7), 0, 23);
    pref.alarm_minute = Clamp(s.GetInt("alarm_min", 0), 0, 59);
    pref.wake = s.GetBool("wake_on", true);
    pref.counter = Clamp(s.GetInt("counter", 0), 0, 999999);
    pref.city = s.GetInt("weather_city", 0);

    int zone = s.GetInt("tz_index", 0);

    pref.timezone_index =
        zone >= 0 && zone < TIMEZONE_COUNT ? zone : 0;

    timezone_cursor = pref.timezone_index;
}

static void SaveSettings() {
    if (!dirty) return;

    unsigned flags = dirty;
    dirty = 0;

    Settings s("hajimi", true);

    // 音量和唤醒词仅保存本地偏好。
    if (flags & DIRTY_VOLUME)
        s.SetInt("volume", pref.volume);

    if (flags & DIRTY_WATER)
        s.SetBool("water_on", pref.water);

    if (flags & DIRTY_ALARM)
        s.SetBool("alarm_on", pref.alarm);

    if (flags & DIRTY_TIME) {
        s.SetInt("alarm_hour", pref.alarm_hour);
        s.SetInt("alarm_min", pref.alarm_minute);
    }

    if (flags & DIRTY_WAKE)
        s.SetBool("wake_on", pref.wake);

    if (flags & DIRTY_COUNTER)
        s.SetInt("counter", pref.counter);

    if (flags & DIRTY_CITY)
        s.SetInt("weather_city", pref.city);

    if (flags & DIRTY_TIMEZONE)
        s.SetInt("tz_index", pref.timezone_index);
}

// -----------------------------------------------------------------------------
// WiFi 状态缓存
// -----------------------------------------------------------------------------

struct WifiCache {
    bool connected = false;
    bool has_ip = false;
    bool has_rssi = false;

    char ssid[33]{};
    char ip[16]{};

    int rssi = 0;
    int64_t next_query = 0;
};

WifiCache wifi_cache;

char wifi_ssid_lines[32][33]{};

int wifi_ssid_line_count = 0;
int wifi_ssid_page = 0;
bool wifi_ssid_dirty = true;

static void UpdateWifi(int64_t now) {
    if (!inside || leaving) return;

    if (current != SETTINGS_PAGE &&
        current != WIFI_DETAIL_PAGE)
        return;

    if (now < wifi_cache.next_query) return;

    WifiCache fresh{};
    fresh.next_query = now + WIFI_CACHE_MS;

    wifi_ap_record_t ap{};

    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        fresh.connected = true;

        size_t capacity = sizeof(fresh.ssid) - 1;
        size_t bytes = sizeof(ap.ssid);

        if (bytes > capacity) bytes = capacity;

        std::memcpy(fresh.ssid, ap.ssid, bytes);

        fresh.ssid[bytes] = '\0';
        fresh.ssid[sizeof(fresh.ssid) - 1] = '\0';

        fresh.rssi = static_cast<int>(ap.rssi);
        fresh.has_rssi = true;

        esp_netif_t* netif =
            esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");

        if (netif) {
            esp_netif_ip_info_t ip_info{};

            if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK &&
                ip_info.ip.addr != 0) {

                unsigned char octets[4]{};

                std::memcpy(octets,
                            &ip_info.ip.addr,
                            sizeof(octets));

                snprintf(fresh.ip, sizeof(fresh.ip),
                         "%u.%u.%u.%u",
                         static_cast<unsigned>(octets[0]),
                         static_cast<unsigned>(octets[1]),
                         static_cast<unsigned>(octets[2]),
                         static_cast<unsigned>(octets[3]));

                fresh.has_ip = true;
            }
        }
    }

    if (fresh.connected != wifi_cache.connected ||
        std::strcmp(fresh.ssid, wifi_cache.ssid) != 0) {

        wifi_ssid_dirty = true;
        wifi_ssid_page = 0;
    }

    wifi_cache = fresh;
}

// -----------------------------------------------------------------------------
// 节拍器独立音效
// 两个原创短促木质滴答音。
// 16kHz 单声道 Ogg Opus，每个音包含三个 20ms 音频包。
// 强拍约 1140Hz，弱拍约 810Hz。
// 利用现有 Application::PlaySound(std::string_view) 播放。
// 编译期展开音频数据，不在节拍循环中进行 Base64 解码。
// -----------------------------------------------------------------------------

struct Click {
    char data[301]{};

    constexpr explicit Click(const char (&src)[405]) {
        unsigned n = 0;
        unsigned bits = 0;
        unsigned out = 0;

        for (char c : src) {
            if (c == '=' || !c) break;

            unsigned v =
                c >= 'A' && c <= 'Z' ? c - 'A' :
                c >= 'a' && c <= 'z' ? c - 'a' + 26 :
                c >= '0' && c <= '9' ? c - '0' + 52 :
                c == '+' ? 62 : 63;

            n = (n << 6) | v;
            bits += 6;

            if (bits >= 8) {
                bits -= 8;

                data[out++] =
                    static_cast<char>((n >> bits) & 255u);
            }
        }
    }
};

#define HJ_OGG_HEADER \
    "T2dnUwAC" "AAAAAAAA" "AAAAAAAA" "AAAAAPeZ" "Q5oBE09w" "dXNIZWFk" "AQF4AIA+" "AAAAAABP" \
    "Z2dTAAAA" "AAAAAAAA" "AAAAAAAB" "AAAASZW+" "VAEuT3B1" "c1RhZ3MG" "AAAAZmZt" "cGVnAQAA" \
    "ABQAAABl" "bmNvZGVy" "PUxhdmMg" "bGlib3B1" "c09nZ1MA" "BOYKAAAA" "AAAAAAAA"

static constexpr Click strongClick(
    HJ_OGG_HEADER "AAIAAAAA"
    "A76tAzIyMrif7Ih3MpE8SvHEW0kHAsLAjo6KLWWIfOFe/99N6pf0xUu8ov2H6Yqu"
    "4EZExEpXCsuLuJ/PVanaJCH6IyITGtjVMoi87eNbXrjV3dbu/6tVy8xav9KHG+0d"
    "TGCoHUzgxMYAk4u4n8A6bioSRBvJ9nr5HlyYmF3FRCWgnVvLWeiug3r0c0ML/MXf"
    "EGUWqHNFZuZ+7QGCiw=="
);

static constexpr Click weakClick(
    HJ_OGG_HEADER "AAIAAAA0"
    "ivEsAzIyMrif7kGJGw2BfGuNm/VEAhX37AswjRzeHwjorITbvXZ3RQDaaon02mxR"
    "Gr5h7kpsrb6duHvGKj70mozhREf7zbDTqEh8+J2B2U9VJlcdbbihPa50cbAcwjWN"
    "z41R3s/z2Vh+4je4fQpAE7jHJIrMxoVXy9jS9cFSfl3rj32fFJkhMDvPKA1yajQ7"
    "EuCPzaOevL13LGiSXg=="
);

#undef HJ_OGG_HEADER

static_assert(sizeof(strongClick.data) == 301,
              "Invalid strong click size");

static_assert(sizeof(weakClick.data) == 301,
              "Invalid weak click size");

struct BeatClock {
    static constexpr int64_t unit = 60000000LL;

    int bpm = 100;
    bool on = false;

    int64_t origin = 0;
    int64_t base = 0;
    int64_t last = -1;

    int64_t Phase(int64_t us) const {
        return on ? base + (us - origin) * bpm : 0;
    }

    void Speed(int next, int64_t us) {
        next = Clamp(next, 40, 200);

        if (next == bpm) return;

        base = Phase(us);
        origin = us;
        bpm = next;
    }

    void Start(bool enable, int64_t us) {
        on = enable;
        base = 0;
        origin = us;
        last = -1;
    }

    int64_t Due() const {
        return origin +
               ((last + 1) * unit - base + bpm - 1) / bpm;
    }

    void Tick(int64_t us) {
        if (!on || us < origin) return;

        int64_t index = Phase(us) / unit;

        if (index <= last) return;

        // 遇到系统阻塞时跳过已经错过的节拍，避免连续补播。
        last = index;

        const Click& click =
            index % 4 == 0 ? strongClick : weakClick;

        Application::GetInstance().PlaySound(
            {click.data, sizeof(click.data)});
    }
};

BeatClock beat;

// -----------------------------------------------------------------------------
// 原有表情动画
// -----------------------------------------------------------------------------

#if HAJIMI_APPS_ANIMATOR

struct EmotionClip {
    const char* name;
    int period;
    const char* frames[16];
};

static const EmotionClip clips[] = {
    {
        "neutral", 350,
        {
            "neutral", "neutral", "neutral", "neutral",
            "neutral_blink", "neutral", "neutral_2", "neutral_2",
            "neutral_2", "neutral_2", "neutral_2", "neutral_5",
            "neutral", "neutral", "neutral_blink", "neutral"
        }
    },
    {
        "happy", 260,
        {
            "happy", "happy", "happy_wave", "happy_wave2",
            "happy_wave", "happy_wave2", "happy_2", "happy",
            "happy_shake", "happy_shake2", "happy_shake", "happy"
        }
    },
    {
        "laughing", 240,
        {
            "laughing", "laughing_2", "laughing_shake", "laughing_3",
            "laughing_shake", "laughing_2", "laughing", "laughing",
            "laughing_3", "laughing_shake", "laughing_2", "laughing"
        }
    },
    {
        "greeting", 260,
        {
            "greeting", "greeting_wave", "greeting_wave2", "greeting_wave",
            "greeting_wave2", "greeting_2", "greeting_3", "greeting",
            "greeting_wave", "greeting_wave2", "greeting_2", "greeting"
        }
    },
    {
        "loving", 300,
        {
            "loving", "loving", "loving_heart", "loving_heart2",
            "loving_heart", "loving_2", "loving_2", "loving",
            "loving_heart", "loving_heart2", "loving", "loving"
        }
    },
    {
        "sad", 400,
        {
            "sad", "sad", "sad_rain", "sad_rain1",
            "sad_rain2", "sad_rain1", "sad_2", "sad_2",
            "sad_rain", "sad_rain1", "sad_rain2", "sad"
        }
    },
    {
        "crying", 330,
        {
            "crying", "crying_2", "crying_3", "crying_2",
            "crying", "crying_2", "crying_3", "crying_3",
            "crying_2", "crying"
        }
    },
    {
        "melancholy", 450,
        {
            "melancholy", "melancholy", "melancholy1", "melancholy1",
            "melancholy2", "melancholy_3", "melancholy2", "melancholy1",
            "melancholy", "melancholy"
        }
    },
    {
        "relaxed", 410,
        {
            "relaxed", "relaxed", "relaxed_note1", "relaxed_note2",
            "relaxed_2", "relaxed_2", "relaxed_note1", "relaxed_note2",
            "relaxed", "relaxed"
        }
    },
    {
        "sleepy", 500,
        {
            "sleepy", "sleepy", "sleepy_2", "sleepy_2",
            "sleepy_zzz", "sleepy_zzz2", "sleepy_zzz", "sleepy_zzz2",
            "sleepy_2", "sleepy", "sleepy", "sleepy"
        }
    },
    {
        "thinking", 380,
        {
            "thinking", "thinking", "thinking_tilt", "thinking_2",
            "thinking_2", "thinking_3", "thinking_tilt", "thinking",
            "thinking", "thinking_2", "thinking_3", "thinking"
        }
    },
    {
        "surprised", 280,
        {
            "surprised", "surprised_2", "surprised_3", "surprised_3",
            "surprised_2", "surprised", "surprised", "surprised_2",
            "surprised_3", "surprised"
        }
    },
    {
        "shocked", 250,
        {
            "shocked", "shocked_2", "shocked_3", "shocked_2",
            "shocked", "shocked", "shocked_3", "shocked_2",
            "shocked_3", "shocked"
        }
    },
    {
        "angry", 290,
        {
            "angry", "angry", "angry_2", "angry_3",
            "angry_2", "angry_3", "angry", "angry",
            "angry_2", "angry_3", "angry_2", "angry"
        }
    },
    {
        "funny", 260,
        {
            "funny", "funny_2", "funny_3", "funny_2",
            "funny", "funny", "funny_3", "funny_2",
            "funny_3", "funny"
        }
    },
    {
        "silly", 270,
        {
            "silly", "silly_2", "silly_3", "silly_3",
            "silly_2", "silly", "silly_2", "silly_3",
            "silly_2", "silly"
        }
    },
    {
        "cool", 350,
        {
            "cool", "cool", "cool_2", "cool_2",
            "cool_3", "cool_2", "cool", "cool",
            "cool_3", "cool"
        }
    },
    {
        "confident", 340,
        {
            "confident", "confident", "confident_2", "confident_3",
            "confident_3", "confident_2", "confident", "confident",
            "confident_2", "confident"
        }
    },
    {
        "embarrassed", 360,
        {
            "embarrassed", "embarrassed_2", "embarrassed_2",
            "embarrassed_3", "embarrassed_3", "embarrassed_2",
            "embarrassed", "embarrassed", "embarrassed_2",
            "embarrassed"
        }
    },
    {
        "kissy", 300,
        {
            "kissy", "kissy_2", "kissy_3", "kissy_3",
            "kissy_2", "kissy", "kissy", "kissy_2",
            "kissy_3", "kissy"
        }
    },
    {
        "delicious", 330,
        {
            "delicious", "delicious_2", "delicious_3", "delicious_2",
            "delicious", "delicious", "delicious_3", "delicious_2",
            "delicious_3", "delicious"
        }
    },
    {
        "confused", 380,
        {
            "confused", "confused_2", "confused_2", "confused_3",
            "confused_3", "confused_2", "confused", "confused",
            "confused_2", "confused"
        }
    },
    {
        "winking", 250,
        {
            "winking", "winking_2", "winking_3", "winking_2",
            "winking", "winking", "winking_2", "winking_3",
            "winking_2", "winking"
        }
    }
};

constexpr int CLIP_COUNT =
    static_cast<int>(sizeof(clips) / sizeof(clips[0]));

static_assert(CLIP_COUNT == 23, "Emotion table size mismatch");

struct Animator {
    int clip = -1;
    int step = 0;
    int64_t next = 0;
    const char* last = nullptr;

    void Reset() {
        clip = -1;
        step = 0;
        next = 0;
        last = nullptr;
    }

    void Tick(Display* d, const char* state, int64_t now) {
        if (!d || !state) return;

        int index = 0;

        for (int i = 0; i < CLIP_COUNT; ++i) {
            if (std::strcmp(clips[i].name, state) == 0) {
                index = i;
                break;
            }
        }

        if (clip != index) {
            clip = index;
            step = 0;
            next = 0;
        }

        if (now < next) return;

        const EmotionClip& c = clips[clip];

        if (step >= 16 || !c.frames[step])
            step = 0;

        const char* frame = c.frames[step];

        if (frame && (!last || std::strcmp(last, frame) != 0)) {
            d->SetEmotion(frame);
            last = frame;
        }

        ++step;

        if (step >= 16 || !c.frames[step])
            step = 0;

        next = now + c.period;
    }
};

Animator animator;

#endif

static void HomeTick(int64_t now) {
    if (!display || inside || IsGameActive()) return;
    if (notice != NOTICE_NONE) return;

    auto state = Application::GetInstance().GetDeviceState();

    if (state == kDeviceStateIdle) {
        if (clear_home) {
            display->SetStatus("");
            display->SetChatMessage("system", "");

#if HAJIMI_APPS_ANIMATOR
            animator.Reset();
#else
            display->SetEmotion("neutral_2");  // v21 waiting pose
#endif
            clear_home = false;
        }

#if HAJIMI_APPS_ANIMATOR
        animator.Tick(display,
                      local_song_playing ? "relaxed" : "neutral",
                      now);
#endif
    } else {
        clear_home = true;

#if HAJIMI_APPS_ANIMATOR
        if (state == kDeviceStateListening) {
            animator.Tick(display, "thinking", now);
        } else {
            animator.Reset();
        }
#else
        (void)now;
#endif
    }
}

// -----------------------------------------------------------------------------
// 时间及日期
// -----------------------------------------------------------------------------

struct ClockData {
    struct tm value{};
    struct tm zoned{};

    bool valid = false;
    bool zoned_valid = false;

    time_t epoch = 0;
    int64_t next = 0;
};

ClockData clock_data;

static bool ReasonableYear(const struct tm& t) {
    return t.tm_year >= 120 && t.tm_year < 300;
}

static void UpdateZonedClock() {
    clock_data.zoned_valid = false;

    if (clock_data.epoch < static_cast<time_t>(1577836800LL))
        return;

    int index = Clamp(pref.timezone_index, 0, TIMEZONE_COUNT - 1);

    int64_t shifted =
        static_cast<int64_t>(clock_data.epoch) +
        static_cast<int64_t>(timezones[index].offset_minutes) * 60LL;

    time_t adjusted = static_cast<time_t>(shifted);

    if (static_cast<int64_t>(adjusted) != shifted)
        return;

    struct tm result{};

    if (gmtime_r(&adjusted, &result) &&
        ReasonableYear(result)) {

        clock_data.zoned = result;
        clock_data.zoned_valid = true;
    }
}

static void UpdateClock(int64_t now) {
    if (now < clock_data.next) return;

    clock_data.next = now + 500;

    time_t t = std::time(nullptr);
    struct tm local{};

    clock_data.epoch = t;

    clock_data.valid =
        localtime_r(&t, &local) != nullptr &&
        ReasonableYear(local);

    if (clock_data.valid)
        clock_data.value = local;

    UpdateZonedClock();
}

static int DaysInMonth(int year, int month) {
    static const int days[12] = {
        31, 28, 31, 30, 31, 30,
        31, 31, 30, 31, 30, 31
    };

    if (month == 2 &&
        ((year % 4 == 0 && year % 100 != 0) ||
         year % 400 == 0))
        return 29;

    return days[Clamp(month, 1, 12) - 1];
}

static int Weekday(int year, int month, int day) {
    static const int offset[12] = {
        0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4
    };

    int y = year;

    if (month < 3) --y;

    return (y + y / 4 - y / 100 + y / 400 +
            offset[month - 1] + day) % 7;
}

int calendar_month = 2026 * 12;
int alarm_field = 0;
int alarm_last_day = -1;

int64_t alarm_edit_until = 0;
int64_t water_due = 0;

static void CalendarToday() {
    if (clock_data.valid) {
        calendar_month =
            (clock_data.value.tm_year + 1900) * 12 +
            clock_data.value.tm_mon;
    }
}

// -----------------------------------------------------------------------------
// 天气城市与当地时间
// 保留原有城市索引，国外城市追加在列表末尾。
// 伦敦、纽约按现行夏令时规则换算。
// -----------------------------------------------------------------------------

enum CityRule {
    FIXED_CITY,
    UK_DST,
    US_DST
};

struct City {
    const char* name;
    const char* lat;
    const char* lon;
    int minutes = 480;
    CityRule rule = FIXED_CITY;
};

static const City cities[] = {
    {"北京", "39.9042", "116.4074"},
    {"上海", "31.2304", "121.4737"},
    {"广州", "23.1291", "113.2644"},
    {"深圳", "22.5431", "114.0579"},
    {"杭州", "30.2741", "120.1551"},
    {"南京", "32.0603", "118.7969"},
    {"武汉", "30.5928", "114.3055"},
    {"成都", "30.5728", "104.0668"},
    {"重庆", "29.5630", "106.5516"},
    {"西安", "34.3416", "108.9398"},
    {"郑州", "34.7466", "113.6254"},
    {"长沙", "28.2282", "112.9388"},
    {"福州", "26.0745", "119.2965"},
    {"厦门", "24.4798", "118.0894"},
    {"济南", "36.6512", "117.1201"},
    {"青岛", "36.0671", "120.3826"},
    {"沈阳", "41.8057", "123.4315"},
    {"哈尔滨", "45.8038", "126.5349"},
    {"昆明", "25.0389", "102.7183"},
    {"南宁", "22.8170", "108.3665"},
    {"合肥", "31.8206", "117.2272"},
    {"南昌", "28.6820", "115.8579"},
    {"天津", "39.3434", "117.3616"},
    {"海口", "20.0440", "110.1999"},
    {"贵阳", "26.6470", "106.6302"},
    {"石家庄", "38.0428", "114.5149"},
    {"太原", "37.8706", "112.5489"},
    {"兰州", "36.0611", "103.8343"},
    {"乌鲁木齐", "43.8256", "87.6168"},
    {"长春", "43.8171", "125.3235"},
    {"大连", "38.9140", "121.6147"},
    {"苏州", "31.2989", "120.5853"},
    {"东京", "35.6762", "139.6503", 540, FIXED_CITY},
    {"伦敦", "51.5074", "-0.1278", 0, UK_DST},
    {"纽约", "40.7128", "-74.0060", -300, US_DST}
};

constexpr int CITY_COUNT =
    static_cast<int>(sizeof(cities) / sizeof(cities[0]));

static bool CityTime(const City& city,
                     time_t epoch,
                     struct tm& out) {
    if (epoch < static_cast<time_t>(1577836800LL))
        return false;

    struct tm utc{};

    if (!gmtime_r(&epoch, &utc) || !ReasonableYear(utc))
        return false;

    int minutes = city.minutes;
    int year = utc.tm_year + 1900;

    int key =
        ((utc.tm_mon + 1) * 32 + utc.tm_mday) * 24 +
        utc.tm_hour;

    if (city.rule == UK_DST) {
        int march = 31 - Weekday(year, 3, 31);
        int october = 31 - Weekday(year, 10, 31);

        int start = (3 * 32 + march) * 24 + 1;
        int end = (10 * 32 + october) * 24 + 1;

        if (key >= start && key < end)
            minutes += 60;
    } else if (city.rule == US_DST) {
        int march = 8 + Wrap(-Weekday(year, 3, 1), 7);
        int november = 1 + Wrap(-Weekday(year, 11, 1), 7);

        int start = (3 * 32 + march) * 24 + 7;
        int end = (11 * 32 + november) * 24 + 6;

        if (key >= start && key < end)
            minutes += 60;
    }

    int64_t local =
        static_cast<int64_t>(epoch) + minutes * 60LL;

    time_t when = static_cast<time_t>(local);

    return static_cast<int64_t>(when) == local &&
           gmtime_r(&when, &out) != nullptr;
}

// -----------------------------------------------------------------------------
// Open-Meteo 异步天气
// 每次切换城市递增请求版本，旧响应不得覆盖新城市。
// 两个独立请求槽，快速切换时只保留最新的待处理请求。
// -----------------------------------------------------------------------------

struct WeatherCache {
    int temperature = -999;
    int code = -1;
    int64_t next = 0;
};

WeatherCache weather_cache[CITY_COUNT];

struct WeatherJob {
    std::atomic<int> state{0};

    uint32_t version = 0;
    int city = 0;

    int temperature = -999;
    int code = -1;

    char body[4096]{};

    int length = 0;
    bool overflow = false;
};

WeatherJob weather_jobs[2];

std::atomic<uint32_t> weather_version{0};

bool weather_loading = false;

static void RequestWeather() {
    weather_version.fetch_add(1);

    weather_cache[pref.city] = WeatherCache{};

    weather_loading = true;
}

static esp_err_t WeatherEvent(esp_http_client_event_t* event) {
    if (!event || !event->user_data)
        return ESP_OK;

    auto* job = static_cast<WeatherJob*>(event->user_data);

    if (job->version != weather_version.load())
        return ESP_FAIL;

    if (event->event_id != HTTP_EVENT_ON_DATA ||
        !event->data ||
        event->data_len <= 0)
        return ESP_OK;

    if (job->length + event->data_len >=
        static_cast<int>(sizeof(job->body))) {

        job->overflow = true;
        return ESP_FAIL;
    }

    std::memcpy(job->body + job->length,
                event->data,
                static_cast<size_t>(event->data_len));

    job->length += event->data_len;
    job->body[job->length] = '\0';

    return ESP_OK;
}

static void FetchWeather(WeatherJob& job) {
    job.length = 0;
    job.body[0] = '\0';
    job.overflow = false;
    job.temperature = -999;
    job.code = -1;

    if (job.city < 0 || job.city >= CITY_COUNT)
        return;

    if (job.version != weather_version.load())
        return;

    const City& city = cities[job.city];

    char url[320];

    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast"
             "?latitude=%s&longitude=%s"
             "&current=temperature_2m,weather_code"
             "&temperature_unit=celsius"
             "&timezone=auto",
             city.lat, city.lon);

    esp_http_client_config_t config{};

    config.url = url;
    config.timeout_ms = 5000;
    config.buffer_size = 1024;
    config.event_handler = WeatherEvent;
    config.user_data = &job;
    config.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client =
        esp_http_client_init(&config);

    if (!client) return;

    esp_http_client_set_header(client,
                               "Accept",
                               "application/json");

    esp_http_client_set_header(client,
                               "Cache-Control",
                               "no-cache");

    esp_err_t result = esp_http_client_perform(client);

    int status = esp_http_client_get_status_code(client);

    esp_http_client_cleanup(client);

    if (job.version != weather_version.load())
        return;

    if (result != ESP_OK ||
        status != 200 ||
        job.overflow ||
        job.length <= 0)
        return;

    cJSON* json = cJSON_Parse(job.body);

    if (!json) return;

    cJSON* data =
        cJSON_GetObjectItemCaseSensitive(json, "current");

    if (data) {
        cJSON* temperature =
            cJSON_GetObjectItemCaseSensitive(data, "temperature_2m");

        cJSON* code =
            cJSON_GetObjectItemCaseSensitive(data, "weather_code");

        if (cJSON_IsNumber(temperature) &&
            temperature->valuedouble >= -90.0 &&
            temperature->valuedouble <= 70.0) {

            job.temperature =
                static_cast<int>(
                    std::lround(temperature->valuedouble));

            if (cJSON_IsNumber(code))
                job.code = code->valueint;
        }
    }

    cJSON_Delete(json);
}

static void WeatherTask(void* arg) {
    auto* job = static_cast<WeatherJob*>(arg);

    if (job) {
        FetchWeather(*job);
        job->state.store(2);
    }

    vTaskDelete(nullptr);
}

static void WeatherTick(int64_t now) {
    for (auto& job : weather_jobs) {
        if (job.state.load() != 2) continue;

        if (job.version == weather_version.load() &&
            job.city == pref.city) {

            WeatherCache& cache = weather_cache[job.city];

            cache.temperature = job.temperature;
            cache.code = job.code;

            cache.next =
                now + (job.temperature == -999 ? 2 : 20) * MINUTE;

            weather_loading = false;
        }

        job.state.store(0);
    }

    if (!inside || leaving || current != WEATHER)
        return;

    if (!weather_loading &&
        now >= weather_cache[pref.city].next)
        RequestWeather();

    if (!weather_loading) return;

    WeatherJob* free_job = nullptr;

    uint32_t version = weather_version.load();

    for (auto& job : weather_jobs) {
        int state = job.state.load();

        if (state == 0) {
            free_job = &job;
        } else if (job.version == version) {
            return;
        }
    }

    // 请求槽都被占用时，旧任务完成后直接处理最新城市。
    if (!free_job) return;

    free_job->version = version;
    free_job->city = pref.city;
    free_job->temperature = -999;
    free_job->code = -1;
    free_job->length = 0;
    free_job->overflow = false;

    free_job->state.store(1);

    if (xTaskCreate(WeatherTask,
                    "hj_weather",
                    8192,
                    free_job,
                    2,
                    nullptr) != pdPASS) {

        free_job->state.store(0);

        WeatherCache& cache = weather_cache[pref.city];

        cache.temperature = -999;
        cache.code = -1;
        cache.next = now + MINUTE;

        weather_loading = false;
    }
}

static const char* WeatherName(int code) {
    switch (code) {
    case 0:
        return "晴";

    case 1:
    case 2:
        return "多云";

    case 3:
        return "阴";

    case 45:
    case 48:
        return "雾";

    case 51:
    case 53:
    case 55:
        return "毛毛雨";

    case 56:
    case 57:
    case 66:
    case 67:
        return "冻雨";

    case 61:
        return "小雨";

    case 63:
        return "中雨";

    case 65:
        return "大雨";

    case 71:
        return "小雪";

    case 73:
        return "中雪";

    case 75:
        return "大雪";

    case 77:
        return "雪粒";

    case 80:
    case 81:
    case 82:
        return "阵雨";

    case 85:
    case 86:
        return "阵雪";

    case 95:
    case 96:
    case 99:
        return "雷雨";

    default:
        return nullptr;
    }
}

// -----------------------------------------------------------------------------
// 功能状态
// -----------------------------------------------------------------------------

struct Timer {
    int64_t duration = 0;
    int64_t remaining = 0;
    int64_t start = 0;

    bool running = false;
    bool finished = false;

    void Reset(int64_t ms) {
        duration = ms;
        remaining = ms;
        start = 0;
        running = false;
        finished = false;
    }

    int64_t Left(int64_t now) const {
        int64_t left = remaining;

        if (running)
            left -= now - start;

        return left > 0 ? left : 0;
    }

    void Toggle(int64_t now) {
        if (running) {
            remaining = Left(now);
            running = false;
        } else {
            if (remaining <= 0)
                remaining = duration;

            start = now;
            running = true;
            finished = false;
        }
    }

    bool Update(int64_t now) {
        if (!running || Left(now) > 0)
            return false;

        remaining = 0;
        running = false;
        finished = true;

        return true;
    }
};

Timer tomato;
Timer countdown;

bool tomato_rest = false;
int countdown_minutes = 5;

struct StopwatchData {
    bool running = false;

    int64_t start = 0;
    int64_t elapsed = 0;
    int64_t lap = 0;
    int64_t lap_start = 0;

    int lap_count = 0;

    int64_t Value(int64_t now) const {
        return elapsed + (running ? now - start : 0);
    }

    void Toggle(int64_t now) {
        if (running) {
            elapsed += now - start;
            running = false;
        } else {
            start = now;
            running = true;
        }
    }

    void Reset() {
        running = false;
        start = 0;
        elapsed = 0;
        lap = 0;
        lap_start = 0;
        lap_count = 0;
    }

    void Lap(int64_t now) {
        int64_t total = Value(now);

        lap = total - lap_start;
        lap_start = total;

        if (lap_count < 999)
            ++lap_count;
    }
};

StopwatchData stopwatch;

int dice_mode = 0;
int dice_result = 0;
int dice_display = 1;

bool dice_rolling = false;

int64_t dice_end = 0;
int64_t dice_next = 0;

int mole_pos = 4;
int mole_target = 4;
int mole_score = 0;

bool mole_running = false;
bool mole_finished = false;

int64_t mole_next = 0;
int64_t mole_since = 0;
int64_t mole_end = 0;

int64_t breath_start = 0;
int wood_count = 0;
int64_t wood_hit = -1000;
int64_t counter_changed = -1000;

struct MemoryData {
    int cards[8]{};
    bool matched[8]{};
    int flip[8]{};

    int cursor = 0;
    int first = -1;
    int second = -1;
    int pairs = 0;

    int64_t hide_at = 0;
};

MemoryData memory;

constexpr int SNAKE_W = 10;
constexpr int SNAKE_H = 9;
constexpr int SNAKE_MAX = SNAKE_W * SNAKE_H;

struct SnakeData {
    int body[SNAKE_MAX]{};

    int length = 3;
    int direction = 1;
    int turn = 0;
    int food = -1;

    bool running = false;
    bool over = false;
    bool won = false;

    int64_t next = 0;
};

SnakeData snake;

// -----------------------------------------------------------------------------
// 提醒
// -----------------------------------------------------------------------------

static void DismissNotice() {
    if (notice == NOTICE_ALARM)
        alarm_pending.store(false);

    notice = NOTICE_NONE;
    notice_until = 0;
    notice_next_sound = 0;
    clear_home = true;
}

static void ShowNotice(Notice type, int64_t now) {
    if (notice == NOTICE_ALARM && type != NOTICE_ALARM)
        return;

    if (notice == NOTICE_WATER && type != NOTICE_WATER) {
        water_pending.store(false);
        water_due = now + MINUTE;
    }

    notice = type;

    notice_until =
        now + (type == NOTICE_ALARM ? 30000 : 15000);

    notice_next_sound = now + 4000;
    sound_request = true;

    if (type == NOTICE_ALARM)
        alarm_pending.store(true);

    if (type == NOTICE_WATER) {
        water_pending.store(true);
        notice_until = now + 30000;
    }
}

static void AckWater(bool drank, int64_t now) {
    water_pending.store(false);

    water_due =
        now + (drank ? WATER_INTERVAL : WATER_SNOOZE);

    if (notice == NOTICE_WATER)
        DismissNotice();
}

static void SetWater(bool enabled, int64_t now) {
    pref.water = enabled;
    dirty |= DIRTY_WATER;

    AckWater(true, now);
}

static void ReminderTick(int64_t now) {
    int ack = water_ack.exchange(0);

    if (ack != 0)
        AckWater(ack == 1, now);

    if (tomato.Update(now))
        ShowNotice(NOTICE_TOMATO, now);

    if (countdown.Update(now))
        ShowNotice(NOTICE_COUNTDOWN, now);

    if (clock_data.valid &&
        pref.alarm &&
        now >= alarm_edit_until) {

        const struct tm& t = clock_data.value;

        int day = (t.tm_year + 1900) * 400 + t.tm_yday;

        if (t.tm_hour == pref.alarm_hour &&
            t.tm_min == pref.alarm_minute &&
            alarm_last_day != day) {

            alarm_last_day = day;
            ShowNotice(NOTICE_ALARM, now);
        }
    }

    if (notice == NOTICE_ALARM &&
        now >= notice_next_sound &&
        now < notice_until) {

        sound_request = true;
        notice_next_sound = now + 4000;
    }

    if (notice != NOTICE_NONE && now >= notice_until) {
        if (notice == NOTICE_WATER)
            AckWater(false, now);
        else
            DismissNotice();
    }

    if (!pref.water || inside || open_request.load())
        return;

    if (notice != NOTICE_NONE || water_pending.load())
        return;

    if (now < water_due ||
        IsGameActive() ||
        local_song_playing)
        return;

    if (Application::GetInstance().GetDeviceState() !=
        kDeviceStateIdle)
        return;

    ShowNotice(NOTICE_WATER, now);
}

// -----------------------------------------------------------------------------
// 记忆翻牌
// -----------------------------------------------------------------------------

static void ResetMemory() {
    memory = MemoryData{};

    for (int i = 0; i < 8; ++i)
        memory.cards[i] = i % 4;

    for (int i = 7; i > 0; --i) {
        int j = Random(i + 1);
        int temp = memory.cards[i];

        memory.cards[i] = memory.cards[j];
        memory.cards[j] = temp;
    }
}

static void FlipMemory(int64_t now) {
    if (memory.pairs == 4) {
        ResetMemory();
        return;
    }

    int i = memory.cursor;

    if (memory.hide_at ||
        memory.matched[i] ||
        memory.first == i ||
        memory.flip[i] != 0)
        return;

    if (memory.first < 0) {
        memory.first = i;
        return;
    }

    if (memory.flip[memory.first] < 4)
        return;

    memory.second = i;

    if (memory.cards[memory.first] == memory.cards[i]) {
        memory.matched[memory.first] = true;
        memory.matched[i] = true;

        ++memory.pairs;

        memory.first = -1;
        memory.second = -1;

        sound_request = true;
    } else {
        memory.hide_at = now + 950;
    }
}

static void MemoryTick(int64_t now) {
    if (memory.hide_at && now >= memory.hide_at) {
        memory.hide_at = 0;
        memory.first = -1;
        memory.second = -1;
    }

    for (int i = 0; i < 8; ++i) {
        bool open =
            memory.matched[i] ||
            i == memory.first ||
            i == memory.second;

        if (open && memory.flip[i] < 4)
            ++memory.flip[i];

        if (!open && memory.flip[i] > 0)
            --memory.flip[i];
    }
}

// -----------------------------------------------------------------------------
// 贪吃蛇
// -----------------------------------------------------------------------------

static bool SnakeContains(int position, int count) {
    for (int i = 0; i < count; ++i) {
        if (snake.body[i] == position)
            return true;
    }

    return false;
}

static void SnakeFood() {
    if (snake.length >= SNAKE_MAX) {
        snake.won = true;
        snake.over = true;
        snake.running = false;
        snake.food = -1;
        return;
    }

    int target = Random(SNAKE_MAX - snake.length);

    for (int i = 0; i < SNAKE_MAX; ++i) {
        if (SnakeContains(i, snake.length))
            continue;

        if (target-- == 0) {
            snake.food = i;
            return;
        }
    }
}

static void ResetSnake() {
    snake = SnakeData{};

    snake.body[0] = 44;
    snake.body[1] = 43;
    snake.body[2] = 42;

    SnakeFood();
}

static void SnakeTick(int64_t now) {
    if (!snake.running || snake.over || now < snake.next)
        return;

    int interval =
        Clamp(340 - (snake.length - 3) * 6, 130, 340);

    snake.next = now + interval;

    snake.direction = Wrap(snake.direction + snake.turn, 4);
    snake.turn = 0;

    int x = snake.body[0] % SNAKE_W;
    int y = snake.body[0] / SNAKE_W;

    switch (snake.direction) {
    case 0: --y; break;
    case 1: ++x; break;
    case 2: ++y; break;
    case 3: --x; break;
    }

    if (x < 0 || x >= SNAKE_W ||
        y < 0 || y >= SNAKE_H) {

        snake.running = false;
        snake.over = true;
        sound_request = true;
        return;
    }

    int next = y * SNAKE_W + x;
    bool eating = next == snake.food;

    if (SnakeContains(next,
                      eating ? snake.length : snake.length - 1)) {

        snake.running = false;
        snake.over = true;
        sound_request = true;
        return;
    }

    if (eating && snake.length < SNAKE_MAX)
        ++snake.length;

    for (int i = snake.length - 1; i > 0; --i)
        snake.body[i] = snake.body[i - 1];

    snake.body[0] = next;

    if (eating) SnakeFood();
}

// -----------------------------------------------------------------------------
// 其他功能更新
// -----------------------------------------------------------------------------

static void NewMole(int64_t now) {
    int previous = mole_target;

    do {
        mole_target = Random(9);
    } while (mole_target == previous);

    mole_since = now;

    mole_next =
        now + Clamp(1800 - mole_score * 35, 750, 1800);
}

static void MoleTick(int64_t now) {
    if (!mole_running) return;

    if (now >= mole_end) {
        mole_running = false;
        mole_finished = true;
        sound_request = true;
        return;
    }

    if (now >= mole_next)
        NewMole(now);
}

static void StartDice(int64_t now) {
    if (dice_rolling) return;

    dice_rolling = true;
    dice_end = now + 750;
    dice_next = now;

    int limit =
        dice_mode == 0 ? 6 : (dice_mode == 1 ? 100 : 999);

    dice_result = 1 + Random(limit);
}

static void DiceTick(int64_t now) {
    if (!dice_rolling) return;

    if (now >= dice_end) {
        dice_rolling = false;
        dice_display = dice_result;
        sound_request = true;
        return;
    }

    if (now >= dice_next) {
        dice_display = 1 + Random(
            dice_mode == 0 ? 6 : (dice_mode == 1 ? 100 : 999));

        dice_next = now + 75;
    }
}

static void FunctionTick(int64_t now) {
    if (!inside || leaving) return;

    switch (current) {
    case DICE:
        DiceTick(now);
        break;

    case MOLE:
        MoleTick(now);
        break;

    case MEMORY:
        MemoryTick(now);
        break;

    case SNAKE:
        SnakeTick(now);
        break;

    case SETTINGS_PAGE:
    case WIFI_DETAIL_PAGE:
        UpdateWifi(now);
        break;

    default:
        break;
    }
}

// -----------------------------------------------------------------------------
// LVGL 矢量绘制
// -----------------------------------------------------------------------------

struct Pen {
    lv_layer_t* layer;
    int ox;
    int oy;
    int size;

    int X(int x) const {
        return ox + (x * size + 32) / 64;
    }

    int Y(int y) const {
        return oy + (y * size + 32) / 64;
    }

    int S(int n) const {
        return Larger(1, (n * size + 32) / 64);
    }

    void RawRect(int x, int y, int w, int h,
                 uint32_t color, int radius = 0) const {
        if (w <= 0 || h <= 0) return;

        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);

        d.bg_color = lv_color_hex(color);
        d.bg_opa = LV_OPA_COVER;
        d.radius = radius;
        d.border_width = 0;

        lv_area_t area{};

        area.x1 = x;
        area.y1 = y;
        area.x2 = x + w - 1;
        area.y2 = y + h - 1;

        lv_draw_rect(layer, &d, &area);
    }

    void Rect(int x, int y, int w, int h,
              uint32_t color, int radius = 0) const {
        int x1 = X(x);
        int y1 = Y(y);
        int x2 = X(x + w);
        int y2 = Y(y + h);

        RawRect(x1, y1,
                Larger(1, x2 - x1),
                Larger(1, y2 - y1),
                color,
                radius ? S(radius) : 0);
    }

    void Circle(int x, int y, int r, uint32_t color) const {
        int radius = S(r);

        RawRect(X(x) - radius,
                Y(y) - radius,
                radius * 2,
                radius * 2,
                color,
                radius);
    }

    void Line(int x1, int y1, int x2, int y2,
              uint32_t color, int width = 3) const {
        lv_draw_line_dsc_t d;
        lv_draw_line_dsc_init(&d);

        d.p1.x = X(x1);
        d.p1.y = Y(y1);
        d.p2.x = X(x2);
        d.p2.y = Y(y2);

        d.color = lv_color_hex(color);
        d.width = S(width);
        d.opa = LV_OPA_COVER;
        d.round_start = 1;
        d.round_end = 1;

        lv_draw_line(layer, &d);
    }

    void Hand(int x, int y, int length,
              int degree, uint32_t color, int width) const {
        double angle = degree * PI / 180.0;

        int dx = static_cast<int>(
            std::lround(std::sin(angle) * length));

        int dy = static_cast<int>(
            std::lround(std::cos(angle) * length));

        Line(x, y, x + dx, y - dy, color, width);
    }
};

static void SegmentDigit(const Pen& p,
                         int x, int y, int w, int h,
                         int t, char ch, uint32_t color) {
    static const unsigned masks[10] = {
        0x3F, 0x06, 0x5B, 0x4F, 0x66,
        0x6D, 0x7D, 0x07, 0x7F, 0x6F
    };

    if (ch == ':') {
        p.RawRect(x, y + h / 4, t, t, color, t / 2);
        p.RawRect(x, y + 3 * h / 4 - t / 2,
                  t, t, color, t / 2);
        return;
    }

    if (ch == '.') {
        p.RawRect(x, y + h - t, t, t, color, t / 2);
        return;
    }

    if (ch == '-') {
        p.RawRect(x, y + (h - t) / 2,
                  w, t, color, t / 2);
        return;
    }

    if (ch < '0' || ch > '9') return;

    unsigned mask = masks[ch - '0'];

    int half = h / 2;
    int middle = (h - t) / 2;
    int radius = t > 1 ? t / 2 : 0;

    if (mask & 0x01)
        p.RawRect(x + 1, y, w - 2, t, color, radius);

    if (mask & 0x02)
        p.RawRect(x + w - t, y + 1,
                  t, half - 1, color, radius);

    if (mask & 0x04)
        p.RawRect(x + w - t, y + half,
                  t, h - half - 1, color, radius);

    if (mask & 0x08)
        p.RawRect(x + 1, y + h - t,
                  w - 2, t, color, radius);

    if (mask & 0x10)
        p.RawRect(x, y + half,
                  t, h - half - 1, color, radius);

    if (mask & 0x20)
        p.RawRect(x, y + 1,
                  t, half - 1, color, radius);

    if (mask & 0x40)
        p.RawRect(x + 1, y + middle,
                  w - 2, t, color, radius);
}

static void DrawDial(const Pen& p, int seconds,
                     bool second_hand,
                     int cx, int cy, int radius) {
    p.Circle(cx, cy, radius, INK);
    p.Circle(cx, cy, radius - 3, WHITE);

    for (int i = 0; i < 12; ++i) {
        double angle = i * PI / 6.0;

        int r = radius - 6;

        int x = cx + static_cast<int>(
            std::lround(std::sin(angle) * r));

        int y = cy - static_cast<int>(
            std::lround(std::cos(angle) * r));

        p.Circle(x, y, i % 3 == 0 ? 2 : 1, MUTED);
    }

    int hour = (seconds / 3600) % 12;
    int minute = (seconds / 60) % 60;
    int second = seconds % 60;

    p.Hand(cx, cy, radius * 45 / 100,
           hour * 30 + minute / 2, INK, 4);

    p.Hand(cx, cy, radius * 68 / 100,
           minute * 6 + second / 10, BLUE, 3);

    if (second_hand)
        p.Hand(cx, cy, radius * 75 / 100,
               second * 6, RED, 2);

    p.Circle(cx, cy, 3, RED);
}

static void DrawSun(const Pen& p,
                    int cx, int cy, int radius, int phase) {
    for (int i = 0; i < 8; ++i) {
        double angle = (i * 45 + phase) * PI / 180.0;

        int x1 = cx + static_cast<int>(
            std::lround(std::cos(angle) * (radius + 3)));

        int y1 = cy + static_cast<int>(
            std::lround(std::sin(angle) * (radius + 3)));

        int x2 = cx + static_cast<int>(
            std::lround(std::cos(angle) * (radius + 7)));

        int y2 = cy + static_cast<int>(
            std::lround(std::sin(angle) * (radius + 7)));

        p.Line(x1, y1, x2, y2, ORANGE, 3);
    }

    p.Circle(cx, cy, radius, ORANGE);
    p.Circle(cx, cy, radius - 2, GOLD);
}

static void DrawCloud(const Pen& p,
                      int x, int y, uint32_t color) {
    p.Rect(x, y + 10, 43, 15, MUTED, 8);
    p.Circle(x + 12, y + 11, 10, MUTED);
    p.Circle(x + 25, y + 8, 13, MUTED);
    p.Circle(x + 35, y + 14, 8, MUTED);

    p.Rect(x + 2, y + 11, 39, 12, color, 6);
    p.Circle(x + 12, y + 11, 8, color);
    p.Circle(x + 25, y + 8, 11, color);
    p.Circle(x + 34, y + 14, 7, color);
}

static void DrawPips(const Pen& p, int value) {
    value = Clamp(value, 1, 6);

    if (value == 1 || value == 3 || value == 5)
        p.Circle(32, 32, 5, value == 1 ? RED : INK);

    if (value >= 2) {
        p.Circle(19, 19, 4, INK);
        p.Circle(45, 45, 4, INK);
    }

    if (value >= 4) {
        p.Circle(45, 19, 4, INK);
        p.Circle(19, 45, 4, INK);
    }

    if (value == 6) {
        p.Circle(19, 32, 4, INK);
        p.Circle(45, 32, 4, INK);
    }
}

static void DrawIcon(const Pen& p, int id, int a, int b) {
    switch (id) {
    case HONEY:
        p.Rect(10, 16, 44, 42, BROWN, 12);
        p.Rect(13, 19, 38, 36, 0xF6AC36, 10);

        p.Rect(16, 8, 32, 13, BROWN, 4);
        p.Rect(18, 10, 28, 8, GOLD, 3);

        p.Rect(13, 18, 38, 8, 0xFFD868, 4);
        p.Rect(19, 21, 6, 12, 0xFFD868, 3);
        p.Rect(36, 21, 7, 8, 0xFFD868, 3);

        p.Circle(32, 40, 11, 0xFFF3CE);
        p.Circle(28, 38, 4, SKY);
        p.Circle(36, 38, 4, SKY);

        p.Rect(25, 39, 14, 7, 0xF0992D, 4);
        p.Line(30, 40, 30, 45, BROWN, 2);
        p.Line(35, 40, 35, 45, BROWN, 2);
        break;

    case TOMATO:
        p.Circle(24, 35, 20, 0xB94448);
        p.Circle(40, 35, 20, 0xB94448);

        p.Circle(24, 34, 18, RED);
        p.Circle(40, 34, 18, RED);
        p.Rect(20, 27, 24, 28, RED, 12);

        p.Line(31, 18, 30, 6, GREEN, 5);
        p.Line(31, 17, 18, 11, GREEN, 6);
        p.Line(31, 17, 45, 10, GREEN, 6);
        p.Line(31, 17, 42, 22, GREEN, 5);
        p.Line(31, 17, 21, 23, GREEN, 5);

        p.Line(15, 28, 19, 24, 0xFFC4B9, 4);

        p.Circle(33, 37, 12, WHITE);
        p.Hand(33, 37, 7, a < 0 ? 0 : a, INK, 3);
        p.Hand(33, 37, 6, 105, RED, 3);
        p.Circle(33, 37, 2, INK);
        break;

    case CLOCK_PAGE:
        DrawDial(p, a < 0 ? 36630 : a, true, 32, 32, 29);
        break;

    case WEATHER: {
        int code = a;
        int phase = b < 0 ? 0 : b;

        if (code == 0) {
            DrawSun(p, 32, 32, 20, phase);
        } else {
            if (code < 3)
                DrawSun(p, 23, 22, 12, phase);

            bool precipitation = code >= 51;

            DrawCloud(p, 15, precipitation ? 20 : 27,
                      code >= 3 ? 0xCADCEB : WHITE);

            if (code >= 95) {
                p.Line(35, 44, 27, 52, GOLD, 5);
                p.Line(27, 52, 35, 52, GOLD, 4);
                p.Line(35, 52, 29, 60, GOLD, 5);
            } else if ((code >= 71 && code <= 77) ||
                       code == 85 || code == 86) {

                for (int i = 0; i < 3; ++i)
                    p.Circle(23 + i * 13,
                             52 + (i % 2) * 4,
                             3, SKY);
            } else if (precipitation) {
                for (int i = 0; i < 3; ++i)
                    p.Line(26 + i * 12, 48,
                           22 + i * 12, 57, BLUE, 3);
            }
        }
        break;
    }

    case METRONOME: {
        int swing = a < 0 ? -12 : Clamp(a, -19, 19);

        p.Line(23, 9, 10, 54, BROWN, 7);
        p.Line(41, 9, 54, 54, BROWN, 7);

        for (int y = 10; y <= 53; y += 3) {
            int width = 8 + (y - 10) * 13 / 43;

            p.Line(32 - width, y, 32 + width, y, WOOD, 4);
        }

        p.Rect(22, 6, 20, 7, BROWN, 3);
        p.Rect(7, 52, 50, 8, BROWN, 3);
        p.Rect(25, 13, 14, 36, 0xFFF0D8, 3);

        for (int i = 0; i < 5; ++i)
            p.Line(27, 17 + i * 6,
                   33, 17 + i * 6, MUTED, 1);

        p.Line(32, 48, 32 + swing, 8, DARK, 3);
        p.Circle(32 + swing * 3 / 5, 24, 5, RED);
        p.Circle(32, 48, 5, DARK);
        p.Circle(32, 48, 2, GOLD);
        break;
    }

    case DICE:
        p.Rect(5, 5, 54, 54, INK, 12);
        p.Rect(8, 8, 48, 48, WHITE, 10);
        DrawPips(p, a < 1 ? 5 : a);
        break;

    case MOLE: {
        int lift = a < 0 ? 24 : Clamp(a, 0, 24);

        p.Rect(4, 43, 56, 16, 0xA16D44, 8);
        p.Rect(9, 45, 46, 10, 0x68412F, 5);

        if (lift > 0) {
            int y = 39 - lift;

            p.Circle(17, y + 4, 6, BROWN);
            p.Circle(47, y + 4, 6, BROWN);
            p.Circle(17, y + 4, 3, 0xEAB292);
            p.Circle(47, y + 4, 3, 0xEAB292);

            p.Rect(13, y, 38, 51 - y, 0xAE7350, 17);

            p.Circle(24, y + 12, 3, DARK);
            p.Circle(40, y + 12, 3, DARK);

            p.Rect(23, y + 16, 18, 11, 0xF4CBA5, 6);
            p.Circle(32, y + 17, 4, 0x59382C);
            p.Rect(29, y + 22, 6, 5, WHITE, 1);
        }

        p.Rect(5, 51, 54, 9, 0xBF8954, 5);
        break;
    }

    case WATER: {
        int level = a < 0 ? 65 : Clamp(a, 0, 100);

        p.Rect(11, 7, 42, 51, BLUE, 8);
        p.Rect(14, 10, 36, 45, WHITE, 6);

        int height = level * 39 / 100;

        if (height > 0) {
            p.Rect(16, 53 - height, 32, height, SKY, 4);

            p.Rect(16, 53 - height, 32,
                   Smaller(5, height), BLUE, 3);

            if (height > 15) {
                p.Circle(24, 46, 3, WHITE);
                p.Circle(38, 41, 2, WHITE);
            }
        }

        p.Line(9, 8, 55, 8, BLUE, 4);
        p.Line(20, 15, 20, 26, 0xC9ECFD, 3);
        break;
    }

    case STOPWATCH: {
        p.Rect(24, 2, 16, 7, INK, 3);
        p.Rect(28, 7, 8, 7, BLUE, 2);
        p.Line(46, 16, 51, 10, INK, 5);

        p.Circle(32, 36, 25, BLUE);
        p.Circle(32, 36, 21, WHITE);

        for (int i = 0; i < 12; ++i) {
            double r = i * PI / 6.0;

            int x = 32 + static_cast<int>(
                std::lround(std::sin(r) * 17));

            int y = 36 - static_cast<int>(
                std::lround(std::cos(r) * 17));

            p.Circle(x, y, i % 3 == 0 ? 2 : 1, MUTED);
        }

        p.Hand(32, 36, 17, a < 0 ? 45 : a, RED, 3);
        p.Circle(32, 36, 3, INK);
        break;
    }

    case COUNTDOWN: {
        int percent = a < 0 ? 55 : Clamp(a, 0, 100);

        p.Rect(10, 4, 44, 7, BROWN, 3);
        p.Rect(10, 53, 44, 7, BROWN, 3);

        p.Line(16, 12, 16, 20, BLUE, 3);
        p.Line(48, 12, 48, 20, BLUE, 3);
        p.Line(16, 20, 32, 32, BLUE, 3);
        p.Line(48, 20, 32, 32, BLUE, 3);
        p.Line(32, 32, 16, 45, BLUE, 3);
        p.Line(32, 32, 48, 45, BLUE, 3);
        p.Line(16, 45, 16, 52, BLUE, 3);
        p.Line(48, 45, 48, 52, BLUE, 3);

        int top = 17 + (100 - percent) * 11 / 100;

        for (int y = top; y < 29; y += 2) {
            int w = Larger(1, 29 - y);
            p.Line(32 - w, y, 32 + w, y, GOLD, 3);
        }

        int bottom = 49 - (100 - percent) * 11 / 100;

        for (int y = bottom; y <= 50; y += 2) {
            int w = Smaller(13, 3 + y - bottom);
            p.Line(32 - w, y, 32 + w, y, ORANGE, 3);
        }

        if (percent > 0)
            p.Line(32, 30, 32, 39, GOLD, 2);

        break;
    }

    case BREATH: {
        int radius = a < 0 ? 15 : Clamp(a, 9, 18);

        for (int i = 0; i < 6; ++i) {
            double angle = i * PI / 3.0;

            int x = 32 + static_cast<int>(
                std::lround(std::cos(angle) * radius));

            int y = 32 + static_cast<int>(
                std::lround(std::sin(angle) * radius));

            p.Circle(x, y, 11,
                     i % 2 ? 0xA7D9F7 : 0x9ADDCF);
        }

        p.Circle(32, 32, 13, WHITE);
        p.Circle(32, 32, 9, GOLD);
        break;
    }

    case MEMORY:
        p.Rect(6, 8, 34, 44, PURPLE, 6);
        p.Rect(9, 11, 28, 38, LAVENDER, 4);

        p.Rect(24, 14, 34, 44, BLUE, 6);
        p.Rect(27, 17, 28, 38, WHITE, 4);

        p.Circle(36, 32, 6, PINK);
        p.Circle(46, 32, 6, PINK);

        p.Line(33, 35, 41, 44, PINK, 6);
        p.Line(49, 35, 41, 44, PINK, 6);
        p.Line(36, 35, 46, 35, PINK, 6);
        break;

    case SNAKE:
        p.Line(11, 49, 41, 49, GREEN, 12);
        p.Line(41, 49, 41, 32, GREEN, 12);
        p.Line(41, 32, 21, 32, GREEN, 12);
        p.Line(21, 32, 21, 15, GREEN, 12);
        p.Line(21, 15, 42, 15, GREEN, 12);

        p.Rect(34, 6, 23, 19, 0x25896F, 8);

        p.Circle(48, 12, 3, WHITE);
        p.Circle(48, 12, 2, DARK);

        p.Line(56, 18, 61, 18, RED, 2);

        p.Circle(14, 48, 3, MINT);
        p.Circle(25, 48, 3, MINT);
        p.Circle(40, 38, 3, MINT);
        p.Circle(21, 22, 3, MINT);

        p.Circle(53, 47, 6, RED);
        p.Line(53, 41, 56, 37, GREEN, 2);
        break;

    case MOKUGYO: {
        int hit = a < 0 ? 0 : Clamp(a, 0, 12);

        p.Rect(4, 25, 56, 34, BROWN, 17);
        p.Rect(7, 27, 50, 28, WOOD, 14);
        p.Rect(12, 29, 39, 18, 0xEAA86A, 9);

        p.Circle(20, 41, 7, BROWN);
        p.Circle(43, 41, 7, BROWN);

        p.Line(20, 41, 43, 41, 0x6C402B, 4);
        p.Line(14, 51, 49, 51, 0xBE7843, 3);

        p.Line(26, 13 + hit, 57, 5 + hit, BROWN, 5);

        p.Circle(20, 15 + hit, 9, BROWN);
        p.Circle(19, 14 + hit, 7, 0xE1A262);
        p.Circle(17, 12 + hit, 3, 0xF5CD91);
        break;
    }

    case ALARM:
        p.Circle(15, 14, 11, RED);
        p.Circle(49, 14, 11, RED);

        p.Line(19, 10, 44, 10, INK, 3);
        p.Line(17, 50, 11, 59, INK, 5);
        p.Line(47, 50, 53, 59, INK, 5);

        DrawDial(p, a < 0 ? 25200 : a, false, 32, 34, 24);
        break;

    case CALENDAR:
        p.Rect(5, 9, 54, 49, INK, 7);
        p.Rect(8, 12, 48, 43, WHITE, 5);
        p.Rect(8, 12, 48, 13, RED, 4);
        p.Rect(15, 4, 6, 14, MUTED, 3);
        p.Rect(43, 4, 6, 14, MUTED, 3);

        for (int i = 0; i < 6; ++i) {
            int x = 15 + (i % 3) * 13;
            int y = 30 + (i / 3) * 12;

            p.Rect(x, y, 8, 7, i == 4 ? RED : BLUE, 2);
        }
        break;

    case COUNTER:
        p.Rect(16, 4, 32, 12, INK, 6);
        p.Rect(20, 7, 24, 6, SKY, 3);

        p.Rect(6, 13, 52, 47, BLUE, 10);
        p.Rect(10, 17, 44, 38, LIGHT, 7);
        p.Rect(14, 21, 36, 16, DARK, 3);

        for (int i = 0; i < 3; ++i) {
            p.Rect(18 + i * 10, 24, 8, 10, MINT, 2);
            p.Rect(20 + i * 10, 26, 4, 6, DARK, 1);
        }

        p.Circle(32, 46, 7, RED);
        p.Circle(32, 45, 4, 0xFFB9B1);
        break;

    case SETTINGS_PAGE: {
        int rotation = a < 0 ? 0 : a;

        for (int i = 0; i < 8; ++i) {
            double angle = (i * 45 + rotation) * PI / 180.0;

            int x1 = 32 + static_cast<int>(
                std::lround(std::cos(angle) * 18));

            int y1 = 32 + static_cast<int>(
                std::lround(std::sin(angle) * 18));

            int x2 = 32 + static_cast<int>(
                std::lround(std::cos(angle) * 26));

            int y2 = 32 + static_cast<int>(
                std::lround(std::sin(angle) * 26));

            p.Line(x1, y1, x2, y2, MUTED, 10);
        }

        p.Circle(32, 32, 23, MUTED);
        p.Circle(32, 32, 17, 0x88A7C6);
        p.Circle(32, 32, 12, INK);
        p.Circle(32, 32, 8, WHITE);
        break;
    }

    default:
        break;
    }
}

// -----------------------------------------------------------------------------
// 节拍器绘制：呼吸扩散环 + 四拍圆点
// 独立 110x110 绘制区域，圆心 (55,55)。
// 同心环随拍相位由内向外扩散并淡出；强拍珊瑚色更亮更粗，
// 弱拍金色。中央留给 BPM 大字（RenderMetronome 叠加绘制）。
// -----------------------------------------------------------------------------

static void DrawBeatRings(const Pen& p,
                          int progress_permille,
                          int beat_index,
                          int pulse) {
    // v21 warm minimal beat rings in a 110x110 box (raw pixels,
    // q.size=64): cream face, thin rose ring, expanding concentric
    // rings, four beat dots. No swinging parts, no blue.
    Pen q{p.layer, p.ox, p.oy, 64};

    bool playing = beat_index >= 0;
    bool strong = beat_index == 0;

    uint32_t accent = strong ? MET_STRONG : MET_WEAK;
    if (!playing) accent = 0xD8BBA6;  // idle tan

    pulse = Clamp(pulse, 0, 255);
    progress_permille = Clamp(progress_permille, 0, 999);

    // Soft halo + thin rose ring + cream face.
    q.Circle(55, 55, 54, 0xFBE3D3);
    q.Circle(55, 55, 52, MET_EDGE);
    q.Circle(55, 55, 50, MET_PANEL);
    // Faint static guide ring for depth (rose tint, 1px).
    q.Circle(55, 55, 46, 0xF7DCE4);
    q.Circle(55, 55, 45, MET_PANEL);

    if (playing) {
        // Three concentric rings breathing outward: each ring's
        // phase is offset by a third of a beat, radius grows
        // 34 -> 45 while its colour fades into the cream face.
        // Drawn largest first so inner rings never erase outer ones.
        // A fresh ring is born bright at the centre medallion edge
        // exactly on the beat; strong beats are brighter/thicker.
        struct Ring { int radius; int thickness; uint32_t color; };
        Ring rings[3];
        for (int k = 0; k < 3; ++k) {
            int phase = (progress_permille + k * 333) % 1000;
            int radius = 34 + phase * 11 / 1000;
            int fade = 255 - phase * 200 / 1000;  // 255 -> 55
            int strength = fade * (strong ? 255 : 200) / 255;
            rings[k].radius = radius;
            rings[k].thickness = (strong && phase < 350) ? 3 : 2;
            rings[k].color = BlendColor(MET_PANEL, accent, strength);
        }
        // Sort descending by radius (3 elements, simple bubble).
        for (int i = 0; i < 3; ++i) {
            for (int j = i + 1; j < 3; ++j) {
                if (rings[j].radius > rings[i].radius) {
                    Ring tmp = rings[i];
                    rings[i] = rings[j];
                    rings[j] = tmp;
                }
            }
        }
        for (int k = 0; k < 3; ++k) {
            q.Circle(55, 55, rings[k].radius, rings[k].color);
            q.Circle(55, 55,
                     rings[k].radius - rings[k].thickness,
                     MET_PANEL);
        }
    } else {
        // Idle: two quiet static rose-tint rings, nothing moves.
        q.Circle(55, 55, 42, 0xF3D9C8);
        q.Circle(55, 55, 40, MET_PANEL);
        q.Circle(55, 55, 35, 0xF7E3D2);
        q.Circle(55, 55, 33, MET_PANEL);
    }

    // Centre medallion behind the BPM digits (drawn by caller).
    q.Circle(55, 55, 32, 0xFFF1E2);
    q.Circle(55, 55, 31, MET_PANEL);

    // Four beat dots along the bottom inside the ring; the active
    // dot grows with the pulse, strong beat = larger coral dot,
    // weak beats = gold. Inactive dots stay pale tan.
    for (int i = 0; i < 4; ++i) {
        int x = 37 + i * 12;
        bool selected_beat = playing && i == beat_index;
        if (selected_beat) {
            uint32_t halo = BlendColor(MET_PANEL, accent,
                                       90 + pulse * 120 / 255);
            // Halo ring around a cream core.
            q.Circle(x, 93, 8, halo);
            q.Circle(x, 93, 6, MET_PANEL);
            int r = (i == 0 ? 5 : 4) + pulse / 170;
            q.Circle(x, 93, r, accent);
            q.Circle(x - 1, 92, 1, WHITE);
        } else {
            // Cream backing so pale dots stay readable over rings.
            q.Circle(x, 93, 4, MET_PANEL);
            q.Circle(x, 93, i == 0 ? 3 : 2,
                     i == 0 ? 0xE4AC8C : 0xDDB49A);
        }
    }
}

// -----------------------------------------------------------------------------
// LVGL 对象池
// -----------------------------------------------------------------------------

enum GraphicType {
    GRAPH_DIGIT = 100,
    GRAPH_MONTH,
    GRAPH_SNAKE,
    GRAPH_BREATH,
    GRAPH_CARD_BACK,
    GRAPH_IP,
    GRAPH_CELSIUS,
    GRAPH_BEAT_RINGS
};

struct Node {
    lv_obj_t* obj = nullptr;

    int x = -32768;
    int y = -32768;
    int w = -1;
    int h = -1;

    bool used = false;
    bool shown = false;

    void Init(lv_obj_t* parent, bool label = false) {
        obj = label
            ? lv_label_create(parent)
            : lv_obj_create(parent);

        lv_obj_remove_style_all(obj);

        lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);

        lv_obj_set_style_pad_all(obj, 0, 0);
        lv_obj_set_style_border_width(obj, 0, 0);
        lv_obj_set_style_shadow_width(obj, 0, 0);
        lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    }

    bool Place(int nx, int ny, int nw, int nh) {
        used = true;

        bool changed = false;

        if (x != nx || y != ny) {
            x = nx;
            y = ny;

            lv_obj_set_pos(obj, x, y);
            changed = true;
        }

        if (w != nw || h != nh) {
            w = nw;
            h = nh;

            lv_obj_set_size(obj, w, h);
            changed = true;
        }

        if (!shown) {
            shown = true;

            lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
            changed = true;
        }

        return changed;
    }

    void Finish() {
        if (!used && shown) {
            lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
            shown = false;
        }

        used = false;
    }
};

struct Rectangle : Node {
    uint32_t color = 0xFFFFFFFF;
    uint32_t border = 0xFFFFFFFF;

    int radius = -1;
    int border_width = -1;

    void Put(int nx, int ny, int nw, int nh,
             uint32_t c, int r = 0,
             uint32_t bc = 0, int bw = 0) {
        if (nw <= 0 || nh <= 0) return;

        Place(nx, ny, nw, nh);

        if (color != c) {
            color = c;

            lv_obj_set_style_bg_color(obj, lv_color_hex(c), 0);
            lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
        }

        if (radius != r) {
            radius = r;
            lv_obj_set_style_radius(obj, r, 0);
        }

        if (border_width != bw) {
            border_width = bw;
            lv_obj_set_style_border_width(obj, bw, 0);
        }

        if (border != bc) {
            border = bc;

            lv_obj_set_style_border_color(
                obj, lv_color_hex(bc), 0);
        }
    }
};

const lv_font_t* ui_font = nullptr;

static int MeasureText(const char* text, int spacing = 0) {
    if (!text || !text[0] || !ui_font)
        return 0;

    lv_point_t size{};

    lv_text_get_size(&size,
                     text,
                     ui_font,
                     spacing,
                     0,
                     4096,
                     LV_TEXT_FLAG_NONE);

    return static_cast<int>(size.x);
}

struct TextNode : Node {
    std::string text;

    uint32_t color = 0xFFFFFFFF;

    int zoom = 256;
    int spacing = 0;

    void Create(lv_obj_t* parent) {
        Init(parent, true);

        lv_label_set_long_mode(obj, LV_LABEL_LONG_CLIP);
        lv_label_set_text(obj, "");

        lv_obj_set_style_text_font(obj, ui_font, 0);
        lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_letter_space(obj, 0, 0);
        lv_obj_set_style_text_line_space(obj, 0, 0);
    }

    void Put(int nx, int ny, int nw, int nh,
             const char* s, uint32_t c = INK,
             int scale = 256, int gap = 0) {
        if (!s) s = "";

        int fh = lv_font_get_line_height(ui_font);

        int top = nh > fh ? (nh - fh) / 2 : 0;
        int height = nh - top;

        if (height < 1) height = 1;

        bool moved = Place(nx, ny + top, nw, height);

        if (text != s) {
            text = s;
            lv_label_set_text(obj, text.c_str());
        }

        if (color != c) {
            color = c;

            lv_obj_set_style_text_color(
                obj, lv_color_hex(c), 0);
        }

        if (spacing != gap) {
            spacing = gap;
            lv_obj_set_style_text_letter_space(obj, gap, 0);
        }

        if (zoom != scale || (moved && scale != 256)) {
            zoom = scale;

            lv_obj_set_style_transform_pivot_x(
                obj, nw / 2, 0);

            lv_obj_set_style_transform_pivot_y(
                obj, height / 2, 0);

            lv_obj_set_style_transform_scale_x(obj, scale, 0);
            lv_obj_set_style_transform_scale_y(obj, scale, 0);
        }
    }

    void Fit(int nx, int ny, int nw, int nh,
             const char* s, uint32_t c = INK) {
        if (!s) s = "";

        int gap = spacing;

        if (text != s || w != nw || !shown) {
            gap = 0;

            while (gap > -2 && MeasureText(s, gap) > nw)
                --gap;
        }

        Put(nx, ny, nw, nh, s, c, 256, gap);
    }
};

struct Graphic : Node {
    int type = -1;
    int a = -9999;
    int b = -9999;
    int c = -9999;

    uint32_t color = INK;

    void Create(lv_obj_t* parent);

    void Put(int nx, int ny, int nw, int nh,
             int id, int pa = -1, int pb = -1,
             int pc = -1, uint32_t col = INK) {
        bool changed = Place(nx, ny, nw, nh);

        if (type != id ||
            a != pa ||
            b != pb ||
            c != pc ||
            color != col) {

            type = id;
            a = pa;
            b = pb;
            c = pc;
            color = col;

            changed = true;
        }

        if (changed)
            lv_obj_invalidate(obj);
    }

    void Icon(int nx, int ny, int size,
              int id, int pa = -1, int pb = -1) {
        Put(nx, ny, size, size, id, pa, pb);
    }
};

uint8_t snake_pixels[SNAKE_MAX]{};

static void DrawMonth(const Pen& p,
                      int year, int month, int today) {
    int first = Weekday(year, month, 1);
    int total = DaysInMonth(year, month);

    for (int d = 1; d <= total; ++d) {
        int index = first + d - 1;

        int col = index % 7;
        int row = index / 7;

        int x = p.ox + col * 18;
        int y = p.oy + row * 18;

        uint32_t color = col == 0 || col == 6 ? PINK : INK;

        if (d == today) {
            p.RawRect(x + 1, y + 1, 16, 16, BLUE, 6);
            color = WHITE;
        }

        if (d >= 10) {
            SegmentDigit(p, x + 2, y + 3, 6, 12, 2,
                         static_cast<char>('0' + d / 10), color);

            SegmentDigit(p, x + 10, y + 3, 6, 12, 2,
                         static_cast<char>('0' + d % 10), color);
        } else {
            SegmentDigit(p, x + 6, y + 3, 6, 12, 2,
                         static_cast<char>('0' + d), color);
        }
    }
}

static void DrawSnakeBoard(const Pen& p) {
    static const uint32_t colors[] = {
        0xE7F0F6, 0x197B68, 0x64C5A3, 0xEC6380
    };

    for (int i = 0; i < SNAKE_MAX; ++i) {
        int x = p.ox + (i % SNAKE_W) * 11;
        int y = p.oy + (i / SNAKE_W) * 11;

        int state = snake_pixels[i];

        p.RawRect(x, y, 10, 10,
                  colors[state],
                  state == 3 ? 5 : 2);

        if (state == 1) {
            p.RawRect(x + 2, y + 2, 2, 2, WHITE, 1);
            p.RawRect(x + 6, y + 2, 2, 2, WHITE, 1);
        }
    }
}

static void DrawIpAddress(const Pen& p,
                          int width, int height,
                          int pair1, int pair2) {
    char ip[20];

    snprintf(ip, sizeof(ip), "%d.%d.%d.%d",
             (pair1 >> 8) & 255,
             pair1 & 255,
             (pair2 >> 8) & 255,
             pair2 & 255);

    int total = 0;

    for (const char* s = ip; *s; ++s)
        total += *s == '.' ? 4 : 8;

    if (total > 0)
        --total;

    int x = p.ox + (width - total) / 2;
    int y = p.oy + (height - 14) / 2;

    for (const char* s = ip; *s; ++s) {
        if (*s == '.') {
            p.RawRect(x, y + 11, 3, 3, BLUE, 1);
            x += 4;
        } else {
            SegmentDigit(p, x, y, 7, 14, 2, *s, INK);
            x += 8;
        }
    }
}

static void DrawCelsius(const Pen& p) {
    int x = p.ox;
    int y = p.oy;

    p.RawRect(x, y + 1, 6, 6, BLUE, 3);
    p.RawRect(x + 2, y + 3, 2, 2, BG, 1);

    p.RawRect(x + 7, y + 3, 10, 3, BLUE, 1);
    p.RawRect(x + 5, y + 5, 3, 10, BLUE, 1);
    p.RawRect(x + 7, y + 14, 10, 3, BLUE, 1);
}

static void GraphicEvent(lv_event_t* e) {
    auto* g = static_cast<Graphic*>(
        lv_event_get_user_data(e));

    if (!g || !g->obj) return;

    lv_layer_t* layer = lv_event_get_layer(e);

    if (!layer) return;

    lv_area_t area{};

    lv_obj_get_coords(g->obj, &area);

    Pen p{
        layer,
        area.x1,
        area.y1,
        Smaller(g->w, g->h)
    };

    switch (g->type) {
    case GRAPH_DIGIT:
        SegmentDigit(p,
                     area.x1, area.y1,
                     g->w, g->h,
                     g->b,
                     static_cast<char>(g->a),
                     g->color);
        break;

    case GRAPH_MONTH:
        DrawMonth(p, g->a, g->b, g->c);
        break;

    case GRAPH_SNAKE:
        DrawSnakeBoard(p);
        break;

    case GRAPH_BREATH: {
        int radius = g->a;

        int x = area.x1 + g->w / 2;
        int y = area.y1 + g->h / 2;

        p.RawRect(x - radius, y - radius,
                  radius * 2, radius * 2,
                  g->b == 2 ? 0x95DCCB : SKY,
                  radius);

        int inner = Larger(4, radius - 6);

        p.RawRect(x - inner, y - inner,
                  inner * 2, inner * 2,
                  g->b == 2 ? 0xD9F5EB : 0xDAF0FF,
                  inner);

        p.RawRect(x - 5, y - 5, 10, 10, WHITE, 5);
        break;
    }

    case GRAPH_CARD_BACK:
        p.Rect(7, 7, 50, 50, BLUE, 10);
        p.Rect(12, 12, 40, 40, LIGHT, 8);
        p.Circle(32, 32, 12, BLUE);
        p.Circle(32, 32, 7, WHITE);
        break;

    case GRAPH_IP:
        DrawIpAddress(p, g->w, g->h, g->a, g->b);
        break;

    case GRAPH_CELSIUS:
        DrawCelsius(p);
        break;

    case GRAPH_BEAT_RINGS:
        DrawBeatRings(p, g->a, g->b, g->c);
        break;

    default:
        DrawIcon(p, g->type, g->a, g->b);
        break;
    }
}

void Graphic::Create(lv_obj_t* parent) {
    Init(parent);

    lv_obj_add_event_cb(obj,
                        GraphicEvent,
                        LV_EVENT_DRAW_MAIN,
                        this);
}

struct Interface {
    lv_obj_t* root = nullptr;
    lv_obj_t* popup = nullptr;

    Rectangle box[18];
    Graphic art[20];
    TextNode text[16];

    Rectangle popup_bg;
    Graphic popup_icon;
    TextNode popup_title;
    TextNode popup_info;

    bool root_visible = false;
    bool popup_visible = false;

    void Create() {
        if (root) return;

        ui_font =
            lv_obj_get_style_text_font(lv_screen_active(), LV_PART_MAIN);

        if (!ui_font) ui_font = LV_FONT_DEFAULT;

        root = lv_obj_create(lv_layer_top());

        lv_obj_remove_style_all(root);
        lv_obj_set_pos(root, 0, 0);
        lv_obj_set_size(root, SW, SH);

        lv_obj_set_style_bg_color(root, lv_color_hex(BG), 0);
        lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);

        lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(root, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);

        for (auto& r : box) r.Init(root);
        for (auto& g : art) g.Create(root);
        for (auto& t : text) t.Create(root);

        popup = lv_obj_create(lv_layer_top());

        lv_obj_remove_style_all(popup);
        lv_obj_set_pos(popup, 4, 29);
        lv_obj_set_size(popup, 120, 102);

        lv_obj_set_style_bg_opa(popup, LV_OPA_TRANSP, 0);

        lv_obj_clear_flag(popup, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(popup, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(popup, LV_OBJ_FLAG_HIDDEN);

        popup_bg.Init(popup);
        popup_icon.Create(popup);
        popup_title.Create(popup);
        popup_info.Create(popup);
    }

    void ShowRoot(bool show) {
        if (!root || root_visible == show)
            return;

        root_visible = show;

        if (show) {
            lv_obj_clear_flag(root, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(root);

            if (popup_visible)
                lv_obj_move_foreground(popup);
        } else {
            lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);
        }
    }

    void ShowPopup(bool show) {
        if (!popup || popup_visible == show)
            return;

        popup_visible = show;

        if (show) {
            lv_obj_clear_flag(popup, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(popup);
        } else {
            lv_obj_add_flag(popup, LV_OBJ_FLAG_HIDDEN);
        }
    }

    void Finish() {
        for (auto& r : box) r.Finish();
        for (auto& g : art) g.Finish();
        for (auto& t : text) t.Finish();
    }
};

Interface ui;

// -----------------------------------------------------------------------------
// SSID UTF-8 安全分行
// -----------------------------------------------------------------------------

static int Utf8Length(const unsigned char* s, int remaining) {
    if (!s || remaining <= 0) return 0;

    unsigned char first = s[0];

    if (first < 0x80) return 1;

    int count = 0;

    if (first >= 0xC2 && first <= 0xDF)
        count = 2;
    else if (first >= 0xE0 && first <= 0xEF)
        count = 3;
    else if (first >= 0xF0 && first <= 0xF4)
        count = 4;
    else
        return 0;

    if (remaining < count) return 0;

    for (int i = 1; i < count; ++i) {
        if ((s[i] & 0xC0) != 0x80)
            return 0;
    }

    if (count == 3) {
        if (first == 0xE0 && s[1] < 0xA0) return 0;
        if (first == 0xED && s[1] >= 0xA0) return 0;
    }

    if (count == 4) {
        if (first == 0xF0 && s[1] < 0x90) return 0;
        if (first == 0xF4 && s[1] >= 0x90) return 0;
    }

    return count;
}

static void PrepareWifiSsid() {
    if (!wifi_ssid_dirty || !ui_font) return;

    wifi_ssid_dirty = false;
    wifi_ssid_page = 0;
    wifi_ssid_line_count = 0;

    std::memset(wifi_ssid_lines, 0, sizeof(wifi_ssid_lines));

    if (!wifi_cache.connected || !wifi_cache.ssid[0]) {
        snprintf(wifi_ssid_lines[0],
                 sizeof(wifi_ssid_lines[0]), "--");

        wifi_ssid_line_count = 1;
        return;
    }

    const unsigned char* bytes =
        reinterpret_cast<const unsigned char*>(wifi_cache.ssid);

    int length = static_cast<int>(std::strlen(wifi_cache.ssid));

    int offset = 0;
    int line = 0;
    int used = 0;

    while (offset < length && line < 32) {
        int n = Utf8Length(bytes + offset, length - offset);

        char glyph[5]{};

        if (n <= 0) {
            glyph[0] = '?';
            n = 1;
        } else if (n == 1 &&
                   (bytes[offset] < 32 || bytes[offset] == 127)) {
            glyph[0] = ' ';
        } else {
            std::memcpy(glyph, bytes + offset,
                        static_cast<size_t>(n));
        }

        int glyph_bytes = static_cast<int>(std::strlen(glyph));

        char trial[38]{};

        std::memcpy(trial,
                    wifi_ssid_lines[line],
                    static_cast<size_t>(used));

        std::memcpy(trial + used,
                    glyph,
                    static_cast<size_t>(glyph_bytes));

        trial[used + glyph_bytes] = '\0';

        if (used > 0 &&
            (used + glyph_bytes > 32 ||
             MeasureText(trial) > 122)) {

            ++line;
            used = 0;

            if (line >= 32) break;
        }

        if (used + glyph_bytes <= 32) {
            std::memcpy(wifi_ssid_lines[line] + used,
                        glyph,
                        static_cast<size_t>(glyph_bytes));

            used += glyph_bytes;

            wifi_ssid_lines[line][used] = '\0';
        }

        offset += n;
    }

    wifi_ssid_line_count = Clamp(line + 1, 1, 32);
}

// -----------------------------------------------------------------------------
// 公共页面组件
// -----------------------------------------------------------------------------

static void Number(const char* s, int y, int unit,
                   uint32_t color = INK,
                   int field = -1,
                   int center_x = 64) {
    if (!s) return;

    int length = static_cast<int>(std::strlen(s));

    if (length <= 0) return;
    if (length > 10) length = 10;

    int width = 0;

    for (;;) {
        width = 0;

        for (int i = 0; i < length; ++i) {
            width += (s[i] == ':' || s[i] == '.')
                         ? unit
                         : unit * 5;

            if (i + 1 < length)
                width += unit;
        }

        if (width <= 124 || unit <= 1) break;

        --unit;
    }

    int x = Clamp(center_x - width / 2, 0, SW - width);
    int height = unit * 9;
    int part = 0;

    for (int i = 0; i < length; ++i) {
        char ch = s[i];

        int w =
            (ch == ':' || ch == '.') ? unit : unit * 5;

        uint32_t digit_color = color;

        if (field >= 0 && ch != ':')
            digit_color = field == part ? PINK : MUTED;

        ui.art[10 + i].Put(
            x, y, w, height,
            GRAPH_DIGIT,
            static_cast<unsigned char>(ch),
            unit, 0, digit_color);

        if (ch == ':') ++part;

        x += w + unit;
    }
}

static void Header(int icon, const char* title) {
    ui.box[0].Put(0, 0, 128, 26, WHITE);
    ui.box[1].Put(0, 25, 128, 1, LINE);

    ui.art[0].Icon(3, 1, 24, icon);

    ui.text[0].Put(29, 0, 97, 25, title, INK);
}

static void Footer(const char* text) {
    ui.box[16].Put(0, 136, 128, 1, LINE);
    ui.text[15].Put(0, 137, 128, 23, text, MUTED);
}

static void Progress(int y, int percent, uint32_t color) {
    percent = Clamp(percent, 0, 100);

    ui.box[12].Put(6, y, 116, 8, LINE, 4);

    int width = percent * 116 / 100;

    if (width > 0)
        ui.box[13].Put(6, y, width, 8, color, 4);
}

static void PageDots(int page, int count, int y) {
    int spacing = 12;

    int start =
        (128 - ((count - 1) * spacing + 7)) / 2;

    for (int i = 0; i < count; ++i) {
        bool chosen = i == page;

        ui.box[10 + i].Put(start + i * spacing,
                           y, 7, 7,
                           chosen ? BLUE : BG,
                           4,
                           chosen ? BLUE : 0x90A9C1,
                           1);
    }
}

static void FormatTimer(char* out, size_t size, int64_t ms) {
    int seconds = static_cast<int>((ms + 999) / 1000);

    if (seconds < 0) seconds = 0;

    snprintf(out, size, "%02d:%02d",
             seconds / 60, seconds % 60);
}

static void FormatStopwatch(char* out, size_t size, int64_t ms) {
    if (ms < 0) ms = 0;

    int seconds = static_cast<int>((ms / 1000) % 360000);
    int tenth = static_cast<int>((ms / 100) % 10);

    if (seconds < 3600) {
        snprintf(out, size, "%02d:%02d.%d",
                 seconds / 60, seconds % 60, tenth);
    } else {
        snprintf(out, size, "%02d:%02d:%02d",
                 seconds / 3600,
                 (seconds / 60) % 60,
                 seconds % 60);
    }
}

// -----------------------------------------------------------------------------
// 主页菜单
// -----------------------------------------------------------------------------

static void RenderMenu(int64_t now) {
    int page = selected / PAGE_SIZE;

    int elapsed =
        Clamp(static_cast<int>(now - selection_time), 0, 300);

    for (int row = 0; row < PAGE_SIZE; ++row) {
        int index = page * PAGE_SIZE + row;

        if (index >= ITEM_COUNT) continue;

        bool chosen = index == selected;

        int y = 1 + row * 37;

        int icon_size = 28;
        int zoom = 256;

        if (chosen) {
            if (elapsed < 50) {
                icon_size = 29;
                zoom = 256;
            } else if (elapsed < 100) {
                icon_size = 32;
                zoom = 270;
            } else if (elapsed < 150) {
                icon_size = 35;
                zoom = 282;
            } else if (elapsed < 200) {
                icon_size = 34;
                zoom = 268;
            } else {
                icon_size = 33;
                zoom = 256;
            }
        }

        ui.box[row].Put(1, y, 126, 36,
                        chosen ? 0xCBE7FF : WHITE,
                        8,
                        chosen ? 0x8ABEEA : WHITE,
                        chosen ? 1 : 0);

        if (chosen)
            ui.box[4].Put(2, y + 8, 3, 20, BLUE, 2);

        int x = 5 + (35 - icon_size) / 2;
        int iy = y + (36 - icon_size) / 2;

        ui.art[row].Icon(x, iy, icon_size, index);

        ui.text[row].Put(40, y + 1, 82, 34,
                         names[index],
                         chosen ? 0x173E67 : INK,
                         zoom,
                         chosen ? 1 : 0);
    }

    PageDots(page, PAGE_COUNT, 151);
}

// -----------------------------------------------------------------------------
// 番茄钟、倒计时
// -----------------------------------------------------------------------------

static void RenderTimer(int64_t now, bool is_tomato) {
    Timer& timer = is_tomato ? tomato : countdown;

    int64_t left = timer.Left(now);

    int percent = timer.duration > 0
        ? static_cast<int>(left * 100 / timer.duration)
        : 0;

    const char* title;

    if (timer.finished) {
        title = "已完成";
    } else if (is_tomato) {
        title = tomato_rest ? "休息时间" : "专注时间";
    } else {
        title = "倒计时";
    }

    Header(is_tomato ? TOMATO : COUNTDOWN, title);

    ui.art[1].Icon(36, 28, 56,
                   is_tomato ? TOMATO : COUNTDOWN,
                   is_tomato
                       ? (100 - percent) * 360 / 100
                       : percent);

    char text[24];

    FormatTimer(text, sizeof(text), left);

    Number(text, 85, 3, is_tomato ? RED : BLUE);

    Progress(120, percent, is_tomato ? RED : BLUE);

    if (is_tomato) {
        Footer(timer.finished ? "#下一轮 ↑重置" : "#启停 ↑重置");
    } else {
        Footer(timer.running ? "#停止计时" : "↑↓调分 #启停");
    }
}

// -----------------------------------------------------------------------------
// 时钟
// -----------------------------------------------------------------------------

static void RenderClock() {
    Header(CLOCK_PAGE, "时钟");

    const TimeZoneEntry& zone =
        timezones[pref.timezone_index];

    char offset[24];

    FormatZoneOffset(offset, sizeof(offset), zone.offset_minutes);

    if (!clock_data.zoned_valid) {
        ui.text[1].Fit(0, 33, 128, 26, zone.name, INK);
        ui.text[2].Fit(0, 60, 128, 24, offset, BLUE);

        Number("--:--:--", 89, 3, MUTED);

        ui.text[3].Put(0, 123, 128, 27,
                       "尚未校时", MUTED);
        return;
    }

    const struct tm& t = clock_data.zoned;

    int seconds =
        t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;

    ui.art[1].Icon(3, 27, 55, CLOCK_PAGE, seconds);

    ui.text[1].Fit(58, 29, 68, 25, zone.name, INK);
    ui.text[2].Fit(57, 54, 70, 24, offset, BLUE);

    char time_text[32];
    char date_text[40];

    snprintf(time_text, sizeof(time_text),
             "%02d:%02d:%02d",
             t.tm_hour, t.tm_min, t.tm_sec);

    snprintf(date_text, sizeof(date_text),
             "%04d-%02d-%02d",
             t.tm_year + 1900,
             t.tm_mon + 1,
             t.tm_mday);

    Number(time_text, 85, 3, INK);

    ui.text[3].Fit(0, 113, 128, 23, date_text, BLUE);

    Footer(weekday_names[Clamp(t.tm_wday, 0, 6)]);
}

// -----------------------------------------------------------------------------
// 天气
// 城市、天气、温度和当地时间统一绑定 pref.city。
// 切换城市时立即清除旧数据，并显示新城市当地时间。
// -----------------------------------------------------------------------------

static void RenderWeather(int64_t now) {
    const City& city = cities[pref.city];
    const WeatherCache& cache = weather_cache[pref.city];

    ui.box[0].Put(0, 0, 128, 24, WHITE);
    ui.box[1].Put(0, 24, 128, 1, LINE);

    ui.text[0].Fit(1, 0, 126, 24, city.name, INK);

    const char* condition = WeatherName(cache.code);

    if (weather_loading) {
        ui.text[1].Put(0, 29, 128, 30,
                       "获取中", BLUE);

        int phase = static_cast<int>((now / 250) % 3);

        for (int i = 0; i < 3; ++i) {
            ui.box[3 + i].Put(51 + i * 10,
                              60, 6, 6,
                              i == phase ? BLUE : LINE, 3);
        }
    } else if (cache.temperature == -999) {
        ui.text[1].Put(0, 30, 128, 34,
                       "暂无数据", MUTED);
    } else {
        int phase = static_cast<int>((now / 400) % 6) * 5;

        if (condition) {
            ui.art[1].Icon(3, 26, 43,
                           WEATHER, cache.code, phase);
        }

        ui.text[1].Fit(47, 25, 79, 22,
                       condition ? condition : "暂无数据",
                       INK);

        char temp[24];

        snprintf(temp, sizeof(temp), "%d", cache.temperature);

        int number_width = Clamp(MeasureText(temp), 10, 46);

        int start_x = 47 + (79 - number_width - 20) / 2;

        ui.text[2].Fit(start_x, 46,
                       number_width + 2, 23, temp, BLUE);

        ui.art[2].Put(start_x + number_width + 3,
                      48, 18, 18, GRAPH_CELSIUS);
    }

    ui.box[2].Put(6, 69, 116, 1, LINE);

    char city_time_name[48];

    snprintf(city_time_name, sizeof(city_time_name),
             "%s时间", city.name);

    ui.text[3].Fit(1, 70, 126, 22, city_time_name, BLUE);

    struct tm local{};

    if (CityTime(city, clock_data.epoch, local)) {
        char date[40];
        char time_week[48];

        snprintf(date, sizeof(date),
                 "%04d-%02d-%02d",
                 local.tm_year + 1900,
                 local.tm_mon + 1,
                 local.tm_mday);

        snprintf(time_week, sizeof(time_week),
                 "%02d:%02d %s",
                 local.tm_hour,
                 local.tm_min,
                 weekday_names[Clamp(local.tm_wday, 0, 6)]);

        ui.text[4].Fit(1, 92, 126, 22, date, INK);
        ui.text[5].Fit(1, 114, 126, 22, time_week, INK);
    } else {
        ui.text[4].Put(0, 98, 128, 30,
                       "尚未校时", MUTED);
    }

    Footer("↑↓城市 #刷新");
}

// -----------------------------------------------------------------------------
// 节拍器
// 0-109 呼吸扩散环 + 中央 BPM 大字 + 四拍圆点
// 112-131 BPM / 4/4 标注
// 137-159 操作提示
// -----------------------------------------------------------------------------

static void RenderMetronome() {
    // v21: cream background, rose ring, coral/gold expanding beat
    // rings, deep-brown BPM in the centre, light-brown
    // footer. Ring phase/pulse interpolated from the beat clock
    // every frame; click sounds unchanged.
    ui.box[0].Put(0, 0, 128, 160, MET_BG);

    int64_t us = esp_timer_get_time();
    int64_t phase = beat.Phase(us);
    if (phase < 0) phase = 0;

    int beat_index = -1;
    int pulse = 0;
    int progress_permille = 0;

    if (beat.on) {
        int64_t whole = phase / BeatClock::unit;
        int64_t fraction = phase % BeatClock::unit;

        beat_index = static_cast<int>(whole % 4);
        progress_permille = static_cast<int>(
            fraction * 1000 / BeatClock::unit);

        int64_t elapsed_us = fraction / beat.bpm;

        int pulse_length =
            beat_index == 0 ? 170000 : 120000;

        if (elapsed_us < pulse_length) {
            pulse = static_cast<int>(
                (pulse_length - elapsed_us) * 255 /
                pulse_length);
        }
    }

    ui.art[1].Put(9, 0, 110, 110,
                  GRAPH_BEAT_RINGS,
                  progress_permille,
                  beat_index,
                  pulse);

    uint32_t accent =
        beat_index == 0 ? MET_STRONG : MET_WEAK;

    if (!beat.on)
        accent = MET_MUTED;

    // BPM large in the centre of the ring (segment digits, unit 4
    // = 36px tall; ring centre is at y=55).
    char bpm_text[16];
    snprintf(bpm_text, sizeof(bpm_text), "%d", beat.bpm);

    Number(bpm_text, 37, 4,
           beat.on ? MET_TEXT : MET_MUTED,
           -1, 64);

    ui.text[1].Fit(24, 111, 80, 20, "BPM · 4/4", accent);

    ui.box[16].Put(6, 136, 116, 1, 0xF0D5C2);

    ui.text[15].Fit(0, 137, 128, 23,
                    beat.on ? "↑↓调速 #停" : "↑↓调速 #启",
                    MET_MUTED);
}

// -----------------------------------------------------------------------------
// 骰子抽签
// -----------------------------------------------------------------------------

static void RenderDice(int64_t now) {
    static const char* const modes[] = {
        "掷骰子", "抽签", "随机数"
    };

    Header(DICE, modes[dice_mode]);

    int offset = 0;

    if (dice_rolling) {
        static const int positions[] = {-3, 1, 3, 0};
        offset = positions[(now / 75) % 4];
    }

    int shown = dice_rolling ? dice_display : dice_result;

    ui.art[1].Icon(32 + offset, 28, 64, DICE,
                   shown > 0 ? (shown - 1) % 6 + 1 : 5);

    char text[24];

    if (shown <= 0)
        snprintf(text, sizeof(text), "--");
    else
        snprintf(text, sizeof(text), "%d", shown);

    Number(text, 99, 3, dice_rolling ? ORANGE : BLUE);

    Footer("↑↓切换 #抽取");
}

// -----------------------------------------------------------------------------
// 打地鼠
// -----------------------------------------------------------------------------

static void RenderMole(int64_t now) {
    char title[48];

    if (mole_running) {
        int sec =
            static_cast<int>((mole_end - now + 999) / 1000);

        sec = Larger(0, sec);

        snprintf(title, sizeof(title), "%d分 %d秒",
                 mole_score, sec);
    } else if (mole_finished) {
        snprintf(title, sizeof(title), "得分%d", mole_score);
    } else {
        snprintf(title, sizeof(title), "打地鼠");
    }

    Header(MOLE, title);

    for (int i = 0; i < 9; ++i) {
        int x = 12 + (i % 3) * 35;
        int y = 28 + (i / 3) * 35;

        bool chosen = i == mole_pos;

        ui.box[2 + i].Put(x, y, 33, 33,
                          chosen ? LIGHT : WHITE,
                          7,
                          chosen ? BLUE : LINE,
                          chosen ? 2 : 1);

        int lift = 0;

        if (mole_running && i == mole_target) {
            int entered =
                static_cast<int>(now - mole_since);

            int remaining =
                static_cast<int>(mole_next - now);

            lift = Clamp(entered * 24 / 200, 0, 24);

            if (remaining < 150) {
                lift = Smaller(
                    lift,
                    Clamp(remaining * 24 / 150, 0, 24));
            }
        } else if (!mole_running && i == 4) {
            lift = 24;
        }

        ui.art[1 + i].Icon(x + 2, y + 2, 29, MOLE, lift);
    }

    Footer(mole_running ? "↑↓选择 #打" : "#开始游戏");
}

// -----------------------------------------------------------------------------
// 喝水提醒
// -----------------------------------------------------------------------------

static void RenderWater(int64_t now) {
    Header(WATER, pref.water ? "提醒已开" : "提醒已关");

    int wave = static_cast<int>((now / 120) % 12);

    if (wave > 6) wave = 12 - wave;

    int level = pref.water ? 65 + wave * 2 : 20;

    ui.art[1].Icon(30, 27, 68, WATER, level);

    char text[48];

    if (pref.water) {
        int64_t left = water_due - now;

        if (left < 0) left = 0;

        snprintf(text, sizeof(text), "还有%d分钟",
                 static_cast<int>((left + 59999) / 60000));
    } else {
        snprintf(text, sizeof(text), "间隔45分钟");
    }

    ui.text[1].Put(0, 101, 128, 25, text, BLUE);

    Footer("↓开关 #已喝");
}

// -----------------------------------------------------------------------------
// 秒表
// -----------------------------------------------------------------------------

static void RenderStopwatch(int64_t now) {
    Header(STOPWATCH, "秒表");

    int64_t elapsed = stopwatch.Value(now);

    int degree =
        static_cast<int>((elapsed % 60000) * 360 / 60000);

    ui.art[1].Icon(38, 27, 52, STOPWATCH, degree);

    char time_text[32];

    FormatStopwatch(time_text, sizeof(time_text), elapsed);

    Number(time_text, 81, 3, stopwatch.running ? GREEN : INK);

    char lap_text[48];

    if (stopwatch.lap_count > 0) {
        int seconds =
            static_cast<int>((stopwatch.lap / 1000) % 6000);

        snprintf(lap_text, sizeof(lap_text),
                 "圈%02d:%02d.%d",
                 seconds / 60,
                 seconds % 60,
                 static_cast<int>((stopwatch.lap / 100) % 10));
    } else {
        snprintf(lap_text, sizeof(lap_text), "#启停");
    }

    ui.text[1].Put(0, 110, 128, 24, lap_text, MUTED);

    Footer("↑清零 ↓记圈");
}

// -----------------------------------------------------------------------------
// 呼吸放松
// -----------------------------------------------------------------------------

static void RenderBreath(int64_t now) {
    Header(BREATH, "呼吸放松");

    int t = static_cast<int>((now - breath_start) % 14000);

    int radius = 15;
    int seconds = 0;
    int phase = 0;

    const char* name = "";

    if (t < 4000) {
        phase = 0;
        name = "吸气";

        radius = 15 + t * 25 / 4000;
        seconds = (4000 - t + 999) / 1000;
    } else if (t < 6000) {
        phase = 1;
        name = "屏息";

        radius = 40;
        seconds = (6000 - t + 999) / 1000;
    } else if (t < 12000) {
        phase = 2;
        name = "呼气";

        radius = 40 - (t - 6000) * 25 / 6000;
        seconds = (12000 - t + 999) / 1000;
    } else {
        phase = 3;
        name = "放松";

        radius = 15;
        seconds = (14000 - t + 999) / 1000;
    }

    ui.art[1].Put(22, 28, 84, 84,
                  GRAPH_BREATH, radius, phase);

    char text[40];

    snprintf(text, sizeof(text), "%s %d秒", name, seconds);

    ui.text[1].Put(0, 112, 128, 23, text, INK);

    Footer("#重新开始");
}

// -----------------------------------------------------------------------------
// 记忆翻牌
// -----------------------------------------------------------------------------

static void RenderMemory() {
    static const int symbols[] = {
        HONEY, TOMATO, BREATH, DICE
    };

    char title[48];

    if (memory.pairs == 4)
        snprintf(title, sizeof(title), "配对成功");
    else
        snprintf(title, sizeof(title), "配对%d组", memory.pairs);

    Header(MEMORY, title);

    for (int i = 0; i < 8; ++i) {
        int x = 3 + (i % 4) * 31;
        int y = 31 + (i / 4) * 50;

        int progress = memory.flip[i];
        int width = 27;

        if (progress == 1 || progress == 3)
            width = 15;
        else if (progress == 2)
            width = 5;

        bool chosen = i == memory.cursor;
        bool front = progress >= 3;

        uint32_t background =
            memory.matched[i] ? MINT :
            front ? WHITE : LIGHT;

        int bx = x + (27 - width) / 2;

        ui.box[2 + i].Put(bx, y, width, 45,
                          background, 6,
                          chosen ? PINK :
                          memory.matched[i] ? GREEN : BLUE,
                          chosen ? 2 : 1);

        if (width >= 13) {
            int size = Smaller(23, width - 2);

            int ax = x + (27 - size) / 2;
            int ay = y + (45 - size) / 2;

            ui.art[1 + i].Icon(
                ax, ay, size,
                front ? symbols[memory.cards[i]] : GRAPH_CARD_BACK);
        }
    }

    Footer(memory.pairs == 4 ? "#再来一次" : "↑↓选牌 #翻");
}

// -----------------------------------------------------------------------------
// 贪吃蛇
// -----------------------------------------------------------------------------

static void UpdateSnakePixels(Graphic& g) {
    uint8_t state[SNAKE_MAX]{};

    if (snake.food >= 0 && snake.food < SNAKE_MAX)
        state[snake.food] = 3;

    for (int i = 0; i < snake.length; ++i)
        state[snake.body[i]] = i == 0 ? 1 : 2;

    lv_area_t bounds{};

    lv_obj_get_coords(g.obj, &bounds);

    for (int i = 0; i < SNAKE_MAX; ++i) {
        if (snake_pixels[i] == state[i]) continue;

        snake_pixels[i] = state[i];

        lv_area_t area{};

        area.x1 = bounds.x1 + (i % SNAKE_W) * 11;
        area.y1 = bounds.y1 + (i / SNAKE_W) * 11;
        area.x2 = area.x1 + 9;
        area.y2 = area.y1 + 9;

        lv_obj_invalidate_area(g.obj, &area);
    }
}

static void RenderSnake() {
    char title[48];

    if (snake.won)
        snprintf(title, sizeof(title), "挑战成功");
    else if (snake.over)
        snprintf(title, sizeof(title), "结束%d分",
                 snake.length - 3);
    else
        snprintf(title, sizeof(title), "得分%d",
                 snake.length - 3);

    Header(SNAKE, title);

    ui.box[2].Put(6, 28, 116, 105, WHITE, 5, LINE, 1);

    bool new_board =
        ui.art[1].type != GRAPH_SNAKE || !ui.art[1].shown;

    ui.art[1].Put(9, 31, 110, 99, GRAPH_SNAKE);

    UpdateSnakePixels(ui.art[1]);

    if (new_board)
        lv_obj_invalidate(ui.art[1].obj);

    Footer(snake.over ? "#重新开始" :
           snake.running ? "↑↓转向 #停" : "#开始游戏");
}

// -----------------------------------------------------------------------------
// 敲木鱼
// -----------------------------------------------------------------------------

static void RenderWood(int64_t now) {
    Header(MOKUGYO, "敲木鱼");

    int elapsed = static_cast<int>(now - wood_hit);
    int hit = 0;

    if (elapsed >= 0 && elapsed < 100)
        hit = elapsed * 12 / 100;
    else if (elapsed >= 100 && elapsed < 250)
        hit = (250 - elapsed) * 12 / 150;

    ui.art[1].Icon(27, 27, 74, MOKUGYO, hit);

    char text[32];

    snprintf(text, sizeof(text), "%d", wood_count);

    Number(text, 103, 3, hit > 0 ? ORANGE : BROWN);

    Footer("#敲击 ↑清零");
}

// -----------------------------------------------------------------------------
// 闹钟
// -----------------------------------------------------------------------------

static void RenderAlarm() {
    Header(ALARM, pref.alarm ? "闹钟已开" : "闹钟已关");

    int seconds =
        pref.alarm_hour * 3600 + pref.alarm_minute * 60;

    ui.art[1].Icon(37, 27, 54, ALARM, seconds);

    char text[24];

    snprintf(text, sizeof(text), "%02d:%02d",
             pref.alarm_hour, pref.alarm_minute);

    Number(text, 82, 4, INK, alarm_field);

    ui.box[4].Put(alarm_field == 0 ? 14 : 70,
                  122, 44, 4, PINK, 2);

    Footer("↑↓调整 #切换");
}

// -----------------------------------------------------------------------------
// 日历
// -----------------------------------------------------------------------------

static void RenderCalendar() {
    int year = calendar_month / 12;
    int month = calendar_month % 12 + 1;

    char text[32];

    snprintf(text, sizeof(text), "%04d-%02d", year, month);

    Header(CALENDAR, text);

    static const char* const week[] = {
        "日", "一", "二", "三", "四", "五", "六"
    };

    for (int i = 0; i < 7; ++i) {
        ui.text[1 + i].Put(1 + i * 18, 26, 18, 22,
                           week[i],
                           i == 0 || i == 6 ? PINK : MUTED);
    }

    int today = 0;

    if (clock_data.valid &&
        year == clock_data.value.tm_year + 1900 &&
        month == clock_data.value.tm_mon + 1) {

        today = clock_data.value.tm_mday;
    }

    ui.art[1].Put(1, 49, 126, 108,
                  GRAPH_MONTH, year, month, today);
}

// -----------------------------------------------------------------------------
// 计数器
// -----------------------------------------------------------------------------

static void RenderCounter(int64_t now) {
    Header(COUNTER, "计数器");

    int64_t elapsed = now - counter_changed;

    int size =
        elapsed >= 0 && elapsed < 150 ? 62 : 56;

    ui.art[1].Icon((128 - size) / 2,
                   28 + (62 - size) / 2,
                   size, COUNTER);

    char text[32];

    snprintf(text, sizeof(text), "%d", pref.counter);

    Number(text, 94, pref.counter < 10000 ? 4 : 3,
           elapsed < 200 ? GREEN : BLUE);

    Footer("↑↓加减 #清零");
}

// -----------------------------------------------------------------------------
// 设置列表
// -----------------------------------------------------------------------------

static void RenderSettings(int64_t now) {
    int page = setting_selected / PAGE_SIZE;

    int angle = static_cast<int>((now / 180) % 9) * 5;

    ui.box[0].Put(0, 0, 128, 35, WHITE);

    ui.art[0].Icon(3, 1, 32, SETTINGS_PAGE, angle);

    const char* title = "设置";

    if (setting_selected == SET_VOLUME ||
        setting_selected == SET_WAKE)
        title = "仅本地保存";

    if (setting_selected == SET_MUSIC &&
        now < music_message_until)
        title = music_failed ? "播放失败" : "本地歌";

    ui.text[0].Fit(34, 2, 93, 31, title, INK);

    for (int row = 0; row < PAGE_SIZE; ++row) {
        int index = page * PAGE_SIZE + row;

        if (index < 0 || index >= SETTING_COUNT)
            continue;

        int y = 36 + row * 28;

        bool chosen = index == setting_selected;

        uint32_t background =
            chosen ? (setting_edit ? ROSE : LIGHT) : WHITE;

        ui.box[1 + row].Put(2, y, 124, 26,
                            background, 6,
                            chosen
                                ? (setting_edit ? PINK : BLUE)
                                : WHITE,
                            chosen ? 1 : 0);

        ui.text[1 + row].Fit(3, y, 68, 26,
                             setting_names[index],
                             chosen ? INK : MUTED);

        char value[48]{};

        switch (index) {
        case SET_VOLUME:
            snprintf(value, sizeof(value), "%d", pref.volume);
            break;

        case SET_WATER:
            snprintf(value, sizeof(value), "%s",
                     pref.water ? "开" : "关");
            break;

        case SET_ALARM:
            snprintf(value, sizeof(value), "%s",
                     pref.alarm ? "开" : "关");
            break;

        case SET_MUSIC:
            snprintf(value, sizeof(value), "%s",
                     local_song_playing ? "停止" : "播放");
            break;

        case SET_WIFI:
            snprintf(value, sizeof(value), "%s",
                     wifi_cache.connected ? "已连接" : "未连接");
            break;

        case SET_TIMEZONE:
            snprintf(value, sizeof(value), "%s",
                     timezones[pref.timezone_index].name);
            break;

        case SET_WAKE:
            snprintf(value, sizeof(value), "%s",
                     pref.wake ? "开" : "关");
            break;

        case SET_ABOUT:
            snprintf(value, sizeof(value), "查看");
            break;

        case SET_REBOOT:
            snprintf(value, sizeof(value), "确认");
            break;

        default:
            value[0] = '\0';
            break;
        }

        uint32_t color = chosen ? BLUE : MUTED;

        if (index == SET_REBOOT)
            color = RED;

        if (index == SET_VOLUME && setting_edit)
            color = PINK;

        if (index == SET_WIFI)
            color = wifi_cache.connected ? GREEN : MUTED;

        ui.text[5 + row].Fit(71, y, 54, 26,
                             value, color);
    }

    PageDots(page, SETTING_PAGE_COUNT, 151);
}

// -----------------------------------------------------------------------------
// WiFi 详情
// -----------------------------------------------------------------------------

static void RenderWifiDetail() {
    PrepareWifiSsid();

    ui.box[0].Put(0, 0, 128, 26, WHITE);
    ui.box[1].Put(0, 25, 128, 1, LINE);

    ui.text[0].Fit(2, 0, 56, 25, "WiFi", INK);

    ui.text[1].Fit(58, 0, 68, 25,
                   wifi_cache.connected ? "已连接" : "未连接",
                   wifi_cache.connected ? GREEN : MUTED);

    int pages =
        Larger(1, (wifi_ssid_line_count + 1) / 2);

    wifi_ssid_page = Clamp(wifi_ssid_page, 0, pages - 1);

    ui.text[2].Fit(1, 26, 126, 21,
                   pages > 1 ? "SSID ↑↓" : "SSID",
                   MUTED);

    ui.box[2].Put(2, 47, 124, 43, WHITE, 6);

    int first = wifi_ssid_page * 2;
    int second = first + 1;

    if (first < wifi_ssid_line_count) {
        if (second < wifi_ssid_line_count) {
            ui.text[3].Fit(3, 47, 122, 21,
                           wifi_ssid_lines[first], INK);

            ui.text[4].Fit(3, 68, 122, 21,
                           wifi_ssid_lines[second], INK);
        } else {
            ui.text[3].Fit(3, 56, 122, 24,
                           wifi_ssid_lines[first], INK);
        }
    } else {
        ui.text[3].Put(3, 56, 122, 24, "--", MUTED);
    }

    ui.text[5].Put(0, 90, 128, 21, "IP", MUTED);

    if (wifi_cache.has_ip) {
        unsigned int a = 0;
        unsigned int b = 0;
        unsigned int c = 0;
        unsigned int d = 0;

        if (sscanf(wifi_cache.ip, "%u.%u.%u.%u",
                   &a, &b, &c, &d) == 4 &&
            a <= 255 && b <= 255 &&
            c <= 255 && d <= 255) {

            int pair1 = static_cast<int>((a << 8) | b);
            int pair2 = static_cast<int>((c << 8) | d);

            ui.art[1].Put(2, 111, 124, 23,
                          GRAPH_IP, pair1, pair2);
        } else {
            ui.text[6].Put(0, 111, 128, 23, "--", MUTED);
        }
    } else {
        ui.text[6].Put(0, 111, 128, 23, "--", MUTED);
    }

    char rssi[40];

    if (wifi_cache.connected && wifi_cache.has_rssi) {
        snprintf(rssi, sizeof(rssi),
                 "RSSI %d dBm", wifi_cache.rssi);
    } else {
        snprintf(rssi, sizeof(rssi), "RSSI --");
    }

    ui.box[16].Put(0, 136, 128, 1, LINE);

    ui.text[15].Fit(1, 137, 126, 23, rssi,
                    wifi_cache.connected ? BLUE : MUTED);
}

// -----------------------------------------------------------------------------
// 时区选择
// -----------------------------------------------------------------------------

static void RenderTimeZone() {
    int page = timezone_cursor / PAGE_SIZE;

    ui.box[0].Put(0, 0, 128, 35, WHITE);

    ui.art[0].Icon(3, 2, 30, CLOCK_PAGE,
                   clock_data.zoned_valid
                       ? clock_data.zoned.tm_hour * 3600 +
                         clock_data.zoned.tm_min * 60 +
                         clock_data.zoned.tm_sec
                       : -1);

    ui.text[0].Put(34, 2, 92, 31, "时钟时区", INK);

    for (int row = 0; row < PAGE_SIZE; ++row) {
        int index = page * PAGE_SIZE + row;

        if (index < 0 || index >= TIMEZONE_COUNT)
            continue;

        int y = 36 + row * 28;

        bool chosen = index == timezone_cursor;
        bool saved = index == pref.timezone_index;

        ui.box[1 + row].Put(2, y, 124, 26,
                            chosen ? LIGHT : WHITE,
                            6,
                            chosen ? BLUE : WHITE,
                            chosen ? 1 : 0);

        if (saved)
            ui.box[5 + row].Put(4, y + 6, 3, 14, GREEN, 2);

        char offset[24];

        FormatZoneOffset(offset, sizeof(offset),
                         timezones[index].offset_minutes);

        ui.text[1 + row].Fit(7, y, 55, 26,
                             timezones[index].name,
                             chosen ? INK : MUTED);

        ui.text[5 + row].Fit(62, y, 62, 26,
                             offset,
                             chosen ? BLUE : MUTED);
    }

    PageDots(page, TIMEZONE_PAGE_COUNT, 151);
}

// -----------------------------------------------------------------------------
// 关于和重启
// -----------------------------------------------------------------------------

static void RenderAbout() {
    Header(SETTINGS_PAGE, "关于");

    ui.art[1].Icon(39, 29, 50, SETTINGS_PAGE);

    ui.text[1].Put(0, 81, 128, 24,
                   "版本 v21", BLUE);

    ui.text[2].Put(0, 106, 128, 24,
                   "128x160", INK);

    Footer("ESP32-S3");
}

static void RenderReboot() {
    Header(SETTINGS_PAGE, "重启设备");

    ui.art[1].Icon(35, 30, 58, SETTINGS_PAGE);

    ui.text[1].Put(0, 94, 128, 28,
                   "确认重启吗", RED);

    Footer("#确认重启");
}

// -----------------------------------------------------------------------------
// 页面渲染分发
// -----------------------------------------------------------------------------

static void RenderPage(int64_t now) {
    switch (current) {
    case MENU:
        RenderMenu(now);
        break;

    case TOMATO:
        RenderTimer(now, true);
        break;

    case CLOCK_PAGE:
        RenderClock();
        break;

    case WEATHER:
        RenderWeather(now);
        break;

    case METRONOME:
        RenderMetronome();
        break;

    case DICE:
        RenderDice(now);
        break;

    case MOLE:
        RenderMole(now);
        break;

    case WATER:
        RenderWater(now);
        break;

    case STOPWATCH:
        RenderStopwatch(now);
        break;

    case COUNTDOWN:
        RenderTimer(now, false);
        break;

    case BREATH:
        RenderBreath(now);
        break;

    case MEMORY:
        RenderMemory();
        break;

    case SNAKE:
        RenderSnake();
        break;

    case MOKUGYO:
        RenderWood(now);
        break;

    case ALARM:
        RenderAlarm();
        break;

    case CALENDAR:
        RenderCalendar();
        break;

    case COUNTER:
        RenderCounter(now);
        break;

    case SETTINGS_PAGE:
        RenderSettings(now);
        break;

    case WIFI_DETAIL_PAGE:
        RenderWifiDetail();
        break;

    case TIMEZONE_PAGE:
        RenderTimeZone();
        break;

    case ABOUT_PAGE:
        RenderAbout();
        break;

    case REBOOT_PAGE:
        RenderReboot();
        break;

    case HONEY:
        break;
    }

    ui.Finish();
}

// -----------------------------------------------------------------------------
// 弹窗
// -----------------------------------------------------------------------------

static void RenderNotice(int64_t now) {
    if (notice == NOTICE_NONE) {
        ui.ShowPopup(false);
        return;
    }

    ui.ShowPopup(true);

    int icon = ALARM;

    const char* title = "";
    const char* help = "#知道了";

    switch (notice) {
    case NOTICE_WATER:
        icon = WATER;
        title = "该喝水了";
        help = "#已喝 ↑延后";
        break;

    case NOTICE_ALARM:
        icon = ALARM;
        title = "闹钟响了";
        help = "#关闭";
        break;

    case NOTICE_TOMATO:
        icon = TOMATO;
        title = tomato_rest ? "休息结束" : "专注完成";
        break;

    case NOTICE_COUNTDOWN:
        icon = COUNTDOWN;
        title = "时间到了";
        break;

    default:
        break;
    }

    ui.popup_bg.Put(0, 0, 120, 102,
                    WHITE, 12, BLUE, 2);

    int dx = 0;

    if (notice == NOTICE_ALARM)
        dx = (now / 200) % 2 ? 2 : -2;

    ui.popup_icon.Icon(39 + dx, 5, 42, icon);

    ui.popup_title.Put(2, 49, 116, 24, title, INK);
    ui.popup_info.Put(2, 74, 116, 23, help, BLUE);

    ui.popup_bg.Finish();
    ui.popup_icon.Finish();
    ui.popup_title.Finish();
    ui.popup_info.Finish();
}

static bool SyncUI(int64_t now) {
    bool show = inside && !leaving;
    bool popup = notice != NOTICE_NONE;

    if (!show && !popup &&
        !ui.root_visible && !ui.popup_visible)
        return true;

    if (!display) return false;

    DisplayLockGuard lock(display);

    if (!lock) return false;

    if (!ui.root) ui.Create();

    ui.ShowRoot(show);

    if (show) RenderPage(now);

    RenderNotice(now);

    return true;
}

// -----------------------------------------------------------------------------
// 页面切换
// -----------------------------------------------------------------------------

static void ResetKeys() {
    primary_request.store(false);
    star_request.store(false);

    for (int i = 0; i < 2; ++i) {
        held[i].store(false);
        pressed[i].store(false);
        repeat_at[i] = 0;
    }
}

static void EnterMenu(int64_t now) {
    if (inside || IsGameActive()) return;

    ResetKeys();

    if (notice == NOTICE_WATER)
        AckWater(false, now);

    if (IsLocalSongPlaying() && !local_song_started)
        StopLocalSong();

    Application::GetInstance().HajimiSetGameMode(true);

    inside = true;
    active.store(true);

    current = MENU;
    selected = 0;
    selection_time = now;

    setting_edit = false;
    leaving = false;
    launch_game = false;

#if HAJIMI_APPS_ANIMATOR
    animator.Reset();
#endif
}

static void FinishExit() {
    bool game = launch_game;

    launch_game = false;
    leaving = false;
    inside = false;

    beat.Start(false, esp_timer_get_time());

    mole_running = false;
    snake.running = false;
    dice_rolling = false;
    setting_edit = false;

    ResetKeys();

    active.store(false);
    open_request.store(false);

    Application::GetInstance().HajimiSetGameMode(false);

    if (display) {
        display->SetStatus("");
        display->SetChatMessage("system", "");
    }

    clear_home = false;

#if HAJIMI_APPS_ANIMATOR
    animator.Reset();

    if (!game && display)
        animator.Tick(display, "neutral", Now());
#else
    if (!game && display)
        display->SetEmotion("neutral_2");  // v21 waiting pose
#endif

    // 仅通过菜单选择接蜂蜜并确认后进入游戏。
    if (game && !IsGameActive()) {
        if (IsLocalSongPlaying()) {
            StopLocalSong();
            local_song_started = false;
        }

        ToggleGame();

        clear_home = true;
    }
}

static void StartApp(int index, int64_t now) {
    if (index < 0 || index >= ITEM_COUNT) return;

    if (index == HONEY) {
        launch_game = true;
        leaving = true;
        return;
    }

    current = static_cast<App>(index);
    selection_time = now;

    switch (current) {
    case CLOCK_PAGE:
        UpdateZonedClock();
        break;

    case WEATHER:
        if (!weather_loading &&
            now >= weather_cache[pref.city].next)
            RequestWeather();
        break;

    case METRONOME:
        beat.Start(false, esp_timer_get_time());
        break;

    case DICE:
        dice_result = 0;
        dice_display = 1;
        dice_rolling = false;
        break;

    case MOLE:
        mole_running = false;
        mole_finished = false;
        mole_pos = 4;
        mole_target = 4;
        mole_score = 0;
        break;

    case BREATH:
        breath_start = now;
        break;

    case MEMORY:
        ResetMemory();
        break;

    case SNAKE:
        ResetSnake();
        break;

    case ALARM:
        alarm_field = 0;
        break;

    case CALENDAR:
        CalendarToday();
        break;

    case SETTINGS_PAGE:
        setting_selected = 0;
        setting_edit = false;
        wifi_ssid_page = 0;
        break;

    default:
        break;
    }
}

static void BackAction(int64_t now) {
    if (current == MENU) {
        leaving = true;
        return;
    }

    if (current == TIMEZONE_PAGE) {
        timezone_cursor = pref.timezone_index;

        current = SETTINGS_PAGE;
        setting_selected = SET_TIMEZONE;
        setting_edit = false;
        return;
    }

    if (current == WIFI_DETAIL_PAGE) {
        current = SETTINGS_PAGE;
        setting_selected = SET_WIFI;
        setting_edit = false;
        wifi_ssid_page = 0;
        return;
    }

    if (current == ABOUT_PAGE ||
        current == REBOOT_PAGE) {

        current = SETTINGS_PAGE;
        setting_edit = false;
        return;
    }

    if (current == SETTINGS_PAGE && setting_edit) {
        setting_edit = false;
        return;
    }

    if (current == METRONOME)
        beat.Start(false, esp_timer_get_time());

    if (current == DICE)
        dice_rolling = false;

    if (current == MOLE)
        mole_running = false;

    if (current == SNAKE)
        snake.running = false;

    current = MENU;
    selection_time = now;
    setting_edit = false;
}

// -----------------------------------------------------------------------------
// 设置确认键
// -----------------------------------------------------------------------------

static void SettingsPrimary(int64_t now) {
    switch (setting_selected) {
    case SET_VOLUME:
        setting_edit = !setting_edit;
        break;

    case SET_WATER:
        SetWater(!pref.water, now);
        break;

    case SET_ALARM:
        pref.alarm = !pref.alarm;
        dirty |= DIRTY_ALARM;
        alarm_edit_until = now + 1500;
        break;

    case SET_MUSIC:
        if (IsLocalSongPlaying())
            music_stop_request = true;
        else
            music_request = true;
        break;

    case SET_WIFI:
        setting_edit = false;
        wifi_ssid_page = 0;
        wifi_ssid_dirty = true;
        current = WIFI_DETAIL_PAGE;
        break;

    case SET_TIMEZONE:
        setting_edit = false;
        timezone_cursor = pref.timezone_index;
        current = TIMEZONE_PAGE;
        break;

    case SET_WAKE:
        pref.wake = !pref.wake;
        dirty |= DIRTY_WAKE;
        break;

    case SET_ABOUT:
        current = ABOUT_PAGE;
        break;

    case SET_REBOOT:
        current = REBOOT_PAGE;
        break;

    default:
        break;
    }
}

// -----------------------------------------------------------------------------
// 确认键处理
// -----------------------------------------------------------------------------

static void PrimaryAction(int64_t now) {
    switch (current) {
    case MENU:
        StartApp(selected, now);
        break;

    case TOMATO:
        if (tomato.finished) {
            tomato_rest = !tomato_rest;

            tomato.Reset(
                (tomato_rest ? 5 : 25) * MINUTE);
        }

        tomato.Toggle(now);
        break;

    case CLOCK_PAGE:
        UpdateZonedClock();
        break;

    case WEATHER:
        RequestWeather();
        break;

    case METRONOME:
        beat.Start(!beat.on, esp_timer_get_time());
        break;

    case DICE:
        StartDice(now);
        break;

    case MOLE:
        if (!mole_running) {
            mole_running = true;
            mole_finished = false;
            mole_score = 0;
            mole_end = now + 30000;

            NewMole(now);
        } else if (mole_pos == mole_target) {
            ++mole_score;
            sound_request = true;

            NewMole(now);
        } else if (mole_score > 0) {
            --mole_score;
        }
        break;

    case WATER:
        AckWater(true, now);
        break;

    case STOPWATCH:
        stopwatch.Toggle(now);
        break;

    case COUNTDOWN:
        countdown.Toggle(now);
        break;

    case BREATH:
        breath_start = now;
        break;

    case MEMORY:
        FlipMemory(now);
        break;

    case SNAKE:
        if (snake.over)
            ResetSnake();

        snake.running = !snake.running;
        snake.turn = 0;
        snake.next = now + 330;
        break;

    case MOKUGYO:
        if (wood_count < 999999)
            ++wood_count;

        wood_hit = now;
        sound_request = true;
        break;

    case ALARM:
        alarm_field = 1 - alarm_field;
        break;

    case CALENDAR:
        CalendarToday();
        break;

    case COUNTER:
        pref.counter = 0;
        dirty |= DIRTY_COUNTER;
        counter_changed = now;
        break;

    case SETTINGS_PAGE:
        SettingsPrimary(now);
        break;

    case WIFI_DETAIL_PAGE:
        current = SETTINGS_PAGE;
        setting_selected = SET_WIFI;
        setting_edit = false;
        wifi_ssid_page = 0;
        break;

    case TIMEZONE_PAGE:
        timezone_cursor =
            Clamp(timezone_cursor, 0, TIMEZONE_COUNT - 1);

        if (pref.timezone_index != timezone_cursor) {
            pref.timezone_index = timezone_cursor;
            dirty |= DIRTY_TIMEZONE;
        }

        UpdateZonedClock();

        current = SETTINGS_PAGE;
        setting_selected = SET_TIMEZONE;
        setting_edit = false;
        break;

    case ABOUT_PAGE:
        current = SETTINGS_PAGE;
        break;

    case REBOOT_PAGE:
        restart_request = true;
        break;

    case HONEY:
        break;
    }
}

// -----------------------------------------------------------------------------
// 上下键处理
// -----------------------------------------------------------------------------

static void MoveAction(bool up, bool repeating, int64_t now) {
    int menu_step = up ? -1 : 1;
    int value_step = up ? 1 : -1;

    switch (current) {
    case MENU:
        selected = Wrap(selected + menu_step, ITEM_COUNT);
        selection_time = now;
        break;

    case TOMATO:
        if (repeating) break;

        if (up) {
            tomato_rest = false;
            tomato.Reset(25 * MINUTE);
        } else {
            tomato_rest = true;
            tomato.Reset(5 * MINUTE);
        }
        break;

    case WEATHER: {
        int next_city =
            Wrap(pref.city + menu_step, CITY_COUNT);

        if (next_city != pref.city) {
            pref.city = next_city;
            dirty |= DIRTY_CITY;

            // 立即作废旧请求及目标城市缓存。
            RequestWeather();
        }
        break;
    }

    case METRONOME:
        beat.Speed(beat.bpm + value_step,
                   esp_timer_get_time());
        break;

    case DICE:
        if (!dice_rolling && !repeating) {
            dice_mode = Wrap(dice_mode + menu_step, 3);
            dice_result = 0;
        }
        break;

    case MOLE:
        mole_pos = Wrap(mole_pos + menu_step, 9);
        break;

    case WATER:
        if (repeating) break;

        if (up) {
            if (pref.water)
                AckWater(false, now);
        } else {
            SetWater(!pref.water, now);
        }
        break;

    case STOPWATCH:
        if (repeating) break;

        if (up)
            stopwatch.Reset();
        else
            stopwatch.Lap(now);
        break;

    case COUNTDOWN:
        if (!countdown.running) {
            countdown_minutes =
                Clamp(countdown_minutes + value_step, 1, 99);

            countdown.Reset(countdown_minutes * MINUTE);
        }
        break;

    case MEMORY:
        if (!memory.hide_at)
            memory.cursor =
                Wrap(memory.cursor + menu_step, 8);
        break;

    case SNAKE:
        if (!repeating &&
            snake.running &&
            !snake.over &&
            snake.turn == 0) {

            snake.turn = up ? -1 : 1;
        }
        break;

    case MOKUGYO:
        if (up && !repeating)
            wood_count = 0;
        break;

    case ALARM:
        if (alarm_field == 0) {
            pref.alarm_hour =
                Wrap(pref.alarm_hour + value_step, 24);
        } else {
            pref.alarm_minute =
                Wrap(pref.alarm_minute + value_step, 60);
        }

        dirty |= DIRTY_TIME;
        alarm_edit_until = now + 2000;
        break;

    case CALENDAR:
        calendar_month =
            Clamp(calendar_month + menu_step,
                  2000 * 12,
                  2099 * 12 + 11);
        break;

    case COUNTER: {
        int old = pref.counter;

        pref.counter =
            Clamp(pref.counter + value_step, 0, 999999);

        if (old != pref.counter) {
            dirty |= DIRTY_COUNTER;
            counter_changed = now;
        }
        break;
    }

    case SETTINGS_PAGE:
        if (setting_edit &&
            setting_selected == SET_VOLUME) {

            int old = pref.volume;

            pref.volume =
                Clamp(pref.volume + value_step, 0, 100);

            if (old != pref.volume)
                dirty |= DIRTY_VOLUME;
        } else {
            setting_selected =
                Wrap(setting_selected + menu_step,
                     SETTING_COUNT);
        }
        break;

    case WIFI_DETAIL_PAGE: {
        int pages =
            Larger(1, (wifi_ssid_line_count + 1) / 2);

        if (pages > 1) {
            wifi_ssid_page =
                Wrap(wifi_ssid_page + menu_step, pages);
        }
        break;
    }

    case TIMEZONE_PAGE:
        timezone_cursor =
            Wrap(timezone_cursor + menu_step,
                 TIMEZONE_COUNT);
        break;

    case CLOCK_PAGE:
    case BREATH:
    case ABOUT_PAGE:
    case REBOOT_PAGE:
    case HONEY:
        break;
    }
}

// -----------------------------------------------------------------------------
// 按键事件及长按连发
// -----------------------------------------------------------------------------

static void HandleInput(int64_t now) {
    if (notice != NOTICE_NONE) {
        bool primary = primary_request.exchange(false);
        bool star = star_request.exchange(false);
        bool up = pressed[0].exchange(false);

        pressed[1].store(false);

        if (notice == NOTICE_WATER) {
            if (primary)
                AckWater(true, now);
            else if (up || star)
                AckWater(false, now);
        } else if (primary || star) {
            DismissNotice();
        }

        for (int i = 0; i < 2; ++i)
            repeat_at[i] = 0;

        return;
    }

    if (!inside || leaving) return;

    if (star_request.exchange(false)) {
        ResetKeys();
        BackAction(now);
        return;
    }

    for (int i = 0; i < 2; ++i) {
        bool first = pressed[i].exchange(false);
        bool down = held[i].load();

        if (first) {
            MoveAction(i == 0, false, now);
            repeat_at[i] = now + HOLD_MS;
        } else if (down &&
                   repeat_at[i] > 0 &&
                   now >= repeat_at[i]) {

            MoveAction(i == 0, true, now);
            repeat_at[i] = now + REPEAT_MS;
        }

        if (!down)
            repeat_at[i] = 0;
    }

    if (primary_request.exchange(false)) {
        PrimaryAction(now);

        for (int i = 0; i < 2; ++i)
            repeat_at[i] = 0;
    }
}

// -----------------------------------------------------------------------------
// 音频及外部操作
// 普通提示音仍供原有提醒、游戏和木鱼使用。
// 节拍器使用独立的 strongClick 和 weakClick。
// -----------------------------------------------------------------------------

static void HandleExternal(int64_t now) {
    if (music_stop_request) {
        music_stop_request = false;

        StopLocalSong();

        local_song_started = false;
        local_song_playing = false;
        music_failed = false;
        music_message_until = now + 1000;
    }

    if (music_request) {
        music_request = false;

        std::string result;

        PlayLocalSong(&result);

        local_song_playing = IsLocalSongPlaying();
        local_song_started = local_song_playing;

        music_failed = !local_song_playing;
        music_message_until = now + 1800;
    }

    if (sound_request) {
        sound_request = false;

        Application::GetInstance().PlaySound(
            Lang::Sounds::OGG_POPUP);
    }

    if (restart_request) {
        restart_request = false;

        SaveSettings();

        if (IsLocalSongPlaying())
            StopLocalSong();

        esp_restart();
    }
}

// -----------------------------------------------------------------------------
// UI 主循环
// UI 维持 50ms 更新周期。
// 节拍器使用独立微秒时间基准，必要时提前唤醒。
// 播放音频时不持有 DisplayLockGuard。
// -----------------------------------------------------------------------------

static void RunFrame(int64_t now) {
    static int64_t next_music_check = 0;

    if (!display)
        display = Board::GetInstance().GetDisplay();

    if (!display) return;

    if (now >= next_music_check) {
        local_song_playing = IsLocalSongPlaying();

        if (!local_song_playing)
            local_song_started = false;

        next_music_check = now + 250;
    }

    UpdateClock(now);

    if (open_request.exchange(false)) {
        if (!inside &&
            !IsGameActive() &&
            notice != NOTICE_ALARM) {

            EnterMenu(now);
        }
    }

    ReminderTick(now);

    HandleInput(now);

    if (inside && current == METRONOME &&
        !leaving && beat.on) {

        beat.Tick(esp_timer_get_time());
    }

    FunctionTick(now);

    WeatherTick(now);

    bool ui_ok = SyncUI(now);

    if (leaving && ui_ok)
        FinishExit();

    SaveSettings();

    HandleExternal(now);

    if (!inside && !leaving)
        HomeTick(now);
}

static void AppsTask(void*) {
    constexpr int64_t frame_period =
        static_cast<int64_t>(TICK_MS) * 1000LL;

    int64_t next_frame = esp_timer_get_time();

    for (;;) {
        int64_t us = esp_timer_get_time();

        if (us >= next_frame) {
            next_frame +=
                ((us - next_frame) / frame_period + 1) *
                frame_period;

            RunFrame(us / 1000LL);
        }

        us = esp_timer_get_time();

        if (inside && current == METRONOME &&
            !leaving && beat.on) {

            beat.Tick(us);
        }

        int64_t deadline = next_frame;

        if (inside && current == METRONOME &&
            !leaving && beat.on) {

            int64_t next_beat = beat.Due();

            if (next_beat < deadline)
                deadline = next_beat;
        }

        int64_t remaining =
            deadline - esp_timer_get_time();

        if (remaining > 0) {
            TickType_t ticks = static_cast<TickType_t>(
                (remaining *
                 static_cast<int64_t>(configTICK_RATE_HZ) +
                 999999LL) / 1000000LL);

            if (ticks < 1)
                ticks = 1;

            vTaskDelay(ticks);
        } else {
            taskYIELD();
        }
    }
}

} // namespace

// -----------------------------------------------------------------------------
// 原有八个公开接口
// -----------------------------------------------------------------------------

bool IsAppsActive() {
    return active.load() ||
           open_request.load() ||
           alarm_pending.load();
}

void AppsInit() {
    if (started.exchange(true))
        return;

    LoadSettings();

    if (pref.city < 0 || pref.city >= CITY_COUNT)
        pref.city = 0;

    pref.timezone_index =
        Clamp(pref.timezone_index, 0, TIMEZONE_COUNT - 1);

    timezone_cursor = pref.timezone_index;

    int64_t now = Now();

    water_due = now + WATER_INTERVAL;

    tomato.Reset(25 * MINUTE);
    countdown.Reset(countdown_minutes * MINUTE);

    stopwatch.Reset();

    beat.Start(false, esp_timer_get_time());

    ResetKeys();
    ResetMemory();
    ResetSnake();

    clear_home = true;

    wifi_cache = WifiCache{};
    wifi_ssid_dirty = true;
    wifi_ssid_page = 0;
    wifi_ssid_line_count = 0;

    weather_loading = false;
    weather_version.store(0);

    for (auto& cache : weather_cache)
        cache = WeatherCache{};

    for (auto& job : weather_jobs) {
        job.state.store(0);
        job.version = 0;
        job.city = 0;
        job.length = 0;
        job.temperature = -999;
        job.code = -1;
        job.overflow = false;
    }

    if (xTaskCreate(AppsTask,
                    "hajimi_apps",
                    10240,
                    nullptr,
                    3,
                    nullptr) != pdPASS) {

        started.store(false);

        ESP_LOGE("hajimi_apps",
                 "Unable to create application task");
    }
}

void OpenMenu() {
    if (!active.load() && !alarm_pending.load())
        open_request.store(true);
}

void AppsMoveKey(bool up, bool down) {
    int index = up ? 0 : 1;

    if (!down) {
        held[index].store(false);
        return;
    }

    if (water_pending.load() && up) {
        water_ack.store(2);
        return;
    }

    if (!active.load() && !alarm_pending.load())
        return;

    if (!held[index].exchange(true))
        pressed[index].store(true);
}

void AppsPrimaryKey() {
    if (water_pending.load()) {
        water_ack.store(1);
        return;
    }

    if (active.load() || alarm_pending.load())
        primary_request.store(true);
}

void AppsStarKey() {
    // 板级代码负责短按和长按进入菜单。
    // 本接口只负责应用内返回及提醒处理。
    if (water_pending.load()) {
        water_ack.store(2);
        return;
    }

    if (active.load() || alarm_pending.load())
        star_request.store(true);
}

bool WaterReminderPending() {
    return water_pending.load();
}

void WaterReminderAck(bool drank) {
    water_ack.store(drank ? 1 : 2);
    water_pending.store(false);
}

} // namespace hajimi
