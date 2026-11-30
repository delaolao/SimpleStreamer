#include "ss/isource.h"
#include "ss/log.h"
#include "ss/audio_convert.h"

#include <chrono>
#include <condition_variable>
#include <mutex>

#include <mmdeviceapi.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>
#include <audioclient.h>
#include <avrt.h>

#include <algorithm>
#include <cstring>
#include <vector>

#pragma comment(lib, "avrt.lib")

namespace ss {

namespace {

constexpr u32 kBufferMs = 200;

bool IsFloatFormat(const WAVEFORMATEX* wf) {
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const auto* ex = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return ex->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    }
    return false;
}

int16_t ToS16(float v) {
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    return (int16_t)(v * 32767.0f);
}

class WasapiAudioSource final : public IAudioSource {
    friend struct ReaderGuard;

    struct ReaderGuard {
        explicit ReaderGuard(WasapiAudioSource* s) : self(s) {}
        ~ReaderGuard() {
            std::lock_guard<std::mutex> lk(self->m_stateMu);
            if (--self->m_readers == 0) self->m_stateCv.notify_all();
        }
        WasapiAudioSource* self;
    };

public:
public:
    ~WasapiAudioSource() override { Stop(); }

    void SetErrorSink(ErrorSink s) override { m_sink = std::move(s); }

    void GetStats(std::wstring& formatDesc, u64& dropped) override {
        formatDesc = m_formatDesc;
        dropped = m_dropped.load();
    }

    HRESULT Enumerate(std::vector<AudioDevice>& out) override {
        out.clear();
        if (!m_enum) {
            HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                          IID_PPV_ARGS(m_enum.GetAddressOf()));
            if (FAILED(hr)) return hr;
        }
        ComPtr<IMMDevice> def;
        std::wstring defId;
        if (SUCCEEDED(m_enum->GetDefaultAudioEndpoint(eCapture, eConsole, def.GetAddressOf()))) {
            LPWSTR id = nullptr;
            if (SUCCEEDED(def->GetId(&id)) && id) {
                defId = id;
                CoTaskMemFree(id);
            }
        }

