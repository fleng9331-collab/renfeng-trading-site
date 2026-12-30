#pragma once
#include <cstdint>
#include <string>

namespace hajimi {

// v41 human-presence sensing: LD2410D OUT (T2, brown wire) -> GPIO8.
// Wiring verified by the user 2026-12-30: T2/OUT->GPIO8, G->GND,
// V->5V; T1 (red) and RX (orange) left unconnected. OUT polarity per
// LD2410D docs: high = someone present, low = nobody. NOT yet verified
// on the real device.
//
// This stage only senses + shows a small indicator + answers the
// self.presence.get_state MCP tool. No auto-greeting / auto-speech:
// that is a later stage, after the sensing accuracy is proven.

constexpr int64_t kPresencePollMs = 200;
// Arrive: continuous high for this long confirms "present".
constexpr int64_t kPresenceArriveMs = 800;
// Leave: continuous low for this long confirms "absent". Long on
// purpose so sitting still / brief OUT dropouts do not flicker.
// Note the LD2410D itself also holds OUT high for its own internal
// "no-one duration" after the person leaves, so the total observed
// leave delay = sensor hold + this 12s.
constexpr int64_t kPresenceLeaveMs = 12000;
// Boot only: declare the initial state faster (low this long at boot
// means "absent" without waiting the full leave time).
constexpr int64_t kPresenceBootAbsentMs = 2000;

enum class PresenceState : int { kUnknown = 0, kPresent = 1, kAbsent = 2 };

// Pure debounce logic, no ESP dependencies, so it can be unit-tested
// on the host (see ../test_presence_debounce.cc).
struct PresenceDebouncer {
    PresenceState state = PresenceState::kUnknown;
    int64_t state_since_ms = 0;   // when `state` was confirmed
    int64_t last_change_ms = 0;   // same instant, kept for reporting
    bool raw_high = false;        // last raw GPIO level seen
    int64_t raw_since_ms = 0;     // when the raw level last flipped
    bool raw_init = false;

    // Feed one raw sample. Returns true iff the confirmed state
    // changed on this sample (caller then updates the indicator once).
    bool Update(bool high, int64_t now_ms) {
        if (!raw_init || high != raw_high) {
            raw_high = high;
            raw_since_ms = now_ms;
            raw_init = true;
        }
        const int64_t held = now_ms - raw_since_ms;
        PresenceState next = state;
        if (high) {
            if (held >= kPresenceArriveMs) next = PresenceState::kPresent;
        } else if (state == PresenceState::kPresent) {
            if (held >= kPresenceLeaveMs) next = PresenceState::kAbsent;
        } else if (state == PresenceState::kUnknown) {
            if (held >= kPresenceBootAbsentMs) next = PresenceState::kAbsent;
        }
        if (next == state) return false;
        state = next;
        state_since_ms = now_ms;
        last_change_ms = now_ms;
        return true;
    }

    int64_t StateDurationMs(int64_t now_ms) const {
        if (state == PresenceState::kUnknown) return 0;
        const int64_t d = now_ms - state_since_ms;
        return d < 0 ? 0 : d;
    }
};

// Start GPIO8 polling task + screen indicator. Idempotent; call once
// from RegisterMusicTools() (same place the other tools register).
void PresenceInit();

// Human-readable snapshot for self.presence.get_state: present/absent,
// how long, and the raw GPIO8 level. Read-only, no side effects.
std::string PresenceStateText();

}  // namespace hajimi
