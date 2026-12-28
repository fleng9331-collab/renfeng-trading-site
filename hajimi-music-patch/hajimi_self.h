#pragma once
#include <string>
namespace hajimi {
// v36 self-awareness: she can read her own screen state and pick her
// own expression. Two MCP tools registered from InitializeTools():
//   self.screen.get_state    -> first-person description of what she
//                               is doing on screen right now + recent
//                               events (entered an app, reminder popped)
//   self.expression.set      -> she chooses her facial expression
//                               (validated against the 23 base emotions
//                               that have asset frames; held ~8s, then
//                               the normal animator resumes)
// No animation/layout change: this only exposes existing state.
void RegisterSelfTools();

// Implemented in hajimi_apps.cc: menu/app/reminder-popup description,
// empty string when on the home screen.
std::string AppsScreenDesc();
// Implemented in hajimi_music.cc: home animator description
// (waiting/listening/speaking/rest/music + current frame/emotion).
std::string AnimatorScreenDesc();
// Implemented in hajimi_music.cc: expression override for the animator.
bool SetExpressionOverride(const char* emotion, std::string* msg);

// Recent-event ring buffer (hajimi_self.cc), fed from apps/music.
void NoteSelfEvent(const char* what);
std::string RecentSelfEvents();
}  // namespace hajimi
