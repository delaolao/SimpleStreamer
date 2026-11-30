// MF H.264 编码器封装：异步 MFT，独立线程跑事件循环
#include "ss/icodec.h"
#include "ss/gpu.h"
#include "ss/log.h"

#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>

#include <cstring>
#include <deque>
#include <utility>
#include <vector>
#include <mutex>
#include <thread>

namespace ss {

namespace {

// {6CA50344-051A-4DED-9779-A43305165E35}
const GUID kClsidH264Encoder = {
    0x6ca50344, 0x051a, 0x4ded, {0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35}};

// 从 AVCC 码流里挑出 SPS(7)/PPS(8)，拼成 AVCDecoderConfigurationRecord
bool BuildAvcCFromNalus(const std::vector<u8>& avcc, std::vector<u8>& out) {
    std::vector<std::vector<u8>> sps, pps;
    size_t p = 0;
    while (p + 4 <= avcc.size()) {
        const size_t n = ((size_t)avcc[p] << 24) | ((size_t)avcc[p + 1] << 16) |
                         ((size_t)avcc[p + 2] << 8) | (size_t)avcc[p + 3];
        p += 4;
        if (n == 0 || p + n > avcc.size()) break;
        const u8 type = avcc[p] & 0x1F;
        if (type == 7) sps.emplace_back(avcc.begin() + p, avcc.begin() + p + n);
        if (type == 8) pps.emplace_back(avcc.begin() + p, avcc.begin() + p + n);
        p += n;
    }
    if (sps.empty() || pps.empty()) return false;

    out.clear();
    out.push_back(1);                        // configurationVersion
    out.push_back(sps[0][1]);                // AVCProfileIndication
    out.push_back(sps[0][2]);                // profile_compatibility
    out.push_back(sps[0][3]);                // AVCLevelIndication
    out.push_back(0xFF);                     // lengthSizeMinusOne = 3
    out.push_back(0xE0 | (u8)(sps.size() & 0x1F));
    for (auto& s : sps) {
        out.push_back((u8)(s.size() >> 8));
        out.push_back((u8)(s.size()));
        out.insert(out.end(), s.begin(), s.end());
    }
    out.push_back((u8)pps.size());
    for (auto& s : pps) {
        out.push_back((u8)(s.size() >> 8));
        out.push_back((u8)(s.size()));
        out.insert(out.end(), s.begin(), s.end());
    }
    return true;
}

// MF 的 H.264 输出可能是 Annex-B（起始码）也可能是 AVCC（长度前缀）。
// FLV 只接受 AVCC，因此必须先识别再转换。
bool LooksAnnexB(const std::vector<u8>& d) {
    return d.size() >= 4 && d[0] == 0 && d[1] == 0 && (d[2] == 1 || (d[2] == 0 && d[3] == 1));
}

void AnnexBToAvcc(const std::vector<u8>& in, std::vector<u8>& out) {
    out.clear();
    std::vector<std::pair<size_t, size_t>> nalus;   // (offset, len)
    size_t i = 0;
    while (i + 3 <= in.size()) {
        size_t start = 0;
        if (in[i] == 0 && in[i + 1] == 0 && in[i + 2] == 1) {
            start = i + 3;
        } else if (i + 4 <= in.size() && in[i] == 0 && in[i + 1] == 0 && in[i + 2] == 0 &&
                   in[i + 3] == 1) {
            start = i + 4;
        } else {
            ++i;
            continue;
        }
        size_t next = in.size();
        for (size_t j = start; j + 3 <= in.size(); ++j) {
            if (in[j] == 0 && in[j + 1] == 0 &&
                (in[j + 2] == 1 ||
                 (j + 3 < in.size() && in[j + 2] == 0 && in[j + 3] == 1))) {
                next = j;
                break;
            }
        }
        if (next > start) nalus.emplace_back(start, next - start);
        i = next;
    }
    for (auto& n : nalus) {
        out.push_back((u8)((n.second >> 24) & 0xFF));
        out.push_back((u8)((n.second >> 16) & 0xFF));
        out.push_back((u8)((n.second >> 8) & 0xFF));
        out.push_back((u8)(n.second & 0xFF));
        out.insert(out.end(), in.begin() + (ptrdiff_t)n.first,
                   in.begin() + (ptrdiff_t)(n.first + n.second));
    }
}

u8 FirstNaluType(const std::vector<u8>& avcc) {
    if (avcc.size() < 5) return 0;
    return avcc[4] & 0x1F;
}

class MfH264Encoder final : public IVideoEncoder {
public:
    ~MfH264Encoder() override { Stop(); }

