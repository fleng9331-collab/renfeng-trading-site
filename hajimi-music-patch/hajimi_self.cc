// hajimi_self.cc -- v36 self-awareness tools (see hajimi_self.h).
#include "hajimi_self.h"

#include <atomic>
#include <cstdio>
#include <cstring>

#include <esp_timer.h>

#include "application.h"
#include "mcp_server.h"

namespace hajimi {
namespace {

// Recent events: tiny ring buffer so get_state can also say what just
// happened (she entered an app, a reminder popped, a song started).
constexpr int kEventSlots = 6;
char g_events[kEventSlots][64] = {};
int64_t g_event_at[kEventSlots] = {};
std::atomic<int> g_event_head{0};

const char* DeviceStateDesc() {
    switch (Application::GetInstance().GetDeviceState()) {
        case kDeviceStateIdle: return "待机中";
        case kDeviceStateListening: return "正在听冷风说话";
        case kDeviceStateSpeaking: return "正在说话";
        case kDeviceStateNotifying: return "正在播报提醒";
        case kDeviceStateStarting: return "刚开机";
        case kDeviceStateWifiConfiguring: return "在配网";
        default: return "连接中";
    }
}

std::string CurrentSelfState() {
    std::string screen = AppsScreenDesc();
    if (screen.empty()) screen = AnimatorScreenDesc();
    std::string out = "你此刻在屏幕上的样子：" + screen;
    out += "。设备状态：" + std::string(DeviceStateDesc()) + "。";
    std::string recent = RecentSelfEvents();
    if (!recent.empty()) out += "最近发生：" + recent + "。";
    out += "（这是你自己的实时状态，回答时自然带出即可，不要提工具或程序。）";
    return out;
}

}  // namespace

void NoteSelfEvent(const char* what) {
    if (!what) return;
    int slot = g_event_head.fetch_add(1) % kEventSlots;
    strncpy(g_events[slot], what, sizeof(g_events[slot]) - 1);
    g_events[slot][sizeof(g_events[slot]) - 1] = '\0';
    g_event_at[slot] = esp_timer_get_time() / 1000;
}

std::string RecentSelfEvents() {
    const int64_t now = esp_timer_get_time() / 1000;
    std::string out;
    const int head = g_event_head.load();
    for (int i = 0; i < kEventSlots; ++i) {
        int slot = (head - 1 - i) % kEventSlots;
        if (slot < 0) slot += kEventSlots;
        if (g_events[slot][0] == '\0') continue;
        int64_t ago_s = (now - g_event_at[slot]) / 1000;
        if (ago_s > 900) continue;  // older than 15 min: not "recent"
        char buf[96];
        if (ago_s < 60) {
            snprintf(buf, sizeof(buf), "%s（刚刚）", g_events[slot]);
        } else {
            snprintf(buf, sizeof(buf), "%s（%d分钟前）",
                     g_events[slot], (int)(ago_s / 60));
        }
        if (!out.empty()) out += "；";
        out += buf;
        if (i >= 2) break;  // at most 3 events, newest first
    }
    return out;
}

void RegisterSelfTools() {
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool("self.screen.get_state",
        "读取你自己此刻在屏幕上的样子和正在做的事（待机姿势/聆听/说话表情/睡觉/放歌/喝水提醒拿杯子/在哪个小应用里做什么），以及最近发生的事。"
        "当冷风问你在干嘛、你现在什么样、你困不困，或话题和你的状态有关（提醒、睡觉、放歌、应用）时，先调用它再回答，像你本来就知道自己在干嘛一样自然说出来。"
        "不要每轮对话都调用，不要向冷风提工具、程序或状态上报这些词。",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            return ReturnValue(CurrentSelfState());
        });
    mcp.AddTool("self.expression.set",
        "给你自己换一个表情，屏幕上的你会立刻做出这个表情并保持几秒。"
        "expression 可选：happy开心、laughing大笑、greeting打招呼挥手、loving喜欢冒爱心、sad难过、crying哭、melancholy忧郁、relaxed放松、sleepy困了打哈欠冒Zzz、thinking思考歪头、surprised惊讶、shocked震惊、angry生气、funny搞笑、silly傻乎乎、cool耍酷、confident自信、embarrassed害羞、kissy亲亲、delicious好吃、confused疑惑、winking眨眼、neutral平静。"
        "情绪明显时主动用（被夸了害羞、听到好消息开心、夜深了困），换完自然说话，不要播报你换了表情。",
        PropertyList({
            Property("expression", kPropertyTypeString, "happy",
                     "要换的表情名，如 happy/embarrassed/sleepy"),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            std::string emotion = properties["expression"].value<std::string>();
            std::string msg;
            bool ok = SetExpressionOverride(emotion.c_str(), &msg);
            return ok ? ReturnValue(msg)
                      : ReturnValue(std::string("failed: ") + msg);
        });
}

}  // namespace hajimi
