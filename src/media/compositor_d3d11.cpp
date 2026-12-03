#include "ss/icompositor.h"
#include "ss/gpu.h"
#include "ss/log.h"

#include <algorithm>
#include <map>
#include <vector>

namespace ss {

namespace {

RECT FitLetterbox(u32 srcW, u32 srcH, u32 dstW, u32 dstH) {
    const double sx = (double)dstW / (double)srcW;
    const double sy = (double)dstH / (double)srcH;
    const double s = (sx < sy) ? sx : sy;
    int w = (int)(srcW * s + 0.5);
    int h = (int)(srcH * s + 0.5);
    w &= ~1;
    h &= ~1;
    if (w > (int)dstW) w = (int)dstW & ~1;
    if (h > (int)dstH) h = (int)dstH & ~1;
    const int x = ((int)dstW - w) / 2;
    const int y = ((int)dstH - h) / 2;
    return RECT{x, y, x + w, y + h};
}

void SetColorSpace(ID3D11VideoContext* ctx, ID3D11VideoProcessor* vp) {
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs{};
    cs.Usage = 0;
    cs.RGB_Range = 0;
    cs.YCbCr_Matrix = 1;
    cs.YCbCr_xvYCC = 0;
    cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    ctx->VideoProcessorSetStreamColorSpace(vp, 0, &cs);
    ctx->VideoProcessorSetOutputColorSpace(vp, &cs);
}

struct Processor {
    ComPtr<ID3D11VideoProcessorEnumerator> en;
    ComPtr<ID3D11VideoProcessor> vp;
    // 输出视图按目标纹理缓存（纹理池是动态的，不能用固定下标）
    std::map<ID3D11Texture2D*, ComPtr<ID3D11VideoProcessorOutputView>> outViews;
    u32 inW = 0, inH = 0;

    bool Matches(u32 w, u32 h) const { return vp && inW == w && inH == h; }
    void Reset() {
        outViews.clear();
        en.Reset();
        vp.Reset();
        inW = inH = 0;
    }
};

HRESULT CreateProcessor(ID3D11VideoDevice* vdev, u32 inW, u32 inH, u32 outW, u32 outH,
                        Processor& p) {
    p.Reset();
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = inW;
    desc.InputHeight = inH;
    desc.OutputWidth = outW;
    desc.OutputHeight = outH;
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    HRESULT hr = vdev->CreateVideoProcessorEnumerator(&desc, p.en.ReleaseAndGetAddressOf());
    if (FAILED(hr)) return hr;
    hr = vdev->CreateVideoProcessor(p.en.Get(), 0, p.vp.ReleaseAndGetAddressOf());
    if (FAILED(hr)) return hr;
    p.inW = inW;
    p.inH = inH;
    return S_OK;
}

}  // namespace

class D3DCompositor final : public IVideoCompositor {
public:
    ~D3DCompositor() override = default;