    HRESULT AttachDevice(ID3D11Device* dev, ID3D11DeviceContext* ctx) override {
        m_dev = dev;
        m_ctx = ctx;
        return S_OK;
    }

    HRESULT Init(u32 w, u32 h, u32 fps, u32 bitrateKbps,
                 std::vector<u8>& outAvcC) override {
        outAvcC.clear();
        m_w = w;
        m_h = h;
        m_fps = fps ? fps : 30;
        m_bitrateKbps = bitrateKbps;

        HRESULT hr = OpenBest();
        if (FAILED(hr)) return hr;


        // 回读用暂存纹理
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = w;
        sd.Height = h;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_NV12;
        sd.SampleDesc = {1, 0};
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = m_dev->CreateTexture2D(&sd, nullptr, m_staging.GetAddressOf());
        if (FAILED(hr)) {
            SS_LOG_ERROR("h264: 创建暂存纹理失败 %s", FormatHr(hr).c_str());
            return hr;
        }

        m_run = true;
        m_thread = std::thread([this] {
            ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            Worker();
        });
        outAvcC = m_avcC;
        return S_OK;
    }

    HRESULT Submit(ID3D11Texture2D* nv12, i64 pts100) override {
        if (!nv12) return E_INVALIDARG;
        InputItem item;
        item.pts = pts100;
        if (m_zeroCopy) {
            item.tex = nv12;      // 只加引用，不做任何拷贝
            item.zeroCopy = true;
        } else {
            if (!ReadBack(nv12, item.data)) return E_FAIL;
        }
        {
            std::lock_guard<std::mutex> lk(m_mu);
            if (m_in.size() >= 8) {
                // 编码器跟不上了：丢最旧的一帧（此时尚未编码，安全）
                m_in.pop_front();
                ++m_dropped;
            }
            m_in.push_back(std::move(item));
        }
        ::SetEvent(m_wake);
        return S_OK;
    }

    bool Poll(EncodedPacket& out) override {
        std::lock_guard<std::mutex> lk(m_mu);
        if (m_out.empty()) return false;
        out = std::move(m_out.front());
        m_out.pop_front();
        return true;
    }

