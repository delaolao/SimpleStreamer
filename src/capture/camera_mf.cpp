#include "ss/isource.h"
#include "ss/gpu.h"
#include "ss/log.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <atomic>
#include <mutex>
#include <thread>

namespace ss {

namespace {

// MF_SOURCE_READER_FIRST_VIDEO_STREAM 是 -4，直接传给 DWORD 参数会有符号告警
constexpr DWORD kFirstVideo = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;

inline DXGI_FORMAT DxgiOf(const GUID& sub, bool& ok) {
    ok = true;
    if (sub == MFVideoFormat_NV12) return DXGI_FORMAT_NV12;
    if (sub == MFVideoFormat_YUY2) return DXGI_FORMAT_YUY2;
    ok = false;
    return DXGI_FORMAT_UNKNOWN;
}

class MfCameraSource final : public ICameraSource {
public:
    ~MfCameraSource() override { Stop(); }

    const wchar_t* Name() const override { return L"MF 摄像头"; }
    void SetErrorSink(ErrorSink s) override { m_sink = std::move(s); }
    u64 FrameCount() const override { return m_frames.load(std::memory_order_relaxed); }
    bool Lost() const override { return m_lost.load(); }
    u64 SkippedFrames() const override { return m_skipped.load(std::memory_order_relaxed); }

    HRESULT AttachDevice(ID3D11Device* dev) override {
        if (!dev) return E_INVALIDARG;
        m_device = dev;
        dev->GetImmediateContext(m_ctx.ReleaseAndGetAddressOf());
        return m_ctx ? S_OK : E_FAIL;
    }

    HRESULT Enumerate(std::vector<CameraInfo>& out) override {
        out.clear();
        ComPtr<IMFAttributes> attrs;
        HRESULT hr = MFCreateAttributes(attrs.GetAddressOf(), 1);
        if (FAILED(hr)) return hr;
        attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                       MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

        IMFActivate** devs = nullptr;
        UINT32 count = 0;
        hr = MFEnumDeviceSources(attrs.Get(), &devs, &count);
        if (FAILED(hr)) return hr;
        for (UINT32 i = 0; i < count; ++i) {
            WCHAR* name = nullptr;
            UINT32 len = 0;
            WCHAR* link = nullptr;
            CameraInfo ci;
            if (SUCCEEDED(devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME,
                                                      &name, &len))) {
                ci.name = name;
                CoTaskMemFree(name);
            }
            if (SUCCEEDED(devs[i]->GetAllocatedString(
                    MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &len))) {
                ci.id = link;
                CoTaskMemFree(link);
            }
            if (!ci.name.empty()) out.push_back(std::move(ci));
            devs[i]->Release();
        }
        CoTaskMemFree(devs);
        return out.empty() ? E_FAIL : S_OK;
    }

    HRESULT Start(const std::wstring& deviceId, bool& converted) override {
        Stop();
        converted = false;
        if (!m_device) {
            Report(ErrCode::E101, L"未初始化 D3D11 设备");
            return E_FAIL;
        }
        m_deviceId = deviceId;   // 记住，重连时用
        bool usesNative = false;
        HRESULT hr = OpenReader(usesNative);
        if (FAILED(hr)) {
            Report(MapCameraOpenHr(hr), L"打开摄像头失败");
            return hr;
        }
        hr = EnsureTextures();
        if (FAILED(hr)) {
            Report(ErrCode::E101, L"创建摄像头纹理失败");
            return hr;
        }
        converted = usesNative;
        m_lost = false;
        m_run = true;
        m_loopDone = false;
        m_lastFrameMs = ::GetTickCount64();
        m_forceLost = false;
        m_watch = std::thread([this] { Watchdog(); });
        m_thread = std::thread([this] { Loop(); });
        return S_OK;
    }

    // 打开（或重新打开）设备并配置格式。重连时复用同一份逻辑。
    HRESULT OpenReader(bool& usesNative) {
        usesNative = false;
        ComPtr<IMFAttributes> attrs;
        HRESULT hr = MFCreateAttributes(attrs.GetAddressOf(), 2);
        if (FAILED(hr)) return hr;
        attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                       MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        if (!m_deviceId.empty())
            attrs->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                             m_deviceId.c_str());

        IMFActivate** devs = nullptr;
        UINT32 count = 0;
        hr = MFEnumDeviceSources(attrs.Get(), &devs, &count);
        if (FAILED(hr) || count == 0) {
            if (devs) CoTaskMemFree(devs);
            return E_FAIL;
        }
        ComPtr<IMFMediaSource> src;
        hr = devs[0]->ActivateObject(IID_PPV_ARGS(src.GetAddressOf()));
        for (UINT32 i = 0; i < count; ++i) devs[i]->Release();
        CoTaskMemFree(devs);
        if (FAILED(hr)) return hr;