    HRESULT Init(ID3D11Device* dev, ID3D11DeviceContext* ctx, u32 outW, u32 outH,
                 bool pipEnabled) override {
        if (!dev || !ctx) return E_INVALIDARG;
        m_dev = dev;
        m_ctx = ctx;
        m_outW = outW & ~1u;
        m_outH = outH & ~1u;
        m_pip = pipEnabled;
        if (m_outW == 0 || m_outH == 0) return E_INVALIDARG;

        HRESULT hr = dev->QueryInterface(IID_PPV_ARGS(m_vdev.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) return hr;
        hr = ctx->QueryInterface(IID_PPV_ARGS(m_vctx.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) return hr;

        if (!CreateBlackTexture()) return E_FAIL;
        for (int i = 0; i < 3; ++i) {
            ComPtr<ID3D11Texture2D> t;
            if (!CreateOutputTexture(t)) return E_FAIL;
            m_out.push_back(std::move(t));
        }
        return S_OK;
    }

    HRESULT Compose(ID3D11Texture2D* desktop, ID3D11Texture2D* camera,
                    ID3D11Texture2D** outNv12, GpuFence* cameraFence, bool cameraLost) override {
        if (!desktop || !outNv12) return E_INVALIDARG;
        *outNv12 = nullptr;
        GpuGuard gpu;   // 立即上下文跨线程串行化

        ID3D11Texture2D* target = AcquireTarget();
        if (!target) return E_FAIL;

        D3D11_TEXTURE2D_DESC dd{};
        desktop->GetDesc(&dd);

        m_ctx->CopyResource(target, m_black.Get());

        HRESULT hr = Blit(target, desktop, dd.Width, dd.Height, m_slotDesktop,
                          FitLetterbox(dd.Width, dd.Height, m_outW, m_outH));
        if (FAILED(hr)) return hr;

        if (m_pip && camera) {
            D3D11_TEXTURE2D_DESC cd{};
            camera->GetDesc(&cd);
            const int pw = std::max<int>(64, (int)(m_outW / 4) & ~1);
            int ph = (int)((double)cd.Height * pw / (double)cd.Width + 0.5);
            ph &= ~1;
            if (ph < 2) ph = 2;
            const int margin = 16;
            RECT dst{(LONG)((int)m_outW - pw - margin), (LONG)((int)m_outH - ph - margin),
                     (LONG)((int)m_outW - margin), (LONG)((int)m_outH - margin)};
            if (dst.left < 0) dst.left = 0;
            if (dst.top < 0) dst.top = 0;
            HRESULT hr2 = Blit(target, camera, cd.Width, cd.Height, m_slotCamera, dst);
            // 到这里关于 camera 纹理的读取命令已经录制完，插一个 GPU 标记，
            // 采集线程据此判断能否覆写这张纹理（避免画中画撕裂）
            if (cameraFence) cameraFence->MarkUsed(m_ctx.Get());
            if (FAILED(hr2)) {
                SS_LOG_WARN("compositor: PiP blit failed hr=%s", FormatHr(hr2).c_str());
            }
        }

        // 摄像头失联：画面是冻结的，必须让老师/学生一眼看出来，否则会误以为"网络卡了"
        if (cameraLost) {
            if (SUCCEEDED(EnsureLostTex()) && m_lostTex) {
                D3D11_TEXTURE2D_DESC td{};
                m_lostTex->GetDesc(&td);
                const int tw = (int)(m_outW * 3 / 5);
                const int th = (int)td.Height * tw / (int)td.Width;
                RECT dst{(LONG)(((int)m_outW - tw) / 2),
                         (LONG)(((int)m_outH - th) / 2),
                         (LONG)(((int)m_outW + tw) / 2),
                         (LONG)(((int)m_outH + th) / 2)};
                const HRESULT bhr = Blit(target, m_lostTex.Get(), td.Width, td.Height, m_slotLost, dst);
                { static bool once = false; if (!once) { once = true;
                  SS_LOG_INFO("compositor: 失联提示 blit hr=%s dst=(%ld,%ld,%ld,%ld)",
                              FormatHr(bhr).c_str(), dst.left, dst.top, dst.right, dst.bottom); } }
            }
        }

        *outNv12 = target;
        return S_OK;
    }

private:
    static constexpr int kSlots = 3;

    // 引用计数为 1 表示只有池自己持有 → 没有下游在用，可以重画。
    // 编码器零拷贝时会持有纹理，此时必须另分配一张，否则会撕裂画面。
    ID3D11Texture2D* AcquireTarget() {
        const size_t n = m_out.size();
        for (size_t i = 0; i < n; ++i) {
            const size_t idx = (m_ring + i) % n;
            ID3D11Texture2D* t = m_out[idx].Get();
            // D3D 的 AddRef 返回"加一之后"的计数：只有池自己持有时是 2。
            // 这里写成 1 会导致每帧都新建纹理（实测 3 分钟涨到 7.5 GB）。
            const ULONG rc = t->AddRef();
            t->Release();
            if (rc == 2) {
                m_ring = idx;
                return t;
            }
        }
        ComPtr<ID3D11Texture2D> extra;
        if (!CreateOutputTexture(extra)) return nullptr;
        m_out.push_back(std::move(extra));
        m_ring = m_out.size() - 1;
        if (m_out.size() % 30 == 0) {
            SS_LOG_WARN("compositor: 纹理池已增长到 %zu 张（每帧新建，疑似下游未释放）", m_out.size());
        }
        return m_out.back().Get();
    }

    bool CreateBlackTexture() {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = m_outW;
        d.Height = m_outH;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_NV12;
        d.SampleDesc = {1, 0};
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_RENDER_TARGET;
        const size_t bytes = (size_t)m_outW * m_outH * 3 / 2;
        std::vector<u8> zero(bytes, 0);
        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = zero.data();
        init.SysMemPitch = m_outW;
        init.SysMemSlicePitch = (UINT)bytes;
        HRESULT hr = m_dev->CreateTexture2D(&d, &init, m_black.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            SS_LOG_ERROR("compositor: create black texture failed %s", FormatHr(hr).c_str());
            return false;
        }
        return true;
    }

    bool CreateOutputTexture(ComPtr<ID3D11Texture2D>& out) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = m_outW;
        d.Height = m_outH;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_NV12;
        d.SampleDesc = {1, 0};
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = m_dev->CreateTexture2D(&d, nullptr, out.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            SS_LOG_ERROR("compositor: create NV12 target failed %s", FormatHr(hr).c_str());
            return false;
        }
        return true;
    }

    HRESULT MakeInputView(ID3D11Texture2D* src, u32 w, u32 h, int slot,
                          ID3D11VideoProcessorInputView** view, Processor*& proc) {
        Processor& p = (slot == m_slotDesktop) ? m_procDesktop
                      : (slot == m_slotLost)  ? m_procLost
                                              : m_procCamera;
        if (!p.Matches(w, h)) {
            HRESULT hr = CreateProcessor(m_vdev.Get(), w, h, m_outW, m_outH, p);
            if (FAILED(hr)) {
                SS_LOG_ERROR("compositor: CreateProcessor(%ux%u) failed %s", w, h,
                             FormatHr(hr).c_str());
                return hr;
            }
        }

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.FourCC = 0;
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        ivd.Texture2D.ArraySlice = 0;

        HRESULT hr = m_vdev->CreateVideoProcessorInputView(src, p.en.Get(), &ivd, view);
        if (SUCCEEDED(hr)) {
            proc = &p;
            return S_OK;
        }

        if (!m_copy[slot] || m_copyW != w || m_copyH != h || (slot == m_slotCamera && m_copyH != h)) {
            D3D11_TEXTURE2D_DESC cd{};
            cd.Width = w;
            cd.Height = h;
            cd.MipLevels = 1;
            cd.ArraySize = 1;
            cd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            cd.SampleDesc = {1, 0};
            cd.Usage = D3D11_USAGE_DEFAULT;
            cd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(m_dev->CreateTexture2D(&cd, nullptr, m_copy[slot].ReleaseAndGetAddressOf())))
                return E_FAIL;
            m_copyW = w;
            m_copyH = h;
        }
        m_ctx->CopyResource(m_copy[slot].Get(), src);
        hr = m_vdev->CreateVideoProcessorInputView(m_copy[slot].Get(), p.en.Get(), &ivd, view);
        if (FAILED(hr)) {
            SS_LOG_ERROR("compositor: input view failed after copy %s", FormatHr(hr).c_str());
            return hr;
        }
        proc = &p;
        return S_OK;
    }

