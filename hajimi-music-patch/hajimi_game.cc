// Project HAJIMI v14 game: 《哈基米接蜂蜜》
// Orange cat at the bottom catches falling honey jars (+10) and the
// occasional fish (+20). Missing a honey jar costs 1 of 3 lives.
// Speed rises with score. Entered only from the app menu (v21: no
// dedicated key); * exits, # starts/pauses/restarts inside the game,
// up/down move left/right while held.
//
// Threading: a dedicated game task ticks every 40ms and does ALL LVGL
// work under DisplayLockGuard (LcdDisplay::Lock == lvgl_port_lock in
// v2.6.0, same lock stock SetEmotion/SetChatMessage use). Button
// callbacks only set atomics, except ToggleGame which builds/tears
// down the overlay under the same lock. An LVGL timer was rejected:
// creating/deleting it still needs the lock, and its callback would
// run inside esp_lvgl_port's task where a long frame stalls rendering.
#include "hajimi_game.h"
#include "hajimi_music.h"

#include <atomic>
#include <cstdio>
#include <cstring>

#include <esp_log.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"  // HajimiSetGameMode (added by patch.py)
#include "board.h"
#include "display.h"      // Display, DisplayLockGuard, lvgl.h

#define TAG "HajimiGame"

namespace hajimi {
namespace {

constexpr int kW = 128;
constexpr int kH = 160;
constexpr int kCatW = 38;
constexpr int kCatY = 120;          // cat container top
constexpr int kGroundY = 152;
constexpr int kMaxItems = 4;
constexpr int kItemW = 18;
constexpr int kItemH = 20;

enum class State { kReady, kPlaying, kPaused, kOver };

std::atomic<bool> g_active{false};
std::atomic<bool> g_held_left{false};
std::atomic<bool> g_held_right{false};
std::atomic<bool> g_primary_pending{false};
std::atomic<bool> g_task_started{false};

State g_state = State::kReady;
int g_score = 0;
int g_lives = 3;
int g_cat_x = (kW - kCatW) / 2;
int g_spawn_ticks = 0;
int g_tick = 0;

lv_obj_t* g_root = nullptr;
lv_obj_t* g_score_label = nullptr;
lv_obj_t* g_lives_label = nullptr;
lv_obj_t* g_hint_label = nullptr;
lv_obj_t* g_cat = nullptr;

struct Item {
    lv_obj_t* obj = nullptr;
    bool alive = false;
    bool fish = false;
    float x = 0;
    float y = 0;
    float speed = 2.0f;
};
Item g_items[kMaxItems];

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
                uint32_t color) {
    lv_obj_t* l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    return l;
}

// Orange tabby from plain shapes: ears, round head, cream muzzle, body.
lv_obj_t* BuildCat(lv_obj_t* parent) {
    lv_obj_t* cat = lv_obj_create(parent);
    lv_obj_set_size(cat, kCatW, 34);
    lv_obj_set_style_bg_opa(cat, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(cat, 0, 0);
    lv_obj_set_style_pad_all(cat, 0, 0);
    lv_obj_clear_flag(cat, LV_OBJ_FLAG_SCROLLABLE);
    // ears + pink inners
    Box(cat, 3, 0, 9, 10, 0xF7A83D, 2);
    Box(cat, 26, 0, 9, 10, 0xF7A83D, 2);
    Box(cat, 5, 2, 5, 6, 0xFF96A0, 2);
    Box(cat, 28, 2, 5, 6, 0xFF96A0, 2);
    // body + cream belly
    Box(cat, 6, 20, 26, 14, 0xF7A83D, 7);
    Box(cat, 13, 24, 12, 10, 0xFFF3DE, 5);
    // head
    Box(cat, 4, 5, 30, 24, 0xF7A83D, LV_RADIUS_CIRCLE);
    // forehead stripes
    Box(cat, 12, 6, 3, 6, 0xD97B1E, 1);
    Box(cat, 18, 5, 3, 7, 0xD97B1E, 1);
    Box(cat, 24, 6, 3, 6, 0xD97B1E, 1);
    // cream muzzle, eyes, nose, blush
    Box(cat, 11, 18, 16, 10, 0xFFF3DE, LV_RADIUS_CIRCLE);
    Box(cat, 11, 14, 4, 5, 0x3E2618, LV_RADIUS_CIRCLE);
    Box(cat, 23, 14, 4, 5, 0x3E2618, LV_RADIUS_CIRCLE);
    Box(cat, 17, 20, 4, 3, 0xFF96A0, 1);
    Box(cat, 6, 19, 5, 3, 0xFFA596, LV_RADIUS_CIRCLE);
    Box(cat, 27, 19, 5, 3, 0xFFA596, LV_RADIUS_CIRCLE);
    // paws up, ready to catch
    Box(cat, 0, 16, 8, 8, 0xF7A83D, LV_RADIUS_CIRCLE);
    Box(cat, 30, 16, 8, 8, 0xF7A83D, LV_RADIUS_CIRCLE);
    return cat;
}

lv_obj_t* BuildItem(lv_obj_t* parent, bool fish) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_set_size(o, kItemW, kItemH);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    if (fish) {
        Box(o, 2, 5, 13, 9, 0x54A0EB, LV_RADIUS_CIRCLE);   // body
        lv_obj_t* tail = Box(o, 13, 5, 6, 9, 0x2E6FB7, 1);
        lv_obj_set_style_transform_rotation(tail, 450, 0);  // 45.0 deg
        Box(o, 5, 8, 3, 3, 0xFFFFFF, LV_RADIUS_CIRCLE);    // eye
    } else {
        Box(o, 3, 0, 12, 5, 0x8A5A2B, 2);                  // lid
        Box(o, 1, 5, 16, 15, 0xFFB020, 4);                 // jar
        Box(o, 4, 9, 10, 7, 0xFFF3DE, 2);                  // label
        Box(o, 7, 11, 4, 3, 0xFF8A00, 1);                  // honey drop
    }
    return o;
}

void RefreshHud() {
    char buf[32];
    snprintf(buf, sizeof(buf), "分数 %d", g_score);
    lv_label_set_text(g_score_label, buf);
    snprintf(buf, sizeof(buf), "命 %d", g_lives);
    lv_label_set_text(g_lives_label, buf);
}

void ShowHint(const char* text) {
    lv_label_set_text(g_hint_label, text);
    if (text[0]) {
        lv_obj_clear_flag(g_hint_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_align(g_hint_label, LV_ALIGN_CENTER, 0, -18);
    } else {
        lv_obj_add_flag(g_hint_label, LV_OBJ_FLAG_HIDDEN);
    }
}

void ResetGame() {
    g_score = 0;
    g_lives = 3;
    g_cat_x = (kW - kCatW) / 2;
    g_spawn_ticks = 0;
    for (auto& it : g_items) {
        it.alive = false;
        if (it.obj) lv_obj_add_flag(it.obj, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_set_pos(g_cat, g_cat_x, kCatY);
    RefreshHud();
}

void SpawnItem() {
    for (auto& it : g_items) {
        if (it.alive) continue;
        it.fish = (esp_random() % 5) == 0;  // ~1 in 5 is a fish
        it.x = (float)(esp_random() % (kW - kItemW));
        it.y = 18.0f;
        float base = 1.6f + g_score / 90.0f;  // faster as score grows
        if (base > 4.6f) base = 4.6f;
        it.speed = base + (esp_random() % 10) / 12.0f;
        if (it.obj) lv_obj_del(it.obj);
        it.obj = BuildItem(g_root, it.fish);
        lv_obj_set_pos(it.obj, (int)it.x, (int)it.y);
        it.alive = true;
        return;
    }
}

// One 40ms tick. Caller holds the display lock.
void TickLocked() {
    if (g_primary_pending.exchange(false)) {
        if (g_state == State::kReady || g_state == State::kPaused) {
            g_state = State::kPlaying;
            ShowHint("");
        } else if (g_state == State::kPlaying) {
            g_state = State::kPaused;
            ShowHint("暂停\n# 继续  * 退出");
        } else if (g_state == State::kOver) {
            ResetGame();
            g_state = State::kPlaying;
            ShowHint("");
        }
    }
    if (g_state != State::kPlaying) return;

    // Held-key movement, ~80px/s, plus the press itself moves a step.
    if (g_held_left) g_cat_x -= 3;
    if (g_held_right) g_cat_x += 3;
    if (g_cat_x < 0) g_cat_x = 0;
    if (g_cat_x > kW - kCatW) g_cat_x = kW - kCatW;
    lv_obj_set_pos(g_cat, g_cat_x, kCatY);

    g_tick++;
    int spawn_every = 24 - g_score / 60;
    if (spawn_every < 13) spawn_every = 13;
    if (++g_spawn_ticks >= spawn_every) {
        g_spawn_ticks = 0;
        SpawnItem();
    }

    int cat_cx = g_cat_x + kCatW / 2;
    for (auto& it : g_items) {
        if (!it.alive) continue;
        it.y += it.speed;
        int item_cx = (int)it.x + kItemW / 2;
        bool caught = it.y + kItemH >= kCatY + 6 && it.y < kCatY + 22 &&
                      item_cx > cat_cx - 22 && item_cx < cat_cx + 22;
        if (caught) {
            g_score += it.fish ? 20 : 10;
            it.alive = false;
            lv_obj_add_flag(it.obj, LV_OBJ_FLAG_HIDDEN);
            RefreshHud();
            continue;
        }
        if (it.y > kGroundY) {
            it.alive = false;
            lv_obj_add_flag(it.obj, LV_OBJ_FLAG_HIDDEN);
            if (!it.fish) {
                g_lives--;
                RefreshHud();
                if (g_lives <= 0) {
                    g_state = State::kOver;
                    char buf[64];
                    snprintf(buf, sizeof(buf),
                             "游戏结束\n分数 %d\n# 重开  * 退出", g_score);
                    ShowHint(buf);
                    return;
                }
            }
            continue;
        }
        lv_obj_set_pos(it.obj, (int)it.x, (int)it.y);
    }
}

void GameTask(void*) {
    while (true) {
        if (!g_active.load()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        {
            auto* display = Board::GetInstance().GetDisplay();
            if (display && g_root) {
                DisplayLockGuard lock(display);
                if (lock && g_active.load() && g_root) TickLocked();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(40));
    }
}

void BuildUiLocked() {
    lv_obj_t* screen = lv_screen_active();
    g_root = lv_obj_create(screen);
    lv_obj_set_pos(g_root, 0, 0);
    lv_obj_set_size(g_root, kW, kH);
    lv_obj_set_style_bg_color(g_root, lv_color_hex(0xFFF8EC), 0);
    lv_obj_set_style_bg_opa(g_root, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_root, 0, 0);
    lv_obj_set_style_border_width(g_root, 0, 0);
    lv_obj_set_style_pad_all(g_root, 0, 0);
    lv_obj_clear_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);

    g_score_label = Label(g_root, "分数 0", 4, 2, 0x3E2618);
    g_lives_label = Label(g_root, "命 3", 92, 2, 0xD93A3A);
    Label(g_root, "v15", 58, 2, 0xB0A090);  // version mark
    Box(g_root, 0, kGroundY + 4, kW, 3, 0xE8C890, 0);  // ground

    g_cat = BuildCat(g_root);
    lv_obj_set_pos(g_cat, g_cat_x, kCatY);
    for (auto& it : g_items) it.obj = nullptr;

    g_hint_label = lv_label_create(g_root);
    lv_obj_set_style_text_color(g_hint_label, lv_color_hex(0x3E2618), 0);
    lv_obj_set_style_text_align(g_hint_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_bg_color(g_hint_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(g_hint_label, LV_OPA_80, 0);
    lv_obj_set_style_radius(g_hint_label, 6, 0);
    lv_obj_set_style_pad_all(g_hint_label, 6, 0);
    ShowHint("哈基米接蜂蜜\n# 开始\n↑左移 ↓右移\n* 退出");
    lv_obj_move_foreground(g_root);
}

void EnterGame() {
    if (IsLocalSongPlaying()) StopLocalSong();
    g_state = State::kReady;
    g_score = 0;
    g_lives = 3;
    g_cat_x = (kW - kCatW) / 2;
    g_held_left = g_held_right = g_primary_pending = false;
    auto* display = Board::GetInstance().GetDisplay();
    if (!display) return;
    {
        DisplayLockGuard lock(display);
        if (!lock) return;
        BuildUiLocked();
    }
    g_active = true;  // animator/wake gating keys off this
    if (!g_task_started.exchange(true)) {
        xTaskCreate(GameTask, "hajimi_game", 6144, nullptr, 3, nullptr);
    }
    // Abort speaking/listening, close channel, wake word off (patch.py).
    Application::GetInstance().HajimiSetGameMode(true);
    ESP_LOGI(TAG, "game entered (v15)");
}

void ExitGame() {
    g_active = false;  // stop ticking before deleting objects
    g_held_left = g_held_right = g_primary_pending = false;
    vTaskDelay(pdMS_TO_TICKS(60));  // let an in-flight tick finish
    auto* display = Board::GetInstance().GetDisplay();
    if (display) {
        {
            DisplayLockGuard lock(display);
            if (lock && g_root) {
                lv_obj_del(g_root);
                g_root = nullptr;
                g_cat = nullptr;
                for (auto& it : g_items) {
                    it.obj = nullptr;
                    it.alive = false;
                }
            }
        }
        // Restore dialogue home: neutral cat, no residual text.
        display->SetStatus("")  /* v18: standby shows no status text */;
        display->SetChatMessage("system", "");
        display->SetEmotion("neutral_2");  // v21 waiting pose
    }
    OnServerEmotion("neutral");  // animator resumes from neutral
    Application::GetInstance().HajimiSetGameMode(false);  // wake back on
    ESP_LOGI(TAG, "game exited");
}

}  // namespace

bool IsGameActive() { return g_active.load(); }

void ToggleGame() {
    static TickType_t last = 0;
    TickType_t now = xTaskGetTickCount();
    if (now - last < pdMS_TO_TICKS(400)) return;  // debounce
    last = now;
    if (g_active.load()) {
        ExitGame();
    } else {
        EnterGame();
    }
}

void GameMoveKey(bool left, bool down) {
    if (!g_active.load()) return;
    if (left) {
        g_held_left = down;
    } else {
        g_held_right = down;
    }
}

void GamePrimaryKey() {
    if (g_active.load()) g_primary_pending = true;
}

}  // namespace hajimi