        ComPtr<IMFAttributes> rattr;
        MFCreateAttributes(rattr.GetAddressOf(), 3);
        rattr->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
        rattr->SetUINT32(MF_LOW_LATENCY, TRUE);
        rattr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);

        hr = MFCreateSourceReaderFromMediaSource(src.Get(), rattr.Get(),
                                                m_reader.ReleaseAndGetAddressOf());
        if (FAILED(hr)) return hr;

        hr = SetType(MFVideoFormat_NV12, 1280, 720, 30);
        if (FAILED(hr)) {
            hr = SetType(MFVideoFormat_YUY2, 1280, 720, 30);
            usesNative = true;
        }
        if (FAILED(hr)) usesNative = true;

        ComPtr<IMFMediaType> actual;
        hr = m_reader->GetCurrentMediaType(kFirstVideo, actual.GetAddressOf());
        if (FAILED(hr)) return hr;
        UINT32 w = 0, h = 0, num = 0, den = 1;
        MFGetAttributeSize(actual.Get(), MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(actual.Get(), MF_MT_FRAME_RATE, &num, &den);
        GUID sub{};
        actual->GetGUID(MF_MT_SUBTYPE, &sub);
        bool okFmt = false;
        const DXGI_FORMAT dxgi = DxgiOf(sub, okFmt);
        if (!okFmt) { m_reader.Reset(); return E_FAIL; }
        m_width = w;
        m_height = h;
        m_format = dxgi;
        LONG stride = MFGetAttributeUINT32(actual.Get(), MF_MT_DEFAULT_STRIDE, w);
        if (stride < 0) stride = -stride;
        m_stride = (u32)stride;
        SS_LOG_INFO("camera: %ux%u @%u/%u dxgi=%u stride=%u native=%d", w, h, num, den,
                    (unsigned)dxgi, m_stride, usesNative ? 1 : 0);
        return S_OK;
    }

    // 按当前格式准备纹理环（尺寸变化时重建）
    HRESULT EnsureTextures() {
        if (m_tex[0] && m_texW == m_width && m_texH == m_height && m_texFmt == m_format)
            return S_OK;
        for (auto& t : m_tex) t.Reset();
        for (auto& f : m_fence) f.reset();
        for (int i = 0; i < kTexCount; ++i) {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = m_width;
            d.Height = m_height;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = m_format;
            d.SampleDesc = {1, 0};
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            HRESULT hr = m_device->CreateTexture2D(&d, nullptr, m_tex[i].ReleaseAndGetAddressOf());
            if (FAILED(hr)) {
                d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                hr = m_device->CreateTexture2D(&d, nullptr, m_tex[i].ReleaseAndGetAddressOf());
            }
            if (FAILED(hr)) return hr;
            m_fence[i] = CreateGpuFence(m_device.Get());
        }
        m_texW = m_width;
        m_texH = m_height;
        m_texFmt = m_format;
        for (int i = 0; i < kTexCount; ++i) m_texUsed[i] = false;
        m_lastSlot = -1;
        return S_OK;
    }