    HRESULT Drain() override {
        if (m_dropped) SS_LOG_WARN("h264: 输入队列满，编码前丢帧 %llu", (unsigned long long)m_dropped);
        if (m_annexB) SS_LOG_INFO("h264: 输出为 Annex-B，已转换 %llu 帧", (unsigned long long)m_annexB);

        // 让 worker 把 MFT 内部缓冲也冲出来：否则尾部若干帧永远留在编码器里
        m_drainRequested = true;
        ::SetEvent(m_wake);
        for (int i = 0; i < 400; ++i) {
            if (m_drained) break;
            ::Sleep(5);
        }
        if (!m_drained) SS_LOG_WARN("h264: Drain 超时，尾部数据可能丢失");
        return S_OK;
    }

private:
    // 选编码器：硬件优先（QSV/NVENC/AMF 这类 MFT 才是 DXGI 感知的），再退回软件
    HRESULT OpenBest() {
        MFT_REGISTER_TYPE_INFO outInfo{MFMediaType_Video, MFVideoFormat_H264};
        IMFActivate** acts = nullptr;
        UINT32 n = 0;
        const UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SYNCMFT |
                             MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER;

        std::vector<std::pair<ComPtr<IMFActivate>, std::wstring>> hw, sw;
        if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, nullptr, &outInfo, &acts, &n))) {
            for (UINT32 i = 0; i < n; ++i) {
                UINT32 f = 0;
                acts[i]->GetUINT32(MF_TRANSFORM_FLAGS_Attribute, &f);
                std::wstring nm;
                WCHAR* name = nullptr;
                UINT32 len = 0;
                if (SUCCEEDED(acts[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name,
                                                          &len))) {
                    nm = name;
                    CoTaskMemFree(name);
                }
                ComPtr<IMFActivate> keep;
                keep.Attach(acts[i]);
                if (f & MFT_ENUM_FLAG_HARDWARE)
                    hw.emplace_back(keep, nm);
                else
                    sw.emplace_back(keep, nm);
            }
            CoTaskMemFree(acts);
        }

        // 硬件异常时的逃生开关：README 与错误提示都提到它，必须真的生效
        wchar_t swFlag[8] = {};
        const bool forceSw = ::GetEnvironmentVariableW(L"SS_FORCE_SW_ENCODER", swFlag, 8) > 0 &&
                            swFlag[0] == L'1';   // 只认 1：设为 0 不应强制软件编码
        if (forceSw && !hw.empty()) SS_LOG_INFO("h264: SS_FORCE_SW_ENCODER=1，跳过硬件编码器");
        for (auto& c : hw) {
            if (forceSw) break;
            SS_LOG_INFO("h264: 尝试硬件编码器 %s", W2U(c.second).c_str());
            if (SUCCEEDED(TryActivate(c.first.Get(), c.second))) return S_OK;
        }
        for (auto& c : sw) {
            SS_LOG_INFO("h264: 尝试软件编码器 %s", W2U(c.second).c_str());
            if (SUCCEEDED(TryActivate(c.first.Get(), c.second))) return S_OK;
        }

