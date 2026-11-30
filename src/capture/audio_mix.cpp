// 两路音频混音：麦克风 + 系统声音（回环）可同时启用。
// 约定：传入的子源必须已经 Start() 过（设备已打开），本类只负责泵数据与混音。
#include "ss/isource.h"
#include "ss/log.h"
#include <chrono>
#include <thread>

#include <avrt.h>
#pragma comment(lib, "avrt.lib")

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace ss {

namespace {

// 单个子源 → 环形缓冲（48k/2ch/s16），供混音线程按固定帧数取用
class Child {
public:
    Child() = default;
    explicit Child(std::unique_ptr<IAudioSource> src) : m_src(std::move(src)) {}
    ~Child() { Stop(); }

    bool Valid() const { return m_src != nullptr; }

    void Pump() {
        if (!m_src || m_run) return;
        m_run = true;
        m_thread = std::thread([this] { Loop(); });
    }

    void Stop() {
        m_run = false;
        m_cv.notify_all();
        if (m_thread.joinable()) m_thread.join();
        if (m_src) m_src->Stop();
    }

    // 取 frames 帧；不足则等到 timeoutMs，仍不足补静音
public:
    u64 Padded() const { return m_padded.load(); }

    // 只取"当前已有"的部分，不等待、不补零，返回实际取到的帧数
    int TakeAvailable(i16* dst, int frames) {
        const size_t need = (size_t)frames * 2;
        std::lock_guard<std::mutex> lk(m_mu);
        const size_t have = std::min(need, m_ring.size());
        if (have) {
            std::copy(m_ring.begin(), m_ring.begin() + (long)have, dst);
            m_ring.erase(m_ring.begin(), m_ring.begin() + (long)have);
        }
        return (int)(have / 2);
    }


private:
    std::atomic<u64> m_padded{0};   // Take 被迫补零的次数（诊断）

    static constexpr size_t kCap = 48000 * 2 * 2;   // 2 秒

    void Loop() {
        // 音频线程进入 MMCSS 的 Audio 类别，降低高负载下的调度抖动
        DWORD taskIdx = 0;
        HANDLE mm = nullptr; (void)taskIdx;   // 试验：暂时禁用 MMCSS
        std::vector<i16> tmp(1024 * 2);
        while (m_run.load(std::memory_order_relaxed)) {
            const int n = m_src->Read(tmp.data(), 1024, 100);
            if (n <= 0) continue;
            {
                std::lock_guard<std::mutex> lk(m_mu);
                const size_t add = (size_t)n * 2;
                if (m_ring.size() + add > kCap) {
                    const size_t drop = m_ring.size() + add - kCap;
                    m_ring.erase(m_ring.begin(), m_ring.begin() + (long)std::min(drop, m_ring.size()));
                }
                m_ring.insert(m_ring.end(), tmp.begin(), tmp.begin() + (long)add);
            }
            m_cv.notify_all();
        }
        if (mm) ::AvRevertMmThreadCharacteristics(mm);
    }

    std::unique_ptr<IAudioSource> m_src;
    std::thread m_thread;

    std::atomic<bool> m_run{false};
    std::mutex m_mu;
    std::condition_variable m_cv;
    std::deque<i16> m_ring;
};

class MixedAudioSource final : public IAudioSource {
public:
    MixedAudioSource(std::unique_ptr<IAudioSource> a, std::unique_ptr<IAudioSource> b)
        : m_a(std::move(a)), m_b(std::move(b)) {}

    ~MixedAudioSource() override { Stop(); }

    HRESULT Enumerate(std::vector<AudioDevice>& out) override {
        out.clear();
        return S_OK;
    }

    HRESULT Start(const std::wstring&) override {
        m_a.Pump();
        m_b.Pump();
        return S_OK;
    }

    // 子源的错误回调在包装前就已注册，这里无需再分发
    void SetErrorSink(ErrorSink) override {}

    void Stop() override {
        m_a.Stop();
        m_b.Stop();
    }

    // 墙钟节奏：输出恒定为 48 kHz，不依赖任何一路是否在供数。
    // 之前用阻塞式 Take：系统声音空闲（WASAPI 不发包）时会卡满 100ms 超时，
    // 实测整条音频只以 0.22× 速度产出，听感就是断断续续。
    void PaceTo(int frames) {
        const i64 block100 = (i64)frames * 10000000LL / 48000;
        for (;;) {
            const i64 now = QpcNow100ns();
            const i64 wait100 = m_next100 - now;
            if (wait100 <= 0) break;
            const i64 us = std::min<i64>(wait100 / 10, 2000);
            std::this_thread::sleep_for(std::chrono::microseconds(us > 0 ? us : 1));
        }
        m_next100 += block100;
        const i64 now = QpcNow100ns();
        if (m_next100 < now - 10000000LL) m_next100 = now;
    }

    int Read(i16* dst, int frames, u32 timeoutMs) override {
        if (frames <= 0) return 0;
        if (!m_a.Valid() && !m_b.Valid()) return 0;
        (void)timeoutMs;
        const size_t n = (size_t)frames * 2;
        if (m_scratch.size() < n) m_scratch.resize(n);

        PaceTo(frames);   // 先按实时节奏等到本帧该出的时刻

        std::fill(dst, dst + n, (i16)0);
        std::fill(m_scratch.begin(), m_scratch.begin() + (long)n, (i16)0);
        if (m_a.Valid()) m_a.TakeAvailable(dst, frames);
        if (m_b.Valid()) m_b.TakeAvailable(m_scratch.data(), frames);

        for (size_t i = 0; i < n; ++i) {
            const int v = (int)dst[i] + (int)m_scratch[i];
            // 软限幅：26000（≈ -2 dBFS）以下完全线性，超过后按 1/4 斜率收口。
            // 直接硬钳位在麦克风音量大 + 系统声音同时播放时会出爆音。
            int o = v;
            const int kKnee = 26000;
            if (v > kKnee) o = kKnee + (v - kKnee) / 4;
            else if (v < -kKnee) o = -kKnee + (v + kKnee) / 4;
            dst[i] = (i16)(o > 32767 ? 32767 : (o < -32768 ? -32768 : o));
        }
        return frames;
    }

    void GetStats(std::wstring& formatDesc, u64& dropped) override {



        formatDesc = (m_a.Valid() && m_b.Valid()) ? L"mic + loopback 混音"
                    : m_a.Valid()                  ? L"mic"
                    : m_b.Valid()                  ? L"loopback"
                                                   : L"none";
        dropped = 0;
    }

private:
    i64 m_next100 = 0;   // 墙钟节奏（100ns），保证 48k/s 恒定输出
    Child m_a;
    Child m_b;
    std::vector<i16> m_scratch;
};

}  // namespace

std::unique_ptr<IAudioSource> CreateMixedAudioSource(std::unique_ptr<IAudioSource> a,
                                                     std::unique_ptr<IAudioSource> b) {
    return std::make_unique<MixedAudioSource>(std::move(a), std::move(b));
}

}  // namespace ss
