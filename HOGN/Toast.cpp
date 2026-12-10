// Internal helpers and module-private state are kept in Toast.cpp.
#include "Toast.h"
#include <condition_variable>
#include <memory>
#include <Shlwapi.h>
#include <ShellScalingApi.h>

#pragma comment(lib, "Shlwapi.lib")
#pragma comment(lib, "Shcore.lib")
#pragma comment(lib, "Version.lib")

// ============================================================================
// Toast notification
// ============================================================================
// Non-blocking, layered, rounded-corner notification window. Lives on its own
// thread so it never stalls the main message loop or the global hooks.
//
// Two looks share one window:
//   * ShowToastMessage - a one-line pill for status messages.
//   * ShowOpenToast    - a card for PATH / PATH_A targets: the target's own
//                        icon, its name in large type and where it lives.
//
// The toast thread is per-monitor DPI aware, so the toast is drawn at the
// monitor's real resolution (crisp at 150% / 200%) and shows on the monitor
// under the cursor, just above the taskbar. Each trigger renders the toast
// once into a premultiplied DIB; the animation then only moves the window
// and changes its constant alpha.
//
// Calling either function from any thread replaces the displayed content and
// restarts the animation.

namespace {

namespace gp = Gdiplus;

// ---- timing ----
constexpr DWORD    FADE_IN_MS       = 200;
constexpr DWORD    HOLD_MSG_MS      = 1800;
constexpr DWORD    HOLD_OPEN_MS     = 2400;   // the card has more to read
constexpr DWORD    FADE_OUT_MS      = 320;
constexpr UINT_PTR TOAST_TIMER_ID   = 0x4001;
constexpr UINT     TOAST_WM_TRIGGER = WM_USER + 100;

// ---- geometry, in DIPs (multiplied by monitor DPI / 96) ----
constexpr float BOTTOM_GAP  = 96.0f;   // toast bottom above the work-area bottom
constexpr float EDGE_GAP    = 24.0f;   // minimum distance from the monitor sides
constexpr float SLIDE       = 10.0f;   // rises this far while fading in
constexpr float SHADOW      = 12.0f;   // transparent margin that holds the shadow
constexpr float MAX_WIDTH   = 560.0f;

constexpr float PILL_HEIGHT = 44.0f;
constexpr float PILL_PAD_X  = 22.0f;
constexpr float PILL_MIN_W  = 120.0f;
constexpr float PILL_FONT   = 15.0f;

constexpr float CARD_RADIUS = 14.0f;
constexpr float CARD_PAD_X  = 18.0f;
constexpr float CARD_PAD_Y  = 14.0f;
constexpr float CARD_MIN_W  = 300.0f;
constexpr float ICON_SIZE   = 40.0f;
constexpr float ICON_GAP    = 14.0f;
constexpr float LABEL_FONT  = 12.0f;
constexpr float TITLE_FONT  = 18.0f;
constexpr float DETAIL_FONT = 12.0f;
constexpr float LINE_GAP    = 1.0f;

// ---- colours (ARGB) ----
const gp::Color BG_COLOR     (255,  32,  32,  36);   // opaque: no blur, so no see-through
const gp::Color BORDER_COLOR ( 30, 255, 255, 255);
const gp::Color TEXT_COLOR   (255, 245, 245, 247);
const gp::Color DETAIL_COLOR (255, 152, 152, 162);
const gp::Color ACCENT_OPEN  (255, 110, 180, 255);
const gp::Color ACCENT_ADMIN (255, 255, 184,  77);

// What the caller asked for; written by any thread, read by the toast thread.
struct ToastRequest {
	bool         open  = false;   // false -> plain message
	bool         admin = false;
	std::wstring text;            // the message, or the target being opened
};

// What gets drawn; built on the toast thread.
struct ToastContent {
	bool         card = false;    // false -> one-line pill
	std::wstring label;           // small accent line above the title
	std::wstring title;
	std::wstring detail;          // muted line under the title
	gp::Color    accent;
	std::unique_ptr<gp::Bitmap> icon;
};

HWND                    g_toastHwnd = nullptr;
std::atomic<bool>       g_toastReady(false);
std::mutex              g_toastMutex;
std::condition_variable g_toastReadyCv;
ToastRequest            g_request;              // guarded by g_toastMutex

// Owned by the toast thread.
HDC     g_surfaceDc     = nullptr;
HBITMAP g_surfaceBitmap = nullptr;
HGDIOBJ g_surfaceOld    = nullptr;
SIZE    g_surfaceSize   = { 0, 0 };
POINT   g_restPos       = { 0, 0 };   // window position once fully shown
int     g_slidePx       = 0;
DWORD   g_holdMs        = HOLD_MSG_MS;
DWORD   g_startTime     = 0;
bool    g_animating     = false;

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

float MinF(float a, float b) { return a < b ? a : b; }
float MaxF(float a, float b) { return a > b ? a : b; }

std::wstring AnsiToWide(const std::string& s) {
	if (s.empty()) return L"";
	int wlen = MultiByteToWideChar(CP_ACP, 0, s.c_str(), -1, NULL, 0);
	if (wlen <= 0) return L"";
	std::wstring w(wlen, L'\0');
	MultiByteToWideChar(CP_ACP, 0, s.c_str(), -1, &w[0], wlen);
	while (!w.empty() && w.back() == L'\0') w.pop_back();
	return w;
}

bool EndsWithI(const std::wstring& s, const wchar_t* suffix) {
	size_t n = wcslen(suffix);
	return s.size() >= n && _wcsicmp(s.c_str() + s.size() - n, suffix) == 0;
}

std::wstring TrimTarget(const std::wstring& s) {
	auto junk = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'"' || c == L'\r' || c == L'\n'; };
	size_t b = 0, e = s.size();
	while (b < e && junk(s[b])) ++b;
	while (e > b && junk(s[e - 1])) --e;
	return s.substr(b, e - b);
}

