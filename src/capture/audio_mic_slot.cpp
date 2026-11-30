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
            const int n = src->Read(dst, frames, timeoutMs);

            if (n > 0) {
                if (n == frames) return n;
                // 读到的比要求的少：补齐静音，保证给下游的永远是整数帧
                std::fill(dst + (size_t)n * kChannels, dst + (size_t)frames * kChannels, (i16)0);
                return frames;
            }
            // 设备出错/超时：本帧补静音，下一帧再试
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

    void ControlLoop() {
        // 注意：m_quit 只在本线程外被 Stop() 置位，OpenDevice 里也会检查它
        bool applied = false;   // 已应用的目标状态
        for (;;) {
            bool want = false;
            {
                std::unique_lock<std::mutex> lk(m_reqMu);
                m_reqCv.wait(lk, [this] { return m_quit || m_want != m_appliedWant; });
                if (m_quit) break;
                want = m_want;
                m_appliedWant = want;
            }

            if (want) {
                OpenDevice();
            } else {
                CloseDevice();
            }
            applied = want;
            (void)applied;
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
    i64 m_next100 = 0;
};

}  // namespace

std::unique_ptr<MicSlot> CreateMicSlot(const std::wstring& deviceId) {
    return std::make_unique<MicSlotImpl>(deviceId);
}

}  // namespace ss
