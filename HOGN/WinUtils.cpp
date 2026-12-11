#include "WinUtils.h"
#include "Globals.h"

double getzoom() {
	HWND hd = GetDesktopWindow();
	int zoom = GetDpiForWindow(hd);
	switch (zoom) {
	case 96:  return 1.0;
	case 120: return 1.25;
	case 144: return 1.5;
	case 192: return 2.0;
	default:  return 1.0;
	}
}

HMODULE GetCurrentModule() {
	HMODULE hModule = NULL;
	GetModuleHandleEx(
		GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
		(LPCTSTR)GetCurrentModule,
		&hModule);
	return hModule;
}

void DrawTextWithLineSpacing(HDC hdc, const TCHAR* text, int /*count*/, RECT* rect, UINT /*format*/, int lineSpacing) {
	HBRUSH hBackgroundBrush = CreateSolidBrush(RGB(0, 0, 0));
	HBRUSH hForegroundBrush = CreateSolidBrush(RGB(255, 255, 255));
	HBRUSH hNullBrush = CreateSolidBrush(RGB(255, 255, 255));

	TEXTMETRIC tm;
	GetTextMetrics(hdc, &tm);

	TCHAR* textCopy = _tcsdup(text);
	TCHAR* context = NULL;
	TCHAR* line = _tcstok_s(textCopy, _T("\n"), &context);
	int y = rect->top;

	while (line) {
		int lineLength = (int)_tcslen(line);
		RECT lineRect = { rect->left, y, rect->left + lineLength * tm.tmAveCharWidth, y + tm.tmHeight };

		for (int i = 0; i < lineLength; i++) {
			TCHAR c = line[i];
			if (c == 'a') {
				SelectObject(hdc, hBackgroundBrush);
				SetBkColor(hdc, RGB(0, 0, 0));
				SetTextColor(hdc, RGB(0, 0, 0));
			} else {
				SelectObject(hdc, hForegroundBrush);
				SetBkColor(hdc, RGB(255, 255, 255));
				SetTextColor(hdc, RGB(255, 255, 255));
			}
			RECT charRect = { lineRect.left + i * tm.tmAveCharWidth, lineRect.top, lineRect.left + (i + 1) * tm.tmAveCharWidth, lineRect.bottom };
			HBRUSH hOldBrush2 = (HBRUSH)SelectObject(hdc, hNullBrush);
			Rectangle(hdc, charRect.left, charRect.top, charRect.right, charRect.bottom);
			SelectObject(hdc, hOldBrush2);
			ExtTextOut(hdc, charRect.left, charRect.top, ETO_CLIPPED | ETO_OPAQUE, &charRect, &c, 1, NULL);
		}

		y += tm.tmHeight + lineSpacing;
		line = _tcstok_s(NULL, _T("\n"), &context);
	}

	free(textCopy);
	DeleteObject(hBackgroundBrush);
	DeleteObject(hForegroundBrush);
	DeleteObject(hNullBrush);
}

bool isActiveWindowExplorer() {
	const int maxLength = 256;
	char className[maxLength];
	HWND activeWindow = GetForegroundWindow();
	GetClassName(activeWindow, className, maxLength);
	std::string wClassName(className);
	return wClassName == "CabinetWClass" || wClassName == "ExploreWClass";
}

// True when the foreground window matches a "DISABLE APP:" rule. A rule
// matches the process exe name (e.g. Photoshop.exe) or the window class,
// case-insensitively; a trailing `*` makes it a prefix match.
bool isActiveAppDisabled() {
	if (g_disabledApps.empty())
		return false;
	HWND hwnd = GetForegroundWindow();
	if (!hwnd)
		return false;

	std::string exe, cls;
	char className[256] = { 0 };
	GetClassNameA(hwnd, className, 256);
	cls = className;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
		char path[MAX_PATH] = { 0 };
		DWORD len = MAX_PATH;
		if (QueryFullProcessImageNameA(h, 0, path, &len)) {
			exe = path;
			size_t slash = exe.find_last_of("\\/");
			if (slash != std::string::npos)
				exe = exe.substr(slash + 1);
		}
		CloseHandle(h);
	}

	auto lower = [](std::string s) {
		for (char& c : s) c = (char)tolower((unsigned char)c);
		return s;
	};
	exe = lower(exe);
	cls = lower(cls);
	for (const std::string& raw : g_disabledApps) {
		std::string rule = lower(raw);
		bool prefix = rule.back() == '*';
		if (prefix) rule.pop_back();
		if (rule.empty()) continue;
		for (const std::string* name : { &exe, &cls }) {
			if (prefix ? name->compare(0, rule.size(), rule) == 0 : *name == rule)
				return true;
		}
	}
	return false;
}