// Drop trailing separators but keep the one of a drive root ("C:\").
std::wstring StripTrailingSlash(std::wstring p) {
	while (p.size() > 1 && (p.back() == L'\\' || p.back() == L'/') &&
	       !(p.size() == 3 && p[1] == L':'))
		p.pop_back();
	return p;
}

std::wstring LastComponent(const std::wstring& p) {
	size_t pos = p.find_last_of(L"\\/");
	return pos == std::wstring::npos ? p : p.substr(pos + 1);
}

std::wstring ParentDir(const std::wstring& p) {
	size_t pos = p.find_last_of(L"\\/");
	if (pos == std::wstring::npos) return L"";
	std::wstring parent = p.substr(0, pos);
	if (parent.size() == 2 && parent[1] == L':') parent += L'\\';
	return _wcsicmp(parent.c_str(), p.c_str()) == 0 ? L"" : parent;
}

// "https://..." / "mailto:..." -> true and the scheme. Drive letters ("C:")
// and shell: targets are not URLs.
bool SplitScheme(const std::wstring& t, std::wstring* scheme) {
	size_t colon = t.find(L':');
	if (colon == std::wstring::npos || colon < 2) return false;
	for (size_t i = 0; i < colon; ++i) {
		wchar_t c = t[i];
		bool letter = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
		bool other  = (c >= L'0' && c <= L'9') || c == L'+' || c == L'-' || c == L'.';
		if (!letter && !(i > 0 && other)) return false;
	}
	std::wstring s = t.substr(0, colon);
	if (_wcsicmp(s.c_str(), L"shell") == 0) return false;
	*scheme = s;
	return true;
}

// ShellExecute finds bare names ("notepad", "CMD", "devmgmt.msc") on the
// search path and in App Paths, and resolves relative paths against openTar's
// working directory, C:\ (so "%homepath%\Downloads" -> "\Users\x\Downloads"
// works). Do the same so the toast shows the real file and its icon.
std::wstring ResolveTarget(const std::wstring& t) {
	if (t.empty()) return t;
	const bool hasSep = t.find_first_of(L"\\/") != std::wstring::npos;
	if (!hasSep && t.find(L':') == std::wstring::npos) {
		wchar_t found[MAX_PATH];
		if (SearchPathW(NULL, t.c_str(), L".exe", MAX_PATH, found, NULL))
			return found;
		const std::wstring key = L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\"
		                       + t + (EndsWithI(t, L".exe") ? L"" : L".exe");
		for (HKEY root : { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE }) {
			wchar_t value[MAX_PATH * 2];
			DWORD bytes = sizeof(value);
			if (RegGetValueW(root, key.c_str(), NULL, RRF_RT_REG_SZ, NULL, value, &bytes) == ERROR_SUCCESS)
				return TrimTarget(value);
		}
		return t;
	}
	const bool rooted = t[0] == L'\\' || t[0] == L'/';
	const bool unc    = rooted && t.size() > 1 && (t[1] == L'\\' || t[1] == L'/');
	if (rooted && !unc) return L"C:" + t;
	if (hasSep && PathIsRelativeW(t.c_str())) return L"C:\\" + t;
	return t;
}

