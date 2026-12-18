#pragma once

// ============================================================================
// Options written after CMD:RECORD / CMD:ACTION in the config. Shared by the
// Windows and macOS builds (header-only, standard library only).
//
//   JFMR CMD:RECORD IGNORE:ON          record: don't keep the time the cursor sits still
//   JFMP CMD:ACTION SPEED:2 TIMES:5    play: twice as fast, five times
//
// Without options: IGNORE:OFF, SPEED:1, TIMES:1. Keys and values are
// case-insensitive; a `//` starts a trailing comment.
// ============================================================================

#include <string>
#include <vector>
#include <sstream>
#include <cctype>
#include <cstdlib>

struct MacroOptions {
	bool ignoreSamePoint = false;  // IGNORE:ON|OFF
	double speed = 1.0;            // SPEED:<multiplier>, 0.1 .. 100
	int times = 1;                 // TIMES:<count>, at least 1
};

// Splits "ACTION SPEED:2 TIMES:5" into the command name ("ACTION") and its
// option tokens ("SPEED:2", "TIMES:5"), upper-cased.
inline std::string SplitCommandOptions(const std::string& command, std::vector<std::string>& options) {
	options.clear();
	std::istringstream in(command);
	std::string name, token;
	in >> name;
	while (in >> token) {
		if (token.compare(0, 2, "//") == 0)
			break;
		for (char& c : token)
			c = (char)std::toupper((unsigned char)c);
		options.push_back(token);
	}
	return name;
}

// Applies `options` to `out`. Tokens that aren't a valid option are appended
// to `rejected` so the caller can report them.
inline void ParseMacroOptions(const std::vector<std::string>& options, MacroOptions& out,
                              std::vector<std::string>& rejected) {
	for (const std::string& opt : options) {
		size_t colon = opt.find(':');
		std::string key = opt.substr(0, colon);
		std::string value = colon == std::string::npos ? "" : opt.substr(colon + 1);
		const char* v = value.c_str();
		char* end = nullptr;
		if (key == "IGNORE" && (value == "ON" || value == "YES" || value == "TRUE" || value == "1")) {
			out.ignoreSamePoint = true;
		} else if (key == "IGNORE" && (value == "OFF" || value == "NO" || value == "FALSE" || value == "0")) {
			out.ignoreSamePoint = false;
		} else if (key == "SPEED" && !value.empty()) {
			double s = std::strtod(v, &end);
			if (*end != '\0' || !(s > 0)) { rejected.push_back(opt); continue; }
			out.speed = s < 0.1 ? 0.1 : (s > 100 ? 100 : s);
		} else if (key == "TIMES" && !value.empty()) {
			long n = std::strtol(v, &end, 10);
			if (*end != '\0' || n < 1) { rejected.push_back(opt); continue; }
			out.times = n > 1000000 ? 1000000 : (int)n;
		} else {
			rejected.push_back(opt);
		}
	}
}
