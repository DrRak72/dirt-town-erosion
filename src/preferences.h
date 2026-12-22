#pragma once
#include <windows.h>
#include <modloader.h>
#include <charconv>
#include <cmath>
#include <string>

namespace prefs {
inline std::string text(const MLApi* api, const char* mod, const char* key, const char* fallback) {
    if (!api || !api->Setting) return fallback;
    char buf[512]{};
    int n = api->Setting(mod,key,buf,sizeof buf);
    return n > 0 && n < int(sizeof buf) && n == int(strlen(buf)) ? buf : fallback;
}

inline double number(const MLApi* api, const char* mod, const char* key, double fallback,
                     double low, double high) {
    auto value = text(api,mod,key,"");
    double n{};
    const char* end = value.data() + value.size();
    auto result = std::from_chars(value.data(),end,n);
    return result.ec == std::errc{} && result.ptr == end && std::isfinite(n) &&
           n >= low && n <= high ? n : fallback;
}

inline bool flag(const MLApi* api, const char* mod, const char* key, bool fallback) {
    auto value = text(api,mod,key,"");
    if (value == "true" || value == "1") return true;
    if (value == "false" || value == "0") return false;
    return fallback;
}

// The menu owns this process-local atom until the closing key is released.
inline constexpr wchar_t menuAtom[] = L"RakModSettings.CaptureEscape.v1";
inline bool menuCapturesEscape() { return FindAtomW(menuAtom) != 0; }
}  // namespace prefs
