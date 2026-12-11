#include "HOGN.h"
#include "ShellOps.h"
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>

// ============================================================================
// Toast notification
// ============================================================================
// Non-activating, click-through panel near the bottom of the screen with the
// mouse. Same design, sizes and timings as the Windows toast (HOGN/Toast.cpp):
//
//   * ShowToastMessage - a one-line pill that sizes to its text.
//   * ShowOpenToast    - a card for PATH / PATH_A targets: the target's own
//                        icon, an accent "Opening" label, its name in large
//                        type (the app's name for an .app bundle, the folder's
//                        display name, the host for a URL) and where it lives
//                        underneath, truncated in the middle.
//
// Both are safe to call from any thread. The work runs on the main queue after
// the caller returns, so the event tap and the open itself never wait for icon
// lookups. Each call replaces what is shown: a new toast fades and rises in,
// one already on screen swaps its content in place; then it holds and fades
// out.

namespace {

// ---- timing ----
constexpr double FADE_IN_S   = 0.20;
constexpr double HOLD_MSG_S  = 1.8;
constexpr double HOLD_OPEN_S = 2.4;   // the card has more to read
constexpr double FADE_OUT_S  = 0.32;

// ---- geometry, in points ----
constexpr CGFloat BOTTOM_GAP  = 96;   // card bottom above the visible-frame bottom (Dock)
constexpr CGFloat EDGE_GAP    = 24;   // minimum distance from the screen sides
constexpr CGFloat SLIDE       = 10;   // rises this far while fading in
constexpr CGFloat SHADOW      = 16;   // transparent margin that holds the shadow
constexpr CGFloat MAX_WIDTH   = 560;

constexpr CGFloat PILL_HEIGHT = 44;
constexpr CGFloat PILL_PAD_X  = 22;
constexpr CGFloat PILL_MIN_W  = 120;
constexpr CGFloat PILL_FONT   = 15;

constexpr CGFloat CARD_RADIUS = 14;
constexpr CGFloat CARD_PAD_X  = 18;
constexpr CGFloat CARD_PAD_Y  = 14;
constexpr CGFloat CARD_MIN_W  = 300;
constexpr CGFloat ICON_SIZE   = 40;
constexpr CGFloat ICON_GAP    = 14;
constexpr CGFloat LABEL_FONT  = 12;
constexpr CGFloat TITLE_FONT  = 18;
constexpr CGFloat DETAIL_FONT = 12;
constexpr CGFloat LINE_GAP    = 0;    // NSTextField line heights already include leading

NSColor* Srgb(int r, int g, int b, int a = 255) {
	return [NSColor colorWithSRGBRed:r / 255.0 green:g / 255.0 blue:b / 255.0 alpha:a / 255.0];
}

// ---- colours (same values as Windows) ----
NSColor* ColorBg()          { return Srgb( 32,  32,  36); }   // opaque: no blur, so no see-through
NSColor* ColorBorder()      { return Srgb(255, 255, 255, 30); }
NSColor* ColorText()        { return Srgb(245, 245, 247); }
NSColor* ColorDetail()      { return Srgb(152, 152, 162); }
NSColor* ColorAccentOpen()  { return Srgb(110, 180, 255); }
NSColor* ColorAccentAdmin() { return Srgb(255, 184,  77); }

// What gets drawn.
struct ToastContent {
	bool      card   = false;   // false -> one-line pill
	NSString* label  = nil;     // small accent line above the title
	NSString* title  = @"";
	NSString* detail = nil;     // muted line under the title
	NSColor*  accent = nil;
	NSImage*  icon   = nil;
};

NSPanel*   g_panel      = nil;
NSView*    g_card       = nil;   // the card currently in the panel
NSUInteger g_generation = 0;     // bumped by every toast; stale timers bail out

// ---------------------------------------------------------------------------
// Content
// ---------------------------------------------------------------------------

NSString* ToNSString(const std::string& s) {
	return [NSString stringWithUTF8String:s.c_str()] ?: @"";
}

NSString* TrimTarget(NSString* s) {
	NSMutableCharacterSet* junk = NSCharacterSet.whitespaceAndNewlineCharacterSet.mutableCopy;
	[junk addCharactersInString:@"\""];
	return [s stringByTrimmingCharactersInSet:junk];
}

NSString* StripTrailingSlash(NSString* p) {
	while (p.length > 1 && [p hasSuffix:@"/"])
		p = [p substringToIndex:p.length - 1];
	return p;
}

// The folder that holds `p`, with the home folder written as "~"; "" for "/"
// and bare names.
NSString* Location(NSString* p) {
	NSString* parent = p.stringByDeletingLastPathComponent;
	if (!parent.length || [parent isEqualToString:p]) return @"";
	return parent.stringByAbbreviatingWithTildeInPath;
}

// The name Finder shows ("Downloads", "Macintosh HD").
NSString* DisplayName(NSString* path) {
	NSString* name = [NSFileManager.defaultManager displayNameAtPath:path];
	return name.length ? name : path.lastPathComponent;
}

bool IsAppBundle(NSString* path) {
	return [path.pathExtension caseInsensitiveCompare:@"app"] == NSOrderedSame;
}

// "Google Chrome" for /Applications/Google Chrome.app, whether or not Finder
// is set to show extensions.
NSString* AppName(NSString* appPath) {
	NSString* name = DisplayName(appPath);
	if (name.length > 4 &&
	    [[name substringFromIndex:name.length - 4] caseInsensitiveCompare:@".app"] == NSOrderedSame)
		name = [name substringToIndex:name.length - 4];
	return name;
}

ToastContent MessageContent(NSString* text) {
	ToastContent c;
	c.title = text;
	return c;
}

// Work out what a PATH target is: its name (title), where it lives (detail)
// and its icon. Targets are classified the way openTar opens them.
ToastContent OpenContent(NSString* raw, bool admin) {
	ToastContent c;
	c.card   = true;
	c.label  = admin ? @"Opening as administrator" : @"Opening";
	c.accent = admin ? ColorAccentAdmin() : ColorAccentOpen();

	NSWorkspace*   ws = NSWorkspace.sharedWorkspace;
	NSFileManager* fm = NSFileManager.defaultManager;
	NSString*      t  = TrimTarget(raw);

	// URLs (https:, mailto:, x-apple.systempreferences:, ...): the host, the
	// full URL and the icon of the app that opens it (the default browser).
	NSURL* url = [NSURL URLWithString:t];
	if (url.scheme.length > 1 && ![t hasPrefix:@"/"]) {
		if (url.fileURL && url.path.length) {
			t = url.path;                         // file:///... is shown as the file
		} else {
			NSString* host = url.host;
			c.title  = host.length ? host : t;
			c.detail = host.length ? t : nil;
			NSURL* handler = [ws URLForApplicationToOpenURL:url];
			if (handler.path) c.icon = [ws iconForFile:handler.path];
			return c;
		}
	}

	t = StripTrailingSlash(t);
	BOOL isDir = NO;
	const bool exists = t.length && [fm fileExistsAtPath:t isDirectory:&isDir];

	NSString* appPath = nil;
	if (exists && isDir && IsAppBundle(t)) {
		appPath = t;
	} else if (!exists) {                         // "Safari", "com.apple.Safari"
		std::string found = findApplication(t.UTF8String ?: "");
		if (!found.empty()) appPath = ToNSString(found);
	}

	if (appPath) {                                // "Google Chrome" + the bundle's path
		c.title  = AppName(appPath);
		c.detail = appPath.stringByAbbreviatingWithTildeInPath;
		c.icon   = [ws iconForFile:appPath];
	} else if (exists && isDir) {                 // "Downloads" + "~"
		c.title  = DisplayName(t);
		c.detail = Location(t);
		c.icon   = [ws iconForFile:t];
	} else if (exists) {                          // "report.pdf" + its folder
		c.title  = t.lastPathComponent;
		c.detail = Location(t);
		c.icon   = [ws iconForFile:t];
	} else {                                      // not there (yet); show what we were given
		c.title  = t.lastPathComponent;
		c.detail = Location(t);
	}

	if (!c.title.length) {
		c.title  = t.length ? t : raw;
		c.detail = nil;
	}
	return c;
}

// ---------------------------------------------------------------------------
// Card
// ---------------------------------------------------------------------------

NSTextField* MakeText(NSString* s, NSFont* font, NSColor* color,
                      NSLineBreakMode mode, NSTextAlignment align) {
	NSTextField* f = [NSTextField labelWithString:s ?: @""];
	f.font = font;
	f.textColor = color;
	f.alignment = align;
	f.lineBreakMode = mode;
	f.usesSingleLineMode = YES;
	f.maximumNumberOfLines = 1;
	f.allowsDefaultTighteningForTruncation = NO;
	return f;
}

// Size the field needs to show all of its text on one line.
NSSize FitSize(NSTextField* f) {
	NSSize s = [f.cell cellSize];
	return NSMakeSize(ceil(s.width), ceil(s.height));
}

// Builds the card (or pill) for `c`, at most `maxW` wide, with its frame
// size set and its origin at zero.
NSView* BuildCard(const ToastContent& c, CGFloat maxW) {
	NSView* card = [[NSView alloc] initWithFrame:NSZeroRect];
	card.wantsLayer = YES;

	CGFloat w, h, radius;
	if (!c.card) {
		NSTextField* text = MakeText(c.title, [NSFont systemFontOfSize:PILL_FONT], ColorText(),
		                             NSLineBreakByTruncatingTail, NSTextAlignmentCenter);
		const NSSize ts = FitSize(text);
		w = floor(std::min(std::max(ts.width + PILL_PAD_X * 2, PILL_MIN_W), maxW));
		h = PILL_HEIGHT;
		radius = h / 2;
		text.frame = NSMakeRect(PILL_PAD_X, floor((h - ts.height) / 2), w - PILL_PAD_X * 2, ts.height);
		[card addSubview:text];
	} else {
		NSTextField* label = MakeText(c.label, [NSFont systemFontOfSize:LABEL_FONT weight:NSFontWeightSemibold],
		                              c.accent, NSLineBreakByTruncatingTail, NSTextAlignmentLeft);
		NSTextField* title = MakeText(c.title, [NSFont systemFontOfSize:TITLE_FONT weight:NSFontWeightSemibold],
		                              ColorText(), NSLineBreakByTruncatingTail, NSTextAlignmentLeft);
		NSTextField* detail = c.detail.length
			? MakeText(c.detail, [NSFont systemFontOfSize:DETAIL_FONT], ColorDetail(),
			           NSLineBreakByTruncatingMiddle, NSTextAlignmentLeft)
			: nil;
		const NSSize ls = FitSize(label);
		const NSSize ts = FitSize(title);
		const NSSize ds = detail ? FitSize(detail) : NSZeroSize;

		const CGFloat blockH  = ls.height + LINE_GAP + ts.height + (detail ? LINE_GAP + ds.height : 0);
		const CGFloat iconCol = c.icon ? ICON_SIZE + ICON_GAP : 0;
		const CGFloat textW   = std::max({ ls.width, ts.width, ds.width });
		w = floor(std::min(std::max(CARD_PAD_X * 2 + iconCol + textW, CARD_MIN_W), maxW));
		h = ceil(std::max(blockH, c.icon ? ICON_SIZE : 0) + CARD_PAD_Y * 2);
		radius = CARD_RADIUS;

		CGFloat x = CARD_PAD_X;
		if (c.icon) {
			NSImageView* iv = [NSImageView imageViewWithImage:c.icon];
			iv.imageScaling = NSImageScaleProportionallyUpOrDown;
			iv.frame = NSMakeRect(x, floor((h - ICON_SIZE) / 2), ICON_SIZE, ICON_SIZE);
			[card addSubview:iv];
			x += iconCol;
		}

		// Text block, centred vertically; laid out top-down in unflipped
		// coordinates.
		const CGFloat colW = w - x - CARD_PAD_X;
		CGFloat y = h - floor((h - blockH) / 2);
		y -= ls.height;
		label.frame = NSMakeRect(x, y, colW, ls.height);
		y -= LINE_GAP + ts.height;
		title.frame = NSMakeRect(x, y, colW, ts.height);
		[card addSubview:label];
		[card addSubview:title];
		if (detail) {
			y -= LINE_GAP + ds.height;
			detail.frame = NSMakeRect(x, y, colW, ds.height);
			[card addSubview:detail];
		}
	}

	card.frame = NSMakeRect(0, 0, w, h);

	CALayer* layer = card.layer;
	layer.backgroundColor = ColorBg().CGColor;
	layer.cornerRadius    = radius;
	layer.borderWidth     = 1;
	layer.borderColor     = ColorBorder().CGColor;

	NSShadow* shadow = [[NSShadow alloc] init];
	shadow.shadowColor      = [NSColor colorWithWhite:0 alpha:0.45];
	shadow.shadowBlurRadius = 12;
	shadow.shadowOffset     = NSMakeSize(0, -2);   // NSShadow offsets are unflipped: down
	card.shadow = shadow;
	CGPathRef path = CGPathCreateWithRoundedRect(CGRectMake(0, 0, w, h), radius, radius, NULL);
	layer.shadowPath = path;
	CGPathRelease(path);

	return card;
}

// ---------------------------------------------------------------------------
// Panel + animation
// ---------------------------------------------------------------------------

void EnsurePanel() {
	if (g_panel) return;

	g_panel = [[NSPanel alloc]
		initWithContentRect:NSMakeRect(0, 0, 100, 100)
		          styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
		            backing:NSBackingStoreBuffered
		              defer:NO];
	g_panel.opaque = NO;
	g_panel.backgroundColor = NSColor.clearColor;
	g_panel.hasShadow = NO;                 // the card carries its own
	g_panel.level = NSStatusWindowLevel;
	g_panel.ignoresMouseEvents = YES;
	g_panel.hidesOnDeactivate = NO;
	g_panel.animationBehavior = NSWindowAnimationBehaviorNone;
	g_panel.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
	g_panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces
		| NSWindowCollectionBehaviorFullScreenAuxiliary
		| NSWindowCollectionBehaviorStationary;

	NSView* root = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 100, 100)];
	root.wantsLayer = YES;
	g_panel.contentView = root;
}