std::wstring UrlHost(const std::wstring& url) {
	size_t start = url.find(L"://");
	if (start == std::wstring::npos) return L"";
	start += 3;
	size_t end = url.find_first_of(L"/?#", start);
	std::wstring host = url.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
	size_t at = host.rfind(L'@');
	return at == std::wstring::npos ? host : host.substr(at + 1);
}

// The name Windows shows for an app ("Google Chrome" for chrome.exe).
std::wstring ExeDescription(const std::wstring& path) {
	DWORD handle = 0;
	DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
	if (!size) return L"";
	std::vector<BYTE> buf(size);
	if (!GetFileVersionInfoW(path.c_str(), 0, size, buf.data())) return L"";

	std::vector<std::pair<WORD, WORD>> langs;
	struct LangCodePage { WORD lang, codePage; } *tr = nullptr;
	UINT trBytes = 0;
	if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", (void**)&tr, &trBytes))
		for (UINT i = 0; i < trBytes / sizeof(LangCodePage); ++i)
			langs.push_back({ tr[i].lang, tr[i].codePage });
	langs.push_back({ 0x0409, 0x04B0 });
	langs.push_back({ 0x0409, 0x04E4 });

	for (const auto& lc : langs) {
		wchar_t key[64];
		swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\FileDescription", lc.first, lc.second);
		wchar_t* value = nullptr;
		UINT len = 0;
		if (VerQueryValueW(buf.data(), key, (void**)&value, &len) && value && len > 1) {
			std::wstring d = TrimTarget(value);
			if (!d.empty()) return d;
		}
	}
	return L"";
}

// ---------------------------------------------------------------------------
// Icons
// ---------------------------------------------------------------------------

// Shell icon bitmaps are 32-bpp and normally premultiplied; check rather than
// assume, and treat a bitmap with no alpha at all as opaque.
std::unique_ptr<gp::Bitmap> ToGdiplusBitmap(HBITMAP hbm) {
	BITMAP bm = {};
	if (!GetObject(hbm, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight == 0)
		return nullptr;
	const int w = bm.bmWidth, h = abs(bm.bmHeight);

	std::vector<DWORD> px((size_t)w * h);
	BITMAPINFO bi = {};
	bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
	bi.bmiHeader.biWidth       = w;
	bi.bmiHeader.biHeight      = -h;
	bi.bmiHeader.biPlanes      = 1;
	bi.bmiHeader.biBitCount    = 32;
	bi.bmiHeader.biCompression = BI_RGB;
	HDC dc = GetDC(NULL);
	int rows = GetDIBits(dc, hbm, 0, h, px.data(), &bi, DIB_RGB_COLORS);
	ReleaseDC(NULL, dc);
	if (rows != h) return nullptr;

	bool anyAlpha = false, straight = false;
	for (DWORD c : px) {
		DWORD a = c >> 24;
		if (a) anyAlpha = true;
		if (((c >> 16) & 0xFF) > a || ((c >> 8) & 0xFF) > a || (c & 0xFF) > a)
			straight = true;
	}
	if (!anyAlpha) {
		for (DWORD& c : px) c |= 0xFF000000;
		straight = false;
	}

	const gp::PixelFormat fmt = straight ? PixelFormat32bppARGB : PixelFormat32bppPARGB;
	auto bmp = std::make_unique<gp::Bitmap>(w, h, fmt);
	if (bmp->GetLastStatus() != gp::Ok) return nullptr;
	gp::Rect rect(0, 0, w, h);
	gp::BitmapData data;
	if (bmp->LockBits(&rect, gp::ImageLockModeWrite, fmt, &data) != gp::Ok) return nullptr;
	for (int y = 0; y < h; ++y)
		memcpy((BYTE*)data.Scan0 + (size_t)y * data.Stride, &px[(size_t)y * w], (size_t)w * 4);
	bmp->UnlockBits(&data);
	return bmp;
}

std::unique_ptr<gp::Bitmap> ShellItemIcon(IShellItem* item, int px) {
	CComPtr<IShellItemImageFactory> factory;
	if (FAILED(item->QueryInterface(IID_PPV_ARGS(&factory)))) return nullptr;
	HBITMAP hbm = nullptr;
	SIZE size = { px, px };
	if (FAILED(factory->GetImage(size, SIIGBF_ICONONLY, &hbm)) || !hbm) return nullptr;
	auto bmp = ToGdiplusBitmap(hbm);
	DeleteObject(hbm);
	return bmp;
}

std::unique_ptr<gp::Bitmap> PathIcon(const std::wstring& path, int px) {
	CComPtr<IShellItem> item;
	if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item))))
		return nullptr;
	return ShellItemIcon(item, px);
}

