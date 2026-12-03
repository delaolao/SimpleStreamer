#include "ss/audio_mic_slot.h"

#include "ss/log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace ss {

namespace {

constexpr u32 kSampleRate = 48000;
constexpr u32 kChannels = 2;

class MicSlotImpl final : public MicSlot {
public:
    explicit MicSlotImpl(std::wstring deviceId) : m_deviceId(std::move(deviceId)) {}
    ~MicSlotImpl() override { Stop(); }

    HRESULT Enumerate(std::vector<AudioDevice>& out) override {
        out.clear();
        return S_OK;
    }

    // 由混音器在包装前调用一次，启动控制线程
    HRESULT Start(const std::wstring&) override {
        m_quit = false;
        m_thread = std::thread([this] { ControlLoop(); });
        return S_OK;
    }

    void Stop() override {
        {
            std::lock_guard<std::mutex> lk(m_reqMu);
            m_quit = true;
        }
        m_reqCv.notify_all();
        if (m_thread.joinable()) m_thread.join();

        std::shared_ptr<IAudioSource> src;
        {
            std::lock_guard<std::mutex> lk(m_srcMu);
            src = std::move(m_active);
        }
        if (src) src->Stop();
    }

    void SetEnabled(bool on) override {
        {
            std::lock_guard<std::mutex> lk(m_reqMu);
            m_want = on;
        }
        m_reqCv.notify_all();
    }

    int State() const override { return m_state.load(std::memory_order_relaxed); }

    // 永远返回 frames 帧：开麦时是麦克风数据，闭麦/打开中是静音
    int Read(i16* dst, int frames, u32 timeoutMs) override {
        if (frames <= 0) return 0;

        std::shared_ptr<IAudioSource> src;
        {
            std::lock_guard<std::mutex> lk(m_srcMu);
            src = m_active;
        }


        if (src) {
            // 关键：直接返回 WASAPI 实际交付的帧数（通常约 480 帧 / 10ms）。
            // 以前这里把不足部分补零凑满 1024 帧，等于每 10ms 制造 544 帧静音缝，
            // AAC 编码后变成宽带噪声（实测 54.6% 的样本为精确零、649 段 544 样本静音）。
            // 下游（混音器 Child 环形缓冲）本来就能处理不等长数据，不需要补齐。
            const int n = src->Read(dst, frames, timeoutMs);
            return n > 0 ? n : 0;
        }

        PaceSilence(frames);
        std::fill(dst, dst + (size_t)frames * kChannels, (i16)0);
        return frames;
    }

    void SetErrorSink(ErrorSink sink) override { m_sink = std::move(sink); }

    void GetStats(std::wstring& formatDesc, u64& dropped) override {
        const int st = State();
        formatDesc = st == On ? L"mic(开)" : (st == Opening ? L"mic(打开中)" : L"mic(关)");
        dropped = 0;
    }

private:
    // 闭麦时的静音节奏：按 48k/2ch 的实时速率放行，保证时间戳连续
    void PaceSilence(int frames) {
        const i64 block100 = (i64)frames * 10000000LL / kSampleRate;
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

    // 每 2 秒巡检一次：要开但没开 → 尝试打开；不要开但开着 → 关闭。
    // 这样设备被拔掉（运行中失效）或首次打开失败后，都会自动重试，
    // 插回来自动恢复，不需要老师点"停止-开始"。
    bool HasDevice() {
        std::lock_guard<std::mutex> lk(m_srcMu);
        return m_active != nullptr;
    }

    void ControlLoop() {
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(m_reqMu);
                m_reqCv.wait_for(lk, std::chrono::milliseconds(2000), [this] {
                    return m_quit || m_want != m_appliedWant || m_retry.exchange(false);
                });
                if (m_quit) break;
                m_appliedWant = m_want;
            }
            const bool want = m_want;
            const bool has = HasDevice();
            if (want && !has) {
                OpenDevice();
            } else if (!want && has) {
                CloseDevice();
            }
        }
        CloseDevice();
    }

    void OpenDevice() {
        m_state = Opening;
        SS_LOG_INFO("mic: 正在打开设备");
        auto src = CreateWasapiAudioSource();
        if (!src) {
            m_state = Failed;
            SS_LOG_ERROR("mic: 无法创建设备对象");
            return;
        }
        src->SetErrorSink([this](ErrCode c, const std::wstring& d) {
            SS_LOG_ERROR("mic: %s %s", W2U(ErrName(c)).c_str(), W2U(d).c_str());
            m_state = Failed;
            {
                std::lock_guard<std::mutex> lk(m_srcMu);
                m_active.reset();   // 设备失效：回到静音，推流不受影响
            }
            m_retry = true;
            m_reqCv.notify_all();
            if (m_sink) m_sink(c, d);
        });
        const HRESULT hr = src->Start(m_deviceId);
        if (FAILED(hr)) {
            m_state = Failed;
            SS_LOG_ERROR("mic: 打开失败 %s", FormatHr(hr).c_str());
            if (m_sink) m_sink(ErrCode::E102, L"麦克风打开失败");
            return;
        }
        {
            std::lock_guard<std::mutex> lk(m_srcMu);
            if (m_quit || !m_want) {
                // 打开期间被要求关闭/正在退出：不要把它挂上去，直接收掉，
                // 否则设备的回调会打到已经析构的对象上（实测崩溃）。
                src->Stop();
                m_state = Off;
                return;
            }
            m_active = std::shared_ptr<IAudioSource>(src.release());
        }
        m_state = On;
        SS_LOG_INFO("mic: 已开麦");
    }

    void CloseDevice() {
        std::shared_ptr<IAudioSource> src;
        {
            std::lock_guard<std::mutex> lk(m_srcMu);
            src = std::move(m_active);
        }
        if (src) {
            src->Stop();
            SS_LOG_INFO("mic: 已闭麦（设备已释放）");
        }
        m_state = Off;
    }

    std::wstring m_deviceId;
    ErrorSink m_sink;

    std::thread m_thread;
    std::mutex m_reqMu;
    std::condition_variable m_reqCv;
    bool m_want = false;
    bool m_appliedWant = false;
    bool m_quit = false;

    std::mutex m_srcMu;
    std::shared_ptr<IAudioSource> m_active;   // 音频线程只短暂持锁取一份引用

    std::atomic<int> m_state{Off};
    std::atomic<bool> m_retry{false};   // 运行中设备失效 → 让控制线程立刻重试
    i64 m_next100 = 0;
};

}  // namespace

std::unique_ptr<MicSlot> CreateMicSlot(const std::wstring& deviceId) {
    return std::make_unique<MicSlotImpl>(deviceId);
}

}  // namespace ss