        ComPtr<IMFTransform> mft;
        if (SUCCEEDED(CoCreateInstance(kClsidH264Encoder, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(mft.GetAddressOf())))) {
            if (SUCCEEDED(TryConfigure(mft.Get()))) {
                m_encoderName = L"Microsoft H.264 Encoder MFT";
                return S_OK;
            }
        }
        SS_LOG_ERROR("h264: 没有可用的 H.264 编码器");
        return E_FAIL;
    }

    HRESULT TryActivate(IMFActivate* act, const std::wstring& name) {
        ComPtr<IUnknown> unk;
        if (FAILED(act->ActivateObject(IID_PPV_ARGS(unk.GetAddressOf()))) || !unk) return E_FAIL;
        ComPtr<IMFTransform> mft;
        if (FAILED(unk.As(&mft)) || !mft) return E_FAIL;
        if (FAILED(TryConfigure(mft.Get()))) {
            SS_LOG_WARN("h264: %s 配置失败，换下一个", W2U(name).c_str());
            return E_FAIL;
        }
        m_encoderName = name;
        return S_OK;
    }

    HRESULT TryConfigure(IMFTransform* mft) {
        m_enc = mft;
        m_async = false;
        m_events = nullptr;
        m_zeroCopy = false;
        m_devMgr = nullptr;
        m_avcC.clear();

        ComPtr<IMFAttributes> attrs;
        HRESULT hr = m_enc->GetAttributes(attrs.GetAddressOf());
        if (FAILED(hr)) return hr;
        UINT32 async = 0;
        attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async);
        m_async = (async != 0);
        if (m_async) {
            attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            if (FAILED(m_enc.As(&m_events)) || !m_events) return E_FAIL;
        }

        // 零拷贝：把 D3D11 设备交给 MFT，输入样本直接引用 GPU 纹理
        UINT32 aware = 0;
        attrs->GetUINT32(MF_SA_D3D11_AWARE, &aware);
        if (aware && m_dev) {
            UINT token = 0;
            if (SUCCEEDED(MFCreateDXGIDeviceManager(&token, m_devMgr.GetAddressOf())) &&
                SUCCEEDED(m_devMgr->ResetDevice(m_dev.Get(), token)) &&
                SUCCEEDED(m_enc->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                (ULONG_PTR)m_devMgr.Get()))) {
                m_zeroCopy = true;
            }
        }
        SS_LOG_INFO("h264: 异步=%d DXGI感知=%u 零拷贝=%d", m_async ? 1 : 0, aware,
                    m_zeroCopy ? 1 : 0);

        ComPtr<IMFMediaType> out;
        MFCreateMediaType(out.GetAddressOf());
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        out->SetUINT32(MF_MT_AVG_BITRATE, m_bitrateKbps * 1000);
        MFSetAttributeSize(out.Get(), MF_MT_FRAME_SIZE, m_w, m_h);
        MFSetAttributeRatio(out.Get(), MF_MT_FRAME_RATE, m_fps, 1);
        out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        // 关键帧上限：2 秒。掉帧时 MF 按帧计数会把 GOP 拉长，这里给出时间基准上限
        out->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING, m_fps * 2);
        hr = m_enc->SetOutputType(0, out.Get(), 0);
        if (FAILED(hr)) {
            out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
            hr = m_enc->SetOutputType(0, out.Get(), 0);
            if (FAILED(hr)) {
                out->DeleteItem(MF_MT_MPEG2_PROFILE);
                hr = m_enc->SetOutputType(0, out.Get(), 0);
            }
        }
        if (FAILED(hr)) return hr;

        ComPtr<IMFMediaType> in;
        MFCreateMediaType(in.GetAddressOf());
        in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, m_w, m_h);
        MFSetAttributeRatio(in.Get(), MF_MT_FRAME_RATE, m_fps, 1);
        MFSetAttributeRatio(in.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        in->SetUINT32(MF_MT_DEFAULT_STRIDE, m_w);
        hr = m_enc->SetInputType(0, in.Get(), 0);
        if (FAILED(hr)) return hr;

        ConfigureCodec(m_bitrateKbps);
        ReadAvcC(m_avcC);
        return S_OK;
    }
    void Stop() {
        if (!m_run) return;
        m_run = false;
        ::SetEvent(m_wake);
        if (m_thread.joinable()) m_thread.join();
    }

    void ConfigureCodec(u32 bitrateKbps) {
        ComPtr<ICodecAPI> api;
        if (FAILED(m_enc.As(&api)) || !api) {
            SS_LOG_WARN("h264: 无 ICodecAPI，使用默认参数");
            return;
        }
        auto setU32 = [&](const GUID& id, u32 v, const char* name) {
            VARIANT var;
            VariantInit(&var);
            var.vt = VT_UI4;
            var.ulVal = v;
            HRESULT hr = api->SetValue(&id, &var);
            if (FAILED(hr))
                SS_LOG_WARN("h264: SetValue(%s) 不受支持 %s", name, FormatHr(hr).c_str());
        };
        auto setBool = [&](const GUID& id, bool v, const char* name) {
            VARIANT var;
            VariantInit(&var);
            var.vt = VT_BOOL;
            var.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE;
            HRESULT hr = api->SetValue(&id, &var);
            if (FAILED(hr))
                SS_LOG_WARN("h264: SetValue(%s) 不受支持 %s", name, FormatHr(hr).c_str());
        };
        // 码率控制：CBR 更贴合直播；不支持就退回默认
        VARIANT rc;
        VariantInit(&rc);
        rc.vt = VT_UI4;
        rc.ulVal = eAVEncCommonRateControlMode_CBR;
        if (FAILED(api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &rc))) {
            SS_LOG_WARN("h264: CBR 不受支持，使用默认码控");
        }
        setU32(CODECAPI_AVEncCommonMeanBitRate, bitrateKbps * 1000, "MeanBitRate");
        setU32(CODECAPI_AVEncMPVGOPSize, m_fps * 2, "GOPSize");
        // 关 B 帧：让 FLV 的 CompositionTime 恒为 0
        setU32(CODECAPI_AVEncMPVDefaultBPictureCount, 0, "BPictureCount");
        setBool(CODECAPI_AVEncCommonLowLatency, true, "LowLatency");
    }

    void ReadAvcC(std::vector<u8>& out) {
        out.clear();
        ComPtr<IMFMediaType> outType;
        if (FAILED(m_enc->GetOutputCurrentType(0, outType.GetAddressOf())) || !outType) return;
        UINT32 n = 0;
        if (SUCCEEDED(outType->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &n)) && n > 0) {
            std::vector<u8> blob(n);
            if (SUCCEEDED(outType->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, blob.data(), n, &n))) {
                blob.resize(n);
                // MF 给的可能是 Annex-B 的 SPS/PPS，而 FLV 需要 AVCDecoderConfigurationRecord
                if (LooksAnnexB(blob)) {
                    std::vector<u8> avcc;
                    AnnexBToAvcc(blob, avcc);
                    std::vector<u8> rec;
                    if (BuildAvcCFromNalus(avcc, rec)) out = std::move(rec);
                } else {
                    out = std::move(blob);
                }
            }
        }
    }

    bool ReadBack(ID3D11Texture2D* tex, std::vector<u8>& out) {
        GpuGuard gpu;   // 立即上下文跨线程互斥（软件路径才会走到这里）
        m_ctx->CopyResource(m_staging.Get(), tex);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(m_ctx->Map(m_staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
        const size_t ySize = (size_t)m_w * m_h;
        out.resize(ySize + ySize / 2);
        const u8* src = (const u8*)m.pData;
        for (u32 y = 0; y < m_h; ++y)
            std::memcpy(out.data() + (size_t)y * m_w, src + (size_t)y * m.RowPitch, m_w);
        for (u32 y = 0; y < m_h / 2; ++y)
            std::memcpy(out.data() + ySize + (size_t)y * m_w, src + (size_t)(m_h + y) * m.RowPitch,
                        m_w);
        m_ctx->Unmap(m_staging.Get(), 0);
        return true;
    }

    void Worker() {
        m_enc->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        m_enc->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        m_enc->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        m_canFeed = true;

        while (m_run) {
            ::WaitForSingleObject(m_wake, m_async ? 4 : 2);
            ::ResetEvent(m_wake);
            if (m_async) {
                DrainEvents();
            } else {
                m_canFeed = true;   // 同步 MFT 没有 NeedInput 事件，每次循环都可喂
            }
            FeedInput();
            DrainOutput();

            if (m_drainRequested && !m_drained) {
                bool inputEmpty = false;
                {
                    std::lock_guard<std::mutex> lk(m_mu);
                    inputEmpty = m_in.empty();
                }
                if (inputEmpty) {
                    m_enc->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
                    for (int k = 0; k < 50; ++k) {
                        DrainOutput();
                        ::Sleep(2);
                    }
                    m_drained = true;
                }
            }
        }

        m_enc->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        DrainOutput();
        m_enc->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        m_enc->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }

    void DrainEvents() {
        for (;;) {
            ComPtr<IMFMediaEvent> ev;
            HRESULT hr = m_events->GetEvent(MF_EVENT_FLAG_NO_WAIT, ev.GetAddressOf());
            if (hr == MF_E_NO_EVENTS_AVAILABLE || FAILED(hr)) break;
            MediaEventType type = MEUnknown;
            ev->GetType(&type);
            if (type == METransformNeedInput) {
                m_canFeed = true;
            } else if (type == METransformHaveOutput) {
                m_hasOutput = true;
            } else if (type == MEError) {
                HRESULT st = S_OK;
                ev->GetStatus(&st);
                SS_LOG_ERROR("h264: MEError %s", FormatHr(st).c_str());
            }
        }
    }

    void FeedInput() {
        if (!m_canFeed) return;
        InputItem item;
        {
            std::lock_guard<std::mutex> lk(m_mu);
            if (m_in.empty()) {
                m_idle = true;
                return;
            }
            item = std::move(m_in.front());
            m_in.pop_front();
            m_idle = false;
        }

        ComPtr<IMFSample> sample;
        if (item.zeroCopy) {
            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), item.tex.Get(), 0,
                                                 FALSE, buf.GetAddressOf()))) {
                SS_LOG_ERROR("h264: MFCreateDXGISurfaceBuffer 失败，回退内存路径");
                m_zeroCopy = false;
                return;
            }
            if (FAILED(MFCreateSample(sample.GetAddressOf()))) return;
            if (FAILED(sample->AddBuffer(buf.Get()))) return;
        } else {
            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(MFCreateMemoryBuffer((DWORD)item.data.size(), buf.GetAddressOf()))) return;
            BYTE* p = nullptr;
            if (FAILED(buf->Lock(&p, nullptr, nullptr))) return;
            std::memcpy(p, item.data.data(), item.data.size());
            buf->Unlock();
            buf->SetCurrentLength((DWORD)item.data.size());
            if (FAILED(MFCreateSample(sample.GetAddressOf()))) return;
            sample->AddBuffer(buf.Get());
        }
        sample->SetSampleTime(item.pts);
        sample->SetSampleDuration(10000000LL / m_fps);

        HRESULT hr = m_enc->ProcessInput(0, sample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            DrainOutput();
            hr = m_enc->ProcessInput(0, sample.Get(), 0);
        }
        if (hr == MF_E_NOTACCEPTING) {
            std::lock_guard<std::mutex> lk(m_mu);
            m_in.push_front(std::move(item));
            m_canFeed = false;
            return;
        }
        if (FAILED(hr)) SS_LOG_ERROR("h264: ProcessInput %s", FormatHr(hr).c_str());
        m_canFeed = false;
    }
    // 从 avcC 里取出 SPS/PPS。每个关键帧前重发一次，
    // 这样晚加入的读取端（如 Owncast 的 ffmpeg）也能拿到参数集。
    void CollectParamSets(std::vector<std::vector<u8>>& out) const {
        out.clear();
        if (m_avcC.size() < 7) return;
        size_t i = 5;
        const size_t numSps = m_avcC[i++] & 0x1F;
        for (size_t k = 0; k < numSps && i + 2 <= m_avcC.size(); ++k) {
            const size_t n = ((size_t)m_avcC[i] << 8) | m_avcC[i + 1];
            i += 2;
            if (i + n > m_avcC.size()) return;
            out.emplace_back(m_avcC.begin() + (long)i, m_avcC.begin() + (long)(i + n));
            i += n;
        }
        if (i >= m_avcC.size()) return;
        const size_t numPps = m_avcC[i++];
        for (size_t k = 0; k < numPps && i + 2 <= m_avcC.size(); ++k) {
            const size_t n = ((size_t)m_avcC[i] << 8) | m_avcC[i + 1];
            i += 2;
            if (i + n > m_avcC.size()) return;
            out.emplace_back(m_avcC.begin() + (long)i, m_avcC.begin() + (long)(i + n));
            i += n;
        }
    }

    // AVCC 格式：4 字节大端长度 + NAL
    void PrependParamSets(std::vector<u8>& pkt) {
        std::vector<std::vector<u8>> ps;
        CollectParamSets(ps);
        if (ps.empty()) return;
        // 已经在帧里带参数集就不重复加
        for (const auto& p : ps) {
            if (pkt.size() >= 5 && pkt[0] == 0 && pkt[1] == 0 && pkt[2] == 0) {
                const size_t n = ((size_t)pkt[0] << 24) | ((size_t)pkt[1] << 16) |
                                 ((size_t)pkt[2] << 8) | pkt[3];
                if (n == p.size() && pkt.size() >= 4 + n &&
                    std::equal(p.begin(), p.end(), pkt.begin() + 4))
                    return;
            }
        }
        std::vector<u8> out;
        out.reserve(pkt.size() + ps.size() * 8 + 64);
        for (const auto& p : ps) {
            const u32 n = (u32)p.size();
            out.push_back((u8)(n >> 24));
            out.push_back((u8)(n >> 16));
            out.push_back((u8)(n >> 8));
            out.push_back((u8)n);
            out.insert(out.end(), p.begin(), p.end());
        }
        out.insert(out.end(), pkt.begin(), pkt.end());
        pkt.swap(out);
    }
    void DrainOutput() {
        for (;;) {
            MFT_OUTPUT_STREAM_INFO info{};
            if (FAILED(m_enc->GetOutputStreamInfo(0, &info))) return;

            // 硬件 MFT 通常自己分配输出样本（PROVIDES_SAMPLES），此时必须传 nullptr，
            // 否则 ProcessOutput 会返回 E_UNEXPECTED（实测 QSV 就是这种）。
            const bool mftProvides =
                (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;

            ComPtr<IMFSample> ownSample;
            ComPtr<IMFMediaBuffer> ownBuffer;
            if (!mftProvides) {
                const DWORD cap = info.cbSize ? info.cbSize : (DWORD)(m_w * m_h * 3 / 2);
                if (FAILED(MFCreateSample(ownSample.GetAddressOf()))) return;
                if (FAILED(MFCreateMemoryBuffer(cap, ownBuffer.GetAddressOf()))) return;
                ownSample->AddBuffer(ownBuffer.Get());
            }

            MFT_OUTPUT_DATA_BUFFER ob{};
            ob.dwStreamID = 0;
            ob.pSample = mftProvides ? nullptr : ownSample.Get();
            DWORD status = 0;
            HRESULT hr = m_enc->ProcessOutput(0, 1, &ob, &status);
            if (ob.pEvents) ob.pEvents->Release();

            IMFSample* outSample = ob.pSample ? ob.pSample : ownSample.Get();
            auto releaseOut = [&] {
                if (ob.pSample && ob.pSample != ownSample.Get()) ob.pSample->Release();
            };

            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                releaseOut();
                return;
            }
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                releaseOut();
                std::vector<u8> fresh;
                ReadAvcC(fresh);
                if (!fresh.empty() && fresh != m_avcC) m_avcC = fresh;
                continue;
            }
            if (FAILED(hr) || !outSample) {
                releaseOut();
                // 异步 MFT 在没有输出时可能返回 E_UNEXPECTED 而不是 NEED_MORE_INPUT，
                // 只要本次已经产出过样本，就当作"本轮结束"
                // E_UNEXPECTED 是硬件 MFT 在"暂无输出"时的正常返回，不是错误
                if (hr == E_UNEXPECTED) return;
                ++m_outFails;
                if (m_outFails <= 2) SS_LOG_ERROR("h264: ProcessOutput %s", FormatHr(hr).c_str());
                return;
            }

            ComPtr<IMFMediaBuffer> contiguous;
            if (FAILED(outSample->ConvertToContiguousBuffer(contiguous.GetAddressOf()))) {
                releaseOut();
                return;
            }
            BYTE* p = nullptr;
            DWORD len = 0;
            if (FAILED(contiguous->Lock(&p, nullptr, &len))) {
                releaseOut();
                return;
            }

            EncodedPacket pkt;
            pkt.data.assign(p, p + len);
            contiguous->Unlock();

            if (LooksAnnexB(pkt.data)) {
                std::vector<u8> avcc;
                AnnexBToAvcc(pkt.data, avcc);
                if (!avcc.empty()) pkt.data.swap(avcc);
                ++m_annexB;
            }

            LONGLONG t = 0;
            outSample->GetSampleTime(&t);
            pkt.pts100 = (i64)t;
            pkt.dts100 = m_dts100;
            pkt.cts100 = pkt.pts100 - pkt.dts100;
            if (pkt.cts100 < 0) pkt.cts100 = 0;
            m_dts100 += 10000000LL / m_fps;
            if (pkt.cts100 > 0 && m_bFrames == 0) {
                ++m_bFrames;
                SS_LOG_WARN("h264: 检测到 B 帧重排（CTS=%lld ms），已按 DTS/CTS 写入 FLV",
                            (long long)(pkt.cts100 / 10000));
            }

            UINT32 clean = 0;
            const bool cleanFlag =
                SUCCEEDED(outSample->GetUINT32(MFSampleExtension_CleanPoint, &clean)) &&
                clean != 0;
            pkt.keyframe = cleanFlag || FirstNaluType(pkt.data) == 5;
            if (pkt.keyframe) PrependParamSets(pkt.data);   // 关键帧带参数集

            if (m_avcC.empty()) {
                std::vector<u8> again;
                ReadAvcC(again);
                if (!again.empty()) m_avcC = again;
            }
            if (m_avcC.empty()) {
                std::vector<u8> built;
                if (BuildAvcCFromNalus(pkt.data, built)) m_avcC = built;
            }
            if (!m_avcC.empty() && (!m_cfgEmitted || pkt.keyframe)) {
                m_cfgEmitted = true;
                EncodedPacket cfg;
                cfg.isConfig = true;
                cfg.data = m_avcC;
                cfg.pts100 = cfg.dts100 = pkt.pts100;
                std::lock_guard<std::mutex> lk(m_mu);
                m_out.push_back(std::move(cfg));
            }

            {
                std::lock_guard<std::mutex> lk(m_mu);
                m_out.push_back(std::move(pkt));
            }
            m_hasOutput = false;
            m_outFails = 0;
            releaseOut();
        }
    }
    ComPtr<ID3D11Device> m_dev;
    ComPtr<ID3D11DeviceContext> m_ctx;
    ComPtr<ID3D11Texture2D> m_staging;
    ComPtr<IMFTransform> m_enc;
    ComPtr<IMFMediaEventGenerator> m_events;
    ComPtr<IMFDXGIDeviceManager> m_devMgr;
    bool m_zeroCopy = false;
    std::wstring m_encoderName;
    u32 m_bitrateKbps = 1200;
    bool m_async = false;

    u32 m_w = 0, m_h = 0, m_fps = 30;
    std::vector<u8> m_avcC;

    std::thread m_thread;
    bool m_run = false;
    bool m_canFeed = false;
    bool m_hasOutput = false;
    bool m_idle = true;
    std::atomic<bool> m_drainRequested{false};
    std::atomic<bool> m_drained{false};
    HANDLE m_wake = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);

    std::mutex m_mu;
    struct InputItem {
        ComPtr<ID3D11Texture2D> tex;
        std::vector<u8> data;
        i64 pts = 0;
        bool zeroCopy = false;
    };
    std::deque<InputItem> m_in;
    std::deque<EncodedPacket> m_out;
    u64 m_dropped = 0;
    u64 m_annexB = 0;
    int m_outFails = 0;
    bool m_producedThisPass = false;
    bool m_cfgEmitted = false;
    i64 m_dts100 = 0;
    u64 m_bFrames = 0;
};

}  // namespace

std::unique_ptr<IVideoEncoder> CreateMfH264Encoder() { return std::make_unique<MfH264Encoder>(); }

}  // namespace ss
