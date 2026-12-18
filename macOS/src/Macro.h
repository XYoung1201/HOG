#pragma once
#include "HOGN.h"

// ============================================================================
// Macro recording + playback.
//
// Recording is driven by the event tap (Hooks.mm). Every event is kept,
// mouse moves included, together with the time since the previous one.
// Playback runs on a detached thread spawned by StartMacroPlayback() and
// replays the events on the recorded schedule, so the cursor follows the
// same path at the same speed instead of jumping between clicks.
//
// State lives in Globals.h:
//   - actions             : recorded event buffer (guarded by actions_mutex)
//   - action_listening    : recording is active
//   - action_doing        : playback is active
//   - action_paused       : playback is paused
// ============================================================================

// Recording sinks – called from the event tap. Each record is stamped with
// the time since the previous one so playback can reproduce the timing.
void recordClick(int button, int state, int x, int y, int clickCount);
void recordKeyboard(int keyCode, int state);
void recordModifiers(int keyCode, uint64_t flags);
void recordMove(int x, int y);
void recordScroll(int deltaY, int deltaX, bool pixels);

// IGNORE:ON. When on, the time the cursor sits still on one point is not
// kept (each such wait is cut to a few ms) and repeated samples at the same
// point are dropped. Set when a recording starts.
void setRecordIgnoreSamePoint(bool on);

// Launch the playback thread: play the macro `repeatCount` times, `speed`
// times as fast as recorded. Returns false if playback couldn't be started
// (already running, nothing to play, currently recording).
bool StartMacroPlayback(int repeatCount, double speed = 1.0);
