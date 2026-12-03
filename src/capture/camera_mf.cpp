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

        ComPtr<IMFAttributes> attrs;
        HRESULT hr = MFCreateAttributes(attrs.GetAddressOf(), 2);
        if (FAILED(hr)) return hr;
        attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                       MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        if (!deviceId.empty())
            attrs->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                             deviceId.c_str());

        IMFActivate** devs = nullptr;
        UINT32 count = 0;
        hr = MFEnumDeviceSources(attrs.Get(), &devs, &count);
        if (FAILED(hr) || count == 0) {
            if (devs) CoTaskMemFree(devs);
            Report(ErrCode::E101, L"未找到摄像头");
            return E_FAIL;
        }

        ComPtr<IMFMediaSource> src;
        hr = devs[0]->ActivateObject(IID_PPV_ARGS(src.GetAddressOf()));
        for (UINT32 i = 0; i < count; ++i) devs[i]->Release();
        CoTaskMemFree(devs);
        if (FAILED(hr)) {
            Report(MapCameraOpenHr(hr), L"打开摄像头失败 " + U2W(FormatHr(hr)));
            return hr;
        }

        ComPtr<IMFAttributes> rattr;
        MFCreateAttributes(rattr.GetAddressOf(), 3);
        rattr->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
        rattr->SetUINT32(MF_LOW_LATENCY, TRUE);
        rattr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);

        hr = MFCreateSourceReaderFromMediaSource(src.Get(), rattr.Get(),
                                                m_reader.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            Report(MapCameraOpenHr(hr), L"创建 SourceReader 失败");
            return hr;
        }

        // 首选 NV12 1280x720@30
        bool usesNative = false;
        hr = SetType(MFVideoFormat_NV12, 1280, 720, 30);
        if (FAILED(hr)) {
            SS_LOG_WARN("camera: NV12 1280x720@30 不接受（%s），尝试 YUY2",
                        FormatHr(hr).c_str());
            hr = SetType(MFVideoFormat_YUY2, 1280, 720, 30);
            usesNative = true;
        }
        if (FAILED(hr)) {
            SS_LOG_WARN("camera: YUY2 也不接受，改用设备当前格式");
            usesNative = true;
        }

        ComPtr<IMFMediaType> actual;
        hr = m_reader->GetCurrentMediaType(kFirstVideo,
                                           actual.GetAddressOf());
        if (FAILED(hr)) {
            Report(ErrCode::E101, L"读取摄像头格式失败");
            return hr;
        }
        UINT32 w = 0, h = 0, num = 0, den = 1;
        MFGetAttributeSize(actual.Get(), MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(actual.Get(), MF_MT_FRAME_RATE, &num, &den);
        GUID sub{};
        actual->GetGUID(MF_MT_SUBTYPE, &sub);

        bool okFmt = false;
        const DXGI_FORMAT dxgi = DxgiOf(sub, okFmt);
        if (!okFmt) {
            Report(ErrCode::E101, L"摄像头格式不受支持（仅 NV12 / YUY2）");
            return E_FAIL;
        }
        m_width = w;
        m_height = h;
        m_format = dxgi;
        LONG stride = MFGetAttributeUINT32(actual.Get(), MF_MT_DEFAULT_STRIDE, w);
        if (stride < 0) stride = -stride;
        m_stride = (u32)stride;
        converted = usesNative;
        SS_LOG_INFO("camera: %ux%u @%u/%u dxgi=%u stride=%u native=%d", w, h, num, den,
                    (unsigned)dxgi, m_stride, usesNative ? 1 : 0);

        // 上传纹理环（3 张，避免管线读到正在写的纹理）
        for (int i = 0; i < 3; ++i) {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = w;
            d.Height = h;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = dxgi;
            d.SampleDesc = {1, 0};
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            hr = m_device->CreateTexture2D(&d, nullptr, m_tex[i].ReleaseAndGetAddressOf());
            if (SUCCEEDED(hr)) m_fence[i] = CreateGpuFence(m_device.Get());
            if (FAILED(hr)) {
                d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                hr = m_device->CreateTexture2D(&d, nullptr, m_tex[i].ReleaseAndGetAddressOf());
            if (SUCCEEDED(hr)) m_fence[i] = CreateGpuFence(m_device.Get());
            }
            if (FAILED(hr)) {
                Report(ErrCode::E101, L"创建摄像头纹理失败");
                return hr;
            }
        }

        m_run = true;
        m_thread = std::thread([this] { Loop(); });
        return S_OK;
    }

    void Stop() override {
        m_run = false;
        // worker 可能正阻塞在 ReadSample 上（设备被占用/异常时不返回）。
        // 先 Flush 打断，再有界等待；等不到就放弃 —— 但放弃之后**绝不能**释放
        // m_reader / 纹理：线程还在用它们，释放就是 0xC000070A 崩溃。
        if (m_reader) m_reader->Flush(kFirstVideo);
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

    void Loop() {
        int ring = 0;
        bool lost = false;
        while (m_run.load(std::memory_order_relaxed)) {
            DWORD idx = 0, flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            HRESULT hr = m_reader->ReadSample(kFirstVideo, 0, &idx,
                                              &flags, &ts, sample.GetAddressOf());
            if (FAILED(hr)) {
                if (m_run.load()) {
                    // 运行中读帧失败是"设备断开"，不是"打不开摄像头"（E101 会误导）
                    SS_LOG_WARN("camera: 读取失败 %s", FormatHr(hr).c_str());
                    Report(ErrCode::E104, L"摄像头已断开");
                    lost = true;
                }
                break;
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                if (m_run.load()) {
                    Report(ErrCode::E104, L"摄像头已断开");
                    lost = true;
                }
                break;
            }
            if (flags & MF_SOURCE_READERF_STREAMTICK) continue;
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
                m_lost = false;
            }
            buf->Unlock();
        }

        if (lost) {
            // 必须释放 SourceReader：摄像头被别的程序独占后读帧会持续失败，
            // 不释放的话本进程会一直占着设备，用户即使关掉占用方也无法恢复
            // （实测 Chrome 关掉后 SimpleStreamer 仍报 "Could not RenderStream"）。
            m_lost = true;   // 仅标记，供"冻结提示"用；采集结构保持 v0.6.5 原样
            m_run = false;
            m_reader.Reset();
            std::lock_guard<std::mutex> lk(m_mu);
            m_pending = RawFrame();   // 由上层按 E104「画面已冻结」降级
        }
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
    std::atomic<bool> m_lost{false};
    std::mutex m_mu;
    RawFrame m_pending;
    u32 m_width = 0, m_height = 0, m_stride = 0;
    DXGI_FORMAT m_format = DXGI_FORMAT_UNKNOWN;
    ErrorSink m_sink;
};

}  // namespace

std::unique_ptr<ICameraSource> CreateMfCameraSource() {
    return std::make_unique<MfCameraSource>();
}

}  // namespace ss
