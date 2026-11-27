#include "ss/common.h"
#include <cstdio>

namespace ss {

std::string W2U(const std::wstring& w) {
    if (w.empty()) return {};
    int n = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring U2W(const std::string& s) {
    if (s.empty()) return {};
    int n = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

static bool IsSpaceA(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && IsSpaceA(s[b])) ++b;
    while (e > b && IsSpaceA(s[e - 1])) --e;
    return s.substr(b, e - b);
}

std::wstring Trim(const std::wstring& s) {
    size_t b = 0, e = s.size();
    auto sp = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; };
    while (b < e && sp(s[b])) ++b;
    while (e > b && sp(s[e - 1])) --e;
    return s.substr(b, e - b);
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

bool EqualsIgnoreCaseAscii(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

std::wstring ExeDir() {
    wchar_t buf[1024] = {};
    DWORD n = ::GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    if (n == 0) return L".\\";
    std::wstring p(buf, n);
    size_t pos = p.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? std::wstring(L".\\") : p.substr(0, pos + 1);
}

std::wstring JoinPath(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) return name;
    wchar_t last = dir[dir.size() - 1];
    if (last == L'\\' || last == L'/') return dir + name;
    return dir + L"\\" + name;
}

std::wstring TempDir() {
    wchar_t buf[MAX_PATH + 1] = {};
    DWORD n = ::GetTempPathW(MAX_PATH, buf);
    if (n == 0) return L".\\";
    return std::wstring(buf, n);
}

i64 QpcNow100ns() {
    static const LARGE_INTEGER freq = [] {
        LARGE_INTEGER f{};
        ::QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER c{};
    ::QueryPerformanceCounter(&c);
    if (freq.QuadPart <= 0) return 0;
    // 拆分整数/余数，避免 c * 10^7 在长开机时间下溢出
    const i64 sec = c.QuadPart / freq.QuadPart;
    const i64 rem = c.QuadPart % freq.QuadPart;
    return sec * 10000000LL + (rem * 10000000LL) / freq.QuadPart;
}

std::string FormatHr(HRESULT hr) {
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "0x%08X", (unsigned)hr);
    return buf;
}

std::string FormatWin32(DWORD err) {
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "win32=%lu", (unsigned long)err);
    return buf;
}

}  // namespace ss
