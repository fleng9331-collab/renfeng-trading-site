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
constexpr int PAGE_COUNT = 4;
constexpr int TICK_MS = 50;
constexpr int HOLD_MS = 420;
constexpr int REPEAT_MS = 150;
constexpr int64_t WATER_MS = 45LL * 60000;
constexpr int64_t SNOOZE_MS = 10LL * 60000;

constexpr uint32_t BG = 0xFFF8FB;
constexpr uint32_t INK = 0x483747;
constexpr uint32_t HEADER = 0x435A78;
constexpr uint32_t MUTED = 0x526680;
constexpr uint32_t PINK = 0xDF6594;
constexpr uint32_t PINK_LIGHT = 0xFFE1EC;
constexpr uint32_t BLUE = 0xACDDF8;
constexpr uint32_t BLUE_LIGHT = 0xEAF3FA;
constexpr uint32_t WHITE = 0xFFFFFF;
constexpr uint32_t GREEN = 0x68BCA5;

enum App {
    MENU = 0,
    TOMATO,
    CLOCK,
    METRONOME,
    DICE,
    MOLE,
    WATER,
    STOPWATCH,
    COUNTDOWN,
    BREATH,
    MEMORY,
    SNAKE,
    MOKUGYO
};

static const char* const names[ITEM_COUNT] = {
    "接蜂蜜", "番茄钟", "时钟天气", "节拍器",
    "骰子抽签", "打地鼠", "喝水提醒", "秒表",
    "倒计时", "呼吸放松", "记忆翻牌", "贪吃蛇",
    "敲木鱼"
};

std::atomic<bool> started{false};
std::atomic<bool> active{false};
std::atomic<bool> request_open{false};
std::atomic<bool> key_primary{false};
std::atomic<bool> key_star{false};
std::atomic<bool> held[2]{};
std::atomic<bool> pressed[2]{};
std::atomic<bool> water_pending{false};
std::atomic<int> water_ack{0};

std::atomic<bool> weather_busy{false};
std::atomic<int> weather_temp{-999};
std::atomic<int> weather_code{-1};

int64_t repeat_at[2]{};
int64_t weather_next = 0;
int64_t water_due = 0;
int64_t last_blink = 0;
int64_t blink_end = 0;
int64_t next_beat = 0;
int64_t breath_start = 0;
int64_t memory_hide_at = 0;
int64_t snake_next = 0;
int64_t mole_next = 0;
int64_t mole_end = 0;
int64_t wood_flash_end = 0;

bool water_enabled = false;  // v17 fix: default off like v15
bool water_notified = false;
bool save_water = false;
bool want_sound = false;
bool want_exit = false;
bool want_game = false;
bool blink_closed = false;

Display* display = nullptr;
lv_obj_t* root = nullptr;
lv_obj_t* title_label = nullptr;
lv_obj_t* footer_label = nullptr;
lv_obj_t* body_label = nullptr;
lv_obj_t* value_label = nullptr;
lv_obj_t* info_label = nullptr;
lv_obj_t* action_label = nullptr;
lv_obj_t* avatar = nullptr;
lv_obj_t* eyes[2]{};
lv_obj_t* eye_lights[2]{};
lv_obj_t* eye_shines[2]{};
lv_obj_t* rows[4]{};
lv_obj_t* row_labels[4]{};
lv_obj_t* row_marks[4]{};
lv_obj_t* dots[4]{};

lv_obj_t* cards[8]{};
lv_obj_t* card_labels[8]{};
lv_obj_t* holes[9]{};
lv_obj_t* hole_labels[9]{};
lv_obj_t* breath_circle = nullptr;
lv_obj_t* breath_inner = nullptr;
lv_obj_t* wood_body = nullptr;
lv_obj_t* wood_center = nullptr;
lv_obj_t* wood_line = nullptr;
lv_obj_t* wood_stick = nullptr;
lv_obj_t* wood_tip = nullptr;

constexpr int SNAKE_W = 10;
constexpr int SNAKE_H = 9;
constexpr int SNAKE_MAX = SNAKE_W * SNAKE_H;

lv_obj_t* snake_board = nullptr;
lv_obj_t* snake_cells[SNAKE_MAX]{};
int snake_colors[SNAKE_MAX]{};

std::string old_title;
std::string old_footer;
std::string old_body;
std::string old_value;
std::string old_info;
std::string old_action;
std::string old_rows[4];
std::string old_cards[8];
std::string old_holes[9];

App current = MENU;
int selected = 0;
int drawn_selected = -1;
int drawn_page = -1;
int bpm = 100;
int dice = 0;
int dice_mode = 0;
int wood_count = 0;
int countdown_minutes = 5;
int last_radius = -1;
int memory_pos = 0;
int memory_a = -1;
int memory_b = -1;
int memory_pairs = 0;
int memory_cards[8]{};
bool memory_matched[8]{};

int mole_pos = 4;
int mole_target = 0;
int mole_score = 0;
bool mole_finished = false;

int snake_body[SNAKE_MAX]{};
int snake_len = 3;
int snake_dir = 1;
int snake_turn = 0;
int snake_food = 0;
bool snake_over = false;
bool snake_win = false;

bool running = false;
bool tomato_rest = false;
bool timer_finished = false;
bool wood_pressed = false;

int64_t timer_start = 0;
int64_t timer_remaining = 0;
int64_t stopwatch_elapsed = 0;

const lv_font_t* normal_font = nullptr;
const lv_font_t* number_font = nullptr;

static int64_t Now() {
    return esp_timer_get_time() / 1000;
}

static int Limit(int n, int lo, int hi) {
    return n < lo ? lo : (n > hi ? hi : n);
}

static void Visible(lv_obj_t* o, bool show) {
    if (!o) return;
    bool hidden = lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN);
    if (show && hidden)
        lv_obj_clear_flag(o, LV_OBJ_FLAG_HIDDEN);
    else if (!show && !hidden)
        lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static void Color(lv_obj_t* o, uint32_t color) {
    if (o)
        lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
}

static void TextColor(lv_obj_t* o, uint32_t color) {
    if (o)
        lv_obj_set_style_text_color(o, lv_color_hex(color), 0);
}

static void SetText(lv_obj_t* o, std::string& cache, const char* text) {
    if (!o || !text || cache == text) return;
    cache = text;
    lv_label_set_text(o, text);
}

static lv_obj_t* Box(lv_obj_t* parent, int x, int y,
                     int w, int h, uint32_t color, int radius = 0) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_shadow_width(o, 0, 0);
    return o;
}

