// Project HAJIMI v15 apps: * long-press menu with pomodoro, clock+
// weather, metronome, dice/lots, whack-a-mole and a water reminder.
// Same architecture as the v14 game: one task ticks every 50ms and does
// ALL LVGL work under DisplayLockGuard; button callbacks only set
// atomics. Entering any app mode reuses HajimiSetGameMode(true) (stop
// conversation, close channel, wake word off + gated); exiting restores
// the dialogue home screen and wake word. The water reminder runs in
// the background task even in dialogue mode, but only pops its notice
// while the device is idle so it never talks over a reply.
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

#include <cJSON.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"          // HajimiSetGameMode, PlaySound, state
#include "assets/lang_config.h"   // Lang::Sounds::OGG_POPUP
#include "board.h"
#include "display.h"              // Display, DisplayLockGuard, lvgl.h
#include "settings.h"             // NVS-backed Settings

#define TAG "HajimiApps"

namespace hajimi {
namespace {

constexpr int kW = 128;
constexpr int kH = 160;
constexpr uint32_t kBg = 0xFFF8EC;
constexpr uint32_t kInk = 0x3E2618;
constexpr uint32_t kAccent = 0xF7A83D;
constexpr uint32_t kAccentDark = 0xD97B1E;
constexpr uint32_t kCream = 0xFFF3DE;
constexpr uint32_t kPink = 0xFF96A0;
constexpr uint32_t kRed = 0xD93A3A;
constexpr uint32_t kBlue = 0x54A0EB;
constexpr uint32_t kGreen = 0x3FA34D;

enum class Mode { kMenu, kPomodoro, kClock, kMetronome, kDice, kWhack, kWater };

std::atomic<bool> g_active{false};
std::atomic<bool> g_task_started{false};
std::atomic<bool> g_held_up{false};
std::atomic<bool> g_held_down{false};
std::atomic<int> g_press_up{0};
std::atomic<int> g_press_down{0};
std::atomic<bool> g_primary_pending{false};
std::atomic<bool> g_star_pending{false};
std::atomic<bool> g_open_menu_pending{false};
std::atomic<bool> g_exit_to_game{false};

Mode g_mode = Mode::kMenu;
lv_obj_t* g_root = nullptr;
int64_t NowMs() { return esp_timer_get_time() / 1000; }

// ---- shared LVGL helpers ---------------------------------------------------
lv_obj_t* Box(lv_obj_t* parent, int x, int y, int w, int h, uint32_t color,
              int radius) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

lv_obj_t* Label(lv_obj_t* parent, const char* text, int x, int y,
                uint32_t color = kInk) {
    lv_obj_t* l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    return l;
}

lv_obj_t* CenterLabel(lv_obj_t* parent, const char* text, int y,
                      uint32_t color = kInk) {
    lv_obj_t* l = Label(parent, text, 0, y, color);
    lv_obj_set_width(l, kW);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    return l;
}

void TitleBar(const char* title) {
    Label(g_root, title, 6, 3);
    Label(g_root, "v15", 104, 3, 0xB0A090);
    Box(g_root, 0, 20, kW, 2, 0xE8C890, 0);
}

// Small orange cat head from shapes (companion / decoration).
lv_obj_t* BuildCatHead(lv_obj_t* parent, int size) {
    lv_obj_t* cat = lv_obj_create(parent);
    lv_obj_set_size(cat, size, size);
    lv_obj_set_style_bg_opa(cat, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(cat, 0, 0);
    lv_obj_set_style_pad_all(cat, 0, 0);
    lv_obj_clear_flag(cat, LV_OBJ_FLAG_SCROLLABLE);
    int u = size / 10;
    Box(cat, u, 0, 2 * u, 3 * u, kAccent, 2);
    Box(cat, size - 3 * u, 0, 2 * u, 3 * u, kAccent, 2);
    Box(cat, u + 2, u / 2, u, 2 * u, kPink, 2);
    Box(cat, size - 2 * u - 2, u / 2, u, 2 * u, kPink, 2);
    Box(cat, 0, 2 * u, size, size - 2 * u, kAccent, LV_RADIUS_CIRCLE);
    Box(cat, 3 * u, size - 3 * u, 4 * u, 3 * u, kCream, LV_RADIUS_CIRCLE);
    Box(cat, 2 * u, 5 * u, u + 2, u + 3, kInk, LV_RADIUS_CIRCLE);
    Box(cat, size - 3 * u - 2, 5 * u, u + 2, u + 3, kInk, LV_RADIUS_CIRCLE);
    Box(cat, size / 2 - 3, size - 3 * u + 1, 6, 4, kPink, 2);
    return cat;
}

// Seven-segment style big digits (no big font dependency).
// Segments per digit: a b c d e f g.
const uint8_t kSeg[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66,
                          0x6D, 0x7D, 0x07, 0x7F, 0x6F};
struct Digit {
    lv_obj_t* seg[7] = {};
};
void BuildDigit(lv_obj_t* parent, Digit* d, int x, int y, int w, int h) {
    int t = w / 4;  // segment thickness
    int hh = h / 2;
    d->seg[0] = Box(parent, x + t, y, w - 2 * t, t, kInk, 2);            // a
    d->seg[1] = Box(parent, x + w - t, y + t, t, hh - t, kInk, 2);       // b
    d->seg[2] = Box(parent, x + w - t, y + hh, t, hh - t, kInk, 2);      // c
    d->seg[3] = Box(parent, x + t, y + h - t, w - 2 * t, t, kInk, 2);    // d
    d->seg[4] = Box(parent, x, y + hh, t, hh - t, kInk, 2);              // e
    d->seg[5] = Box(parent, x, y + t, t, hh - t, kInk, 2);               // f
    d->seg[6] = Box(parent, x + t, y + hh - t / 2, w - 2 * t, t, kInk, 2);  // g
}
void SetDigit(Digit* d, int v, uint32_t color = kInk) {
    uint8_t bits = (v >= 0 && v <= 9) ? kSeg[v] : 0;
    for (int i = 0; i < 7; i++) {
        if (bits & (1 << i)) {
            lv_obj_clear_flag(d->seg[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(d->seg[i], lv_color_hex(color), 0);
        } else {
            lv_obj_add_flag(d->seg[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}
// HH:MM / MM:SS as 4 digits + colon; returns digit array via out param.
struct BigTime {
    Digit d[4];
    lv_obj_t* colon[2] = {};
};
void BuildBigTime(lv_obj_t* parent, BigTime* bt, int y, int dw, int dh) {
    int gap = 4, colon_w = 8;
    int total = 4 * dw + 3 * gap + colon_w;
    int x = (kW - total) / 2;
    for (int i = 0; i < 4; i++) {
        if (i == 2) {
            bt->colon[0] = Box(parent, x + 2, y + dh / 4, 5, 5, kInk, LV_RADIUS_CIRCLE);
            bt->colon[1] = Box(parent, x + 2, y + 3 * dh / 4, 5, 5, kInk, LV_RADIUS_CIRCLE);
            x += colon_w + gap;
        }
        BuildDigit(parent, &bt->d[i], x, y, dw, dh);
        x += dw + gap;
    }
}
void SetBigTime(BigTime* bt, int left, int right, bool colon_on,
                uint32_t color = kInk) {
    SetDigit(&bt->d[0], left / 10, color);
    SetDigit(&bt->d[1], left % 10, color);
    SetDigit(&bt->d[2], right / 10, color);
    SetDigit(&bt->d[3], right % 10, color);
    for (auto* c : bt->colon) {
        if (colon_on) lv_obj_clear_flag(c, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);
    }
}

void BeepPopup() {
    Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
}

// Short synthesized click through the same PCM queue the local song
// uses (24kHz mono). Blocks only while the 2-deep queue is full, which
// a 30ms click drains quickly; stop_flag aborts on mode exit.
volatile bool g_click_stop = false;
void Click(bool accent) {
    const int rate = 24000, n = 720;  // 30ms
    double freq = accent ? 2400.0 : 1800.0;
    std::vector<int16_t> pcm(n);
    for (int i = 0; i < n; i++) {
        double env = 1.0 - (double)i / n;
        pcm[i] = (int16_t)(12000 * env *
                           std::sin(2 * M_PI * freq * i / rate));
    }
    Application::GetInstance().GetAudioService().PushPcmToPlaybackQueue(
        std::move(pcm), &g_click_stop);
}

// ---- menu ------------------------------------------------------------------
const char* kMenuItems[] = {"接蜂蜜", "番茄钟", "时钟天气", "节拍器",
                            "骰子抽签", "打地鼠", "喝水提醒"};
constexpr int kMenuCount = 7;
int g_menu_sel = 0;
lv_obj_t* g_menu_rows[kMenuCount] = {};
lv_obj_t* g_menu_labels[kMenuCount] = {};

bool g_water_on = false;  // defined here, used by menu label

void RefreshMenu() {
    for (int i = 0; i < kMenuCount; i++) {
        bool sel = i == g_menu_sel;
        lv_obj_set_style_bg_color(g_menu_rows[i],
                                  lv_color_hex(sel ? kAccent : 0xFFFFFF), 0);
        char buf[40];
        if (i == 6) {
            snprintf(buf, sizeof(buf), "%s %s", kMenuItems[i],
                     g_water_on ? "开" : "关");
        } else {
            snprintf(buf, sizeof(buf), "%s", kMenuItems[i]);
        }
        lv_label_set_text(g_menu_labels[i], buf);
        lv_obj_set_style_text_color(g_menu_labels[i],
                                    lv_color_hex(sel ? 0xFFFFFF : kInk), 0);
    }
}

void BuildMenu() {
    TitleBar("功能菜单");
    for (int i = 0; i < kMenuCount; i++) {
        int y = 24 + i * 18;
        g_menu_rows[i] = Box(g_root, 10, y, kW - 20, 16, 0xFFFFFF, 5);
        g_menu_labels[i] = Label(g_root, kMenuItems[i], 20, y + 1);
    }
    CenterLabel(g_root, "↑↓选 #确认 *返回", 148, 0x8A7A68);
    RefreshMenu();
}

// ---- pomodoro --------------------------------------------------------------
int g_pomo_focus_min = 25;
bool g_pomo_break = false;
bool g_pomo_running = false;
int g_pomo_remain_sec = 25 * 60;
int64_t g_pomo_last_ms = 0;
int64_t g_pomo_flash_until = 0;
BigTime g_pomo_time;
lv_obj_t* g_pomo_phase = nullptr;
lv_obj_t* g_pomo_hint = nullptr;
lv_obj_t* g_pomo_cat = nullptr;

void PomoRefresh() {
    SetBigTime(&g_pomo_time, g_pomo_remain_sec / 60, g_pomo_remain_sec % 60,
               !g_pomo_running || (NowMs() / 500) % 2 == 0,
               g_pomo_break ? kGreen : kAccentDark);
    char buf[48];
    snprintf(buf, sizeof(buf), "%s %d分钟", g_pomo_break ? "休息" : "专注",
             g_pomo_break ? 5 : g_pomo_focus_min);
    lv_label_set_text(g_pomo_phase, buf);
    lv_label_set_text(g_pomo_hint,
                      g_pomo_running ? "#暂停 *返回" : "↑↓调时长 #开始 *返回");
}

void BuildPomodoro() {
    TitleBar("番茄钟");
    g_pomo_phase = CenterLabel(g_root, "", 28);
    BuildBigTime(g_root, &g_pomo_time, 48, 24, 44);
    g_pomo_cat = BuildCatHead(g_root, 44);
    lv_obj_set_pos(g_pomo_cat, (kW - 44) / 2, 100);
    g_pomo_hint = CenterLabel(g_root, "", 148, 0x8A7A68);
    PomoRefresh();
}

void PomoTick() {
    int64_t now = NowMs();
    if (g_pomo_running && now - g_pomo_last_ms >= 1000) {
        g_pomo_last_ms = now;
        if (--g_pomo_remain_sec <= 0) {
            BeepPopup();
            g_pomo_flash_until = now + 3000;
            g_pomo_break = !g_pomo_break;
            g_pomo_remain_sec = (g_pomo_break ? 5 : g_pomo_focus_min) * 60;
            // Keep cycling focus<->break until user pauses/exits.
        }
        PomoRefresh();
    }
    // Cat bob + end-of-phase background flash.
    int bob = (int)(3 * std::sin(now / 350.0));
    lv_obj_set_pos(g_pomo_cat, (kW - 44) / 2, 100 + bob);
    bool flash = now < g_pomo_flash_until && (now / 300) % 2 == 0;
    lv_obj_set_style_bg_color(g_root, lv_color_hex(flash ? 0xFFE1B0 : kBg), 0);
    if (g_pomo_running && (now / 500) % 2 != ((now - 50) / 500) % 2) {
        PomoRefresh();  // blink colon
    }
}

// ---- clock + weather -------------------------------------------------------
BigTime g_clock_time;
lv_obj_t* g_clock_date = nullptr;
lv_obj_t* g_clock_weather = nullptr;
std::atomic<bool> g_weather_fetching{false};
std::atomic<bool> g_weather_ok{false};
std::atomic<int> g_weather_temp_x10{0};
std::atomic<int> g_weather_code{-1};
int64_t g_weather_fetched_ms = 0;

const char* WeatherText(int code) {
    if (code == 0) return "晴";
    if (code <= 2) return "多云";
    if (code == 3) return "阴";
    if (code == 45 || code == 48) return "雾";
    if (code >= 51 && code <= 57) return "毛毛雨";
    if (code >= 61 && code <= 67) return "雨";
    if (code >= 71 && code <= 77) return "雪";
    if (code >= 80 && code <= 82) return "阵雨";
    if (code >= 85 && code <= 86) return "阵雪";
    if (code >= 95) return "雷雨";
    return "未知";
}

void WeatherTask(void*) {
    // Jiujiang city-level coordinates only.
    const char* url =
        "https://api.open-meteo.com/v1/forecast?latitude=29.7&longitude=116.0"
        "&current=temperature_2m,weather_code&timezone=Asia%2FShanghai";
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.timeout_ms = 8000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client) {
        std::string body;
        if (esp_http_client_open(client, 0) == ESP_OK) {
            esp_http_client_fetch_headers(client);
            char buf[512];
            int n;
            while ((n = esp_http_client_read(client, buf, sizeof(buf))) > 0) {
                body.append(buf, n);
                if (body.size() > 8192) break;
            }
            esp_http_client_close(client);
            cJSON* root = cJSON_Parse(body.c_str());
            if (root) {
                cJSON* cur = cJSON_GetObjectItem(root, "current");
                cJSON* temp = cur ? cJSON_GetObjectItem(cur, "temperature_2m")
                                  : nullptr;
                cJSON* code = cur ? cJSON_GetObjectItem(cur, "weather_code")
                                  : nullptr;
                if (cJSON_IsNumber(temp) && cJSON_IsNumber(code)) {
                    g_weather_temp_x10 = (int)(temp->valuedouble * 10);
                    g_weather_code = code->valueint;
                    g_weather_ok = true;
                    g_weather_fetched_ms = NowMs();
                    ESP_LOGI(TAG, "weather ok %.1fC code %d",
                             temp->valuedouble, code->valueint);
                }
                cJSON_Delete(root);
            }
        }
        esp_http_client_cleanup(client);
    }
    g_weather_fetching = false;
    vTaskDelete(nullptr);
}

void MaybeFetchWeather() {
    if (g_weather_fetching.load()) return;
    if (g_weather_ok.load() && NowMs() - g_weather_fetched_ms < 30 * 60 * 1000)
        return;
    g_weather_fetching = true;
    if (xTaskCreate(WeatherTask, "hajimi_weather", 8192, nullptr, 2,
                    nullptr) != pdPASS) {
        g_weather_fetching = false;
    }
}

void BuildClock() {
    TitleBar("时钟天气");
    BuildBigTime(g_root, &g_clock_time, 34, 24, 44);
    g_clock_date = CenterLabel(g_root, "", 88);
    g_clock_weather = CenterLabel(g_root, "天气加载中", 108);
    lv_obj_t* cat = BuildCatHead(g_root, 36);
    lv_obj_set_pos(cat, (kW - 36) / 2, 124);
    CenterLabel(g_root, "*返回", 148, 0x8A7A68);
    MaybeFetchWeather();
}

void ClockTick() {
    time_t now = time(nullptr);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    if (tm_now.tm_year >= 2025 - 1900) {
        SetBigTime(&g_clock_time, tm_now.tm_hour, tm_now.tm_min,
                   tm_now.tm_sec % 2 == 0);
        static const char* kWeek[] = {"日", "一", "二", "三",
                                      "四", "五", "六"};
        char buf[48];
        snprintf(buf, sizeof(buf), "%d月%d日 星期%s", tm_now.tm_mon + 1,
                 tm_now.tm_mday, kWeek[tm_now.tm_wday]);
        lv_label_set_text(g_clock_date, buf);
    } else {
        SetBigTime(&g_clock_time, 0, 0, false);
        lv_label_set_text(g_clock_date, "时间未同步");
    }
    if (g_weather_ok.load()) {
        char buf[48];
        int t = g_weather_temp_x10.load();
        snprintf(buf, sizeof(buf), "九江 %s %d.%d°C",
                 WeatherText(g_weather_code.load()), t / 10,
                 std::abs(t % 10));
        lv_label_set_text(g_clock_weather, buf);
    } else if (!g_weather_fetching.load()) {
        lv_label_set_text(g_clock_weather, "天气暂无");
    }
}

// ---- metronome -------------------------------------------------------------
int g_bpm = 90;
bool g_metro_running = false;
int g_metro_beat = 0;
int64_t g_metro_next_ms = 0;
lv_obj_t* g_metro_bpm_label = nullptr;
lv_obj_t* g_metro_cat = nullptr;
lv_obj_t* g_metro_dots[4] = {};
lv_obj_t* g_metro_hint = nullptr;

void MetroRefresh() {
    char buf[24];
    snprintf(buf, sizeof(buf), "%d", g_bpm);
    lv_label_set_text(g_metro_bpm_label, buf);
    lv_label_set_text(g_metro_hint,
                      g_metro_running ? "#停止 *返回" : "↑↓调速 #开始 *返回");
}

void BuildMetronome() {
    TitleBar("节拍器");
    g_metro_bpm_label = CenterLabel(g_root, "90", 30, kAccentDark);
    CenterLabel(g_root, "BPM", 48, 0x8A7A68);
    for (int i = 0; i < 4; i++) {
        g_metro_dots[i] = Box(g_root, 28 + i * 20, 68, 12, 12, 0xE8D8C0,
                              LV_RADIUS_CIRCLE);
    }
    g_metro_cat = BuildCatHead(g_root, 48);
    lv_obj_set_pos(g_metro_cat, (kW - 48) / 2, 88);
    g_metro_hint = CenterLabel(g_root, "", 148, 0x8A7A68);
    MetroRefresh();
}

void MetroTick() {
    if (!g_metro_running) return;
    int64_t now = NowMs();
    if (now >= g_metro_next_ms) {
        int interval = 60000 / g_bpm;
        g_metro_next_ms = now + interval;
        int beat = g_metro_beat % 4;
        for (int i = 0; i < 4; i++) {
            lv_obj_set_style_bg_color(
                g_metro_dots[i],
                lv_color_hex(i == beat ? (beat == 0 ? kRed : kAccent)
                                       : 0xE8D8C0),
                0);
        }
        lv_obj_set_pos(g_metro_cat, (kW - 48) / 2, 92);  // nod down
        g_metro_beat++;
        Click(beat == 0);
    } else if (g_metro_next_ms - now < 60000 / g_bpm - 120) {
        lv_obj_set_pos(g_metro_cat, (kW - 48) / 2, 88);  // head back up
    }
}

// ---- dice / lots -----------------------------------------------------------
bool g_dice_mode = true;  // true=dice, false=lots
bool g_dice_rolling = false;
int64_t g_dice_roll_until = 0;
int g_dice_value = 6;
lv_obj_t* g_dice_title = nullptr;
lv_obj_t* g_dice_face = nullptr;
lv_obj_t* g_dice_pips[9] = {};
lv_obj_t* g_dice_result = nullptr;

const char* kLots[] = {"吃面", "吃饭", "吃粉", "吃饺子", "喝粥",
                       "吃包子", "随便", "再想想", "听猫的"};
constexpr int kLotsCount = 9;

void DiceShowFace(int v) {
    static const bool kPips[7][9] = {
        {0, 0, 0, 0, 0, 0, 0, 0, 0},
        {0, 0, 0, 0, 1, 0, 0, 0, 0},
        {1, 0, 0, 0, 0, 0, 0, 0, 1},
        {1, 0, 0, 0, 1, 0, 0, 0, 1},
        {1, 0, 1, 0, 0, 0, 1, 0, 1},
        {1, 0, 1, 0, 1, 0, 1, 0, 1},
        {1, 0, 1, 1, 0, 1, 1, 0, 1},
    };
    for (int i = 0; i < 9; i++) {
        if (kPips[v][i]) lv_obj_clear_flag(g_dice_pips[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(g_dice_pips[i], LV_OBJ_FLAG_HIDDEN);
    }
}

void DiceRefresh() {
    lv_label_set_text(g_dice_title, g_dice_mode ? "骰子" : "抽签");
    if (g_dice_mode) {
        lv_obj_clear_flag(g_dice_face, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(g_dice_result, "");
        DiceShowFace(g_dice_value);
    } else {
        lv_obj_add_flag(g_dice_face, LV_OBJ_FLAG_HIDDEN);
    }
}

void BuildDice() {
    TitleBar("骰子抽签");
    g_dice_title = CenterLabel(g_root, "骰子", 26, kAccentDark);
    g_dice_face = Box(g_root, 34, 44, 60, 60, 0xFFFFFF, 10);
    lv_obj_set_style_border_color(g_dice_face, lv_color_hex(kInk), 0);
    lv_obj_set_style_border_width(g_dice_face, 2, 0);
    for (int i = 0; i < 9; i++) {
        int cx = 34 + 12 + (i % 3) * 18;
        int cy = 44 + 12 + (i / 3) * 18;
        g_dice_pips[i] = Box(g_root, cx - 5, cy - 5, 10, 10, kRed,
                             LV_RADIUS_CIRCLE);
    }
    g_dice_result = CenterLabel(g_root, "", 62, kAccentDark);
    CenterLabel(g_root, "↑↓切换 #摇 *返回", 148, 0x8A7A68);
    DiceRefresh();
}

void DiceTick() {
    if (!g_dice_rolling) return;
    if (NowMs() < g_dice_roll_until) {
        if (g_dice_mode) {
            DiceShowFace(1 + esp_random() % 6);
        } else {
            lv_label_set_text(g_dice_result,
                              kLots[esp_random() % kLotsCount]);
        }
    } else {
        g_dice_rolling = false;
        if (g_dice_mode) {
            g_dice_value = 1 + esp_random() % 6;
            DiceShowFace(g_dice_value);
        } else {
            lv_label_set_text(g_dice_result,
                              kLots[esp_random() % kLotsCount]);
        }
        BeepPopup();
    }
}

// ---- whack-a-mole ----------------------------------------------------------
bool g_whack_running = false;
bool g_whack_over = false;
int g_whack_score = 0;
int g_whack_sel = 4;
int g_whack_mole = -1;
int64_t g_whack_end_ms = 0;
int64_t g_whack_next_ms = 0;
lv_obj_t* g_whack_cells[9] = {};
lv_obj_t* g_whack_moles[9] = {};
lv_obj_t* g_whack_hud = nullptr;
lv_obj_t* g_whack_hint = nullptr;

void WhackRefresh() {
    for (int i = 0; i < 9; i++) {
        lv_obj_set_style_border_color(
            g_whack_cells[i],
            lv_color_hex(i == g_whack_sel ? kRed : 0xC8B090), 0);
        lv_obj_set_style_border_width(g_whack_cells[i],
                                      i == g_whack_sel ? 3 : 1, 0);
        if (i == g_whack_mole && g_whack_running) {
            lv_obj_clear_flag(g_whack_moles[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(g_whack_moles[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    char buf[48];
    int remain = g_whack_running
                     ? (int)((g_whack_end_ms - NowMs()) / 1000) + 1
                     : 30;
    if (remain < 0) remain = 0;
    snprintf(buf, sizeof(buf), "分数 %d  %d秒", g_whack_score, remain);
    lv_label_set_text(g_whack_hud, buf);
    lv_label_set_text(g_whack_hint,
                      g_whack_over ? "#重开 *返回"
                                   : (g_whack_running ? "↑↓移动 #敲 *退出"
                                                      : "#开始 *返回"));
}

void BuildWhack() {
    TitleBar("打地鼠");
    g_whack_hud = CenterLabel(g_root, "", 24);
    for (int i = 0; i < 9; i++) {
        int x = 14 + (i % 3) * 36;
        int y = 42 + (i / 3) * 32;
        g_whack_cells[i] = Box(g_root, x, y, 32, 28, 0xEFE0C8, 6);
        lv_obj_set_style_border_color(g_whack_cells[i],
                                      lv_color_hex(0xC8B090), 0);
        lv_obj_set_style_border_width(g_whack_cells[i], 1, 0);
        // Mole: brown head + ears + pink nose, hidden until it pops.
        lv_obj_t* mole = lv_obj_create(g_root);
        lv_obj_set_pos(mole, x + 4, y + 3);
        lv_obj_set_size(mole, 24, 22);
        lv_obj_set_style_bg_opa(mole, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(mole, 0, 0);
        lv_obj_set_style_pad_all(mole, 0, 0);
        lv_obj_clear_flag(mole, LV_OBJ_FLAG_SCROLLABLE);
        Box(mole, 2, 0, 6, 6, 0x8A5A2B, LV_RADIUS_CIRCLE);
        Box(mole, 16, 0, 6, 6, 0x8A5A2B, LV_RADIUS_CIRCLE);
        Box(mole, 2, 3, 20, 19, 0xA9743F, LV_RADIUS_CIRCLE);
        Box(mole, 6, 9, 3, 4, kInk, LV_RADIUS_CIRCLE);
        Box(mole, 15, 9, 3, 4, kInk, LV_RADIUS_CIRCLE);
        Box(mole, 9, 14, 6, 4, kPink, LV_RADIUS_CIRCLE);
        lv_obj_add_flag(mole, LV_OBJ_FLAG_HIDDEN);
        g_whack_moles[i] = mole;
    }
    g_whack_hint = CenterLabel(g_root, "", 148, 0x8A7A68);
    WhackRefresh();
}

void WhackTick() {
    if (!g_whack_running) return;
    int64_t now = NowMs();
    if (now >= g_whack_end_ms) {
        g_whack_running = false;
        g_whack_over = true;
        g_whack_mole = -1;
        BeepPopup();
        WhackRefresh();
        return;
    }
    if (now >= g_whack_next_ms) {
        int next;
        do { next = esp_random() % 9; } while (next == g_whack_mole);
        g_whack_mole = next;
        int show_ms = 900 - g_whack_score * 15;
        if (show_ms < 450) show_ms = 450;
        g_whack_next_ms = now + show_ms;
        WhackRefresh();
    } else if ((now / 1000) != ((now - 50) / 1000)) {
        WhackRefresh();  // countdown second changed
    }
}

// ---- water reminder --------------------------------------------------------
int64_t g_water_due_ms = 0;
std::atomic<bool> g_water_pending{false};
int64_t g_water_pending_since = 0;
int64_t g_water_last_notice = 0;
lv_obj_t* g_water_state = nullptr;

void WaterSave() {
    Settings settings("hajimi", true);
    settings.SetBool("water_on", g_water_on);
}
void WaterLoad() {
    Settings settings("hajimi", false);
    g_water_on = settings.GetBool("water_on", false);
    if (g_water_on) g_water_due_ms = NowMs() + 45 * 60 * 1000;
}

void BuildWater() {
    TitleBar("喝水提醒");
    lv_obj_t* cat = BuildCatHead(g_root, 52);
    lv_obj_set_pos(cat, (kW - 52) / 2, 34);
    g_water_state = CenterLabel(g_root, "", 96, kAccentDark);
    CenterLabel(g_root, "开着每45分钟提醒", 116, 0x8A7A68);
    CenterLabel(g_root, "#开关 *返回", 148, 0x8A7A68);
    lv_label_set_text(g_water_state, g_water_on ? "现在：开" : "现在：关");
}

// Background check, runs in dialogue too. Only pops while idle and not
// in a game/app, so it never talks over a reply; re-notices every 20s
// until acked (# drank / up snooze), auto-snoozes after 10 minutes.
void WaterTick() {
    if (!g_water_on) return;
    int64_t now = NowMs();
    if (!g_water_pending.load()) {
        if (g_water_due_ms > 0 && now >= g_water_due_ms &&
            !g_active.load() && !IsGameActive() &&
            Application::GetInstance().GetDeviceState() ==
                kDeviceStateIdle) {
            g_water_pending = true;
            g_water_pending_since = now;
            g_water_last_notice = 0;
        }
        return;
    }
    if (now - g_water_pending_since > 10 * 60 * 1000) {
        g_water_pending = false;
        g_water_due_ms = now + 10 * 60 * 1000;  // auto snooze
        return;
    }
    if (now - g_water_last_notice >= 20000 &&
        Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
        g_water_last_notice = now;
        auto* display = Board::GetInstance().GetDisplay();
        if (display) {
            display->ShowNotification("喝水啦 #已喝 ↑延后");
            display->SetEmotion("loving");
        }
        BeepPopup();
    }
}

// ---- mode management -------------------------------------------------------
void BuildUiLocked() {
    lv_obj_t* screen = lv_screen_active();
    g_root = lv_obj_create(screen);
    lv_obj_set_pos(g_root, 0, 0);
    lv_obj_set_size(g_root, kW, kH);
    lv_obj_set_style_bg_color(g_root, lv_color_hex(kBg), 0);
    lv_obj_set_style_bg_opa(g_root, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_root, 0, 0);
    lv_obj_set_style_border_width(g_root, 0, 0);
    lv_obj_set_style_pad_all(g_root, 0, 0);
    lv_obj_clear_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);
    switch (g_mode) {
        case Mode::kMenu: BuildMenu(); break;
        case Mode::kPomodoro: BuildPomodoro(); break;
        case Mode::kClock: BuildClock(); break;
        case Mode::kMetronome: BuildMetronome(); break;
        case Mode::kDice: BuildDice(); break;
        case Mode::kWhack: BuildWhack(); break;
        case Mode::kWater: BuildWater(); break;
    }
    lv_obj_move_foreground(g_root);
}

void RebuildUiLocked() {
    if (g_root) {
        lv_obj_del(g_root);
        g_root = nullptr;
    }
    BuildUiLocked();
}

void EnterApps() {
    if (IsLocalSongPlaying()) StopLocalSong();
    g_mode = Mode::kMenu;
    g_held_up = g_held_down = false;
    g_primary_pending = g_star_pending = false;
    auto* display = Board::GetInstance().GetDisplay();
    if (!display) return;
    {
        DisplayLockGuard lock(display);
        if (!lock) return;
        BuildUiLocked();
    }
    g_active = true;
    Application::GetInstance().HajimiSetGameMode(true);
    ESP_LOGI(TAG, "menu entered (v15)");
}

void ExitApps(bool to_game) {
    g_active = false;
    g_click_stop = true;
    g_metro_running = false;
    g_pomo_running = false;
    g_whack_running = false;
    g_held_up = g_held_down = false;
    vTaskDelay(pdMS_TO_TICKS(60));
    auto* display = Board::GetInstance().GetDisplay();
    if (display) {
        {
            DisplayLockGuard lock(display);
            if (lock && g_root) {
                lv_obj_del(g_root);
                g_root = nullptr;
            }
        }
        if (!to_game) {
            display->SetStatus("待机");
            display->SetChatMessage("system", "");
            display->SetEmotion("neutral");
        }
    }
    if (to_game) {
        ToggleGame();  // sets game mode itself
    } else {
        OnServerEmotion("neutral");
        Application::GetInstance().HajimiSetGameMode(false);
    }
    ESP_LOGI(TAG, "apps exited to_game=%d", (int)to_game);
}

// Held-key repeat: first press acts immediately (pending count), then
// repeats every 200ms after 400ms held. Returns repeat steps this tick.
int HeldRepeats(std::atomic<bool>& held, int64_t* since, int64_t* last) {
    int64_t now = NowMs();
    if (!held.load()) {
        *since = 0;
        return 0;
    }
    if (*since == 0) {
        *since = now;
        *last = now;
        return 0;
    }
    if (now - *since > 400 && now - *last >= 200) {
        *last = now;
        return 1;
    }
    return 0;
}

void HandlePrimaryLocked() {
    switch (g_mode) {
        case Mode::kMenu: {
            if (g_menu_sel == 0) {
                // Honey game: leave apps, enter game (handled outside
                // the lock by flagging star+game via open pending path).
                g_exit_to_game = true;  // AppsTick exits outside the lock
                return;
            }
            g_mode = static_cast<Mode>(g_menu_sel);  // 1..6 map directly
            if (g_mode == Mode::kPomodoro) {
                g_pomo_break = false;
                g_pomo_running = false;
                g_pomo_remain_sec = g_pomo_focus_min * 60;
            }
            if (g_mode == Mode::kWhack) {
                g_whack_running = false;
                g_whack_over = false;
                g_whack_score = 0;
                g_whack_mole = -1;
                g_whack_sel = 4;
            }
            RebuildUiLocked();
            break;
        }
        case Mode::kPomodoro:
            g_pomo_running = !g_pomo_running;
            g_pomo_last_ms = NowMs();
            PomoRefresh();
            break;
        case Mode::kClock:
            MaybeFetchWeather();
            break;
        case Mode::kMetronome:
            g_metro_running = !g_metro_running;
            g_click_stop = !g_metro_running;
            if (g_metro_running) {
                g_metro_beat = 0;
                g_metro_next_ms = NowMs();
            }
            MetroRefresh();
            break;
        case Mode::kDice:
            g_dice_rolling = true;
            g_dice_roll_until = NowMs() + 700;
            break;
        case Mode::kWhack:
            if (!g_whack_running) {
                g_whack_score = 0;
                g_whack_over = false;
                g_whack_running = true;
                g_whack_mole = -1;
                g_whack_end_ms = NowMs() + 30000;
                g_whack_next_ms = NowMs();
            } else if (g_whack_sel == g_whack_mole) {
                g_whack_score += 10;
                g_whack_mole = -1;
                g_whack_next_ms = NowMs() + 150;
            }
            WhackRefresh();
            break;
        case Mode::kWater:
            g_water_on = !g_water_on;
            WaterSave();
            if (g_water_on) {
                g_water_due_ms = NowMs() + 45 * 60 * 1000;
            } else {
                g_water_pending = false;
            }
            lv_label_set_text(g_water_state,
                              g_water_on ? "现在：开" : "现在：关");
            break;
    }
}

void HandleMoveLocked(int steps_up, int steps_down) {
    int delta = steps_down - steps_up;  // down = next/increase
    if (delta == 0) return;
    switch (g_mode) {
        case Mode::kMenu:
            g_menu_sel = (g_menu_sel + delta) % kMenuCount;
            if (g_menu_sel < 0) g_menu_sel += kMenuCount;
            RefreshMenu();
            break;
        case Mode::kPomodoro:
            if (!g_pomo_running && !g_pomo_break) {
                g_pomo_focus_min += delta * 5;
                if (g_pomo_focus_min < 5) g_pomo_focus_min = 5;
                if (g_pomo_focus_min > 60) g_pomo_focus_min = 60;
                g_pomo_remain_sec = g_pomo_focus_min * 60;
                PomoRefresh();
            }
            break;
        case Mode::kMetronome:
            g_bpm += delta;
            if (g_bpm < 40) g_bpm = 40;
            if (g_bpm > 200) g_bpm = 200;
            MetroRefresh();
            break;
        case Mode::kDice:
            g_dice_mode = !g_dice_mode;
            DiceRefresh();
            break;
        case Mode::kWhack:
            g_whack_sel = (g_whack_sel + delta) % 9;
            if (g_whack_sel < 0) g_whack_sel += 9;
            WhackRefresh();
            break;
        default:
            break;
    }
}

void AppsTick() {
    WaterTick();
    if (g_open_menu_pending.exchange(false) && !g_active.load() &&
        !IsGameActive()) {
        EnterApps();
        return;
    }
    if (!g_active.load()) return;
    if (g_exit_to_game.exchange(false)) {
        ExitApps(true);
        return;
    }
    if (g_star_pending.exchange(false)) {
        if (g_mode == Mode::kMenu) {
            ExitApps(false);
        } else {
            g_click_stop = true;
            g_metro_running = false;
            g_pomo_running = false;
            g_whack_running = false;
            g_mode = Mode::kMenu;
            auto* display = Board::GetInstance().GetDisplay();
            if (display) {
                DisplayLockGuard lock(display);
                if (lock && g_root) RebuildUiLocked();
            }
        }
        return;
    }
    auto* display = Board::GetInstance().GetDisplay();
    if (!display || !g_root) return;
    static int64_t up_since = 0, up_last = 0, down_since = 0, down_last = 0;
    int steps_up = g_press_up.exchange(0) +
                   HeldRepeats(g_held_up, &up_since, &up_last);
    int steps_down = g_press_down.exchange(0) +
                     HeldRepeats(g_held_down, &down_since, &down_last);
    bool primary = g_primary_pending.exchange(false);
    DisplayLockGuard lock(display);
    if (!lock || !g_active.load() || !g_root) return;
    if (steps_up || steps_down) HandleMoveLocked(steps_up, steps_down);
    if (primary) HandlePrimaryLocked();
    if (g_exit_to_game.load()) return;  // handled next tick, outside lock
    switch (g_mode) {
        case Mode::kPomodoro: PomoTick(); break;
        case Mode::kClock: ClockTick(); break;
        case Mode::kMetronome: MetroTick(); break;
        case Mode::kDice: DiceTick(); break;
        case Mode::kWhack: WhackTick(); break;
        default: break;
    }
}

void AppsTask(void*) {
    WaterLoad();
    while (true) {
        AppsTick();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

}  // namespace

bool IsAppsActive() { return g_active.load(); }

void AppsInit() {
    if (!g_task_started.exchange(true)) {
        xTaskCreate(AppsTask, "hajimi_apps", 8192, nullptr, 3, nullptr);
    }
}

void OpenMenu() {
    AppsInit();
    if (!g_active.load() && !IsGameActive()) g_open_menu_pending = true;
}

void AppsMoveKey(bool up, bool down) {
    if (!g_active.load()) return;
    if (up) {
        g_held_up = down;
        if (down) g_press_up++;
    } else {
        g_held_down = down;
        if (down) g_press_down++;
    }
}

void AppsPrimaryKey() {
    if (g_active.load()) g_primary_pending = true;
}

void AppsStarKey() {
    if (g_active.load()) g_star_pending = true;
}

bool WaterReminderPending() { return g_water_pending.load(); }

void WaterReminderAck(bool drank) {
    if (!g_water_pending.exchange(false)) return;
    g_water_due_ms = NowMs() + (drank ? 45 : 10) * 60 * 1000;
    auto* display = Board::GetInstance().GetDisplay();
    if (display) {
        display->ShowNotification(drank ? "好样的" : "10分钟后再提醒");
    }
}

}  // namespace hajimi
