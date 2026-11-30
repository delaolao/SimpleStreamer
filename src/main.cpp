// 入口：CLI 分发（GUI 于 M4 接入）
#include "ss/common.h"
#include "ss/config.h"
#include "ss/error.h"
#include "ss/gui.h"
#include "ss/log.h"
#include "ss/selftest.h"
#include "ss/smoke.h"

#include <shellapi.h>
#include <string>
#include <vector>

using namespace ss;

namespace {

// 输出到父进程控制台 / 管道。WINDOWS 子系统下 CRT 的 stdout 不可靠，直接用 HANDLE。
void Out(const std::string& s) {
    HANDLE h = ::GetStdHandle(STD_OUTPUT_HANDLE);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        if (::AttachConsole(ATTACH_PARENT_PROCESS)) {
            h = ::CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
        }
    }
    if (h && h != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        ::WriteFile(h, s.data(), (DWORD)s.size(), &w, nullptr);
    }
}

// 不依赖 manifest，取真实系统版本
std::string OsVersionString() {
    struct Osvi {
        ULONG dwOSVersionInfoSize;
        ULONG dwMajorVersion;
        ULONG dwMinorVersion;
        ULONG dwBuildNumber;
        ULONG dwPlatformId;
        WCHAR szCSDVersion[128];
    } vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    using Fn = LONG(WINAPI*)(void*);
    HMODULE nt = ::GetModuleHandleW(L"ntdll.dll");
    if (nt) {
        auto fn = (Fn)::GetProcAddress(nt, "RtlGetVersion");
        if (fn && fn(&vi) == 0) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%lu.%lu.%lu", vi.dwMajorVersion, vi.dwMinorVersion,
                          vi.dwBuildNumber);
            return buf;
        }
    }
    return "unknown";
}

int RunDiag() {
    const std::wstring dir = ExeDir();
    const std::wstring cfgPath = JoinPath(dir, L"config.ini");
    Logger::Get().Init(dir, LogLevel::Info);

    std::string s;
    s += "SimpleStreamer " SS_VERSION_STRING "\n";
    s += "os        = " + OsVersionString() + "\n";
    s += "exe_dir   = " + W2U(dir) + "\n";
    s += "log       = " + W2U(JoinPath(dir, L"app.log")) + "\n";

    ConfigLoadResult c = LoadConfig(cfgPath);
    s += "config    = " + W2U(cfgPath) + (c.fileExisted ? " (exists)" : " (missing, defaults)") + "\n";
    s += std::string("config_ok = ") + (c.ok ? "1" : "0") + "\n";
    char buf[256];
    std::snprintf(buf, sizeof(buf), "video     = %dx%d @%dfps %dkbps pip=%d\n", c.cfg.video.width,
                  c.cfg.video.height, c.cfg.video.fps, c.cfg.video.bitrateKbps,
                  c.cfg.video.pipEnabled ? 1 : 0);
    s += buf;
    std::snprintf(buf, sizeof(buf), "audio     = %dkbps %dHz\n", c.cfg.audio.bitrateKbps,
                  c.cfg.audio.sampleRate);
    s += buf;
    s += std::string("warnings  = ") + std::to_string((int)c.warnings.size()) + "\n";

    SS_LOG_INFO("diag: os=%s config_ok=%d", OsVersionString().c_str(), c.ok ? 1 : 0);
    Out(s);
    Logger::Get().Shutdown();
    return 0;
}

bool ParseInt(const std::wstring& s, int& out) {
    try {
        out = std::stoi(s);
        return true;
    } catch (...) {
        return false;
    }
}

void ShowGuiPlaceholderUnused() {
    ::MessageBoxW(nullptr,
                  L"M4 之前的构建：图形界面尚未接入。\n\n"
                  L"当前可用：\n"
                  L"  SimpleStreamer.exe --selftest\n"
                  L"  SimpleStreamer.exe --diag\n"
                  L"  SimpleStreamer.exe --smoke 10 --out smoke.nv12",
                  L"SimpleStreamer " SS_VERSION_STRING, MB_OK | MB_ICONINFORMATION);
}

