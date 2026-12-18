#include "Macro.h"
#include "Globals.h"
#include "Clipboard.h"
#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>
#include <pthread.h>

// ============================================================================
// Recording
// ============================================================================
// All recorders are called from the event tap. We hold actions_mutex briefly
// to keep playback (running on its own thread) safe from concurrent growth.
//
// Each record carries the time since the previous one. Mouse moves are no
// longer coalesced: on macOS a drag only works when the intermediate
// dragged events are replayed, and dropping them made the cursor teleport
// from click to click.

namespace {

using Clock = std::chrono::steady_clock;
Clock::time_point g_lastRecordTime;

// IGNORE:ON on the RECORD line. While the mouse moves, macOS reports it at
// least every ~16 ms, so a longer gap between two records means the cursor
// sat still on one point; with IGNORE:ON that wait is not kept and is cut
// down to kStillGapMs, while the speed of the motion itself is kept.
bool g_ignoreSamePoint = false;
constexpr uint32_t kStillGapMs = 30;
// Where the recorded input last put the cursor (moves and clicks).
bool g_hasLastPoint = false;
int g_lastX = 0, g_lastY = 0;

void notePoint(int x, int y) {
	g_hasLastPoint = true;
	g_lastX = x;
	g_lastY = y;
}

// Appends `record`, stamping it with the gap since the previous record.
// Caller holds actions_mutex.
void pushRecord(actionRecord record) {
	Clock::time_point now = Clock::now();
	if (actions.empty()) {
		record.delay_ms = 0;
		g_hasLastPoint = false;
	} else {
		auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_lastRecordTime).count();
		record.delay_ms = gap < 0 ? 0 : (uint32_t)gap;
		if (g_ignoreSamePoint && record.delay_ms > kStillGapMs)
			record.delay_ms = kStillGapMs;
	}
	g_lastRecordTime = now;
	actions.push_back(record);
}

} // anonymous namespace

void setRecordIgnoreSamePoint(bool on) {
	std::lock_guard<std::mutex> lk(actions_mutex);
	g_ignoreSamePoint = on;
}

void recordClick(int button, int state, int x, int y, int clickCount) {
	actionRecord record;
	record.action = 0;
	record.value1 = state;   // 0 down, 1 up
	record.value2 = button;  // 0 left, 1 right
	record.x = x;
	record.y = y;
	record.extra = clickCount < 1 ? 1 : clickCount;
	std::lock_guard<std::mutex> lk(actions_mutex);
	pushRecord(record);
	notePoint(x, y);
}

void recordKeyboard(int keyCode, int state) {
	actionRecord record;
	record.action = 1;
	record.value1 = state;
	record.value2 = keyCode;
	std::lock_guard<std::mutex> lk(actions_mutex);
	pushRecord(record);
}

// Modifier keys (Shift, Ctrl, Option, Cmd) arrive as flags-changed events on
// macOS; we store the resulting flag mask so playback can reproduce it.
void recordModifiers(int keyCode, uint64_t flags) {
	actionRecord record;
	record.action = 3;
	record.value1 = (int)(uint32_t)flags;
	record.value2 = keyCode;
	std::lock_guard<std::mutex> lk(actions_mutex);
	pushRecord(record);
}

void recordMove(int x, int y) {
	actionRecord record;
	record.action = 2;
	record.value1 = x;
	record.value2 = y;
	std::lock_guard<std::mutex> lk(actions_mutex);
	// Sub-pixel motion and pointer jitter report the same whole-pixel point
	// over and over; with IGNORE:ON only the first of them is kept.
	if (g_ignoreSamePoint && !actions.empty() && g_hasLastPoint && g_lastX == x && g_lastY == y)
		return;
	pushRecord(record);
	notePoint(x, y);
}

void recordScroll(int deltaY, int deltaX, bool pixels) {
	if (deltaY == 0 && deltaX == 0)
		return;
	actionRecord record;
	record.action = 4;
	record.value1 = deltaY;
	record.value2 = deltaX;
	record.extra = pixels ? 1 : 0;
	std::lock_guard<std::mutex> lk(actions_mutex);
	pushRecord(record);
}

