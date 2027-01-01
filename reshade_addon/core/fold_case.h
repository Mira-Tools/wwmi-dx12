#pragma once

// The engine's (util.cpp), which remembers what the CRT said: towlower looks the locale up for every character, and
// that was a twentieth of a load of many Mods.
wchar_t lower_past_ascii(wchar_t c);

inline wchar_t LowerCase(wchar_t c)
{
    if (c < 0x80) return c >= L'A' && c <= L'Z' ? (wchar_t)(c + 32) : c;
    return lower_past_ascii(c);
}