        ComPtr<IMMDeviceCollection> coll;
        HRESULT hr = m_enum->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE,
                                                coll.GetAddressOf());
        if (FAILED(hr)) return hr;
        UINT n = 0;
        coll->GetCount(&n);
        for (UINT i = 0; i < n; ++i) {
            ComPtr<IMMDevice> d;
            if (FAILED(coll->Item(i, d.GetAddressOf()))) continue;
            LPWSTR id = nullptr;
            d->GetId(&id);
            AudioDevice ad;
            if (id) {
                ad.id = id;
                CoTaskMemFree(id);
            }
            ComPtr<IPropertyStore> ps;
            if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, ps.GetAddressOf()))) {
                PROPVARIANT v;
                PropVariantInit(&v);
                if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR)
                    ad.name = v.pwszVal;
                PropVariantClear(&v);
            }
            ad.isDefault = (!ad.id.empty() && ad.id == defId);
            if (!ad.name.empty()) out.push_back(std::move(ad));
        }
        return out.empty() ? E_FAIL : S_OK;
    }

    HRESULT Start(const std::wstring& deviceId) override {
        Stop();   // 清掉上一次的残留（Stop 会把 m_stopping 置真）
        {
            // 关键：复位停止标志。否则本次启动后 Read() 会立刻返回 0，
            // 表现为"设备打开成功但一点声音都没有"（所有音源全静音）。
            std::lock_guard<std::mutex> lk(m_stateMu);
            m_stopping = false;
            m_readers = 0;
        }
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      IID_PPV_ARGS(m_enum.GetAddressOf()));
        if (FAILED(hr)) return hr;

        // "__loopback__" = 采集系统正在播放的声音（桌面放视频/音乐的典型场景）
        m_loopback = (deviceId == L"__loopback__");
        ComPtr<IMMDevice> dev;
        if (m_loopback) {
            hr = m_enum->GetDefaultAudioEndpoint(eRender, eConsole, dev.GetAddressOf());
            SS_LOG_INFO("audio: 使用系统声音回环（默认播放设备）");
        } else if (deviceId.empty()) {
            hr = m_enum->GetDefaultAudioEndpoint(eCapture, eConsole, dev.GetAddressOf());
        } else {
            hr = m_enum->GetDevice(deviceId.c_str(), dev.GetAddressOf());
        }
        if (FAILED(hr)) {
            Report(ErrCode::E102, L"找不到麦克风设备");
            return hr;
        }

        hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void**>(m_client.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            Report(MapAudioDeviceHr(hr), L"激活音频客户端失败");
            return hr;
        }

        hr = m_client->GetMixFormat(&m_mix);
        if (FAILED(hr)) {
            Report(ErrCode::E102, L"读取混音格式失败");
            return hr;
        }
        m_isFloat = IsFloatFormat(m_mix);
        m_channels = m_mix->nChannels;
        m_rate = m_mix->nSamplesPerSec;
        m_bits = m_mix->wBitsPerSample ? m_mix->wBitsPerSample : 16;
        // 只支持 16/24/32 位整型与 float32。其它位深（如 8-bit 老设备）
        // 必须在启动时明确报错，而不是"打开成功但永远没有声音"。
        if (m_isFloat ? (m_bits != 32) : (m_bits != 16 && m_bits != 24 && m_bits != 32)) {
            wchar_t msg[128];
            std::swprintf(msg, 128, L"不支持的音频格式：%u 位 %s", m_bits,
                          m_isFloat ? L"float" : L"pcm");
            Report(ErrCode::E102, msg);
            return E_INVALIDARG;
        }
        m_blockAlign = m_mix->nBlockAlign;
        m_channelMask = 0;
        if (m_mix->cbSize >= 22) {   // WAVEFORMATEXTENSIBLE
            const WAVEFORMATEXTENSIBLE* we = (const WAVEFORMATEXTENSIBLE*)m_mix;
            m_channelMask = we->dwChannelMask;
        }
        m_rs.Reset();
        m_carry.clear();

        wchar_t desc[192];
        std::swprintf(desc, 192, L"%s %u Hz / %u ch / %u bit / %s",
                      m_loopback ? L"loopback" : L"mic", m_rate, m_channels,
                      m_mix->wBitsPerSample, m_isFloat ? L"float" : L"pcm");
        m_formatDesc = desc;
        m_dropped = 0;

        if (!m_event) m_event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        if (m_loopback) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
        hr = m_client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, kBufferMs * 10000, 0, m_mix,
                                  nullptr);
        if (FAILED(hr)) {
            Report(MapAudioDeviceHr(hr), L"初始化音频客户端失败");
            return hr;
        }
        m_client->SetEventHandle(m_event);

        hr = m_client->GetService(__uuidof(IAudioCaptureClient),
                                  reinterpret_cast<void**>(m_cap.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            Report(ErrCode::E102, L"获取采集接口失败");
            return hr;
        }
        hr = m_client->Start();
        if (FAILED(hr)) {
            Report(ErrCode::E102, L"启动音频采集失败");
            return hr;
        }
        SS_LOG_INFO("audio: start %s", W2U(m_formatDesc).c_str());
        return S_OK;
    }

    void Stop() override {
        // 关键：Read() 可能正阻塞在 WaitForSingleObject(m_event) 上。
        // 直接 CloseHandle + Reset(m_cap) 会让它等在已关闭（甚至被复用的）句柄上，
        // 随后解引用空指针 —— 实测表现为崩溃 0xC0000005。
        // 正确做法：置停止标志 → 唤醒等待 → 等所有 Read 退出 → 再释放。
        bool drained = true;
        {
            std::unique_lock<std::mutex> lk(m_stateMu);
            if (m_stopping) return;
            m_stopping = true;
            if (m_readers > 0 && m_event) ::SetEvent(m_event);
            drained = m_stateCv.wait_for(lk, std::chrono::milliseconds(2000),
                                         [this] { return m_readers == 0; });
        }
        if (!drained) {
            // 读者 2 秒还没退出来：绝不能释放句柄/接口，否则就是访问违例。
            // 宁可把这一份设备对象泄漏掉（进程退出时由系统回收），也不要崩。
            SS_LOG_ERROR("audio: 停止时仍有读者未退出，跳过资源释放以避免崩溃");
            return;
        }
        if (m_client) {
            m_client->Stop();
            m_client.Reset();
        }
        m_cap.Reset();
        if (m_mix) {
            CoTaskMemFree(m_mix);
            m_mix = nullptr;
        }
        if (m_event) {
            ::CloseHandle(m_event);
            m_event = nullptr;
        }
        m_carry.clear();
    }

    int Read(i16* dst, int frames, u32 timeoutMs) override {
        if (!dst || frames <= 0) return 0;
        {
            std::lock_guard<std::mutex> lk(m_stateMu);
            if (m_stopping || !m_cap) return 0;
            ++m_readers;
        }
        ReaderGuard guard(this);   // 离开作用域时退出登记
        int produced = 0;

        // 先吐出上次残留
        if (!m_carry.empty()) {
            const int n = std::min<int>((int)(m_carry.size() / 2), frames);
            std::memcpy(dst, m_carry.data(), (size_t)n * 2 * sizeof(i16));
            m_carry.erase(m_carry.begin(), m_carry.begin() + (size_t)n * 2);
            produced += n;
            if (produced >= frames) return produced;
        }

        ::WaitForSingleObject(m_event, timeoutMs);

        for (;;) {
            if (m_stopping) break;
            UINT32 packet = 0;
            if (FAILED(m_cap->GetNextPacketSize(&packet)) || packet == 0) break;
            BYTE* data = nullptr;
            UINT32 got = 0;
            DWORD flags = 0;
            if (FAILED(m_cap->GetBuffer(&data, &got, &flags, nullptr, nullptr))) break;

            if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && data) {
                AppendConverted(data, got);
            } else {
                // 静音包也必须走同一套转换：否则 44.1k 设备在静音期只产出 44.1k 帧、
                // 重采样相位也不推进，恢复声音时会出现时间线漂移或跳变。
                const size_t bytes = (size_t)got * (m_blockAlign ? m_blockAlign : m_channels * 4);
                if (m_zeroBuf.size() < bytes) m_zeroBuf.assign(bytes, 0);
                AppendConverted(m_zeroBuf.data(), got);
            }
            m_cap->ReleaseBuffer(got);

            const int n = std::min<int>((int)(m_carry.size() / 2), frames - produced);
            if (n > 0) {
                std::memcpy(dst + (size_t)produced * 2, m_carry.data(), (size_t)n * 2 * sizeof(i16));
                m_carry.erase(m_carry.begin(), m_carry.begin() + (size_t)n * 2);
                produced += n;
            }
            if (produced >= frames) break;
        }
        return produced;
    }