    void Stop() override {
        m_run = false;
        // worker 可能正阻塞在 ReadSample 上（设备被占用/异常时不返回）。
        // 先 Flush 打断，再有界等待；等不到就放弃 —— 但放弃之后**绝不能**释放
        // m_reader / 纹理：线程还在用它们，释放就是 0xC000070A 崩溃。
        if (m_reader) m_reader->Flush(kFirstVideo);
        if (m_watch.joinable()) m_watch.join();
        if (m_thread.joinable()) {
            bool done = false;
            for (int i = 0; i < 30 && !done; ++i) {   // 最多 3 秒
                done = m_loopDone.load(std::memory_order_acquire);
                if (!done) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (done) {
                m_thread.join();
            } else {
                SS_LOG_ERROR("camera: 采集线程 3 秒未退出，放弃 join（资源整体泄漏，避免崩溃）");
                m_abandoned = true;
                m_thread.detach();
                return;   // 什么都不释放：线程还在用 m_reader / m_tex
            }
        }
        if (m_reader) m_reader.Reset();
        {
            std::lock_guard<std::mutex> lk(m_mu);
            m_pending = RawFrame();
        }
        for (auto& t : m_tex) t.Reset();
    }

    bool Abandoned() const override { return m_abandoned; }

    bool TryGetLatest(RawFrame& out) override {
        std::lock_guard<std::mutex> lk(m_mu);
        if (!m_pending.valid) return false;
        out = std::move(m_pending);
        m_pending.Reset();
        return true;
    }

private:
    HRESULT SetType(const GUID& sub, UINT32 w, UINT32 h, UINT32 fps) {
        ComPtr<IMFMediaType> mt;
        HRESULT hr = MFCreateMediaType(mt.GetAddressOf());
        if (FAILED(hr)) return hr;
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, sub);
        MFSetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, fps, 1);
        mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        return m_reader->SetCurrentMediaType(kFirstVideo, nullptr,
                                             mt.Get());
    }

    void Report(ErrCode code, const std::wstring& detail) {
        SS_LOG_ERROR("%s %s", W2U(ErrName(code)).c_str(), W2U(detail).c_str());
        if (m_sink) m_sink(code, detail);
    }

    // 看门狗：拔掉 USB 摄像头时 MF 的 ReadSample 会一直阻塞，循环根本没机会发现，
    // 所以这里 3 秒没出帧就主动 Flush 打断读取，并标记失联交给外层重连。
    void Watchdog() {
        while (m_run.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            if (!m_run.load(std::memory_order_relaxed)) break;
            const u64 now = ::GetTickCount64();
            // 从没出过帧（启动 / 重连后一直没画面）：给 5 秒宽限，且按"没有画面"提示，
            // 不能说成"中途断开"——那是误导，老师会以为刚才还好好的。
            const bool everHadFrame = m_gotAnyFrame.load(std::memory_order_relaxed);
            const u64 grace = everHadFrame ? 3000 : 5000;
            if (now - m_lastFrameMs.load(std::memory_order_relaxed) < grace) continue;
            if (!m_lost.exchange(true)) {
                m_lostSinceMs = now;
                if (everHadFrame) {
                    SS_LOG_WARN("camera: 3 秒没有画面，判定设备失联，中断读取");
                    Report(ErrCode::E104, L"摄像头已断开");
                } else {
                    SS_LOG_WARN("camera: 5 秒内没有收到任何画面，尝试重新打开");
                    Report(ErrCode::E101, L"摄像头没有画面");
                }
            } else if (m_lostSinceMs && now - m_lostSinceMs > 60000) {
                if (!m_giveUp.exchange(true))
                    SS_LOG_ERROR("camera: 重连 60 秒仍无画面，放弃（请重新开始推流）");
                continue;
            }
            if (m_giveUp.load()) continue;
            m_forceLost = true;
            ComPtr<IMFSourceReader> r = m_reader;
            if (r) r->Flush(kFirstVideo);
            m_lastFrameMs = now;
        }
    }

    // 失联后每 2 秒重试一次，最多 60 秒；成功返回 true
    bool TryReopen() {
        if (m_giveUp.load()) return false;
        const u64 startMs = ::GetTickCount64();
        int attempt = 0;
        while (m_run.load(std::memory_order_relaxed)) {
            if (::GetTickCount64() - startMs > 60000) {
                SS_LOG_ERROR("camera: 重连超时（60 秒），放弃");
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2000));
            if (!m_run.load(std::memory_order_relaxed)) return false;
            ++attempt;
            bool conv = false;
            if (SUCCEEDED(OpenReader(conv)) && SUCCEEDED(EnsureTextures())) {
                // 不清 m_lost：只有真正出帧才算恢复，否则 60 秒计时会被反复重置
                SS_LOG_INFO("camera: 第 %d 次重连成功，恢复出帧", attempt);
                return true;
            }
            SS_LOG_WARN("camera: 第 %d 次重连失败，2 秒后再试", attempt);
        }
        return false;
    }

    void Loop() {
        int ring = 0;
        bool lost = false;
        while (m_run.load(std::memory_order_relaxed)) {
            if (!m_reader) {          // 失联后重新打开设备
                if (!TryReopen()) break;
                lost = false;
            }
            DWORD idx = 0, flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            HRESULT hr = S_OK;
            if (m_forceLost.exchange(false)) {   // 看门狗判定失联：跳出读循环去重连
                lost = true;
                goto read_end;
            }
            hr = m_reader->ReadSample(kFirstVideo, 0, &idx,
                                          &flags, &ts, sample.GetAddressOf());
            if (FAILED(hr)) {
                if (m_run.load()) {
                    // 运行中读帧失败属于"设备断开"，不是"打不开摄像头"（E101 会误导）
                    // 运行中读帧失败：区分"被占用"与"设备断开"
                    if ((unsigned)hr == 0xC00D3704u) {   // MF_E_HW_MFT_FAILED_START_STREAMING
                        if (!m_lost.exchange(true))
                            Report(ErrCode::E103, L"摄像头被其它程序占用");
                    } else {
                        SS_LOG_WARN("camera: 读取失败 %s", FormatHr(hr).c_str());
                    }
                }
                goto read_end;

            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                if (m_run.load()) {
                    Report(ErrCode::E104, L"摄像头已断开");
                    lost = true;
                }
                goto read_end;
            }
            if (!sample) continue;

            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(sample->ConvertToContiguousBuffer(buf.GetAddressOf())) || !buf) continue;
            BYTE* data = nullptr;
            DWORD len = 0;
            if (FAILED(buf->Lock(&data, nullptr, &len))) continue;
            if (data && len >= (size_t)m_stride * m_height * 3 / 2) {
                // 选一张"GPU 已用完"的纹理：合成器读完会 MarkUsed，这里没就绪就换下一张；
                // 三张都还在用就丢掉这一帧 —— 宁可少一帧，也不要在合成器读的时候覆写。
                int slot = -1;
                {
                    GpuGuard gpu;
                    for (int k = 0; k < kTexCount; ++k) {
                        const int c = (ring + k) % kTexCount;
                        // 未上膛（从没被读）或 GPU 已越过标记 → 可复用
                        if (!m_texUsed[c] || m_fence[c]->Ready(m_ctx.Get())) {
                            slot = c;
                            break;
                        }
                    }
                    if (slot >= 0) {
                        m_ctx->UpdateSubresource(m_tex[slot].Get(), 0, nullptr, data, m_stride,
                                                 m_stride * m_height);
                        m_texUsed[slot] = true;
                        ring = (slot + 1) % kTexCount;
                    }
                }
                if (slot < 0) {
                    ++m_skipped;
                    buf->Unlock();
                    continue;
                }
                RawFrame f;
                f.tex = m_tex[slot];
                f.fence = m_fence[slot];
                f.qpc100 = QpcNow100ns();
                f.width = m_width;
                f.height = m_height;
                f.format = m_format;
                f.valid = true;
                {
                    std::lock_guard<std::mutex> lk(m_mu);
                    m_pending = std::move(f);
                }
                m_frames.fetch_add(1, std::memory_order_relaxed);
                m_lastFrameMs.store(::GetTickCount64(), std::memory_order_relaxed);
                m_gotAnyFrame = true;
                if (m_lost.exchange(false)) {
                    m_lostSinceMs = 0;
                    SS_LOG_INFO("camera: 画面已恢复");
                }
            }
            buf->Unlock();
        }

    read_end:
        if (lost && m_run.load(std::memory_order_relaxed)) {
            // 设备失联：释放 SourceReader（否则一直占着设备），
            // 但**不退出线程** —— 外层会每 2 秒重试重连。
            m_reader.Reset();
            if (!m_lost.exchange(true)) {
                SS_LOG_WARN("camera: 设备失联，画面冻结，开始自动重连");
                Report(ErrCode::E104, L"摄像头已断开");
            }
        }
        }   // while (m_run)
        m_loopDone.store(true, std::memory_order_release);   // 通知 Stop() 可以安全 join
    }

    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_ctx;
    ComPtr<IMFSourceReader> m_reader;
    static constexpr int kTexCount = 3;
    ComPtr<ID3D11Texture2D> m_tex[kTexCount];
    std::shared_ptr<GpuFence> m_fence[kTexCount];
    bool m_texUsed[kTexCount] = {false, false, false};
    int m_lastSlot = -1;   // 最近一次交给合成器的纹理下标
    std::atomic<u64> m_skipped{0};   // 因三张纹理都在用而丢掉的帧数
    std::atomic<bool> m_loopDone{false};   // 采集线程已退出（Stop 的有界等待用）
    bool m_abandoned = false;   // 停止时线程卡死，资源不释放
    std::thread m_thread;
    std::atomic<bool> m_run{false};
    std::atomic<u64> m_frames{0};
    std::mutex m_mu;
    RawFrame m_pending;
    u32 m_width = 0, m_height = 0, m_stride = 0;
    DXGI_FORMAT m_format = DXGI_FORMAT_UNKNOWN;
    std::wstring m_deviceId;   // 重连时用
    u32 m_texW = 0, m_texH = 0;
    DXGI_FORMAT m_texFmt = DXGI_FORMAT_UNKNOWN;
    std::atomic<bool> m_lost{false};   // 失联中（画面冻结），供冻结提示用
    std::atomic<u64> m_lastFrameMs{0};   // 最近一次出帧时刻（看门狗用）
    std::atomic<bool> m_forceLost{false};   // 看门狗判定失联
    std::atomic<bool> m_gotAnyFrame{false};   // 是否出过帧（区分"启动无画面"与"中途断开"）
    std::atomic<u64> m_lostSinceMs{0};   // 失联起始时刻（60 秒后放弃）
    std::atomic<bool> m_giveUp{false};
    std::thread m_watch;
    ErrorSink m_sink;
};

}  // namespace

std::unique_ptr<ICameraSource> CreateMfCameraSource() {
    return std::make_unique<MfCameraSource>();
}

}  // namespace ss
