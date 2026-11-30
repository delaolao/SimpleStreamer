#include "ss/log.h"

#include <cstdarg>
#include <cstdio>

namespace ss {

namespace {
constexpr u64 kMaxLogBytes = 5ull * 1024ull * 1024ull;  // 5 MB 滚动上限
}

std::string Redact(const std::string& line, const std::vector<std::string>& secrets) {
    std::string out = line;
    for (const auto& s : secrets) {
        if (s.empty()) continue;
        std::string mask = (s.size() <= 4) ? std::string("***")
                                           : s.substr(0, 2) + "***" + s.substr(s.size() - 2);
        size_t pos = 0;
        while ((pos = out.find(s, pos)) != std::string::npos) {
            out.replace(pos, s.size(), mask);
            pos += mask.size();
        }
    }
    return out;
}

Logger& Logger::Get() {
    static Logger inst;
    return inst;
}

Logger::~Logger() { CloseLocked(); }

bool Logger::Init(const std::wstring& dir, LogLevel level) {
    std::lock_guard<std::mutex> lk(m_mu);
    CloseLocked();
    m_dir = dir;
    m_path = JoinPath(dir, L"app.log");
    m_level = level;
    return OpenLocked();
}

bool Logger::OpenLocked() {
    m_file = ::CreateFileW(m_path.c_str(), FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (m_file == INVALID_HANDLE_VALUE) {
        m_bytes = 0;
        return false;
    }
    LARGE_INTEGER sz{};
    m_bytes = ::GetFileSizeEx(m_file, &sz) ? (u64)sz.QuadPart : 0;
    return true;
}

void Logger::CloseLocked() {
    if (m_file != INVALID_HANDLE_VALUE) {
        ::CloseHandle(m_file);
        m_file = INVALID_HANDLE_VALUE;
    }
}

void Logger::Shutdown() {
    std::lock_guard<std::mutex> lk(m_mu);
    CloseLocked();
}

void Logger::RollLocked() {
    CloseLocked();
    std::wstring old = m_path + L".1";
    ::MoveFileExW(m_path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
    m_bytes = 0;
    OpenLocked();
}

void Logger::SetLevel(LogLevel lv) {
    std::lock_guard<std::mutex> lk(m_mu);
    m_level = lv;
}

// 把 URL 末尾的流名、以及显式密钥登记为敏感串。
// 生产路径必须在任何涉及 URL 的日志之前调用，否则密钥会原样落盘。
void RegisterUrlSecrets(const std::string& url, const std::string& key) {
    auto& lg = Logger::Get();
    if (!key.empty()) lg.AddSecret(key);
    if (url.empty()) return;
    std::string path = url;
    const size_t q = path.find_first_of("?#");
    if (q != std::string::npos) path.resize(q);
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos || slash + 1 >= path.size()) return;
    const std::string tail = path.substr(slash + 1);
    // "rtmp://host:1935" 这种没有流名；只登记看起来像流名的段
    if (tail.find(':') == std::string::npos && tail.find('/') == std::string::npos)
        lg.AddSecret(tail);
}

void Logger::AddSecret(const std::string& secret) {
    if (secret.empty()) return;
    std::lock_guard<std::mutex> lk(m_mu);
    for (const auto& s : m_secrets)
        if (s == secret) return;
    m_secrets.push_back(secret);
}

void Logger::ClearSecrets() {
    std::lock_guard<std::mutex> lk(m_mu);
    m_secrets.clear();
}

void Logger::Flush() {
    std::lock_guard<std::mutex> lk(m_mu);
    if (m_file != INVALID_HANDLE_VALUE) ::FlushFileBuffers(m_file);
}

void Logger::Write(LogLevel lv, const char* fmt, ...) {
    char msg[4096] = {};
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    std::lock_guard<std::mutex> lk(m_mu);
    if ((int)lv < (int)m_level) return;

    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char ts[40] = {};
    std::snprintf(ts, sizeof(ts), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

    const char lvch = (lv == LogLevel::Error) ? 'E' : (lv == LogLevel::Warn) ? 'W' : 'I';
    char prefix[96] = {};
    std::snprintf(prefix, sizeof(prefix), "%s [%c] pid=%lu tid=%lu ", ts, lvch,
                  (unsigned long)::GetCurrentProcessId(), (unsigned long)::GetCurrentThreadId());

    std::string line = prefix;
    line += msg;
    line += "\r\n";

    // 关键：脱敏在写盘之前统一执行，不依赖各处自觉（§4.8 / S12）
    if (!m_secrets.empty()) line = Redact(line, m_secrets);

    if (m_echo) {
        HANDLE he = ::GetStdHandle(STD_ERROR_HANDLE);
        if (he && he != INVALID_HANDLE_VALUE) {
            DWORD w = 0;
            ::WriteFile(he, line.data(), (DWORD)line.size(), &w, nullptr);
        }
    }

    if (m_file == INVALID_HANDLE_VALUE) return;
    if (m_bytes + line.size() > kMaxLogBytes) RollLocked();
    if (m_file == INVALID_HANDLE_VALUE) return;

    DWORD written = 0;
    if (::WriteFile(m_file, line.data(), (DWORD)line.size(), &written, nullptr))
        m_bytes += written;
}

}  // namespace ss
