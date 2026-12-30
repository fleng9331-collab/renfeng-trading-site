// Project HAJIMI v41: LD2410D human-presence sensing on GPIO8.
// Polls OUT every 200ms in its own low-priority task, debounces
// (arrive 0.8s high / leave 12s low), and touches the screen ONLY
// when the confirmed state changes: a small pill in the top-right
// corner (x=90,y=2, 36x16) on lv_layer_top. Home layout is person
// 124x124 at y=2..126 + subtitle strip y=126..160, top bar hidden
// since v20, so the corner pill sits on background, clear of the
// face and of the subtitle. No per-frame redraw, no animation
// change (v40 lesson: periodic SetEmotion/layout caused the lag).
// All LVGL work under DisplayLockGuard, same as hajimi_apps/game.
#include "hajimi_presence.h"

#include <atomic>
#include <cstdio>

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "board.h"
#include "display.h"  // Display, DisplayLockGuard, lvgl.h
#include "hajimi_apps.h"  // IsAppsVisible: don't paint over app UI

#define TAG "HajimiPresence"

namespace hajimi {
namespace {

constexpr gpio_num_t kPresenceGpio = GPIO_NUM_8;

std::atomic<bool> g_started{false};
std::atomic<int> g_state{static_cast<int>(PresenceState::kUnknown)};
std::atomic<bool> g_raw_high{false};
std::atomic<int64_t> g_state_since_ms{0};
std::atomic<int64_t> g_last_change_ms{0};

// Indicator objects: created/updated only by PresenceTask under the
// display lock, and only when the confirmed state changes (or once
// at startup). Never touched by the MCP tool thread.
lv_obj_t* g_pill = nullptr;
lv_obj_t* g_pill_label = nullptr;
bool g_indicator_dirty = true;  // draw once after boot

int64_t NowMs() { return esp_timer_get_time() / 1000; }

void DrawIndicatorLocked(PresenceState state) {
    if (!g_pill) {
        g_pill = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(g_pill);
        lv_obj_set_pos(g_pill, 90, 2);
        lv_obj_set_size(g_pill, 36, 16);
        lv_obj_set_style_radius(g_pill, 8, 0);
        lv_obj_set_style_bg_opa(g_pill, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_all(g_pill, 0, 0);
        lv_obj_clear_flag(g_pill, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(g_pill, LV_OBJ_FLAG_CLICKABLE);

        g_pill_label = lv_label_create(g_pill);
        const lv_font_t* font =
            lv_obj_get_style_text_font(lv_screen_active(), LV_PART_MAIN);
        if (font) lv_obj_set_style_text_font(g_pill_label, font, 0);
        lv_obj_set_style_text_color(g_pill_label, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_align(g_pill_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_size(g_pill_label, 36, 16);
        lv_obj_set_pos(g_pill_label, 0, 0);
    }
    const char* text = "感应中";
    uint32_t color = 0x9AA5B1;  // grey: not confirmed yet
    if (state == PresenceState::kPresent) {
        text = "有人";
        color = 0x36A285;  // same green as hajimi_apps GREEN
    } else if (state == PresenceState::kAbsent) {
        text = "没人";
        color = 0x59708A;  // same muted blue-grey as hajimi_apps MUTED
    }
    lv_obj_set_style_bg_color(g_pill, lv_color_hex(color), 0);
    lv_label_set_text(g_pill_label, text);
    // Apps root/popup also live on lv_layer_top and move themselves
    // to the foreground when shown; re-raise the pill only on a
    // state change so it stays visible without periodic redraws.
    lv_obj_move_foreground(g_pill);
}

// Returns true when the indicator now matches `state`.
bool SyncIndicator(PresenceState state) {
    auto* display = Board::GetInstance().GetDisplay();
    if (!display) return false;
    DisplayLockGuard lock(display);
    if (!lock) return false;
    DrawIndicatorLocked(state);
    return true;
}

void PresenceTask(void*) {
    // Let the display/LVGL finish coming up before first draw.
    vTaskDelay(pdMS_TO_TICKS(1000));
    PresenceDebouncer deb;
    for (;;) {
        // `high` = interpreted "someone present" signal fed to the
        // debouncer; g_raw_high keeps the actual electrical level
        // for reporting. With kPresenceOutHighMeansPresent=true
        // (v41 behavior) the two are identical.
        const bool raw_level_high = gpio_get_level(kPresenceGpio) != 0;
        const bool high = kPresenceOutHighMeansPresent ? raw_level_high
                                                        : !raw_level_high;
        const int64_t now = NowMs();
        g_raw_high.store(raw_level_high);
        if (deb.Update(high, now)) {
            g_state.store(static_cast<int>(deb.state));
            g_state_since_ms.store(deb.state_since_ms);
            g_last_change_ms.store(deb.last_change_ms);
            g_indicator_dirty = true;
            ESP_LOGI(TAG, "presence -> %s (raw %s)",
                     deb.state == PresenceState::kPresent ? "present"
                                                          : "absent",
                     high ? "high" : "low");
        }
        // While an app screen is up, leave its UI alone (and don't
        // take the display lock every poll); the pill is drawn
        // within one poll after returning home.
        if (g_indicator_dirty && !IsAppsVisible() &&
            SyncIndicator(deb.state)) {
            g_indicator_dirty = false;
        }
        vTaskDelay(pdMS_TO_TICKS(kPresencePollMs));
    }
}

}  // namespace

void PresenceInit() {
    if (g_started.exchange(true)) return;
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = 1ULL << kPresenceGpio;
    cfg.mode = GPIO_MODE_INPUT;
    // OUT is a driven 3.3V logic output; the weak pull-down only
    // defines the level if the sensor is ever unplugged (reads
    // "absent", the safe default) and does not fight the output.
    cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_ENABLE;
    cfg.intr_type = GPIO_INTR_DISABLE;
    const esp_err_t err = gpio_config(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config GPIO8 failed: %d", static_cast<int>(err));
        g_started.store(false);
        return;
    }
    if (xTaskCreate(PresenceTask, "hajimi_presence", 4096, nullptr, 2,
                    nullptr) != pdPASS) {
        ESP_LOGE(TAG, "unable to create presence task");
        g_started.store(false);
    }
}

std::string PresenceStateText() {
    const auto state = static_cast<PresenceState>(g_state.load());
    const bool raw_high = g_raw_high.load();
    const int64_t now = NowMs();
    std::string out;
    if (state == PresenceState::kPresent) {
        out = "感应结果：有人在你面前";
    } else if (state == PresenceState::kAbsent) {
        out = "感应结果：现在没人在你面前";
    } else {
        out = "感应结果：刚开机，还没确认有没有人";
    }
    if (state != PresenceState::kUnknown) {
        int64_t dur_s = (now - g_state_since_ms.load()) / 1000;
        if (dur_s < 0) dur_s = 0;
        char buf[80];
        if (dur_s >= 60) {
            snprintf(buf, sizeof(buf), "，这个状态已持续约 %lld 分钟",
                     static_cast<long long>(dur_s / 60));
        } else {
            snprintf(buf, sizeof(buf), "，这个状态已持续约 %lld 秒",
                     static_cast<long long>(dur_s));
        }
        out += buf;
    }
    const bool present_signal =
        kPresenceOutHighMeansPresent ? raw_high : !raw_high;
    out += raw_high ? "；感应器此刻的原始信号是高电平"
                    : "；感应器此刻的原始信号是低电平";
    out += present_signal ? "（按当前极性设置表示有人）"
                          : "（按当前极性设置表示没人）";
    out += "。这是人体存在感应，不是摄像头：你只能知道有没有人、"
           "大概在不在，不能说看见长相或具体动作。回答时自然带出"
           "即可，不要提工具或程序。";
    return out;
}

}  // namespace hajimi