// ============================================================================
// Replay primitives
// ============================================================================

namespace {

constexpr uint64_t kModifierMask = kCGEventFlagMaskShift | kCGEventFlagMaskControl
	| kCGEventFlagMaskAlternate | kCGEventFlagMaskCommand | kCGEventFlagMaskSecondaryFn;

struct ReplayState {
	uint64_t flags = 0;          // modifiers currently "held" by the macro
	bool buttonDown[2] = { false, false };
	bool hasPoint = false;       // last point the macro put the cursor at
	CGPoint point = CGPointZero;
};

void postEvent(CGEventRef e, uint64_t flags) {
	CGEventSetFlags(e, (CGEventFlags)flags);
	CGEventSetIntegerValueField(e, kCGEventSourceUserData, HOGN_EVENT_MARK);
	CGEventPost(kCGHIDEventTap, e);
	CFRelease(e);
}

CGPoint currentCursor() {
	CGEventRef e = CGEventCreate(NULL);
	CGPoint p = CGEventGetLocation(e);
	CFRelease(e);
	return p;
}

void replayMouseClick(ReplayState& st, int button, int state, CGPoint p, int clickCount) {
	bool left = button == 0;
	CGEventType type = left ? (state == 0 ? kCGEventLeftMouseDown : kCGEventLeftMouseUp)
	                        : (state == 0 ? kCGEventRightMouseDown : kCGEventRightMouseUp);
	st.buttonDown[left ? 0 : 1] = (state == 0);
	CGEventRef e = CGEventCreateMouseEvent(NULL, type, p, left ? kCGMouseButtonLeft : kCGMouseButtonRight);
	if (!e) return;
	// Without the click count every click is a single click, so recorded
	// double clicks (open a file, select a word) did nothing on replay.
	CGEventSetIntegerValueField(e, kCGMouseEventClickState, clickCount < 1 ? 1 : clickCount);
	postEvent(e, st.flags);
	st.point = p;
	st.hasPoint = true;
}

void replayMouseMove(ReplayState& st, int x, int y) {
	CGPoint p = CGPointMake(x, y);
	CGEventType type = kCGEventMouseMoved;
	CGMouseButton button = kCGMouseButtonLeft;
	if (st.buttonDown[0]) {
		type = kCGEventLeftMouseDragged;
	} else if (st.buttonDown[1]) {
		type = kCGEventRightMouseDragged;
		button = kCGMouseButtonRight;
	}
	CGEventRef e = CGEventCreateMouseEvent(NULL, type, p, button);
	if (!e) return;
	// Relative motion, which apps that track deltas rather than positions
	// (canvas tools, games, some sliders) rely on.
	CGPoint from = st.hasPoint ? st.point : currentCursor();
	CGEventSetIntegerValueField(e, kCGMouseEventDeltaX, (int64_t)(p.x - from.x));
	CGEventSetIntegerValueField(e, kCGMouseEventDeltaY, (int64_t)(p.y - from.y));
	postEvent(e, st.flags);
	st.point = p;
	st.hasPoint = true;
}

void replayScroll(ReplayState& st, int deltaY, int deltaX, bool pixels) {
	CGEventRef e = CGEventCreateScrollWheelEvent(NULL,
		pixels ? kCGScrollEventUnitPixel : kCGScrollEventUnitLine, 2, deltaY, deltaX);
	if (!e) return;
	postEvent(e, st.flags);
}

void replayModifiers(ReplayState& st, int keyCode, uint32_t flags) {
	st.flags = flags & kModifierMask;
	CGEventRef e = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)keyCode, true);
	if (!e) return;
	CGEventSetType(e, kCGEventFlagsChanged);
	postEvent(e, st.flags);
}

// ============================================================================
// Playback thread
// ============================================================================

// Lead-in before the first event of each round.
constexpr auto kRoundLead = std::chrono::milliseconds(300);
// How often a long wait wakes up to check for pause / stop.
constexpr auto kPollStep = std::chrono::milliseconds(20);

