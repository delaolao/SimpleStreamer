#define _SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS 1
#include "ss/isource.h"
#include "ss/log.h"

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <type_traits>

namespace ss {

namespace {

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;
namespace wgdd = winrt::Windows::Graphics::DirectX::Direct3D11;
using DxgiAccess = ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;

// MinUpdateInterval 属于 IGraphicsCaptureSession3（Win11 23H2+ / SDK 10.0.26100+）。
// 用编译期能力探测兼容更老的 SDK（如 22621）：没有该成员就跳过帧率上限，
// 输出帧率下限由下游 CFR 整形器保证，不影响正确性（方案 §3.8 分级降级）。
template <typename T, typename = void>
struct HasMinUpdateInterval : std::false_type {};

template <typename T>
struct HasMinUpdateInterval<
    T, std::void_t<decltype(std::declval<T&>().MinUpdateInterval(
           std::declval<winrt::Windows::Foundation::TimeSpan>()))>> : std::true_type {};

// 必须在模板上下文里 if constexpr，否则被丢弃分支仍会做语义检查而报 C2039
template <typename Session>
void TrySetMinUpdateInterval(Session const& session, int fpsCap) {
    if constexpr (HasMinUpdateInterval<Session>::value) {
        try {
            const int cap = (fpsCap > 0) ? fpsCap : 30;
            session.MinUpdateInterval(std::chrono::milliseconds(1000 / cap));
        } catch (winrt::hresult_error const&) {
        }
        SS_LOG_INFO("wgc: MinUpdateInterval=%d ms", 1000 / ((fpsCap > 0) ? fpsCap : 30));
    } else {
        SS_LOG_INFO("wgc: 当前 SDK/系统不支持 MinUpdateInterval，帧率由 CFR 整形器控制");
    }
}

// 持有 WGC 帧：管线用完纹理后由析构函数 Close，避免帧池缓冲被永久占用
struct WgcFrameOwner final : IFrameOwner {
    wgc::Direct3D11CaptureFrame frame{nullptr};
    explicit WgcFrameOwner(wgc::Direct3D11CaptureFrame f) : frame(std::move(f)) {}
    ~WgcFrameOwner() override {
        if (frame) {
            try {
                frame.Close();
            } catch (...) {
            }
        }
    }
};

class WgcDesktopSource final : public IDesktopSource {
public:
    ~WgcDesktopSource() override { Stop(); }

    const wchar_t* Name() const override { return L"WGC 桌面采集"; }

    void SetErrorSink(ErrorSink sink) override { m_sink = std::move(sink); }

    HRESULT AttachDevice(ID3D11Device* dev) override {
        if (!dev) return E_INVALIDARG;
        m_device = dev;
        ComPtr<IDXGIDevice> dxgi;
        HRESULT hr = dev->QueryInterface(IID_PPV_ARGS(dxgi.GetAddressOf()));
        if (FAILED(hr)) return hr;
        winrt::com_ptr<IInspectable> insp;
        hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.put());
        if (FAILED(hr)) {
            SS_LOG_ERROR("wgc: CreateDirect3D11DeviceFromDXGIDevice %s", FormatHr(hr).c_str());
            return hr;
        }
        m_rtDevice = insp.as<wgdd::IDirect3DDevice>();
        return S_OK;
    }

    HRESULT EnumerateMonitors(std::vector<MonitorInfo>& out) override {
        out.clear();
        std::vector<HMONITOR> handles;
        EnumMonitors(out, handles);
        return out.empty() ? E_FAIL : S_OK;
    }

    HRESULT Start(int monitorIndex, int fpsCap) override {
        Stop();
        if (!m_rtDevice) {
            Report(ErrCode::E100, L"未初始化 D3D11 设备");
            return E_FAIL;
        }
        if (!wgc::GraphicsCaptureSession::IsSupported()) {
            Report(ErrCode::E100, L"系统不支持 Windows.Graphics.Capture（需 Windows 10 1803+）");
            return E_FAIL;
        }

        std::vector<MonitorInfo> mons;
        std::vector<HMONITOR> handles;
        EnumMonitors(mons, handles);
        if (mons.empty()) {
            Report(ErrCode::E105, L"未找到可采集的显示器");
            return E_FAIL;
        }
        int idx = monitorIndex;
        if (idx < 0 || idx >= (int)mons.size()) {
            idx = 0;
            for (size_t i = 0; i < mons.size(); ++i)
                if (mons[i].isPrimary) idx = (int)i;
        }

        try {
            auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem,
                                                        IGraphicsCaptureItemInterop>();
            winrt::com_ptr<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem> abiItem;
            HRESULT hr = interop->CreateForMonitor(
                handles[idx],
                winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                abiItem.put_void());
            if (FAILED(hr)) {
                SS_LOG_ERROR("wgc: CreateForMonitor %s", FormatHr(hr).c_str());
                Report(ErrCode::E100, L"创建采集项失败");
                return hr;
            }
            m_item = abiItem.as<wgc::GraphicsCaptureItem>();

            const auto size = m_item.Size();
            m_width = (u32)size.Width;
            m_height = (u32)size.Height;

            // 3 个缓冲：管线同一时刻只持有一帧，3 个足够且能吸收突发
            m_pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
                m_rtDevice, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, size);
            m_session = m_pool.CreateCaptureSession(m_item);
        } catch (winrt::hresult_error const& e) {
            SS_LOG_ERROR("wgc: 初始化异常 %s", FormatHr(e.code()).c_str());
            Report(ErrCode::E100, L"桌面采集初始化异常");
            return e.code();
        }