// Icon of the app that handles a URL scheme (the default browser for https).
std::unique_ptr<gp::Bitmap> SchemeHandlerIcon(const std::wstring& scheme, int px) {
	wchar_t exe[MAX_PATH * 2];
	DWORD len = ARRAYSIZE(exe);
	if (FAILED(AssocQueryStringW(ASSOCF_IS_PROTOCOL, ASSOCSTR_EXECUTABLE,
	                             scheme.c_str(), NULL, exe, &len)))
		return nullptr;
	return PathIcon(exe, px);
}

// ---------------------------------------------------------------------------
// Content
// ---------------------------------------------------------------------------

ToastContent MessageContent(const std::wstring& text) {
	ToastContent c;
	c.title = text;
	return c;
}

// Work out what a PATH target is: its name (title), where it lives (detail)
// and its icon. Runs on the toast thread, so slow shell lookups never touch
// the caller.
ToastContent OpenContent(const std::wstring& raw, bool admin, int iconPx) {
	ToastContent c;
	c.card   = true;
	c.label  = admin ? L"Opening as administrator" : L"Opening";
	c.accent = admin ? ACCENT_ADMIN : ACCENT_OPEN;

	std::wstring t = TrimTarget(raw);
	std::wstring scheme;
	if (SplitScheme(t, &scheme)) {
		std::wstring host = UrlHost(t);
		c.title  = host.empty() ? t : host;
		c.detail = (c.title == t) ? L"" : t;
		c.icon   = SchemeHandlerIcon(scheme, iconPx);
		return c;
	}

	t = StripTrailingSlash(ResolveTarget(t));
	CComPtr<IShellItem> item;
	if (SUCCEEDED(SHCreateItemFromParsingName(t.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
		SFGAOF attrs = 0;
		item->GetAttributes(SFGAO_FOLDER | SFGAO_STREAM | SFGAO_FILESYSTEM | SFGAO_LINK, &attrs);
		const bool fileSystem = (attrs & SFGAO_FILESYSTEM) != 0;
		const bool folder     = (attrs & SFGAO_FOLDER) && !(attrs & SFGAO_STREAM);  // .zip is both

		std::wstring display;
		PWSTR name = nullptr;
		if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &name)) && name) {
			display = name;
			CoTaskMemFree(name);
		}

		if (!fileSystem) {                       // SHELL:RecycleBinFolder and friends
			c.title  = display;
			c.detail = t;
		} else if (folder) {                     // "Desktop", "Local Disk (C:)", "etc"
			c.title  = display.empty() ? LastComponent(t) : display;
			c.detail = ParentDir(t);
		} else {
			std::wstring description = EndsWithI(t, L".exe") ? ExeDescription(t) : L"";
			if (!description.empty()) {          // "Google Chrome" + full path to the exe
				c.title  = description;
				c.detail = t;
			} else {
				c.title  = (attrs & SFGAO_LINK) && !display.empty() ? display : LastComponent(t);
				c.detail = ParentDir(t);
			}
		}
		c.icon = ShellItemIcon(item, iconPx);
	} else {                                     // not there (yet); show what we were given
		c.title  = LastComponent(t);
		c.detail = ParentDir(t);
	}

	if (c.title.empty()) {
		c.title = t;
		c.detail.clear();
	}
	return c;
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