    HRESULT Blit(ID3D11Texture2D* target, ID3D11Texture2D* src, u32 w, u32 h, int slot,
                 const RECT& dst) {
        ComPtr<ID3D11VideoProcessorInputView> inView;
        Processor* p = nullptr;
        HRESULT hr = MakeInputView(src, w, h, slot, inView.ReleaseAndGetAddressOf(), p);
        if (FAILED(hr)) return hr;
        if (!p) return E_FAIL;

        RECT srcRect{0, 0, (LONG)w, (LONG)h};

        m_vctx->VideoProcessorSetStreamFrameFormat(p->vp.Get(), 0,
                                                   D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        m_vctx->VideoProcessorSetStreamOutputRate(p->vp.Get(), 0,
                                                  D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_NORMAL, FALSE,
                                                  nullptr);
        m_vctx->VideoProcessorSetStreamSourceRect(p->vp.Get(), 0, TRUE, &srcRect);
        m_vctx->VideoProcessorSetStreamDestRect(p->vp.Get(), 0, TRUE, &dst);
        // 输出目标矩形收敛到本路 dest：设为整幅会让驱动刷黑 dest 之外（实测踩到）
        m_vctx->VideoProcessorSetOutputTargetRect(p->vp.Get(), TRUE, &dst);
        m_vctx->VideoProcessorSetStreamAlpha(p->vp.Get(), 0, TRUE, 1.0f);
        m_vctx->VideoProcessorSetOutputAlphaFillMode(
            p->vp.Get(), D3D11_VIDEO_PROCESSOR_ALPHA_FILL_MODE_OPAQUE, 0);
        m_vctx->VideoProcessorSetStreamAutoProcessingMode(p->vp.Get(), 0, FALSE);
        SetColorSpace(m_vctx.Get(), p->vp.Get());

        ComPtr<ID3D11VideoProcessorOutputView>& outView = p->outViews[target];
        if (!outView) {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
            ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            ovd.Texture2D.MipSlice = 0;
            hr = m_vdev->CreateVideoProcessorOutputView(target, p->en.Get(), &ovd,
                                                        outView.ReleaseAndGetAddressOf());
            if (FAILED(hr)) return hr;
        }

        D3D11_VIDEO_PROCESSOR_STREAM s{};
        s.Enable = TRUE;
        s.OutputIndex = 0;
        s.InputFrameOrField = 0;
        s.pInputSurface = inView.Get();
        return m_vctx->VideoProcessorBlt(p->vp.Get(), outView.Get(), 0, 1, &s);
    }

    // 生成"摄像头已断开"提示图（GDI 画字 → 转 NV12 → 纹理），只做一次
    HRESULT EnsureLostTex() {
        if (m_lostTex) return S_OK;
        const int W = 720, H = 112;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;   // 自上而下
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp || !bits) {
            if (bmp) DeleteObject(bmp);
            DeleteDC(dc);
            return E_FAIL;
        }
        HGDIOBJ old = SelectObject(dc, bmp);
        RECT rc{0, 0, W, H};
        HBRUSH bg = CreateSolidBrush(RGB(150, 24, 24));
        FillRect(dc, &rc, bg);
        DeleteObject(bg);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        HFONT f = CreateFontW(-44, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                              DEFAULT_PITCH, L"Microsoft YaHei UI");
        HGDIOBJ oldF = SelectObject(dc, f);
        DrawTextW(dc, L"摄像头已断开，正在尝试重连…", -1, &rc,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, oldF);
        DeleteObject(f);
        GdiFlush();

        // RGB → NV12（BT.709 limited）
        const u32 ySize = (u32)W * H;
        std::vector<u8> nv12(ySize + ySize / 2, 0);
        const u8* px = (const u8*)bits;
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const u8* p3 = px + ((size_t)y * W + x) * 4;
                const double R = p3[2], G = p3[1], B = p3[0];
                const double Y = 16 + 0.183 * R + 0.614 * G + 0.062 * B;
                nv12[(size_t)y * W + x] = (u8)(Y < 16 ? 16 : (Y > 235 ? 235 : Y));
            }
        }
        u8* uv = nv12.data() + ySize;
        for (int y = 0; y < H / 2; ++y) {
            for (int x = 0; x < W / 2; ++x) {
                double r = 0, g = 0, b = 0;
                for (int dy = 0; dy < 2; ++dy) {
                    for (int dx = 0; dx < 2; ++dx) {
                        const u8* p3 = px + ((size_t)(y * 2 + dy) * W + (x * 2 + dx)) * 4;
                        r += p3[2]; g += p3[1]; b += p3[0];
                    }
                }
                r /= 4; g /= 4; b /= 4;
                const double U = 128 - 0.101 * r - 0.339 * g + 0.439 * b;
                const double V = 128 + 0.439 * r - 0.399 * g - 0.040 * b;
                uv[(size_t)y * W + x * 2] = (u8)(U < 16 ? 16 : (U > 240 ? 240 : U));
                uv[(size_t)y * W + x * 2 + 1] = (u8)(V < 16 ? 16 : (V > 240 ? 240 : V));
            }
        }

