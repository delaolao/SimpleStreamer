#pragma once
// 采集→合成→编码→输出的运行器。
// CLI（--smoke）与 GUI 共用同一条管线：GUI 传 cancel 指针与状态回调即可。
#include "ss/common.h"
#include "ss/error.h"

#include <atomic>
#include <functional>
#include <string>

namespace ss {

enum class RunState { Idle = 0, Connecting = 1, Streaming = 2, Stopping = 3, Error = 4 };

// 每秒回调一次的运行指标（GUI 状态栏用）
struct RunStats {
    double fps = 0;        // 实际编码帧率
    u32 kbps = 0;          // 实际发送码率
    u64 droppedTags = 0;   // 拥塞丢弃的 tag 数
    u64 frames = 0;        // 累计编码帧数
    int micState = -1;   // -1 未启用；0 关；1 打开中；2 开；3 失败
};

const wchar_t* RunStateText(RunState s);

// 音频源的特殊设备 ID：采集系统正在播放的声音
inline constexpr const wchar_t* kLoopbackDeviceId = L"__loopback__";

struct SmokeOptions {
    std::wstring outFile;      // 裸 NV12（空 = 不落）
    std::wstring flvFile;      // FLV（空 = 不落盘）
    std::string  rtmpUrl;      // 推流地址（空 = 不推流）
    std::string  rtmpKey;
    int seconds = 10;          // 0 = 一直跑到 cancel
    int fps = 30;
    int width = 1280;
    int height = 720;
    bool pip = true;
    int monitorIndex = -1;     // -1 = 主显示器
    bool useCamera = true;     // false = 纯桌面
    std::wstring cameraId;     // 空 = 第一个摄像头
    bool useMic = true;        // 麦克风开关
    bool useSystemAudio = false;  // 系统声音（回环）开关，可与麦克风同时开启
    std::wstring micId;        // 空 = 默认麦克风
    bool allowNoAudioTrack = false;   // true = 允许完全无音轨（--no-audio，仅诊断用）
    int videoKbps = 1200;
    int audioKbps = 128;

    // ---- GUI 用 ----
    std::atomic<bool>* cancel = nullptr;
    // 麦克风开关（推流中可切换）：0 = 闭麦，1 = 开麦；为空表示不参与控制
    std::atomic<int>* micOn = nullptr;
    bool micOnAtStart = false;   // 启动时是否立即开麦
    int micToggleAtSec = -1;     // 测试用：跑到第 N 秒自动开麦（-1 = 不自动）
    std::function<void(RunState)> onState;
    // 致命错误：推流已无法继续（桌面采集 / 编码器 / RTMP / 配置）
    std::function<void(ErrCode, const std::wstring&)> onError;
    // 可选源降级：摄像头 / 麦克风 / 系统声音失效，管线继续跑（纯桌面、单路声音）。
    // 与 onError 分开是必须的：老师最常见的场景就是摄像头被别的程序占着，
    // 此时纯桌面照推才是对的行为，不能因此把界面判死（§3.8 分级降级）。
    std::function<void(ErrCode, const std::wstring&)> onDegraded;
    std::function<void(const RunStats&)> onStats;
};

// 返回进程退出码：0 = 成功
int RunSmoke(const SmokeOptions& opt);

}  // namespace ss