// Sleeps until `deadline`, honouring pause and stop. Time spent paused is
// added to the deadline so the rest of the macro keeps its rhythm. Returns
// false once playback is stopped.
bool waitUntil(Clock::time_point& deadline) {
	for (;;) {
		if (!action_doing.load())
			return false;
		if (action_paused.load()) {
			Clock::time_point pausedAt = Clock::now();
			while (action_paused.load() && action_doing.load())
				std::this_thread::sleep_for(kPollStep);
			deadline += Clock::now() - pausedAt;
			continue;
		}
		Clock::time_point now = Clock::now();
		if (now >= deadline)
			return true;
		Clock::duration left = deadline - now;
		std::this_thread::sleep_until(left > kPollStep ? now + kPollStep : deadline);
	}
}

void PlaybackThreadProc(int repeat_num, double speed) {
	@autoreleasepool {
	// Run at interactive priority and keep App Nap from coalescing our
	// timers while HOG sits in the background; either one turns a smooth
	// cursor path into visible stutter.
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	id<NSObject> activity = [NSProcessInfo.processInfo
		beginActivityWithOptions:NSActivityUserInitiated | NSActivityLatencyCritical
		                  reason:@"Macro playback"];

	std::vector<actionRecord> snapshot;
	{
		std::lock_guard<std::mutex> lk(actions_mutex);
		snapshot = actions;
	}

	ReplayState st;
	for (int r = 0; r < repeat_num && action_doing.load(); r++) {
		// Events are scheduled against absolute deadlines, so the time it
		// takes to post one doesn't add up into drift over a long macro.
		Clock::time_point deadline = Clock::now() + kRoundLead;
		for (size_t i = 0; i < snapshot.size(); i++) {
			const actionRecord& record = snapshot[i];
			if (i > 0)
				deadline += std::chrono::duration_cast<Clock::duration>(
					std::chrono::duration<double, std::milli>(record.delay_ms / speed));
			if (!waitUntil(deadline)) break;

			switch (record.action) {
			case 0:
				replayMouseClick(st, record.value2, record.value1,
					CGPointMake(record.x, record.y), record.extra);
				break;
			case 1:
				postKey(record.value2, record.value1 == 1, st.flags);
				break;
			case 2:
				replayMouseMove(st, record.value1, record.value2);
				break;
			case 3:
				replayModifiers(st, record.value2, (uint32_t)record.value1);
				break;
			case 4:
				replayScroll(st, record.value1, record.value2, record.extra != 0);
				break;
			}
		}
	}

	// Never leave a modifier or mouse button stuck down.
	if (st.flags)
		replayModifiers(st, 0x38 /* kVK_Shift */, 0);
	for (int b = 0; b < 2; b++)
		if (st.buttonDown[b])
			replayMouseClick(st, b, 1, currentCursor(), 1);

	[NSProcessInfo.processInfo endActivity:activity];

	bool stopped_by_user = !action_doing.load();
	action_doing = false;
	action_paused = false;
	ShowToastMessage(stopped_by_user ? "Macro playback stopped" : "Macro playback finished");
	}
}

} // anonymous namespace

bool StartMacroPlayback(int repeatCount, double speed) {
	if (action_listening) {
		ShowToastMessage("Cannot play macro while recording");
		return false;
	}
	if (action_doing.load()) {
		ShowToastMessage("Macro already playing");
		return false;
	}
	{
		std::lock_guard<std::mutex> lk(actions_mutex);
		if (actions.empty()) {
			ShowToastMessage("No macro recorded");
			return false;
		}
	}
	if (repeatCount < 1) repeatCount = 1;
	if (!(speed > 0)) speed = 1.0;

	action_doing = true;
	action_paused = false;
	std::string msg = "Macro playback started";
	if (repeatCount > 1) msg += " · " + std::to_string(repeatCount) + " times";
	if (speed != 1.0) {
		char buf[32];
		snprintf(buf, sizeof buf, " · %gx", speed);
		msg += buf;
	}
	ShowToastMessage(msg);
	std::thread(PlaybackThreadProc, repeatCount, speed).detach();
	return true;
}