private:
    void Report(ErrCode code, const std::wstring& detail) {
        SS_LOG_ERROR("%s %s", W2U(ErrName(code)).c_str(), W2U(detail).c_str());
        if (m_sink) m_sink(code, detail);
    }

    // 统一转成 48k/2ch/16bit。混音格式通常是 48k float，因此常态路径是
    // "float32 -> int16 + 单声道复制"，不需要重采样。
    // 把设备给的任意格式统一成 48k/2ch/s16（重采样、位深、下混都在 audio_convert 里）
    void AppendConverted(const BYTE* data, UINT32 frames) {
        if (!data || frames == 0) return;
        PcmFormat fmt;
        fmt.rate = m_rate;
        fmt.channels = m_channels;
        fmt.bits = m_bits;
        fmt.isFloat = m_isFloat;
        fmt.blockAlign = m_blockAlign;
        fmt.channelMask = m_channelMask;
        AppendPcm48(data, frames, fmt, m_rs, m_carry);
    }
    ComPtr<IMMDeviceEnumerator> m_enum;
    ComPtr<IAudioClient> m_client;

    // Read/Stop 之间的生命周期保护：Stop 必须等所有 Read 退出后才能释放设备
    std::mutex m_stateMu;
    std::condition_variable m_stateCv;
    int m_readers = 0;
    std::atomic<bool> m_stopping{false};
    ComPtr<IAudioCaptureClient> m_cap;
    WAVEFORMATEX* m_mix = nullptr;
    HANDLE m_event = nullptr;

    bool m_loopback = false;
    bool m_isFloat = true;
    u32 m_channels = 1;
    u32 m_rate = 48000;
    u32 m_bits = 16;        // 容器位深（16/24/32）
    u32 m_blockAlign = 0;   // 每帧字节数，来自 WAVEFORMATEX
    u32 m_channelMask = 0;  // WAVEFORMATEXTENSIBLE 通道掩码
    ResampleState m_rs;     // 重采样相位（跨块连续，避免块边界咔哒声）
    std::wstring m_formatDesc;
    std::vector<i16> m_carry;
    std::vector<u8> m_zeroBuf;   // 静音包转换用的零缓冲
    std::atomic<u64> m_dropped{0};
    ErrorSink m_sink;
};

}  // namespace

std::unique_ptr<IAudioSource> CreateWasapiAudioSource() {
    return std::make_unique<WasapiAudioSource>();
}

}  // namespace ss