bool HasCjk(const std::wstring& s) {
	for (wchar_t c : s)
		if (c >= 0x2E80) return true;
	return false;
}

// GDI+ knows four styles per family, so Segoe UI's semibold is a family of
// its own. Text with CJK characters gets YaHei UI so it never falls back to
// a mismatched face.
std::unique_ptr<gp::Font> MakeFont(const std::wstring& text, float px, bool strong) {
	const bool cjk = HasCjk(text);
	const wchar_t* family = cjk ? L"Microsoft YaHei UI" : (strong ? L"Segoe UI Semibold" : L"Segoe UI");
	const INT style = (cjk && strong) ? gp::FontStyleBold : gp::FontStyleRegular;
	auto font = std::make_unique<gp::Font>(family, px, style, gp::UnitPixel);
	if (!font->IsAvailable())
		font = std::make_unique<gp::Font>(L"Segoe UI", px, style, gp::UnitPixel);
	return font;
}

void SetupFormat(gp::StringFormat& f, gp::StringTrimming trimming, bool center) {
	f.SetFormatFlags(gp::StringFormatFlagsNoWrap);
	f.SetTrimming(trimming);
	f.SetAlignment(center ? gp::StringAlignmentCenter : gp::StringAlignmentNear);
	f.SetLineAlignment(center ? gp::StringAlignmentCenter : gp::StringAlignmentNear);
}

float TextWidth(gp::Graphics& g, const std::wstring& s, const gp::Font& f, const gp::StringFormat& fmt) {
	if (s.empty()) return 0.0f;
	gp::RectF box;
	g.MeasureString(s.c_str(), (INT)s.size(), &f, gp::PointF(0, 0), &fmt, &box);
	return box.Width;
}

void AddRoundRect(gp::GraphicsPath& path, float x, float y, float w, float h, float r) {
	r = MinF(r, MinF(w, h) / 2.0f);
	const float d = r * 2.0f;
	path.AddArc(x,         y,         d, d, 180.0f, 90.0f);
	path.AddArc(x + w - d, y,         d, d, 270.0f, 90.0f);
	path.AddArc(x + w - d, y + h - d, d, d,   0.0f, 90.0f);
	path.AddArc(x,         y + h - d, d, d,  90.0f, 90.0f);
	path.CloseFigure();
}

void ReleaseSurface() {
	if (!g_surfaceDc) return;
	SelectObject(g_surfaceDc, g_surfaceOld);
	DeleteObject(g_surfaceBitmap);
	DeleteDC(g_surfaceDc);
	g_surfaceDc = nullptr;
	g_surfaceBitmap = nullptr;
	g_surfaceOld = nullptr;
}

