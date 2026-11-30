#pragma once
// 音频格式转换：任意采样率 / 位深 / 声道数 → 48 kHz 双声道 s16。
//
// 为什么单独抽出来：真实教室里的采集设备五花八门——44.1 kHz 的 USB 摄像头麦克风、
// 24-bit 的专业声卡、5.1 的 HDMI 采集。以前遇到非 48k 直接丢样本，等于不出声。
// 抽成纯函数后，不依赖硬件也能用 L0 覆盖。
#include "ss/common.h"

#include <vector>

namespace ss {

struct PcmFormat {
    u32 rate = 48000;      // 输入采样率
    u32 channels = 2;      // 输入声道数
    u32 bits = 16;         // 容器位深：16 / 24 / 32
    bool isFloat = false;  // true = IEEE float32（此时 bits 视作 32）
    u32 blockAlign = 0;    // 每帧字节数；0 = 由上面推导
    u32 channelMask = 0;   // WAVEFORMATEXTENSIBLE.dwChannelMask；0 = 按默认顺序
};

// 跨块保持的重采样状态（块边界处必须连续，否则每块首尾会有咔哒声）
struct ResampleState {
    double phase = 0.0;    // 输出采样在当前输入帧内的位置 [0,1)
    float prevL = 0.0f;
    float prevR = 0.0f;
    bool primed = false;   // 是否已填入 prevL/prevR
    void Reset() { *this = ResampleState{}; }
};

constexpr u32 kOutRate = 48000;
constexpr u32 kOutChannels = 2;

// 把一段输入追加成 48k/2ch/s16 到 out。
// 返回写入的输出帧数（= out 新增样本数 / 2）。
// 支持 16/24/32-bit 整型与 float32；单声道复制到双声道；
// 多声道按 FL/FR/FC/BL/BR 做 -3 dB 下混（忽略 LFE）。
u32 AppendPcm48(const u8* data, u32 frames, const PcmFormat& fmt, ResampleState& st,
                std::vector<i16>& out);

}  // namespace ss