static void Border(lv_obj_t* o, uint32_t color, int width) {
    lv_obj_set_style_border_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_border_width(o, width, 0);
    lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
}

static lv_obj_t* Label(lv_obj_t* parent, int x, int y,
                       int w, int h, uint32_t color,
                       const lv_font_t* font = nullptr) {
    lv_obj_t* o = lv_label_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_long_mode(o, LV_LABEL_LONG_CLIP);
    lv_label_set_text(o, "");
    lv_obj_set_style_text_font(o, font ? font : normal_font, 0);
    lv_obj_set_style_text_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(o, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_letter_space(o, 0, 0);
    lv_obj_set_style_text_line_space(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    return o;
}

static void PlaceLabel(lv_obj_t* o, int x, int y,
                       int w, int h, const lv_font_t* font) {
    int fh = lv_font_get_line_height(font);
    int offset = h > fh ? (h - fh) / 2 : 0;
    lv_obj_set_style_text_font(o, font, 0);
    lv_obj_set_pos(o, x, y + offset);
    lv_obj_set_size(o, w, h - offset);
}

static void MakeAvatar() {
    avatar = Box(root, 81, 33, 46, 72, BG, 0);
    lv_obj_set_style_bg_opa(avatar, LV_OPA_TRANSP, 0);

    constexpr uint32_t HAIR_EDGE = 0x974C70;
    constexpr uint32_t HAIR = 0xF18CB2;
    constexpr uint32_t HAIR_DARK = 0xD96998;
    constexpr uint32_t HAIR_LIGHT = 0xFFB8D0;
    constexpr uint32_t SKIN = 0xFFE5DD;
    constexpr uint32_t EYE = 0x503344;

    // 圆润长发轮廓
    Box(avatar, 3, 1, 40, 49, HAIR_EDGE, 20);
    Box(avatar, 1, 20, 14, 48, HAIR_EDGE, 7);
    Box(avatar, 31, 20, 14, 48, HAIR_EDGE, 7);
    Box(avatar, 5, 3, 36, 45, HAIR, 18);
    Box(avatar, 3, 20, 11, 46, HAIR_DARK, 6);
    Box(avatar, 32, 20, 11, 46, HAIR_DARK, 6);
    Box(avatar, 4, 19, 7, 43, HAIR, 4);
    Box(avatar, 35, 19, 7, 43, HAIR, 4);
    Box(avatar, 5, 29, 2, 24, HAIR_LIGHT, 1);
    Box(avatar, 39, 29, 2, 24, HAIR_LIGHT, 1);

    // 颈部与浅蓝衣服
    Box(avatar, 18, 40, 10, 12, 0xECAFAE, 4);
    Box(avatar, 19, 41, 8, 10, SKIN, 4);
    Box(avatar, 7, 48, 32, 23, 0x638DA9, 10);
    Box(avatar, 8, 49, 30, 21, 0xA8DCF6, 9);
    Box(avatar, 13, 49, 10, 9, WHITE, 4);
    Box(avatar, 23, 49, 10, 9, WHITE, 4);
    Box(avatar, 20, 54, 6, 5, 0xE97FA8, 2);
    Box(avatar, 22, 59, 2, 9, 0xE4F5FF, 1);

    // 耳朵与脸
    Box(avatar, 6, 26, 7, 10, 0xEBA5A5, 4);
    Box(avatar, 33, 26, 7, 10, 0xEBA5A5, 4);
    Box(avatar, 8, 11, 30, 35, 0xAF6077, 15);
    Box(avatar, 9, 12, 28, 33, SKIN, 14);

    // 两侧垂发
    Box(avatar, 6, 14, 5, 30, HAIR_DARK, 3);
    Box(avatar, 35, 14, 5, 30, HAIR_DARK, 3);
    Box(avatar, 7, 14, 3, 27, HAIR, 2);
    Box(avatar, 36, 14, 3, 27, HAIR, 2);

    // 圆弧刘海
    Box(avatar, 7, 5, 32, 15, HAIR, 8);
    Box(avatar, 9, 9, 10, 14, HAIR, 5);
    Box(avatar, 16, 7, 9, 14, HAIR, 5);
    Box(avatar, 23, 8, 9, 11, HAIR, 5);
    Box(avatar, 30, 10, 7, 13, HAIR, 4);
    Box(avatar, 12, 7, 10, 3, HAIR_LIGHT, 2);
    Box(avatar, 23, 6, 8, 2, HAIR_LIGHT, 1);

    // 蓝白发夹
    Box(avatar, 33, 14, 8, 4, 0x638DA9, 2);
    Box(avatar, 34, 15, 6, 2, 0xD7F2FF, 1);
    Box(avatar, 35, 18, 5, 2, WHITE, 1);

    // 眉毛
    Box(avatar, 12, 23, 7, 1, 0xA56576, 1);
    Box(avatar, 27, 23, 7, 1, 0xA56576, 1);

    // 大眼睛与高光
    for (int i = 0; i < 2; ++i) {
        int x = i == 0 ? 13 : 27;
        Box(avatar, x - 1, 26, 8, 2, EYE, 1);
        eyes[i] = Box(avatar, x, 26, 6, 8, EYE, 3);
        eye_lights[i] = Box(avatar, x + 1, 30, 4, 3, 0x99647E, 2);
        eye_shines[i] = Box(avatar, x + 1, 27, 2, 2, WHITE, 1);
    }

    // 腮红与微笑
    Box(avatar, 10, 35, 7, 3, 0xF7A4B5, 2);
    Box(avatar, 29, 35, 7, 3, 0xF7A4B5, 2);
    Box(avatar, 20, 38, 6, 2, 0xA65368, 1);
    Box(avatar, 21, 39, 4, 2, 0xD87B8A, 1);

    last_blink = Now();
    blink_closed = false;
}

static void AvatarTick(int64_t now) {
    if (!avatar || lv_obj_has_flag(avatar, LV_OBJ_FLAG_HIDDEN))
        return;

    if (!blink_closed && now - last_blink >= 3400) {
        blink_closed = true;
        blink_end = now + 150;

        for (int i = 0; i < 2; ++i) {
            lv_obj_set_height(eyes[i], 2);
            Visible(eye_lights[i], false);
            Visible(eye_shines[i], false);
        }
    } else if (blink_closed && now >= blink_end) {
        blink_closed = false;
        last_blink = now;

        for (int i = 0; i < 2; ++i) {
            lv_obj_set_height(eyes[i], 8);
            Visible(eye_lights[i], true);
            Visible(eye_shines[i], true);
        }
    }
}

static void ClearCache() {
    old_title.clear();
    old_footer.clear();
    old_body.clear();
    old_value.clear();
    old_info.clear();
    old_action.clear();

    for (auto& s : old_rows) s.clear();
    for (auto& s : old_cards) s.clear();
    for (auto& s : old_holes) s.clear();

    drawn_selected = -1;
    drawn_page = -1;
    last_radius = -1;
}

static void CreateUI() {
    if (root) return;

    ClearCache();

    normal_font = lv_obj_get_style_text_font(lv_screen_active(), LV_PART_MAIN);
    if (!normal_font) normal_font = LV_FONT_DEFAULT;

    number_font = normal_font;

#if defined(LV_FONT_MONTSERRAT_24) && LV_FONT_MONTSERRAT_24
    number_font = &lv_font_montserrat_24;
#elif defined(LV_FONT_MONTSERRAT_22) && LV_FONT_MONTSERRAT_22
    number_font = &lv_font_montserrat_22;
#elif defined(LV_FONT_MONTSERRAT_20) && LV_FONT_MONTSERRAT_20
    number_font = &lv_font_montserrat_20;
#elif defined(LV_FONT_MONTSERRAT_18) && LV_FONT_MONTSERRAT_18
    number_font = &lv_font_montserrat_18;
#endif

    root = Box(lv_screen_active(), 0, 0, 128, 160, BG, 0);

    Box(root, 0, 0, 128, 22, HEADER, 0);

    title_label = Label(root, 0, 0, 128, 22, WHITE);
    PlaceLabel(title_label, 0, 0, 128, 22, normal_font);

    Box(root, 0, 136, 128, 1, 0xD7DFEC, 0);
    Box(root, 0, 137, 128, 23, BLUE_LIGHT, 0);

    footer_label = Label(root, 0, 137, 128, 23, MUTED);
    PlaceLabel(footer_label, 0, 137, 128, 23, normal_font);

    // 菜单左侧四行，右侧独立头像区
    for (int i = 0; i < 4; ++i) {
        rows[i] = Box(root, 2, 26 + i * 27, 77, 24, BLUE_LIGHT, 6);
        row_marks[i] = Box(rows[i], 0, 5, 3, 14, PINK, 2);
        row_labels[i] = Label(rows[i], 3, 0, 73, 24, INK);
        PlaceLabel(row_labels[i], 3, 0, 73, 24, normal_font);
        Visible(row_marks[i], false);
    }

    // 四个独立圆点
    for (int i = 0; i < 4; ++i) {
        dots[i] = Box(root, 83 + i * 11, 116, 8, 8, BG, 4);
        Border(dots[i], 0x879CB5, 1);
    }

    // 普通功能页
    body_label = Label(root, 1, 27, 79, 23, INK);
    value_label = Label(root, 1, 83, 126, 30, PINK, number_font);
    info_label = Label(root, 1, 53, 79, 23, MUTED);
    action_label = Label(root, 0, 113, 128, 22, MUTED);

    MakeAvatar();

    // 呼吸动画区域
    breath_circle = Box(root, 8, 36, 60, 60, BLUE, 30);
    breath_inner = Box(root, 14, 42, 48, 48, 0xE6F6FF, 24);
    Visible(breath_circle, false);
    Visible(breath_inner, false);

    // 记忆翻牌，四列两行
    for (int i = 0; i < 8; ++i) {
        int x = 2 + (i % 4) * 19;
        int y = 29 + (i / 4) * 34;
        cards[i] = Box(root, x, y, 17, 30, BLUE_LIGHT, 4);
        card_labels[i] = Label(cards[i], 0, 0, 17, 30, INK);
        PlaceLabel(card_labels[i], 0, 0, 17, 30, normal_font);
        Visible(cards[i], false);
    }

    // 打地鼠，三列三行
    for (int i = 0; i < 9; ++i) {
        int x = 3 + (i % 3) * 25;
        int y = 26 + (i / 3) * 24;
        holes[i] = Box(root, x, y, 22, 21, BLUE_LIGHT, 7);
        hole_labels[i] = Label(holes[i], 0, 0, 22, 21, INK);
        PlaceLabel(hole_labels[i], 0, 0, 22, 21, normal_font);
        Visible(holes[i], false);
    }

    // 贪吃蛇，十列九行
    snake_board = Box(root, 2, 28, 74, 67, 0xDCEAF2, 4);

    for (int i = 0; i < SNAKE_MAX; ++i) {
        int x = 2 + (i % SNAKE_W) * 7;
        int y = 2 + (i / SNAKE_W) * 7;
        snake_cells[i] = Box(snake_board, x, y, 6, 6, 0xF4FAFD, 1);
        snake_colors[i] = 0;
    }

    Visible(snake_board, false);

    // 木鱼
    wood_body = Box(root, 7, 48, 62, 42, 0xA65B36, 21);
    wood_center = Box(root, 10, 50, 56, 35, 0xD99558, 18);
    wood_line = Box(root, 12, 65, 42, 5, 0x75432E, 3);
    wood_stick = Box(root, 38, 31, 34, 5, 0xA76D45, 3);
    wood_tip = Box(root, 29, 27, 16, 13, 0xC88047, 7);

    Visible(wood_body, false);
    Visible(wood_center, false);
    Visible(wood_line, false);
    Visible(wood_stick, false);
    Visible(wood_tip, false);
}

static void HideGraphics() {
    for (auto* o : rows) Visible(o, false);
    for (auto* o : dots) Visible(o, false);
    for (auto* o : cards) Visible(o, false);
    for (auto* o : holes) Visible(o, false);

    Visible(snake_board, false);
    Visible(breath_circle, false);
    Visible(breath_inner, false);

    Visible(wood_body, false);
    Visible(wood_center, false);
    Visible(wood_line, false);
    Visible(wood_stick, false);
    Visible(wood_tip, false);

    Visible(body_label, false);
    Visible(value_label, false);
    Visible(info_label, false);
    Visible(action_label, false);
}

static void SetScreen(App app) {
    current = app;
    running = false;
    last_radius = -1;

    HideGraphics();

    Visible(avatar, true);

    if (app == MENU) {
        lv_obj_set_pos(avatar, 81, 32);
        SetText(title_label, old_title, "功能菜单");
        SetText(footer_label, old_footer, "↑↓选择 #确认");

        drawn_selected = -1;
        drawn_page = -1;

        for (auto* o : dots) Visible(o, true);
        return;
    }

    SetText(title_label, old_title, names[static_cast<int>(app)]);
    SetText(footer_label, old_footer, "长按返回键返回");

    lv_obj_set_pos(avatar, 81, 25);

    PlaceLabel(body_label, 0, 29, 80, 23, normal_font);
    PlaceLabel(info_label, 0, 55, 80, 23, normal_font);
    PlaceLabel(value_label, 0, 82, 128, 30, number_font);
    PlaceLabel(action_label, 0, 113, 128, 22, normal_font);

    TextColor(value_label, PINK);
    TextColor(info_label, MUTED);
    TextColor(body_label, INK);

    SetText(body_label, old_body, "");
    SetText(value_label, old_value, "");
    SetText(info_label, old_info, "");
    SetText(action_label, old_action, "");

    Visible(body_label, true);
    Visible(info_label, true);
    Visible(value_label, true);
    Visible(action_label, true);

    switch (app) {
    case CLOCK:
        PlaceLabel(body_label, 0, 28, 80, 23, normal_font);
        PlaceLabel(info_label, 0, 54, 80, 23, normal_font);
        PlaceLabel(value_label, 0, 82, 128, 30, number_font);
        break;

    case WATER:
        PlaceLabel(value_label, 0, 85, 128, 25, normal_font);
        break;

    case DICE:
        PlaceLabel(value_label, 0, 82, 128, 30, number_font);
        break;

    case MOLE:
    case MEMORY:
    case SNAKE:
    case BREATH:
    case MOKUGYO:
        Visible(body_label, false);
        Visible(info_label, false);
        PlaceLabel(value_label, 0, 96, 128, 20, normal_font);
        PlaceLabel(action_label, 0, 116, 128, 20, normal_font);

        if (app == MOLE) {
            for (auto* o : holes) Visible(o, true);
        }

        if (app == MEMORY) {
            for (auto* o : cards) Visible(o, true);
        }

        if (app == SNAKE) {
            Visible(snake_board, true);
        }

        if (app == BREATH) {
            Visible(breath_circle, true);
            Visible(breath_inner, true);
        }

        if (app == MOKUGYO) {
            Visible(wood_body, true);
            Visible(wood_center, true);
            Visible(wood_line, true);
            Visible(wood_stick, true);
            Visible(wood_tip, true);
        }
        break;

    default:
        break;
    }
}

static void RenderMenu() {
    int page = selected / PAGE_SIZE;

    if (drawn_selected == selected && drawn_page == page)
        return;

    for (int i = 0; i < PAGE_SIZE; ++i) {
        int index = page * PAGE_SIZE + i;
        bool valid = index < ITEM_COUNT;

        Visible(rows[i], valid);
        if (!valid) continue;

        bool chosen = index == selected;

        SetText(row_labels[i], old_rows[i], names[index]);

        Color(rows[i], chosen ? 0xC4E6FA : BLUE_LIGHT);
        TextColor(row_labels[i], chosen ? 0x253D5A : INK);
        Visible(row_marks[i], chosen);
    }

    if (page != drawn_page) {
        for (int i = 0; i < PAGE_COUNT; ++i) {
            bool chosen = i == page;
            Color(dots[i], chosen ? PINK : BG);
            Border(dots[i], chosen ? PINK : 0x879CB5, 1);
        }
    }

    drawn_selected = selected;
    drawn_page = page;
}

static void Content(const char* body, const char* info,
                    const char* value, const char* action) {
    SetText(body_label, old_body, body);
    SetText(info_label, old_info, info);
    SetText(value_label, old_value, value);
    SetText(action_label, old_action, action);
}

static void FormatTime(char* out, size_t size, int64_t ms) {
    if (ms < 0) ms = 0;
    int seconds = static_cast<int>((ms + 999) / 1000);
    snprintf(out, size, "%02d:%02d", seconds / 60, seconds % 60);
}

static void ResetMemory() {
    memory_pos = 0;
    memory_a = -1;
    memory_b = -1;
    memory_pairs = 0;
    memory_hide_at = 0;

    for (int i = 0; i < 8; ++i) {
        memory_cards[i] = i % 4 + 1;
        memory_matched[i] = false;
    }

    for (int i = 7; i > 0; --i) {
        int j = static_cast<int>(esp_random() % (i + 1));
        int t = memory_cards[i];
        memory_cards[i] = memory_cards[j];
        memory_cards[j] = t;
    }
}

static void FlipMemory(int64_t now) {
    if (memory_pairs >= 4) {
        ResetMemory();
        return;
    }

    if (memory_hide_at || memory_matched[memory_pos] ||
        memory_a == memory_pos)
        return;

    if (memory_a < 0) {
        memory_a = memory_pos;
        return;
    }

    memory_b = memory_pos;

    if (memory_cards[memory_a] == memory_cards[memory_b]) {
        memory_matched[memory_a] = true;
        memory_matched[memory_b] = true;
        ++memory_pairs;
        memory_a = -1;
        memory_b = -1;
        want_sound = true;
    } else {
        memory_hide_at = now + 850;
    }
}

static void DrawMemory(int64_t now) {
    if (memory_hide_at && now >= memory_hide_at) {
        memory_a = -1;
        memory_b = -1;
        memory_hide_at = 0;
    }

    for (int i = 0; i < 8; ++i) {
        bool opened = memory_matched[i] || i == memory_a || i == memory_b;
        bool chosen = i == memory_pos;

        uint32_t bg = memory_matched[i] ? 0xBCE9D8 :
                      opened ? 0xFFE0EC :
                      chosen ? 0xB9DEF8 : 0xE3EAF4;

        char text[8];

        if (opened)
            snprintf(text, sizeof(text), "%d", memory_cards[i]);
        else
            snprintf(text, sizeof(text), "?");

        std::string state = text;
        state += chosen ? "1" : "0";
        state += memory_matched[i] ? "1" : "0";

        static std::string drawn[8];

        if (drawn[i] != state || old_cards[i] != text) {
            drawn[i] = state;
            Color(cards[i], bg);
            Border(cards[i], chosen ? PINK : bg, chosen ? 2 : 0);
            SetText(card_labels[i], old_cards[i], text);
        }
    }

    char buf[40];
    if (memory_pairs >= 4)
        snprintf(buf, sizeof(buf), "配对成功");
    else
        snprintf(buf, sizeof(buf), "已配对%d组", memory_pairs);

    SetText(value_label, old_value, buf);
    SetText(action_label, old_action,
            memory_pairs >= 4 ? "#再来一次" : "↑↓选牌 #翻");
}

static bool SnakeContains(int pos, int count) {
    for (int i = 0; i < count; ++i) {
        if (snake_body[i] == pos) return true;
    }
    return false;
}

static void PlaceFood() {
    if (snake_len >= SNAKE_MAX) {
        snake_win = true;
        snake_over = true;
        running = false;
        snake_food = -1;
        return;
    }

    int free_count = SNAKE_MAX - snake_len;
    int target = static_cast<int>(esp_random() % free_count);

    for (int i = 0; i < SNAKE_MAX; ++i) {
        if (SnakeContains(i, snake_len)) continue;
        if (target-- == 0) {
            snake_food = i;
            return;
        }
    }
}

static void ResetSnake() {
    snake_len = 3;
    snake_body[0] = 44;
    snake_body[1] = 43;
    snake_body[2] = 42;
    snake_dir = 1;
    snake_turn = 0;
    snake_over = false;
    snake_win = false;
    running = false;
    snake_next = Now() + 350;
    PlaceFood();

    for (int i = 0; i < SNAKE_MAX; ++i)
        snake_colors[i] = -1;
}

static void SnakeStep(int64_t now) {
    if (!running || snake_over || now < snake_next) return;

    int interval = 350 - (snake_len - 3) * 6;
    if (interval < 150) interval = 150;
    snake_next = now + interval;

    snake_dir = (snake_dir + snake_turn + 4) % 4;
    snake_turn = 0;

    int x = snake_body[0] % SNAKE_W;
    int y = snake_body[0] / SNAKE_W;

    switch (snake_dir) {
    case 0: --y; break;
    case 1: ++x; break;
    case 2: ++y; break;
    case 3: --x; break;
    }

    if (x < 0 || x >= SNAKE_W || y < 0 || y >= SNAKE_H) {
        snake_over = true;
        running = false;
        want_sound = true;
        return;
    }

    int next = y * SNAKE_W + x;
    bool eating = next == snake_food;

    if (SnakeContains(next, eating ? snake_len : snake_len - 1)) {
        snake_over = true;
        running = false;
        want_sound = true;
        return;
    }

    if (eating && snake_len < SNAKE_MAX) ++snake_len;

    for (int i = snake_len - 1; i > 0; --i)
        snake_body[i] = snake_body[i - 1];

    snake_body[0] = next;

    if (eating) PlaceFood();
}

static void DrawSnake(int64_t now) {
    SnakeStep(now);

    int state[SNAKE_MAX]{};

    if (snake_food >= 0 && snake_food < SNAKE_MAX)
        state[snake_food] = 3;

    for (int i = 0; i < snake_len; ++i)
        state[snake_body[i]] = i == 0 ? 1 : 2;

    constexpr uint32_t colors[] = {
        0xF4FAFD, 0x347D77, 0x70C6AA, 0xF2779E
    };

    for (int i = 0; i < SNAKE_MAX; ++i) {
        if (snake_colors[i] == state[i]) continue;
        snake_colors[i] = state[i];
        Color(snake_cells[i], colors[state[i]]);
    }

    char buf[48];

    if (snake_win)
        snprintf(buf, sizeof(buf), "挑战成功");
    else if (snake_over)
        snprintf(buf, sizeof(buf), "结束 %d分", snake_len - 3);
    else
        snprintf(buf, sizeof(buf), "得分 %d", snake_len - 3);

    SetText(value_label, old_value, buf);

    SetText(action_label, old_action,
            snake_over ? "#重新开始" :
            running ? "↑↓转向 #停" : "#开始游戏");
}

static void NewMole(int64_t now) {
    int previous = mole_target;

    do {
        mole_target = static_cast<int>(esp_random() % 9);
    } while (mole_target == previous);

    int duration = 1800 - mole_score * 35;
    if (duration < 750) duration = 750;

    mole_next = now + duration;
}

static void DrawMole(int64_t now) {
    if (running && now >= mole_end) {
        running = false;
        mole_finished = true;
        want_sound = true;
    }

    if (running && now >= mole_next)
        NewMole(now);

    static int drawn[9] = {
        -1, -1, -1, -1, -1, -1, -1, -1, -1
    };

    for (int i = 0; i < 9; ++i) {
        bool target = running && i == mole_target;
        bool chosen = i == mole_pos;

        int state = (target ? 1 : 0) | (chosen ? 2 : 0);

        if (drawn[i] != state || old_holes[i].empty()) {
            drawn[i] = state;

            uint32_t bg = target ? 0xF6BA86 :
                          chosen ? BLUE : 0xE1EAF1;

            Color(holes[i], bg);
            Border(holes[i], chosen ? PINK : bg, chosen ? 2 : 0);

            SetText(hole_labels[i], old_holes[i], target ? "鼠" : "·");
        }
    }

    char buf[48];

    if (running) {
        int sec = static_cast<int>((mole_end - now + 999) / 1000);
        if (sec < 0) sec = 0;
        snprintf(buf, sizeof(buf), "%d分 %d秒", mole_score, sec);
    } else if (mole_finished) {
        snprintf(buf, sizeof(buf), "得分 %d", mole_score);
    } else {
        snprintf(buf, sizeof(buf), "准备挑战");
    }

    SetText(value_label, old_value, buf);
    SetText(action_label, old_action,
            running ? "↑↓选择 #打" : "#开始游戏");
}

static void DrawBreath(int64_t now) {
    int t = static_cast<int>((now - breath_start) % 14000);
    int radius;
    int seconds;
    const char* phase;

    if (t < 4000) {
        phase = "吸气";
        radius = 12 + t * 19 / 4000;
        seconds = (4000 - t + 999) / 1000;
    } else if (t < 6000) {
        phase = "屏息";
        radius = 31;
        seconds = (6000 - t + 999) / 1000;
    } else if (t < 12000) {
        phase = "呼气";
        radius = 31 - (t - 6000) * 19 / 6000;
        seconds = (12000 - t + 999) / 1000;
    } else {
        phase = "放松";
        radius = 12;
        seconds = (14000 - t + 999) / 1000;
    }

    if (radius != last_radius) {
        last_radius = radius;

        int inner = radius - 5;

        lv_obj_set_pos(breath_circle, 39 - radius, 61 - radius);
        lv_obj_set_size(breath_circle, radius * 2, radius * 2);
        lv_obj_set_style_radius(breath_circle, radius, 0);

        lv_obj_set_pos(breath_inner, 39 - inner, 61 - inner);
        lv_obj_set_size(breath_inner, inner * 2, inner * 2);
        lv_obj_set_style_radius(breath_inner, inner, 0);
    }

    char buf[40];
    snprintf(buf, sizeof(buf), "%s %d秒", phase, seconds);

    SetText(value_label, old_value, buf);
    SetText(action_label, old_action, "跟随圆圈呼吸");
}

static void DrawWood(int64_t now) {
    bool down = now < wood_flash_end;

    if (down != wood_pressed) {
        wood_pressed = down;

        lv_obj_set_y(wood_stick, down ? 40 : 31);
        lv_obj_set_y(wood_tip, down ? 36 : 27);
        Color(wood_center, down ? 0xF1B67C : 0xD99558);
    }

    char buf[48];
    snprintf(buf, sizeof(buf), "敲击%d次", wood_count);
    SetText(value_label, old_value, buf);
    SetText(action_label, old_action, "#敲击 ↑清零");
}

static esp_err_t WeatherEvent(esp_http_client_event_t* event) {
    if (event->event_id == HTTP_EVENT_ON_DATA &&
        event->user_data && event->data && event->data_len > 0) {
        auto* result = static_cast<std::string*>(event->user_data);
        if (result->size() + static_cast<size_t>(event->data_len) <= 24576)
            result->append(static_cast<const char*>(event->data),
                           event->data_len);
    }
    return ESP_OK;
}

static void WeatherTask(void*) {
    std::string result;
    result.reserve(4096);

    esp_http_client_config_t config{};
    config.url = "https://wttr.in/?format=j1";
    config.timeout_ms = 5000;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.event_handler = WeatherEvent;
    config.user_data = &result;
    config.buffer_size = 1024;

    esp_http_client_handle_t client = esp_http_client_init(&config);

    int temp = -999;
    int code = -1;

    if (client) {
        esp_http_client_set_header(client, "User-Agent", "curl/8.0");

        esp_err_t err = esp_http_client_perform(client);

        if (err == ESP_OK &&
            esp_http_client_get_status_code(client) == 200 &&
            !result.empty()) {
            cJSON* json = cJSON_Parse(result.c_str());

            if (json) {
                cJSON* conditions =
                    cJSON_GetObjectItemCaseSensitive(json, "current_condition");

                cJSON* first = cJSON_GetArrayItem(conditions, 0);

                if (first) {
                    cJSON* t = cJSON_GetObjectItemCaseSensitive(first, "temp_C");
                    cJSON* c = cJSON_GetObjectItemCaseSensitive(first, "weatherCode");

                    int parsed = -999;

                    if (cJSON_IsString(t) && t->valuestring &&
                        sscanf(t->valuestring, "%d", &parsed) == 1 &&
                        parsed >= -90 && parsed <= 70) {
                        temp = parsed;
                    } else if (cJSON_IsNumber(t)) {
                        temp = t->valueint;
                    }

                    if (cJSON_IsString(c) && c->valuestring)
                        sscanf(c->valuestring, "%d", &code);
                    else if (cJSON_IsNumber(c))
                        code = c->valueint;
                }

                cJSON_Delete(json);
            }
        }

        esp_http_client_cleanup(client);
    }

    weather_code.store(code);
    weather_temp.store(temp);
    weather_busy.store(false);

    vTaskDelete(nullptr);
}

static void RequestWeather(int64_t now) {
    if (now < weather_next || weather_busy.exchange(true)) return;

    weather_next = now + 15LL * 60000;

    if (xTaskCreate(WeatherTask, "hj_weather", 8192,
                    nullptr, 2, nullptr) != pdPASS) {
        weather_busy.store(false);
        weather_next = now + 60000;
    }
}

static const char* WeatherName(int code) {
    switch (code) {
    case 113: return "晴";
    case 116: return "多云";
    case 119:
    case 122: return "阴";
    case 143:
    case 248:
    case 260: return "雾";
    case 179:
    case 182:
    case 227:
    case 230:
    case 323:
    case 326:
    case 329:
    case 332:
    case 335:
    case 338:
    case 368:
    case 371:
    case 392:
    case 395:
        return "雪";
    case 200:
    case 386:
    case 389:
        return "雷雨";
    default:
        return code >= 176 ? "雨" : "";
    }
}

static void DrawClock() {
    char date[40];
    char clock_text[24];
    char weather[48];
    char week[24];

    time_t t = time(nullptr);
    struct tm tmv{};

    if (localtime_r(&t, &tmv) && tmv.tm_year >= 120) {
        static const char* const weekdays[] = {
            "星期日", "星期一", "星期二", "星期三",
            "星期四", "星期五", "星期六"
        };

        snprintf(date, sizeof(date), "%d月%d日",
                 tmv.tm_mon + 1, tmv.tm_mday);

        snprintf(week, sizeof(week), "%s", weekdays[tmv.tm_wday]);

        snprintf(clock_text, sizeof(clock_text), "%02d:%02d",
                 tmv.tm_hour, tmv.tm_min);
    } else {
        snprintf(date, sizeof(date), "等待校时");
        snprintf(week, sizeof(week), "网络时间");
        snprintf(clock_text, sizeof(clock_text), "--:--");
    }

    int temp = weather_temp.load();
    int code = weather_code.load();

    if (temp >= -90 && temp <= 70) {
        snprintf(weather, sizeof(weather), "%s %d度",
                 WeatherName(code), temp);
    } else {
        snprintf(weather, sizeof(weather), "天气暂无");
    }

    Content(date, week, clock_text, weather);
}

static void ResetTomato() {
    tomato_rest = false;
    timer_finished = false;
    timer_remaining = 25LL * 60000;
    running = false;
}

static void ResetCountdown() {
    timer_remaining = static_cast<int64_t>(countdown_minutes) * 60000;
    timer_finished = false;
    running = false;
}

static int64_t Remaining(int64_t now) {
    int64_t value = timer_remaining;
    if (running) value -= now - timer_start;
    return value > 0 ? value : 0;
}

static void ToggleTimer(int64_t now) {
    if (running) {
        timer_remaining = Remaining(now);
        running = false;
        return;
    }

    if (timer_remaining <= 0) {
        if (current == TOMATO) {
            tomato_rest = !tomato_rest;
            timer_remaining = (tomato_rest ? 5LL : 25LL) * 60000;
        } else {
            timer_remaining =
                static_cast<int64_t>(countdown_minutes) * 60000;
        }
    }

    timer_finished = false;
    timer_start = now;
    running = true;
}

static void DrawTimer(int64_t now) {
    int64_t left = Remaining(now);

    if (running && left <= 0) {
        running = false;
        timer_finished = true;
        timer_remaining = 0;
        want_sound = true;
    }

    char buf[32];
    FormatTime(buf, sizeof(buf), left);

    if (current == TOMATO) {
        Content(tomato_rest ? "休息时间" : "专注时间",
                timer_finished ? "已完成" :
                running ? "进行中" : "已暂停",
                buf,
                timer_finished ? "#下一轮" : "#启停 ↑重置");
    } else {
        Content("剩余时间",
                timer_finished ? "时间到" :
                running ? "计时中" : "调分钟",
                buf,
                running ? "#暂停" : "↑↓调整 #启");
    }
}

static void DrawStopwatch(int64_t now) {
    int64_t ms = stopwatch_elapsed;
    if (running) ms += now - timer_start;

    int64_t seconds = ms / 1000;
    int minutes = static_cast<int>((seconds / 60) % 100);
    int sec = static_cast<int>(seconds % 60);
    int tenth = static_cast<int>((ms / 100) % 10);

    char val[32];
    char extra[40];

    snprintf(val, sizeof(val), "%02d:%02d.%d", minutes, sec, tenth);

    if (seconds >= 6000) {
        snprintf(extra, sizeof(extra), "%lld分钟",
                 static_cast<long long>(seconds / 60));
    } else {
        snprintf(extra, sizeof(extra), "累计时间");
    }

    Content(running ? "计时中" : "已暂停",
            extra, val, "#启停 ↑清零");
}

static void DrawMetronome(int64_t now) {
    if (running && now >= next_beat) {
        int interval = 60000 / bpm;
        if (next_beat <= 0) next_beat = now;
        do {
            next_beat += interval;
        } while (next_beat <= now);
        want_sound = true;
    }

    char val[24];
    snprintf(val, sizeof(val), "%d", bpm);

    Content(running ? "播放中" : "已暂停",
            "每分拍数", val, "↑↓调速 #启");
}

static void DrawDice() {
    char val[24];

    if (dice > 0)
        snprintf(val, sizeof(val), "%d", dice);
    else
        snprintf(val, sizeof(val), "--");

    Content(dice_mode == 0 ? "投骰子" : "随机抽签",
            dice_mode == 0 ? "一至六" : "一至百",
            val, "↑↓切换 #抽");
}

static void DrawWater(int64_t now) {
    char val[48];

    if (!water_enabled) {
        snprintf(val, sizeof(val), "提醒已关闭");
    } else if (water_pending.load()) {
        snprintf(val, sizeof(val), "该喝水了");
    } else {
        int64_t remain = water_due - now;
        if (remain < 0) remain = 0;

        int minutes = static_cast<int>((remain + 59999) / 60000);
        snprintf(val, sizeof(val), "还剩%d分钟", minutes);
    }

    Content("喝水间隔", "45分钟", val,
            water_pending.load() ? "#已喝 ↑延后" : "↓开关 #已喝");
}

static void RenderApp(int64_t now) {
    switch (current) {
    case MENU:
        RenderMenu();
        break;

    case TOMATO:
    case COUNTDOWN:
        DrawTimer(now);
        break;

    case CLOCK:
        DrawClock();
        break;

    case METRONOME:
        DrawMetronome(now);
        break;

    case DICE:
        DrawDice();
        break;

    case MOLE:
        DrawMole(now);
        break;

    case WATER:
        DrawWater(now);
        break;

    case STOPWATCH:
        DrawStopwatch(now);
        break;

    case BREATH:
        DrawBreath(now);
        break;

    case MEMORY:
        DrawMemory(now);
        break;

    case SNAKE:
        DrawSnake(now);
        break;

    case MOKUGYO:
        DrawWood(now);
        break;
    }

    AvatarTick(now);
}

static void StartApp(int index, int64_t now) {
    if (index < 0 || index >= ITEM_COUNT) return;

    if (index == 0) {
        want_game = true;
        want_exit = true;
        return;
    }

    SetScreen(static_cast<App>(index));

    switch (current) {
    case TOMATO:
        ResetTomato();
        break;

    case CLOCK:
        break;

    case METRONOME:
        next_beat = now;
        break;

    case DICE:
        dice = 0;
        dice_mode = 0;
        break;

    case MOLE:
        mole_score = 0;
        mole_pos = 4;
        mole_target = 0;
        mole_finished = false;
        break;

    case WATER:
        break;

    case STOPWATCH:
        stopwatch_elapsed = 0;
        timer_start = now;
        break;

    case COUNTDOWN:
        ResetCountdown();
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

    case MOKUGYO:
        wood_flash_end = 0;
        break;

    default:
        break;
    }
}

static void AckWater(bool drank, int64_t now) {
    water_pending.store(false);
    water_notified = false;
    water_due = now + (drank ? WATER_MS : SNOOZE_MS);
}

static void PrimaryAction(int64_t now) {
    switch (current) {
    case MENU:
        StartApp(selected, now);
        break;

    case TOMATO:
    case COUNTDOWN:
        ToggleTimer(now);
        break;

    case CLOCK:
        weather_next = 0;
        break;

    case METRONOME:
        running = !running;
        next_beat = now;
        break;

    case DICE:
        dice = 1 + static_cast<int>(
            esp_random() % (dice_mode == 0 ? 6 : 100));
        want_sound = true;
        break;

    case MOLE:
        if (!running) {
            mole_score = 0;
            mole_finished = false;
            running = true;
            mole_end = now + 30000;
            NewMole(now);
        } else if (mole_target == mole_pos) {
            ++mole_score;
            want_sound = true;
            NewMole(now);
        } else if (mole_score > 0) {
            --mole_score;
        }
        break;

    case WATER:
        AckWater(true, now);
        break;

    case STOPWATCH:
        if (running) {
            stopwatch_elapsed += now - timer_start;
            running = false;
        } else {
            timer_start = now;
            running = true;
        }
        break;

    case BREATH:
        breath_start = now;
        break;

    case MEMORY:
        FlipMemory(now);
        break;

    case SNAKE:
        if (snake_over) ResetSnake();
        running = !running;
        snake_next = now + 350;
        break;

    case MOKUGYO:
        if (wood_count < 999999) ++wood_count;
        wood_flash_end = now + 150;
        want_sound = true;
        break;
    }
}

static void MoveAction(bool up, int64_t now, bool repeat) {
    int step = up ? -1 : 1;

    switch (current) {
    case MENU:
        selected = (selected + step + ITEM_COUNT) % ITEM_COUNT;
        break;

    case TOMATO:
        if (up && !repeat) ResetTomato();
        break;

    case CLOCK:
        break;

    case METRONOME:
        bpm = Limit(bpm + (up ? 1 : -1), 40, 200);
        if (running) next_beat = now + 60000 / bpm;
        break;

    case DICE:
        if (!repeat) {
            dice_mode = 1 - dice_mode;
            dice = 0;
        }
        break;

    case MOLE:
        mole_pos = (mole_pos + step + 9) % 9;
        break;

    case WATER:
        if (repeat) break;

        if (up) {
            if (water_enabled) AckWater(false, now);
        } else {
            water_enabled = !water_enabled;
            save_water = true;
            AckWater(true, now);
        }
        break;

    case STOPWATCH:
        if (up && !repeat) {
            stopwatch_elapsed = 0;
            timer_start = now;
            running = false;
        }
        break;

    case COUNTDOWN:
        if (!running) {
            countdown_minutes = Limit(
                countdown_minutes + (up ? 1 : -1), 1, 99);
            ResetCountdown();
        }
        break;

    case BREATH:
        break;

    case MEMORY:
        if (!memory_hide_at)
            memory_pos = (memory_pos + step + 8) % 8;
        break;

    case SNAKE:
        if (running && !snake_over && snake_turn == 0 && !repeat)
            snake_turn = up ? -1 : 1;
        break;

    case MOKUGYO:
        if (up && !repeat) wood_count = 0;
        break;
    }
}

static void ResetKeys() {
    key_primary.store(false);
    key_star.store(false);

    for (int i = 0; i < 2; ++i) {
        held[i].store(false);
        pressed[i].store(false);
        repeat_at[i] = 0;
    }
}

static void HandleInput(int64_t now) {
    if (key_star.exchange(false)) {
        ResetKeys();

        if (current == MENU) {
            want_exit = true;
        } else {
            SetScreen(MENU);
        }
        return;
    }

    for (int i = 0; i < 2; ++i) {
        bool first = pressed[i].exchange(false);
        bool down = held[i].load();

        if (first) {
            MoveAction(i == 0, now, false);
            repeat_at[i] = now + HOLD_MS;
        } else if (down && repeat_at[i] > 0 && now >= repeat_at[i]) {
            MoveAction(i == 0, now, true);
            repeat_at[i] = now + REPEAT_MS;
        }

        if (!down) repeat_at[i] = 0;
    }

    if (key_primary.exchange(false)) {
        PrimaryAction(now);
    }
}

static void DeleteUI() {
    if (root) {
        lv_obj_delete(root);
        root = nullptr;
    }

    title_label = nullptr;
    footer_label = nullptr;
    body_label = nullptr;
    value_label = nullptr;
    info_label = nullptr;
    action_label = nullptr;
    avatar = nullptr;
    snake_board = nullptr;
    breath_circle = nullptr;
    breath_inner = nullptr;

    ClearCache();
}

static void FinishExit() {
    bool launch_game = want_game;
    want_game = false;
    want_exit = false;
    want_sound = false;
    running = false;

    ResetKeys();

    active.store(false);
    request_open.store(false);

    Application::GetInstance().HajimiSetGameMode(false);

    if (display && !launch_game) {
        display->SetStatus("待机");
        display->SetChatMessage("system", "");
        display->SetEmotion("neutral");
        OnServerEmotion("neutral");  // v17 fix: restore like v15
    }

    if (launch_game && !IsGameActive())
        ToggleGame();
}

static void WaterTick(int64_t now) {
    int ack = water_ack.exchange(0);

    if (ack != 0)
        AckWater(ack == 1, now);

    if (!water_enabled) return;

    if (water_pending.load() && water_notified)
        return;

    if (now < water_due) return;
    if (active.load() || request_open.load()) return;
    if (IsGameActive() || IsLocalSongPlaying()) return;

    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle)
        return;

    Display* d = Board::GetInstance().GetDisplay();
    if (!d) return;

    water_pending.store(true);
    water_notified = true;

    d->ShowNotification("该喝水了");
    Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
}

static void AppsTask(void*) {
    TickType_t wake = xTaskGetTickCount();
    const TickType_t period = pdMS_TO_TICKS(TICK_MS);

    for (;;) {
        vTaskDelayUntil(&wake, period);

        int64_t now = Now();

        if (request_open.exchange(false)) {
            if (!active.load() && !IsGameActive()) {
                ResetKeys();

                if (IsLocalSongPlaying())
                    StopLocalSong();

                Application::GetInstance().HajimiSetGameMode(true);

                selected = 0;
                current = MENU;
                want_exit = false;
                want_game = false;
                want_sound = false;
                active.store(true);
            }
        }

        WaterTick(now);

        if (!active.load()) continue;

        display = Board::GetInstance().GetDisplay();
        if (!display) continue;

        bool exit_now = false;
        bool fetch_weather = false;

        {
            DisplayLockGuard lock(display);
            if (!lock) continue;

            if (!root) {
                CreateUI();
                SetScreen(MENU);
            }

            HandleInput(now);

            if (want_exit) {
                DeleteUI();
                exit_now = true;
            } else {
                RenderApp(now);
                fetch_weather = current == CLOCK;
            }
        }

        if (exit_now) {
            FinishExit();
            continue;
        }

        if (save_water) {
            save_water = false;
            Settings settings("hajimi", true);
            settings.SetBool("water_on", water_enabled);  // v17 fix
        }

        if (fetch_weather)
            RequestWeather(now);

        if (want_sound) {
            want_sound = false;
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
        }

        TickType_t current_tick = xTaskGetTickCount();

        if (current_tick - wake > period * 2)
            wake = current_tick;
    }
}

} // namespace