// Lay out and draw `c` into a new premultiplied surface (the card plus a
// transparent shadow margin). `s` is the DPI scale. Returns the margin, or
// -1 on failure.
int BuildSurface(const ToastContent& c, float s, float maxCardW) {
	const float pad      = c.card ? CARD_PAD_X * s : PILL_PAD_X * s;
	const float iconSide = c.icon ? (float)c.icon->GetWidth() : 0.0f;

	auto labelFont  = MakeFont(c.label,  LABEL_FONT * s,  true);
	auto titleFont  = MakeFont(c.title,  (c.card ? TITLE_FONT : PILL_FONT) * s, c.card);
	auto detailFont = MakeFont(c.detail, DETAIL_FONT * s, false);

	gp::StringFormat fmtEnd, fmtPath, fmtCenter;
	SetupFormat(fmtEnd,    gp::StringTrimmingEllipsisCharacter, false);
	SetupFormat(fmtPath,   gp::StringTrimmingEllipsisPath,      false);
	SetupFormat(fmtCenter, gp::StringTrimmingEllipsisCharacter, true);

	// ---- measure ----
	float cardW, cardH, radius, labelH = 0, titleH = 0, detailH = 0, blockH = 0;
	{
		gp::Bitmap probe(1, 1, PixelFormat32bppPARGB);
		gp::Graphics mg(&probe);
		mg.SetTextRenderingHint(gp::TextRenderingHintAntiAliasGridFit);
		if (c.card) {
			labelH  = c.label.empty()  ? 0 : labelFont->GetHeight(&mg);
			titleH  = titleFont->GetHeight(&mg);
			detailH = c.detail.empty() ? 0 : detailFont->GetHeight(&mg);
			blockH  = labelH + titleH + detailH
			        + (labelH  > 0 ? LINE_GAP * s : 0)
			        + (detailH > 0 ? LINE_GAP * s : 0);
			float textW = MaxF(TextWidth(mg, c.label, *labelFont, fmtEnd),
			              MaxF(TextWidth(mg, c.title, *titleFont, fmtEnd),
			                   TextWidth(mg, c.detail, *detailFont, fmtPath)));
			float iconCol = c.icon ? iconSide + ICON_GAP * s : 0.0f;
			cardW  = pad * 2 + iconCol + textW + 2 * s;
			cardW  = MinF(MaxF(cardW, CARD_MIN_W * s), maxCardW);
			cardH  = MaxF(blockH, iconSide) + CARD_PAD_Y * s * 2;
			radius = CARD_RADIUS * s;
		} else {
			float textW = TextWidth(mg, c.title, *titleFont, fmtCenter);
			cardW  = MinF(MaxF(textW + pad * 2 + 2 * s, PILL_MIN_W * s), maxCardW);
			cardH  = PILL_HEIGHT * s;
			radius = cardH / 2;
		}
	}
	cardW = floorf(cardW);
	cardH = floorf(cardH);

	const int margin = (int)ceilf(SHADOW * s);
	const int W = (int)cardW + margin * 2;
	const int H = (int)cardH + margin * 2;

	// ---- surface ----
	BITMAPINFO bmi = {};
	bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth       = W;
	bmi.bmiHeader.biHeight      = -H;   // top-down, so row 0 is the top
	bmi.bmiHeader.biPlanes      = 1;
	bmi.bmiHeader.biBitCount    = 32;
	bmi.bmiHeader.biCompression = BI_RGB;
	void* bits = nullptr;
	HBITMAP bitmap = CreateDIBSection(NULL, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
	if (!bitmap || !bits) {
		if (bitmap) DeleteObject(bitmap);
		return -1;
	}
	memset(bits, 0, (size_t)W * H * 4);

	// ---- draw (straight into the DIB, already premultiplied) ----
	{
		gp::Bitmap canvas(W, H, W * 4, PixelFormat32bppPARGB, (BYTE*)bits);
		gp::Graphics g(&canvas);
		g.SetSmoothingMode(gp::SmoothingModeAntiAlias);
		g.SetTextRenderingHint(gp::TextRenderingHintAntiAliasGridFit);
		g.SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);

		const float x0 = (float)margin, y0 = (float)margin;

		// Soft shadow: stacked, slightly offset rounded rects.
		const int   steps = (int)MaxF(1.0f, roundf(10.0f * s));
		const float drop  = 2.0f * s;
		const BYTE  stepA = (BYTE)MaxF(1.0f, roundf(56.0f / steps));
		gp::SolidBrush shadowBrush(gp::Color(stepA, 0, 0, 0));
		for (int i = steps; i >= 1; --i) {
			gp::GraphicsPath sp;
			AddRoundRect(sp, x0 - i, y0 - i + drop, cardW + 2.0f * i, cardH + 2.0f * i, radius + i);
			g.FillPath(&shadowBrush, &sp);
		}

		gp::GraphicsPath body;
		AddRoundRect(body, x0, y0, cardW, cardH, radius);
		gp::SolidBrush bgBrush(BG_COLOR);
		g.FillPath(&bgBrush, &body);

		gp::GraphicsPath edge;
		AddRoundRect(edge, x0 + 0.5f, y0 + 0.5f, cardW - 1.0f, cardH - 1.0f, radius - 0.5f);
		gp::Pen borderPen(BORDER_COLOR, 1.0f);
		g.DrawPath(&borderPen, &edge);

		gp::SolidBrush textBrush(TEXT_COLOR);
		if (!c.card) {
			gp::RectF r(x0 + pad, y0, cardW - pad * 2, cardH);
			g.DrawString(c.title.c_str(), -1, titleFont.get(), r, &fmtCenter, &textBrush);
		} else {
			float x = x0 + pad;
			if (c.icon) {
				float iy = floorf(y0 + (cardH - iconSide) / 2);
				g.DrawImage(c.icon.get(), gp::RectF(floorf(x), iy, iconSide, iconSide));
				x += iconSide + ICON_GAP * s;
			}
			const float textW = x0 + cardW - pad - x;
			float y = floorf(y0 + (cardH - blockH) / 2);
			if (labelH > 0) {
				gp::SolidBrush accentBrush(c.accent);
				g.DrawString(c.label.c_str(), -1, labelFont.get(),
				             gp::RectF(x, y, textW, labelH), &fmtEnd, &accentBrush);
				y = floorf(y + labelH + LINE_GAP * s);
			}
			g.DrawString(c.title.c_str(), -1, titleFont.get(),
			             gp::RectF(x, y, textW, titleH), &fmtEnd, &textBrush);
			y = floorf(y + titleH + LINE_GAP * s);
			if (detailH > 0) {
				gp::SolidBrush detailBrush(DETAIL_COLOR);
				g.DrawString(c.detail.c_str(), -1, detailFont.get(),
				             gp::RectF(x, y, textW, detailH), &fmtPath, &detailBrush);
			}
		}
	}

	ReleaseSurface();
	g_surfaceDc     = CreateCompatibleDC(NULL);
	g_surfaceBitmap = bitmap;
	g_surfaceOld    = SelectObject(g_surfaceDc, bitmap);
	g_surfaceSize   = { W, H };
	return margin;
}

