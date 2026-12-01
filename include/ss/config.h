#pragma once
// 配置（§4.8 / §6.1）：config.ini，与 exe 同目录
#include "ss/common.h"
#include "ss/error.h"

namespace ss {

struct VideoConfig {
    int  width = 1280;
    int  height = 720;
    int  fps = 30;              // 仅 15 / 30
    int  bitrateKbps = 2500;    // 500..20000；按服务端 720p 档(1308k)反推，源需约 2 倍
    bool pipEnabled = true;
};

struct AudioConfig {
    int bitrateKbps = 128;      // 32..320
    int sampleRate = 48000;     // 固定 48000
    bool micEnabled = false;    // 上次开播时麦克风是否勾选（记住老师的使用习惯）
};

struct StreamConfig {
    std::string url;
    std::string key;
};

struct AppConfig {
    VideoConfig video;
    AudioConfig audio;
    StreamConfig stream;
};

struct ConfigWarning {
    WarnCode code = WarnCode::None;
    std::string note;
};

struct ConfigLoadResult {
    bool ok = true;
    bool fileExisted = false;
    AppConfig cfg;
    std::vector<ConfigWarning> warnings;
    std::wstring error;         // ok=false 时有效
};

// 缺失文件 -> 全默认值且 ok=true；文件不可读 -> ok=false
ConfigLoadResult LoadConfig(const std::wstring& path);

bool SaveConfig(const std::wstring& path, const AppConfig& cfg, std::wstring& error);

}  // namespace ss