bool IsAppsActive() {
    return active.load() || request_open.load();
}

void AppsInit() {
    if (started.exchange(true)) return;

    {
        Settings settings("hajimi", false);
        water_enabled = settings.GetBool("water_on", false);  // v17 fix
    }

    water_due = Now() + WATER_MS;

    if (xTaskCreate(AppsTask, "hajimi_apps", 8192,
                    nullptr, 3, nullptr) != pdPASS) {
        started.store(false);
        ESP_LOGE("hajimi_apps", "Task creation failed");
    }
}

void OpenMenu() {
    if (!active.load())
        request_open.store(true);
}

void AppsMoveKey(bool up, bool down) {
    int index = up ? 0 : 1;

    if (!down) {
        held[index].store(false);
        return;
    }

    if (!active.load()) {
        if (up && water_pending.load())
            water_ack.store(2);
        return;
    }

    if (!held[index].exchange(true))
        pressed[index].store(true);
}

void AppsPrimaryKey() {
    if (active.load()) {
        key_primary.store(true);
    } else if (water_pending.load()) {
        water_ack.store(1);
    }
}

void AppsStarKey() {
    if (active.load())
        key_star.store(true);
}

bool WaterReminderPending() {
    return water_pending.load();
}

void WaterReminderAck(bool drank) {
    water_ack.store(drank ? 1 : 2);
    water_pending.store(false);
}

} // namespace hajimi