NSScreen* ScreenWithMouse() {
	NSPoint p = NSEvent.mouseLocation;
	for (NSScreen* s in NSScreen.screens)
		if (NSPointInRect(p, s.frame))
			return s;
	return NSScreen.mainScreen;
}

void ShowOnMain(const ToastContent& content, double holdS) {
	EnsurePanel();

	// Centred on the screen the user is working on, above the Dock.
	const NSRect  vf   = ScreenWithMouse().visibleFrame;
	const CGFloat maxW = std::min(MAX_WIDTH, vf.size.width - EDGE_GAP * 2);
	NSView* card = BuildCard(content, maxW);
	const NSSize cs = card.frame.size;

	// The panel is the card plus a shadow margin, with room below for the rise.
	const NSRect frame = NSMakeRect(round(NSMidX(vf) - cs.width / 2) - SHADOW,
	                                round(NSMinY(vf) + BOTTOM_GAP) - SHADOW - SLIDE,
	                                cs.width + SHADOW * 2,
	                                cs.height + SHADOW * 2 + SLIDE);
	const NSPoint rest  = NSMakePoint(SHADOW, SHADOW + SLIDE);
	const NSPoint start = NSMakePoint(SHADOW, SHADOW);

	// Still on screen (holding or fading out): swap the content in place
	// instead of fading in again. The old card takes its animations with it.
	const bool onScreen = g_panel.visible;
	[g_card removeFromSuperview];
	g_card = card;
	[g_panel setFrame:frame display:NO];
	[card setFrameOrigin:onScreen ? rest : start];
	card.alphaValue = onScreen ? 1 : 0;
	[g_panel.contentView addSubview:card];
	[g_panel orderFrontRegardless];

	const NSUInteger gen = ++g_generation;
	if (!onScreen) {
		[NSAnimationContext runAnimationGroup:^(NSAnimationContext* ctx) {
			ctx.duration = FADE_IN_S;
			ctx.timingFunction = [CAMediaTimingFunction functionWithControlPoints:0.33f :1.0f :0.68f :1.0f];  // ease-out cubic
			card.animator.alphaValue = 1;
			[card.animator setFrameOrigin:rest];
		} completionHandler:nil];
	}

	const double holdEnd = (onScreen ? 0 : FADE_IN_S) + holdS;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(holdEnd * NSEC_PER_SEC)),
		dispatch_get_main_queue(), ^{
			if (gen != g_generation) return;
			[NSAnimationContext runAnimationGroup:^(NSAnimationContext* ctx) {
				ctx.duration = FADE_OUT_S;
				ctx.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
				card.animator.alphaValue = 0;
			} completionHandler:^{
				if (gen != g_generation) return;
				[g_panel orderOut:nil];
				[g_card removeFromSuperview];
				g_card = nil;
			}];
		});
}

} // anonymous namespace

void ShowToastMessage(const std::string& message) {
	NSString* text = ToNSString(message);
	dispatch_async(dispatch_get_main_queue(), ^{
		ShowOnMain(MessageContent(text), HOLD_MSG_S);
	});
}

void ShowOpenToast(const std::string& target, bool asAdmin) {
	NSString* t = ToNSString(target);
	dispatch_async(dispatch_get_main_queue(), ^{
		ShowOnMain(OpenContent(t, asAdmin), HOLD_OPEN_S);
	});
}