// ---------------------------------------------------------------------------
// Window + animation
// ---------------------------------------------------------------------------

// Push the frame for the current time. Returns false once the toast is done.
bool ApplyFrame(HWND hwnd) {
	const DWORD t = GetTickCount() - g_startTime;
	float alpha, rise;
	if (t < FADE_IN_MS) {
		float p = (float)t / FADE_IN_MS;
		float e = 1.0f - (1.0f - p) * (1.0f - p) * (1.0f - p);   // ease-out cubic
		alpha = e;
		rise  = 1.0f - e;
	} else if (t < FADE_IN_MS + g_holdMs) {
		alpha = 1.0f;
		rise  = 0.0f;
	} else if (t < FADE_IN_MS + g_holdMs + FADE_OUT_MS) {
		float p = (float)(t - FADE_IN_MS - g_holdMs) / FADE_OUT_MS;
		alpha = 1.0f - p * p * (3.0f - 2.0f * p);                  // smoothstep
		rise  = 0.0f;
	} else {
		return false;
	}

	POINT dst = { g_restPos.x, g_restPos.y + (LONG)lroundf(rise * g_slidePx) };
	POINT src = { 0, 0 };
	BLENDFUNCTION blend = { AC_SRC_OVER, 0, (BYTE)lroundf(alpha * 255.0f), AC_SRC_ALPHA };
	UpdateLayeredWindow(hwnd, NULL, &dst, &g_surfaceSize, g_surfaceDc, &src, 0, &blend, ULW_ALPHA);
	return true;
}

void OnTrigger(HWND hwnd) {
	ToastRequest req;
	{
		std::lock_guard<std::mutex> lock(g_toastMutex);
		req = g_request;
	}

	// Show on the monitor the user is working on, at that monitor's DPI.
	POINT cursor = { 0, 0 };
	GetCursorPos(&cursor);
	HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
	MONITORINFO mi = { sizeof(mi) };
	GetMonitorInfo(monitor, &mi);
	UINT dpiX = 96, dpiY = 96;
	if (FAILED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) || dpiX == 0)
		dpiX = 96;
	const float s = dpiX / 96.0f;
	const RECT& work = mi.rcWork;
	const float maxCardW = MinF(MAX_WIDTH * s, (float)(work.right - work.left) - EDGE_GAP * s * 2);

	ToastContent content = req.open
		? OpenContent(req.text, req.admin, (int)lroundf(ICON_SIZE * s))
		: MessageContent(req.text);

	const int margin = BuildSurface(content, s, maxCardW);
	if (margin < 0) return;

	const int cardW = g_surfaceSize.cx - margin * 2;
	const int cardH = g_surfaceSize.cy - margin * 2;
	g_restPos.x = work.left + ((work.right - work.left) - cardW) / 2 - margin;
	g_restPos.y = work.bottom - (LONG)lroundf(BOTTOM_GAP * s) - cardH - margin;
	g_slidePx   = (int)lroundf(SLIDE * s);
	g_holdMs    = req.open ? HOLD_OPEN_MS : HOLD_MSG_MS;

	// Already on screen: swap the content in place instead of fading in again.
	g_startTime = GetTickCount() - (g_animating ? FADE_IN_MS : 0);
	g_animating = true;
	ApplyFrame(hwnd);
	ShowWindow(hwnd, SW_SHOWNOACTIVATE);
	KillTimer(hwnd, TOAST_TIMER_ID);
	SetTimer(hwnd, TOAST_TIMER_ID, 15, NULL);
}