int RunSmokeCli(const std::vector<std::wstring>& argv, int first) {
    SmokeOptions opt;

    opt.seconds = 10;

    for (int i = first + 1; i < (int)argv.size(); ++i) {
        const std::wstring a = argv[i];
        auto next = [&](std::wstring& v) -> bool {
            if (i + 1 >= (int)argv.size()) return false;
            v = argv[++i];
            return true;
        };
        if (a == L"--out") {
            std::wstring v;
            if (!next(v)) return 3;
            opt.outFile = v;
        } else if (a == L"--rtmp") {
            std::wstring v;
            if (!next(v)) return 3;
            opt.rtmpUrl = W2U(v);
        } else if (a == L"--key") {
            std::wstring v;
            if (!next(v)) return 3;
            opt.rtmpKey = W2U(v);
        } else if (a == L"--flv") {
            std::wstring v;
            if (!next(v)) return 3;
            opt.flvFile = v;
        } else if (a == L"--vbitrate") {
            std::wstring v;
            if (!next(v)) return 3;
            ParseInt(v, opt.videoKbps);
        } else if (a == L"--abitrate") {
            std::wstring v;
            if (!next(v)) return 3;
            ParseInt(v, opt.audioKbps);
        } else if (a == L"--no-pip") {
            opt.pip = false;
        } else if (a == L"--no-camera") {
            opt.useCamera = false;
        } else if (a == L"--system-audio") {
            opt.useSystemAudio = true;
        } else if (a == L"--no-mic") {
            opt.useMic = false;
        } else if (a == L"--no-audio") {
            opt.useMic = false;
            opt.useSystemAudio = false;
            opt.allowNoAudioTrack = true;   // 仅诊断用：完全不带音轨
        } else if (a == L"--mic-toggle-at") {
            std::wstring v;
            if (!next(v)) return 3;
            ParseInt(v, opt.micToggleAtSec);
        } else if (a == L"--monitor") {
            std::wstring v;
            if (!next(v)) return 3;
            ParseInt(v, opt.monitorIndex);
        } else if (a == L"--fps") {
            std::wstring v;
            if (!next(v)) return 3;
            ParseInt(v, opt.fps);
        } else if (a == L"--size") {
            std::wstring v;
            if (!next(v)) return 3;
            const size_t x = v.find(L'x');
            if (x == std::wstring::npos) return 3;
            ParseInt(v.substr(0, x), opt.width);
            ParseInt(v.substr(x + 1), opt.height);
        } else if (a == L"--camera") {
            std::wstring v;
            if (!next(v)) return 3;
            opt.cameraId = v;
        } else if (a == L"--mic") {
            std::wstring v;
            if (!next(v)) return 3;
            opt.micId = v;
        } else if (a.rfind(L"--", 0) != 0) {
            // 位置参数：--smoke <秒>
            int secs = 0;
            if (!ParseInt(a, secs)) return 3;
            opt.seconds = secs;
        } else {
            Out("未知的 --smoke 参数: " + W2U(a) + "\n");
            return 3;
        }
    }

    if (opt.outFile.empty() && opt.flvFile.empty() && opt.rtmpUrl.empty()) {
        Out("--smoke 需要 --out <nv12> / --flv <f> / --rtmp <url> --key <k> 之一\n");
        return 3;
    }

    Logger::Get().Init(ExeDir(), LogLevel::Info);
    const int rc = RunSmoke(opt);
    Logger::Get().Shutdown();
    return rc;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argvW = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    for (int i = 0; i < argc; ++i) args.push_back(argvW[i]);
    if (argvW) ::LocalFree(argvW);

    std::string cmd;
    LogLevel level = LogLevel::Info;
    int cmdIndex = -1;
    for (int i = 1; i < argc; ++i) {
        const std::wstring& a = args[i];
        if (a == L"--log-level" && i + 1 < argc) {
            std::string v = ToLowerAscii(W2U(args[++i]));
            if (v == "warn") level = LogLevel::Warn;
            else if (v == "error") level = LogLevel::Error;
            else level = LogLevel::Info;
        } else if (cmd.empty()) {
            cmd = W2U(a);
            cmdIndex = i;
        }
    }

    int rc = 0;
    if (cmd.empty() || cmd == "--gui-autostart") {
        std::wstring au, ak;
        for (int i = 1; i < argc; ++i) {
            if (args[i] == L"--gui-autostart" && i + 2 < argc) {
                au = args[i + 1];
                ak = args[i + 2];
            }
        }
        rc = RunGui(hInst, au, ak);
    } else if (cmd == "--selftest") {
        const std::wstring path = JoinPath(ExeDir(), L"selftest.log");
        int failed = RunSelfTest(path);
        Out("\nselftest: " + std::string(failed == 0 ? "ALL PASS" : "FAILED") +
            " (fails=" + std::to_string(failed) + "), transcript=" + W2U(path) + "\n");
        rc = (failed == 0) ? 0 : 1;
    } else if (cmd == "--diag") {
        rc = RunDiag();
    } else if (cmd == "--smoke") {
        rc = RunSmokeCli(args, cmdIndex);
    } else if (cmd == "--version") {
        Out("SimpleStreamer " SS_VERSION_STRING "\n");
    } else if (cmd == "--push") {
        Out("'--push' 将于 M3 提供\n");
        rc = 2;
    } else {
        Out("未知参数: " + cmd + "\n可用: --selftest | --diag | --smoke | --version\n");
        rc = 3;
    }

    Logger::Get().Shutdown();
    return rc;
}
