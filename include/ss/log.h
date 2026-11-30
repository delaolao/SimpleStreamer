#pragma once
// 日志（§4.8）：滚动 5 MB、保留 1 份、密钥强制脱敏、线程安全
#include "ss/common.h"
#include <mutex>

namespace ss {

enum class LogLevel { Info = 0, Warn = 1, Error = 2 };

// 纯函数，便于 L0 单测：把 secrets 中出现的子串替换为 "前2***后2"
std::string Redact(const std::string& line, const std::vector<std::string>& secrets);

class Logger {
public:
    static Logger& Get();

    bool Init(const std::wstring& dir, LogLevel level);
    void Shutdown();

    void SetLevel(LogLevel lv);
    LogLevel Level() const { return m_level; }

    // 注册/清除需要脱敏的密钥（UTF-8）。重复注册同一密钥无副作用。
    void AddSecret(const std::string& secret);

    void ClearSecrets();

    // printf 风格（UTF-8 输入）
    void Write(LogLevel lv, const char* fmt, ...);

    void SetEcho(bool on) { m_echo = on; }
    void Flush();

    // 测试用：当前日志文件路径与大小
    const std::wstring& Path() const { return m_path; }
    u64 Bytes() const { return m_bytes; }

private:
    Logger() = default;
    ~Logger();
    bool OpenLocked();
    void CloseLocked();
    void RollLocked();

    std::mutex m_mu;
    std::wstring m_dir;
    std::wstring m_path;
    HANDLE m_file = INVALID_HANDLE_VALUE;
    u64 m_bytes = 0;
    LogLevel m_level = LogLevel::Info;
    bool m_echo = false;
    std::vector<std::string> m_secrets;
};

// 生产路径入口调用：把 URL 流名与密钥登记为敏感串（日志自动打码）
void RegisterUrlSecrets(const std::string& url, const std::string& key);

}  // namespace ss

#define SS_LOG_INFO(...)  ::ss::Logger::Get().Write(::ss::LogLevel::Info, __VA_ARGS__)
#define SS_LOG_WARN(...)  ::ss::Logger::Get().Write(::ss::LogLevel::Warn, __VA_ARGS__)
#define SS_LOG_ERROR(...) ::ss::Logger::Get().Write(::ss::LogLevel::Error, __VA_ARGS__)
