#include "ss/config.h"

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace ss {

namespace {

bool ReadAllBytes(const std::wstring& path, std::string& out, DWORD& lastError) {
    out.clear();
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        lastError = ::GetLastError();
        return false;
    }
    char buf[8192];
    DWORD n = 0;
    while (::ReadFile(h, buf, sizeof(buf), &n, nullptr) && n > 0) out.append(buf, n);
    ::CloseHandle(h);
    lastError = ERROR_SUCCESS;
    return true;
}

bool WriteAllBytes(const std::wstring& path, const std::string& data, std::wstring& error) {
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        error = L"无法写入配置文件: " + path;
        return false;
    }
    DWORD w = 0;
    bool ok = ::WriteFile(h, data.data(), (DWORD)data.size(), &w, nullptr) != 0;
    ::CloseHandle(h);
    if (!ok) error = L"写入配置文件失败: " + path;
    return ok;
}

bool ParseInt(const std::string& v, int& out) {
    if (v.empty()) return false;
    char* end = nullptr;
    long x = std::strtol(v.c_str(), &end, 10);
    if (end == v.c_str() || *end != '\0') return false;
    out = (int)x;
    return true;
}

int NearestFps(int v) { return (std::abs(v - 15) <= std::abs(v - 30)) ? 15 : 30; }

}  // namespace

ConfigLoadResult LoadConfig(const std::wstring& path) {
    ConfigLoadResult r;
    std::string raw;
    DWORD err = ERROR_SUCCESS;

    if (!ReadAllBytes(path, raw, err)) {
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            r.ok = true;          // 首次运行：全默认值
            r.fileExisted = false;
            return r;
        }
        r.ok = false;
        r.error = L"配置读取失败: " + path;
        return r;
    }
    r.fileExisted = true;

    // 去 BOM
    if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB &&
        (unsigned char)raw[2] == 0xBF) {
        raw.erase(0, 3);
    }

    auto warn = [&](const std::string& note) {
        r.warnings.push_back({WarnCode::W006, note});
    };

    std::string section;
    size_t pos = 0;
    while (pos <= raw.size()) {
        size_t nl = raw.find('\n', pos);
        std::string line = (nl == std::string::npos) ? raw.substr(pos) : raw.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? raw.size() + 1 : nl + 1;

        line = Trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = ToLowerAscii(Trim(line.substr(1, line.size() - 2)));
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) {
            warn("忽略无法解析的行: " + line);
            continue;
        }
        std::string key = ToLowerAscii(Trim(line.substr(0, eq)));
        std::string val = Trim(line.substr(eq + 1));

        if (section == "video") {
            if (key == "width") {
                int v = 0;
                if (!ParseInt(val, v) || v < 320 || v > 3840) {
                    r.cfg.video.width = 1280;
                    warn("video.width 非法，使用 1280");
                } else {
                    if (v % 2) { --v; warn("video.width 取偶"); }
                    r.cfg.video.width = v;
                }
            } else if (key == "height") {
                int v = 0;
                if (!ParseInt(val, v) || v < 240 || v > 2160) {
                    r.cfg.video.height = 720;
                    warn("video.height 非法，使用 720");
                } else {
                    if (v % 2) { --v; warn("video.height 取偶"); }
                    r.cfg.video.height = v;
                }
            } else if (key == "fps") {
                int v = 0;
                if (!ParseInt(val, v)) {
                    r.cfg.video.fps = 30;
                    warn("video.fps 非法，使用 30");
                } else if (v != 15 && v != 30) {
                    r.cfg.video.fps = NearestFps(v);
                    warn("video.fps 仅支持 15/30，已取最近值");
                } else {
                    r.cfg.video.fps = v;
                }
            } else if (key == "bitrate_kbps") {
                int v = 0;
                if (!ParseInt(val, v) || v < 500 || v > 20000) {
                    r.cfg.video.bitrateKbps = 2500;
                    warn("video.bitrate_kbps 超出 500..20000，使用 2500");
                } else {
                    r.cfg.video.bitrateKbps = v;
                }
            } else if (key == "pip_enabled") {
                if (val == "0") r.cfg.video.pipEnabled = false;
                else if (val == "1") r.cfg.video.pipEnabled = true;
                else { r.cfg.video.pipEnabled = true; warn("video.pip_enabled 非法，使用 1"); }
            }
            // 未知键忽略
        } else if (section == "audio") {
            if (key == "bitrate_kbps") {
                int v = 0;
                if (!ParseInt(val, v) || v < 32 || v > 320) {
                    r.cfg.audio.bitrateKbps = 128;
                    warn("audio.bitrate_kbps 超出 32..320，使用 128");
                } else {
                    r.cfg.audio.bitrateKbps = v;
                }
            } else if (key == "sample_rate") {
                int v = 0;
                if (!ParseInt(val, v) || v != 48000) {
                    r.cfg.audio.sampleRate = 48000;
                    warn("audio.sample_rate 仅支持 48000");
                } else {
                    r.cfg.audio.sampleRate = v;
                }
            } else if (key == "mic_enabled") {
                r.cfg.audio.micEnabled = (val == "1" || val == "true");
            }
        } else if (section == "stream") {
            if (key == "url") r.cfg.stream.url = val;
            else if (key == "key") r.cfg.stream.key = val;
        } else {
            // 段外或未知段：忽略
        }
    }
    return r;
}

bool SaveConfig(const std::wstring& path, const AppConfig& cfg, std::wstring& error) {
    std::string s;
    s += "; SimpleStreamer 配置（密钥为明文，请视同密码文件保管）\r\n";
    s += "[video]\r\n";
    s += "width=" + std::to_string(cfg.video.width) + "\r\n";
    s += "height=" + std::to_string(cfg.video.height) + "\r\n";
    s += "fps=" + std::to_string(cfg.video.fps) + "\r\n";
    s += "bitrate_kbps=" + std::to_string(cfg.video.bitrateKbps) + "\r\n";
    s += std::string("pip_enabled=") + (cfg.video.pipEnabled ? "1" : "0") + "\r\n";
    s += "\r\n[audio]\r\n";
    s += "bitrate_kbps=" + std::to_string(cfg.audio.bitrateKbps) + "\r\n";
    s += "sample_rate=" + std::to_string(cfg.audio.sampleRate) + "\r\n";
    s += "mic_enabled=" + std::string(cfg.audio.micEnabled ? "1" : "0") + "\r\n";
    s += "\r\n[stream]\r\n";
    s += "url=" + cfg.stream.url + "\r\n";
    s += "key=" + cfg.stream.key + "\r\n";
    return WriteAllBytes(path, s, error);
}

}  // namespace ss