        SelectObject(dc, old);
        DeleteObject(bmp);
        DeleteDC(dc);

        D3D11_TEXTURE2D_DESC d{};
        d.Width = W;
        d.Height = H;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_NV12;
        d.SampleDesc = {1, 0};
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA sd{};
        sd.pSysMem = nv12.data();
        sd.SysMemPitch = (UINT)W;
        sd.SysMemSlicePitch = 0;
        HRESULT hr = m_dev->CreateTexture2D(&d, &sd, m_lostTex.GetAddressOf());
        if (FAILED(hr)) SS_LOG_WARN("compositor: 失联提示纹理创建失败 %s", FormatHr(hr).c_str());
        return hr;
    }

    ComPtr<ID3D11Device> m_dev;
    ComPtr<ID3D11DeviceContext> m_ctx;
    ComPtr<ID3D11VideoDevice> m_vdev;
    ComPtr<ID3D11VideoContext> m_vctx;

    u32 m_outW = 0, m_outH = 0;
    bool m_pip = true;
    size_t m_ring = 0;

    ComPtr<ID3D11Texture2D> m_black;
    std::vector<ComPtr<ID3D11Texture2D>> m_out;

    Processor m_procDesktop;
    Processor m_procCamera;
    Processor m_procLost;   // 摄像头失联提示用
    ComPtr<ID3D11Texture2D> m_lostTex;
    static constexpr int m_slotLost = 2;

    ComPtr<ID3D11Texture2D> m_copy[kSlots];
    u32 m_copyW = 0, m_copyH = 0;

    static constexpr int m_slotDesktop = 0;
    static constexpr int m_slotCamera = 1;
};

std::unique_ptr<IVideoCompositor> CreateD3DCompositor() {
    return std::make_unique<D3DCompositor>();
}

}  // namespace ss