        // 三项可选能力：失败只降级，不致命（§3.8）
        try {
            m_session.IsCursorCaptureEnabled(true);
        } catch (winrt::hresult_error const& e) {
            SS_LOG_WARN("%s 光标采集不可用 %s", W2U(WarnName(WarnCode::W007)).c_str(),
                        FormatHr(e.code()).c_str());
        }
        try {
            m_session.IsBorderRequired(false);   // Win11 22H2+
        } catch (winrt::hresult_error const&) {
            SS_LOG_INFO("wgc: 本系统不支持关闭捕获边框（Win10 常态）");
        }
        TrySetMinUpdateInterval(m_session, fpsCap);

        m_token = m_pool.FrameArrived(
            [this](wgc::Direct3D11CaptureFramePool const&, winrt::Windows::Foundation::IInspectable const&) {
                OnFrameArrived();
            });
        m_closedToken = m_item.Closed(
            [this](wgc::GraphicsCaptureItem const&, winrt::Windows::Foundation::IInspectable const&) {
                Report(ErrCode::E104, L"桌面采集项已关闭");
            });

        try {
            m_session.StartCapture();
        } catch (winrt::hresult_error const& e) {
            SS_LOG_ERROR("wgc: StartCapture %s", FormatHr(e.code()).c_str());
            Report(ErrCode::E100, L"启动桌面采集失败");
            return e.code();
        }

        SS_LOG_INFO("wgc: start monitor=%d %ux%u fpsCap=%d", idx, m_width, m_height, fpsCap);
        return S_OK;
    }

    void Stop() override {
        if (m_pool) {
            try {
                if (m_token) m_pool.FrameArrived(m_token);
            } catch (...) {
            }
        }
        if (m_item && m_closedToken) {
            try {
                m_item.Closed(m_closedToken);
            } catch (...) {
            }
        }
        m_token = {};
        m_closedToken = {};
        if (m_session) {
            try {
                m_session.Close();
            } catch (...) {
            }
            m_session = nullptr;
        }
        if (m_pool) {
            try {
                m_pool.Close();
            } catch (...) {
            }
            m_pool = nullptr;
        }
        m_item = nullptr;
        std::lock_guard<std::mutex> lk(m_mu);
        m_pending = RawFrame();
    }

    bool TryGetLatest(RawFrame& out) override {
        std::lock_guard<std::mutex> lk(m_mu);
        if (!m_pending.valid) return false;
        out = std::move(m_pending);
        m_pending.Reset();
        return true;
    }

    u64 FrameCount() const { return m_frames.load(std::memory_order_relaxed); }

private:
    void Report(ErrCode code, const std::wstring& detail) {
        SS_LOG_ERROR("%s %s", W2U(ErrName(code)).c_str(), W2U(detail).c_str());
        if (m_sink) m_sink(code, detail);
    }

    void EnumMonitors(std::vector<MonitorInfo>& out, std::vector<HMONITOR>& handles) {
        struct Ctx {
            std::vector<MonitorInfo>* v;
            std::vector<HMONITOR>* h;
            int idx;
        } ctx{&out, &handles, 0};

        ::EnumDisplayMonitors(
            nullptr, nullptr,
            [](HMONITOR h, HDC, LPRECT, LPARAM p) -> BOOL {
                auto* c = reinterpret_cast<Ctx*>(p);
                MONITORINFOEXW mi{};
                mi.cbSize = sizeof(mi);
                if (!::GetMonitorInfoW(h, &mi)) return TRUE;
                MonitorInfo m;
                m.index = c->idx;
                m.deviceName = mi.szDevice;
                m.boundsPx = mi.rcMonitor;
                m.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
                m.dpi = 96;
                c->v->push_back(m);
                c->h->push_back(h);
                ++c->idx;
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&ctx));
    }

    void OnFrameArrived() {
        try {
            auto frame = m_pool.TryGetNextFrame();
            if (!frame) return;
            auto surf = frame.Surface();
            auto access = surf.as<DxgiAccess>();
            ComPtr<ID3D11Texture2D> tex;
            if (FAILED(access->GetInterface(IID_PPV_ARGS(tex.GetAddressOf()))) || !tex) return;

            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);

            RawFrame f;
            f.tex = tex;
            f.owner = std::make_shared<WgcFrameOwner>(frame);
            f.qpc100 = QpcNow100ns();
            f.width = d.Width;
            f.height = d.Height;
            f.format = d.Format;
            f.valid = true;

            {
                std::lock_guard<std::mutex> lk(m_mu);
                m_pending = std::move(f);   // 覆盖旧值：旧 owner 析构即 Close
            }
            m_frames.fetch_add(1, std::memory_order_relaxed);
        } catch (...) {
            // 帧回调里绝不抛异常给 WinRT
        }
    }

    ComPtr<ID3D11Device> m_device;
    wgdd::IDirect3DDevice m_rtDevice{nullptr};
    wgc::GraphicsCaptureItem m_item{nullptr};
    wgc::Direct3D11CaptureFramePool m_pool{nullptr};
    wgc::GraphicsCaptureSession m_session{nullptr};
    winrt::event_token m_token{};
    winrt::event_token m_closedToken{};

    std::mutex m_mu;
    RawFrame m_pending;
    std::atomic<u64> m_frames{0};

    u32 m_width = 0, m_height = 0;
    ErrorSink m_sink;
};

}  // namespace

std::unique_ptr<IDesktopSource> CreateWgcDesktopSource() {
    return std::make_unique<WgcDesktopSource>();
}

}  // namespace ss