LRESULT CALLBACK ToastWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	switch (msg) {
	case TOAST_WM_TRIGGER:
		OnTrigger(hwnd);
		return 0;
	case WM_TIMER:
		if (wParam == TOAST_TIMER_ID && !ApplyFrame(hwnd)) {
			KillTimer(hwnd, TOAST_TIMER_ID);
			ShowWindow(hwnd, SW_HIDE);
			g_animating = false;
		}
		return 0;
	case WM_DPICHANGED:   // size and position are recomputed on every trigger
	case WM_CLOSE:
		return 0;
	}
	return DefWindowProc(hwnd, msg, wParam, lParam);
}

void ToastThreadProc() {
	// Windows created on this thread get real pixels instead of being
	// bitmap-stretched (blurry) on high-DPI monitors.
	if (!SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
		SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE);
	// Shell item / icon lookups need COM.
	CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

	HINSTANCE hInstance = GetModuleHandle(NULL);
	const TCHAR* className = _T("HOGNToastClass");

	WNDCLASS wc = { 0 };
	wc.lpfnWndProc = ToastWndProc;
	wc.hInstance = hInstance;
	wc.hbrBackground = NULL;
	wc.lpszClassName = className;
	wc.hCursor = LoadCursor(NULL, IDC_ARROW);
	RegisterClass(&wc);

	g_toastHwnd = CreateWindowEx(
		WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
		className,
		_T("HOGN Toast"),
		WS_POPUP,
		0, 0, 1, 1,
		NULL, NULL, hInstance, NULL);

	{
		std::lock_guard<std::mutex> lk(g_toastMutex);
		g_toastReady = true;
	}
	g_toastReadyCv.notify_all();

	if (!g_toastHwnd)
		return;

	// The first shell-item / icon / version-info lookup and the first use of
	// each font cost a few hundred ms; pay that now, off screen, so the first
	// real toast shows as fast as later ones. A trigger posted meanwhile just
	// waits in the queue.
	{
		wchar_t explorer[MAX_PATH];
		GetWindowsDirectoryW(explorer, MAX_PATH);
		wcscat_s(explorer, L"\\explorer.exe");
		ToastContent warm = OpenContent(explorer, false, (int)ICON_SIZE);
		warm.title += L" 打开";   // CJK, so YaHei UI gets loaded too
		BuildSurface(warm, 1.0f, MAX_WIDTH);
		BuildSurface(MessageContent(L"HOGN"), 1.0f, MAX_WIDTH);
		ReleaseSurface();
	}

	MSG msg;
	while (GetMessage(&msg, NULL, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessage(&msg);
	}
}

void EnsureToastThread() {
	static std::once_flag toastInitFlag;
	std::call_once(toastInitFlag, []() {
		std::thread(ToastThreadProc).detach();
		std::unique_lock<std::mutex> lk(g_toastMutex);
		g_toastReadyCv.wait_for(lk, std::chrono::seconds(1),
			[]() { return g_toastReady.load(); });
	});
}

void PostToast(const ToastRequest& req) {
	EnsureToastThread();

	{
		std::lock_guard<std::mutex> lock(g_toastMutex);
		g_request = req;
	}

	HWND h = g_toastHwnd;
	if (h)
		PostMessage(h, TOAST_WM_TRIGGER, 0, 0);
}

} // anonymous namespace

void InitToast() {
	EnsureToastThread();
}

void ShowToastMessage(const std::string& message) {
	ToastRequest req;
	req.text = AnsiToWide(message);
	PostToast(req);
}

void ShowOpenToast(const std::string& target, bool asAdmin) {
	ToastRequest req;
	req.open  = true;
	req.admin = asAdmin;
	req.text  = AnsiToWide(target);
	PostToast(req);
}
