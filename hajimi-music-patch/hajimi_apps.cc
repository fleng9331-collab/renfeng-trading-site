// hajimi_apps.cc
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
#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "display.h"
#include "settings.h"

namespace hajimi {
namespace {

constexpr int ITEM_COUNT = 13;
constexpr int PAGE_SIZE = 4;
constexpr int TICK_MS = 50;
constexpr int REPEAT_MS = 180;
constexpr int WATER_MS = 45 * 60 * 1000;

enum App {
    MENU, TOMATO, CLOCK, METRONOME, DICE, MOLE, WATER,
    STOPWATCH, COUNTDOWN, BREATH, MEMORY, SNAKE, MOKUGYO
};

static const char* names[ITEM_COUNT] = {
    "接蜂蜜", "番茄钟", "时钟天气", "节拍器",
    "骰子抽签", "打地鼠", "喝水提醒", "秒表",
    "倒计时", "呼吸放松", "记忆翻牌", "贪吃蛇", "敲木鱼"
};

std::atomic<bool> active{false};
std::atomic<bool> request_open{false};
std::atomic<bool> key_up{false};
std::atomic<bool> key_down{false};
std::atomic<bool> key_primary{false};
std::atomic<bool> key_star{false};
std::atomic<bool> water_pending{false};
std::atomic<bool> exit_pending{false};  // v16 fix: exit outside LVGL lock
std::atomic<bool> game_pending{false};

Display* display = nullptr;
lv_obj_t* root = nullptr;
lv_obj_t* title_label = nullptr;
lv_obj_t* footer_label = nullptr;
lv_obj_t* body_label = nullptr;
lv_obj_t* value_label = nullptr;
lv_obj_t* page_label = nullptr;
lv_obj_t* avatar = nullptr;
lv_obj_t* rows[4]{};
lv_obj_t* row_labels[4]{};
lv_obj_t* avatar_parts[12]{};
lv_obj_t* extra[8]{};

App current = MENU;
int selected = 0;
int page = 0;
int bpm = 100;
int dice = 0;
int mole = 0;
int score = 0;
int water_delay = 0;
int countdown_minutes = 5;
int memory_pos = 0;
int memory_a = -1;
int memory_b = -1;
int memory_pairs = 0;
int snake_direction = 0;
int snake_x = 3;
int snake_y = 3;
int snake_food_x = 5;
int snake_food_y = 5;
int snake_score = 0;
int breath_phase = 0;
int breath_tick = 0;
int tomato_seconds = 25 * 60;
int tomato_mode = 0;
int64_t timer_start = 0;
int64_t last_tick = 0;
int64_t last_repeat = 0;
int64_t last_animation = 0;
int64_t last_water = 0;
int64_t stopwatch_elapsed = 0;
int64_t countdown_end = 0;
bool running = false;
bool tomato_running = false;
bool water_enabled = false;  // v16 fix: v15 default off
bool snake_running = false;
bool memory_revealed[8]{};
bool memory_matched[8]{};
int memory_cards[8]{0, 1, 2, 3, 0, 1, 2, 3};
bool up_held = false;
bool down_held = false;
bool up_consumed = false;
bool down_consumed = false;
std::string old_title;
std::string old_body;
std::string old_value;
std::string old_footer;
std::string old_page;
std::string old_rows[4];

static int64_t Now() {
    return esp_timer_get_time() / 1000;
}

static void SetText(lv_obj_t* obj, std::string& cache, const char* text) {
    if (!obj || !text) return;
    if (cache != text) {
        cache = text;
        lv_label_set_text(obj, text);
    }
}

static lv_obj_t* Box(lv_obj_t* parent, int x, int y, int w, int h,
                     uint32_t color, int radius = 5) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    return o;
}

static lv_obj_t* Label(lv_obj_t* parent, int x, int y, int w, int h,
                       const char* text, int size, uint32_t color) {
    lv_obj_t* o = lv_label_create(parent);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_label_set_text(o, text);
    lv_label_set_long_mode(o, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(o, LV_FONT_DEFAULT, 0);
    lv_obj_set_style_text_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(o, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(o, 0, 0);
    (void)size;
    return o;
}

static void MakeAvatar() {
    avatar = lv_obj_create(root);
    lv_obj_remove_style_all(avatar);
    lv_obj_set_pos(avatar, 91, 27);
    lv_obj_set_size(avatar, 32, 43);
    lv_obj_set_style_bg_opa(avatar, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(avatar, LV_OBJ_FLAG_SCROLLABLE);

    // Hair
    avatar_parts[0] = Box(avatar, 2, 1, 28, 29, 0xE98DAF, 12);
    avatar_parts[1] = Box(avatar, 0, 10, 8, 25, 0xD96F99, 5);
    avatar_parts[2] = Box(avatar, 24, 10, 8, 25, 0xD96F99, 5);
    // Face
    avatar_parts[3] = Box(avatar, 7, 8, 18, 23, 0xFFE1DC, 9);
    // Fringe
    avatar_parts[4] = Box(avatar, 7, 6, 18, 8, 0xE98DAF, 6);
    avatar_parts[5] = Box(avatar, 13, 5, 8, 10, 0xF3A4BD, 5);
    // Eyes
    avatar_parts[6] = Box(avatar, 10, 17, 3, 5, 0x563C50, 2);
    avatar_parts[7] = Box(avatar, 20, 17, 3, 5, 0x563C50, 2);
    // Blush
    avatar_parts[8] = Box(avatar, 8, 23, 5, 2, 0xF5A0B0, 2);
    avatar_parts[9] = Box(avatar, 20, 23, 5, 2, 0xF5A0B0, 2);
    // Clothes
    avatar_parts[10] = Box(avatar, 4, 32, 24, 10, 0xB8DDF4, 5);
    avatar_parts[11] = Box(avatar, 13, 32, 7, 7, 0xFFFFFF, 3);
}

static void CreateUI() {
    if (root) return;

    root = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(root);
    lv_obj_set_pos(root, 0, 0);
    lv_obj_set_size(root, 128, 160);
    lv_obj_set_style_bg_color(root, lv_color_hex(0xFFF9FC), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);

    Box(root, 0, 0, 128, 22, 0x34465F, 0);
    title_label = Label(root, 3, 2, 120, 19, "HAJIMI v16", 16, 0xFFFFFF);
    page_label = Label(root, 92, 137, 32, 17, "1/4", 14, 0x52677F);

    for (int i = 0; i < 4; ++i) {
        rows[i] = Box(root, 5, 27 + i * 27, 82, 24,  // v16 fix: leave room for avatar
        // 0xEDF3F9, 5);
        row_labels[i] = Label(rows[i], 3, 1, 76, 21, "", 14, 0x35475B);
    }

    body_label = Label(root, 5, 52, 82, 62, "", 16, 0x34465F);
    value_label = Label(root, 5, 72, 82, 40, "", 24, 0xD96F99);
    footer_label = Label(root, 3, 140, 86, 18, "*返回  #确认", 14, 0x52677F);

    MakeAvatar();
    lv_obj_move_foreground(root);  // v16 fix

    for (int i = 0; i < 8; ++i) {
        extra[i] = Box(root, 0, 0, 1, 1, 0xFFFFFF, 3);
        lv_obj_add_flag(extra[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void HideMenuRows() {
    for (int i = 0; i < 4; ++i) {
        lv_obj_add_flag(rows[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void ShowAvatar(bool show) {
    if (!avatar) return;
    if (show) lv_obj_clear_flag(avatar, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(avatar, LV_OBJ_FLAG_HIDDEN);
}

static void SetScreen(App app) {
    current = app;
    running = false;
    old_body.clear();
    old_value.clear();
    old_footer.clear();

    HideMenuRows();

    for (int i = 0; i < 8; ++i) {
        lv_obj_add_flag(extra[i], LV_OBJ_FLAG_HIDDEN);
    }

    ShowAvatar(true);
    if (app == MENU) lv_obj_clear_flag(page_label, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(page_label, LV_OBJ_FLAG_HIDDEN);  // v16 fix

    switch (app) {
    case MENU:
        SetText(title_label, old_title, "HAJIMI v16");
        SetText(footer_label, old_footer, "↑↓选择  #确认  *退出");
        ShowAvatar(true);
        break;
    case TOMATO:
        SetText(title_label, old_title, "番茄钟");
        SetText(footer_label, old_footer, "#开始/暂停  ↑重置");
        break;
    case CLOCK:
        SetText(title_label, old_title, "时钟天气");
        SetText(footer_label, old_footer, "*返回");
        break;
    case METRONOME:
        SetText(title_label, old_title, "节拍器");
        SetText(footer_label, old_footer, "↑↓调节速度  #开关");
        break;
    case DICE:
        SetText(title_label, old_title, "骰子抽签");
        SetText(footer_label, old_footer, "#掷骰子");
        break;
    case MOLE:
        SetText(title_label, old_title, "打地鼠");
        SetText(footer_label, old_footer, "#开始  ↑↓击打");
        break;
    case WATER:
        SetText(title_label, old_title, "喝水提醒");
        SetText(footer_label, old_footer, "#已喝  ↑延后  ↓开关");
        break;
    case STOPWATCH:
        SetText(title_label, old_title, "秒表");
        SetText(footer_label, old_footer, "#开始/暂停  ↑清零");
        break;
    case COUNTDOWN:
        SetText(title_label, old_title, "倒计时");
        SetText(footer_label, old_footer, "↑↓调分钟  #开始");
        break;
    case BREATH:
        SetText(title_label, old_title, "呼吸放松");
        SetText(footer_label, old_footer, "*返回");
        break;
    case MEMORY:
        SetText(title_label, old_title, "记忆翻牌");
        SetText(footer_label, old_footer, "↑↓选牌  #翻牌");
        break;
    case SNAKE:
        SetText(title_label, old_title, "贪吃蛇");
        SetText(footer_label, old_footer, "↑↓转向  #暂停");
        break;
    case MOKUGYO:
        SetText(title_label, old_title, "敲木鱼");
        SetText(footer_label, old_footer, "#敲击  *返回");
        break;
    }
}

static void RenderMenu() {
    SetText(title_label, old_title, "HAJIMI v16");  // v16 fix
    SetText(footer_label, old_footer, "↑↓选择  #确认  *退出");
    page = selected / PAGE_SIZE;
    for (int i = 0; i < PAGE_SIZE; ++i) {
        int index = page * PAGE_SIZE + i;
        if (index >= ITEM_COUNT) {
            lv_obj_add_flag(rows[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }

        lv_obj_clear_flag(rows[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_color(rows[i],
            index == selected ? lv_color_hex(0xB8DDF4)
                              : lv_color_hex(0xEDF3F9), 0);

        char buf[48];
        snprintf(buf, sizeof(buf), "%s", names[index]);
        SetText(row_labels[i], old_rows[i], buf);
    }

    char p[16];
    snprintf(p, sizeof(p), "%d/4", page + 1);
    SetText(page_label, old_page, p);
    SetText(body_label, old_body, "");
    SetText(value_label, old_value, "");
}

static void ShowContent(const char* body, const char* value) {
    SetText(body_label, old_body, body);
    SetText(value_label, old_value, value);
}

static void ResetMemory() {
    for (int i = 0; i < 8; ++i) {
        memory_revealed[i] = false;
        memory_matched[i] = false;
        memory_cards[i] = i % 4;
    }
    for (int i = 7; i > 0; --i) {
        int j = esp_random() % (i + 1);
        int t = memory_cards[i];
        memory_cards[i] = memory_cards[j];
        memory_cards[j] = t;
    }
    memory_pos = 0;
    memory_a = -1;
    memory_b = -1;
    memory_pairs = 0;
}

static void DrawMemory() {
    char buf[80];
    snprintf(buf, sizeof(buf), "已配对 %d/4", memory_pairs);
    ShowContent("记忆翻牌", buf);

    for (int i = 0; i < 8; ++i) {
        int x = 7 + (i % 4) * 30;
        int y = 103 + (i / 4) * 19;
        lv_obj_set_pos(extra[i], x, y);
        lv_obj_set_size(extra[i], 26, 16);
        lv_obj_set_style_bg_color(extra[i],
            memory_matched[i] || memory_revealed[i]
                ? lv_color_hex(0xB8DDF4)
                : (i == memory_pos ? lv_color_hex(0xE98DAF)
                                   : lv_color_hex(0xDDE5ED)), 0);
        lv_obj_clear_flag(extra[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void DrawSnake() {
    char buf[64];
    snprintf(buf, sizeof(buf), "得分 %d", snake_score);
    ShowContent("贪吃蛇", buf);

    for (int i = 0; i < 8; ++i) {
        lv_obj_set_pos(extra[i], 10 + (i % 4) * 28,
                       100 + (i / 4) * 17);
        lv_obj_set_size(extra[i], 8, 8);
        lv_obj_set_style_bg_color(extra[i],
            lv_color_hex(i == 0 ? 0xE98DAF : 0xB8DDF4), 0);
        lv_obj_clear_flag(extra[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void StartApp(int index) {
    if (index < 0 || index >= ITEM_COUNT) return;

    if (index == 0) {
        game_pending.store(true);  // v16 fix: ToggleGame outside LVGL lock
        return;
    }

    SetScreen(static_cast<App>(index));

    switch (current) {
    case TOMATO:
        tomato_seconds = 25 * 60;
        tomato_running = false;
        break;
    case METRONOME:
        bpm = 100;
        break;
    case DICE:
        dice = 0;
        break;
    case MOLE:
        score = 0;
        mole = esp_random() % 9;
        break;
    case WATER:
        break;
    case STOPWATCH:
        stopwatch_elapsed = 0;
        timer_start = Now();
        break;
    case COUNTDOWN:
        countdown_minutes = 5;
        break;
    case BREATH:
        breath_phase = 0;
        breath_tick = 0;
        break;
    case MEMORY:
        ResetMemory();
        break;
    case SNAKE:
        snake_x = 3;
        snake_y = 3;
        snake_score = 0;
        snake_direction = 0;
        snake_running = false;
        break;
    case MOKUGYO:
        score = 0;
        break;
    default:
        break;
    }
}

static void ExitApps() {
    active.store(false);
    request_open.store(false);
    water_pending.store(false);

    if (root && display) {
        DisplayLockGuard lock(display);  // v16 fix
        if (lock) lv_obj_delete(root);
        root = nullptr;
    }

    if (display) {
        display->SetStatus("待机");  // v16 fix: restore like v15
        display->SetChatMessage("system", "");
        display->SetEmotion("neutral");
    }
    OnServerEmotion("neutral");
    Application::GetInstance().HajimiSetGameMode(false);
}

static void PrimaryAction() {
    if (current == MENU) {
        StartApp(selected);
        return;
    }

    switch (current) {
    case TOMATO:
        tomato_running = !tomato_running;
        break;
    case METRONOME:
        running = !running;
        break;
    case DICE:
        dice = 1 + esp_random() % 6;
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
        break;
    case MOLE:
        if (mole >= 0) {
            ++score;
            mole = esp_random() % 9;
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
        }
        break;
    case WATER:
        water_pending.store(false);
        water_delay = 0;
        last_water = Now();
        break;
    case STOPWATCH:
        if (running) {
            stopwatch_elapsed += Now() - timer_start;
            running = false;
        } else {
            timer_start = Now();
            running = true;
        }
        break;
    case COUNTDOWN:
        if (!running) {
            countdown_end = Now() + countdown_minutes * 60000LL;
            running = true;
        } else {
            running = false;
        }
        break;
    case MEMORY:
        if (memory_matched[memory_pos] || memory_revealed[memory_pos])
            break;

        memory_revealed[memory_pos] = true;

        if (memory_a < 0) {
            memory_a = memory_pos;
        } else {
            memory_b = memory_pos;
            if (memory_cards[memory_a] == memory_cards[memory_b]) {
                memory_matched[memory_a] = true;
                memory_matched[memory_b] = true;
                ++memory_pairs;
                memory_a = -1;
                memory_b = -1;
            }
        }
        break;
    case SNAKE:
        snake_running = !snake_running;
        break;
    case MOKUGYO:
        ++score;
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
        break;
    default:
        break;
    }
}

static void MoveAction(bool up) {
    if (current == MENU) {
        selected += up ? -1 : 1;
        if (selected < 0) selected = ITEM_COUNT - 1;
        if (selected >= ITEM_COUNT) selected = 0;
        return;
    }

    switch (current) {
    case TOMATO:
        if (up) {
            tomato_seconds = 25 * 60;
            tomato_running = false;
        }
        break;
    case METRONOME:
        bpm += up ? 1 : -1;
        if (bpm < 40) bpm = 40;
        if (bpm > 200) bpm = 200;
        break;
    case MOLE:
        if (up) mole = (mole + 8) % 9;
        else mole = (mole + 1) % 9;
        break;
    case WATER:
        if (up) {
            water_pending.store(false);
            water_delay = 10;
            last_water = Now();
        } else {
            water_enabled = !water_enabled;
            Settings settings("hajimi", true);  // v16 fix: save like v15
            settings.SetBool("water_on", water_enabled);
        }
        break;
    case STOPWATCH:
        if (up) {
            stopwatch_elapsed = 0;
            timer_start = Now();
            running = false;
        }
        break;
    case COUNTDOWN:
        countdown_minutes += up ? 1 : -1;
        if (countdown_minutes < 1) countdown_minutes = 1;
        if (countdown_minutes > 99) countdown_minutes = 99;
        break;
    case MEMORY:
        memory_pos += up ? -1 : 1;
        if (memory_pos < 0) memory_pos = 7;
        if (memory_pos > 7) memory_pos = 0;
        break;
    case SNAKE:
        snake_direction = (snake_direction + (up ? 3 : 1)) % 4;
        break;
    default:
        break;
    }
}

static void RenderApp(int64_t now) {
    char buf[128];
    char val[64];

    switch (current) {
    case MENU:
        RenderMenu();
        break;

    case TOMATO: {
        if (tomato_running && now - last_tick >= 1000) {
            tomato_seconds--;
            last_tick = now;
            if (tomato_seconds <= 0) {
                tomato_seconds = 0;
                tomato_running = false;
                Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
            }
        }
        snprintf(val, sizeof(val), "%02d:%02d",
                 tomato_seconds / 60, tomato_seconds % 60);
        ShowContent("番茄工作钟", val);
        break;
    }

    case CLOCK: {
        time_t t = time(nullptr);
        struct tm tmv{};
        localtime_r(&t, &tmv);
        snprintf(val, sizeof(val), "%02d:%02d",
                 tmv.tm_hour, tmv.tm_min);
        snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                 tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
        ShowContent(buf, val);
        break;
    }

    case METRONOME:
        snprintf(val, sizeof(val), "%d BPM", bpm);
        ShowContent(running ? "节拍器运行中" : "节拍器已暂停", val);
        if (running && now - last_tick >= 60000 / bpm) {
            last_tick = now;
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
        }
        break;

    case DICE:
        snprintf(val, sizeof(val), "%d", dice);
        ShowContent("按 # 投掷骰子", val);
        break;

    case MOLE:
        snprintf(val, sizeof(val), "得分 %d", score);
        snprintf(buf, sizeof(buf), "目标位置 %d", mole + 1);
        ShowContent(buf, val);
        break;

    case WATER:
        snprintf(val, sizeof(val), "%s", water_enabled ? "提醒已开启" : "提醒已关闭");
        ShowContent("45分钟喝水提醒", val);
        break;

    case STOPWATCH: {
        int64_t ms = stopwatch_elapsed;
        if (running) ms += now - timer_start;
        int sec = ms / 1000;
        snprintf(val, sizeof(val), "%02d:%02d.%02d",
                 sec / 60, sec % 60, (int)(ms % 1000) / 10);
        ShowContent(running ? "计时中" : "已暂停", val);
        break;
    }

    case COUNTDOWN:
        if (running) {
            int64_t remain = countdown_end - now;
            if (remain <= 0) {
                remain = 0;
                running = false;
                Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
            }
            snprintf(val, sizeof(val), "%02lld:%02lld",
                     (long long)(remain / 60000),
                     (long long)((remain / 1000) % 60));
        } else {
            snprintf(val, sizeof(val), "%02d:00", countdown_minutes);
        }
        ShowContent(running ? "倒计时中" : "设置分钟数", val);
        break;

    case BREATH: {
        static const char* phases[] = {
            "吸气", "屏息", "呼气", "休息"
        };
        static const int durations[] = {4, 2, 6, 2};
        if (now - last_animation >= 1000) {
            last_animation = now;
            ++breath_tick;
            if (breath_tick >= durations[breath_phase]) {
                breath_tick = 0;
                breath_phase = (breath_phase + 1) % 4;
            }
        }
        int radius = 12 + (breath_phase == 0 ? breath_tick * 3 :
                           breath_phase == 2 ? (6 - breath_tick) * 2 : 12);
        if (radius < 8) radius = 8;
        if (radius > 28) radius = 28;
        lv_obj_set_pos(extra[0], 64 - radius, 83 - radius);
        lv_obj_set_size(extra[0], radius * 2, radius * 2);
        lv_obj_set_style_radius(extra[0], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(extra[0], lv_color_hex(0xB8DDF4), 0);
        lv_obj_clear_flag(extra[0], LV_OBJ_FLAG_HIDDEN);
        ShowContent(phases[breath_phase], "跟随圆圈呼吸");
        break;
    }

    case MEMORY:
        DrawMemory();
        break;

    case SNAKE:
        DrawSnake();
        break;

    case MOKUGYO:
        snprintf(val, sizeof(val), "%d", score);
        ShowContent("功德 +1", val);
        break;

    default:
        break;
    }
}

static void WaterTick(int64_t now) {
    if (!water_enabled || active.load()) return;
    if (hajimi::IsGameActive()) return;
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle)
        return;

    if (last_water == 0) last_water = now;

    int interval = WATER_MS;
    if (water_delay > 0) interval += water_delay * 60000;

    if (now - last_water >= interval) {
        water_pending.store(true);
        water_delay = 0;
        last_water = now;
        auto* d = Board::GetInstance().GetDisplay();  // v16 fix: notify like v15
        if (d) d->ShowNotification("喝水啦 #已喝 ↑延后");
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
    }
}

static void HandleInput(int64_t now) {
    bool up = key_up.exchange(false);
    bool down = key_down.exchange(false);
    bool primary = key_primary.exchange(false);
    bool star = key_star.exchange(false);

    if (star) {
        if (current == MENU) {
            exit_pending.store(true);  // v16 fix
            return;
        }
        SetScreen(MENU);
        return;
    }

    if (up) MoveAction(true);
    if (down) MoveAction(false);
    // v16 fix: held-key repeat in task (button callback only fires on press/release)
    if (!up && !down && (up_held || down_held) && now - last_repeat >= REPEAT_MS) {
        last_repeat = now;
        MoveAction(up_held);
    }
    if (primary) PrimaryAction();

    if (current == MEMORY && memory_a >= 0 && memory_b >= 0) {
        if (now - last_animation > 700) {
            memory_revealed[memory_a] = false;
            memory_revealed[memory_b] = false;
            memory_a = -1;
            memory_b = -1;
            last_animation = now;
        }
    }

    if (current == SNAKE && snake_running && now - last_animation >= 350) {
        last_animation = now;
        switch (snake_direction) {
        case 0: --snake_y; break;
        case 1: ++snake_x; break;
        case 2: ++snake_y; break;
        case 3: --snake_x; break;
        }
        if (snake_x < 0 || snake_x > 7 || snake_y < 0 || snake_y > 7) {
            snake_running = false;
            snake_x = 3;
            snake_y = 3;
            snake_score = 0;
        } else if (snake_x == snake_food_x && snake_y == snake_food_y) {
            ++snake_score;
            snake_food_x = esp_random() % 8;
            snake_food_y = esp_random() % 8;
        }
    }
}

static void AppsTask(void*) {
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));

        if (request_open.exchange(false)) {
            active.store(true);
            if (hajimi::IsLocalSongPlaying())
                hajimi::StopLocalSong();
            Application::GetInstance().HajimiSetGameMode(true);
            selected = 0;
            current = MENU;
            old_title.clear();
            old_body.clear();
            old_value.clear();
            old_footer.clear();
            old_page.clear();
        }

        int64_t now = Now();
        WaterTick(now);

        if (exit_pending.exchange(false)) { ExitApps(); continue; }  // v16 fix
        if (game_pending.exchange(false)) {
            ExitApps();
            ToggleGame();
            continue;
        }

        if (!active.load()) continue;

        display = Board::GetInstance().GetDisplay();
        if (!display) continue;

        DisplayLockGuard lock(display);
        if (!lock) continue;

        if (!root) CreateUI();

        HandleInput(now);
        if (!active.load()) continue;

        if (current == MENU) {
            RenderMenu();
        } else {
            RenderApp(now);
        }
    }
}

} // namespace

bool IsAppsActive() {
    return active.load();
}

void AppsInit() {
    Settings settings("hajimi", false);  // v16 fix: load like v15
    water_enabled = settings.GetBool("water_on", false);
    last_water = Now();

    static bool started = false;
    if (!started) {
        started = true;
        xTaskCreate(AppsTask, "hajimi_apps", 6144, nullptr, 3, nullptr);
    }
}

void OpenMenu() {
    if (hajimi::IsGameActive()) return;
    request_open.store(true);
}

void AppsMoveKey(bool up, bool down) {
    if (!active.load()) return;

    if (up) {
        if (down) {
            if (!up_held) {
                up_held = true;
                up_consumed = false;
                key_up.store(true);
                last_repeat = Now();
            }
        } else {
            up_held = false;
            up_consumed = false;
        }
    } else {
        if (down) {
            if (!down_held) {
                down_held = true;
                down_consumed = false;
                key_down.store(true);
                last_repeat = Now();
            }
        } else {
            down_held = false;
            down_consumed = false;
        }
    }

    int64_t now = Now();
    if (now - last_repeat >= REPEAT_MS) {
        if (up_held) key_up.store(true);
        if (down_held) key_down.store(true);
        last_repeat = now;
    }
}

void AppsPrimaryKey() {
    if (active.load()) key_primary.store(true);
}

void AppsStarKey() {
    if (active.load()) key_star.store(true);
}

bool WaterReminderPending() {
    return water_pending.load();
}

void WaterReminderAck(bool drank) {
    water_pending.store(false);
    water_delay = drank ? 0 : 10;
    last_water = Now();
}

} // namespace hajimi