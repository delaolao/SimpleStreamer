// 静音音轨：没有可用麦克风/系统声音时的兜底。
//
// 为什么需要它：很多 RTMP 服务端（如 Owncast 默认配置）在转码时强制映射音频轨
// （ffmpeg 的 `-map a:0`），推纯视频流会让它们报
//   [hls] Unable to map stream at a:0
//   Could not write header (incorrect codec parameters ?)
// 转码失败 → 服务端断开推流者 → 客户端只看到 E302「推流中断」。
//
// 所以宁可发一条听不见的静音轨，也不要让老师因为麦克风没插就完全开不了播。
#include "ss/isource.h"
#include "ss/log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

namespace ss {

namespace {

constexpr u32 kSampleRate = 48000;
constexpr u32 kChannels = 2;

class SilentAudioSource final : public IAudioSource {
public:
    ~SilentAudioSource() override { Stop(); }

    HRESULT Enumerate(std::vector<AudioDevice>& out) override {
        out.clear();
        return S_OK;
    }

    HRESULT Start(const std::wstring&) override {
        m_stop = false;
        // 从"现在"开始，第一次读立即返回，之后按帧数节奏放行
        m_next100 = QpcNow100ns();
        SS_LOG_INFO("audio: 使用静音音轨（无可用采集设备，保证服务端能解码）");
        return S_OK;
    }

    void Stop() override { m_stop = true; }

    int Read(i16* dst, int frames, u32 /*timeoutMs*/) override {
        if (frames <= 0) return 0;
        const i64 block100 = (i64)frames * 10000000LL / kSampleRate;

        // 等到该交数据的时刻。用短睡眠轮询而不是递归——递归等待会踩栈
        // （实测 0xC0000409 栈缓冲区越界）。
        for (;;) {
            if (m_stop.load(std::memory_order_relaxed)) return 0;
            const i64 now = QpcNow100ns();
            const i64 wait100 = m_next100 - now;
            if (wait100 <= 0) break;
            const i64 us = std::min<i64>(wait100 / 10, 2000);   // 最多 2ms
            std::this_thread::sleep_for(std::chrono::microseconds(us > 0 ? us : 1));
        }

        std::fill(dst, dst + (size_t)frames * kChannels, (i16)0);
        // 累加而不是"现在 + 块长"，避免每次读的误差累积成漂移
        m_next100 += block100;
        const i64 now = QpcNow100ns();
        if (m_next100 < now - 10000000LL) m_next100 = now;   // 落后超过 1 秒就重新对齐
        return frames;
    }

    void SetErrorSink(ErrorSink) override {}   // 静音源不会出错

    void GetStats(std::wstring& formatDesc, u64& dropped) override {
        formatDesc = L"silence 48k/2ch";
        dropped = 0;
    }

private:
    std::atomic<bool> m_stop{false};
    i64 m_next100 = 0;
};

}  // namespace

std::unique_ptr<IAudioSource> CreateSilentAudioSource() {
    return std::make_unique<SilentAudioSource>();
}

}  // namespace ss
