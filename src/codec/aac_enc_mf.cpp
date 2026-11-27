// MF AAC 编码器封装：同步 MFT，直接阻塞调用
#include "ss/icodec.h"
#include "ss/log.h"

#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>

#include <cstring>
#include <deque>

namespace ss {

namespace {

// {93AF0C51-2275-45D2-A35B-F2BA21CAED00}
const GUID kClsidAacEncoder = {
    0x93af0c51, 0x2275, 0x45d2, {0xa3, 0x5b, 0xf2, 0xba, 0x21, 0xca, 0xed, 0x00}};

constexpr int kFrameSamples = 1024;   // AAC-LC 一帧固定 1024 样本

class MfAacEncoder final : public IAudioEncoder {
public:
    ~MfAacEncoder() override { Stop(); }

    HRESULT Init(u32 bitrateKbps, std::vector<u8>& outAsc) override {
        outAsc.clear();
        // MS AAC 编码器对立体声 48k 只接受有限码率区间；超出会返回 MF_E_INVALIDMEDIATYPE
        if (bitrateKbps < 96) {
            SS_LOG_WARN("aac: 码率 %u kbps 低于编码器下限，改用 96", bitrateKbps);
            bitrateKbps = 96;
        } else if (bitrateKbps > 192) {
            SS_LOG_WARN("aac: 码率 %u kbps 高于编码器上限，改用 192", bitrateKbps);
            bitrateKbps = 192;
        }
        HRESULT hr = CoCreateInstance(kClsidAacEncoder, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(m_enc.GetAddressOf()));
        if (FAILED(hr)) {
            SS_LOG_ERROR("aac: CoCreateInstance %s（可能缺少媒体功能包）", FormatHr(hr).c_str());
            return hr;
        }

        // 输出类型
        ComPtr<IMFMediaType> out;
        MFCreateMediaType(out.GetAddressOf());
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, bitrateKbps * 1000 / 8);
        out->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);   // raw AAC（FLV 需要）
        out->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);   // AAC-LC
        hr = m_enc->SetOutputType(0, out.Get(), 0);
        if (FAILED(hr)) {
            SS_LOG_ERROR("aac: SetOutputType %s", FormatHr(hr).c_str());
            return hr;
        }

        // 输入类型：16-bit PCM 48k 2ch
        ComPtr<IMFMediaType> in;
        MFCreateMediaType(in.GetAddressOf());
        in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        in->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);
        hr = m_enc->SetInputType(0, in.Get(), 0);
        if (FAILED(hr)) {
            SS_LOG_ERROR("aac: SetInputType %s", FormatHr(hr).c_str());
            return hr;
        }

        hr = m_enc->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        hr = m_enc->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        hr = m_enc->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        if (FAILED(hr)) {
            SS_LOG_ERROR("aac: 启动失败 %s", FormatHr(hr).c_str());
            return hr;
        }

        // AudioSpecificConfig
        UINT32 n = 0;
        if (SUCCEEDED(out->GetBlobSize(MF_MT_USER_DATA, &n)) && n > 12) {
            std::vector<u8> blob(n);
            if (SUCCEEDED(out->GetBlob(MF_MT_USER_DATA, blob.data(), n, &n))) {
                blob.resize(n);
                outAsc.assign(blob.begin() + 12, blob.end());   // 前 12 字节是 HEAACWAVEINFO
            }
        }
        if (outAsc.empty()) {
            outAsc.assign(fmt::kAsc48000Stereo, fmt::kAsc48000Stereo + 2);
            SS_LOG_WARN("aac: MF_MT_USER_DATA 无 ASC，使用固定值 0x11 0x90");
        }
        SS_LOG_INFO("aac: init %u kbps, asc=%02X%02X", bitrateKbps, outAsc[0],
                    outAsc.size() > 1 ? outAsc[1] : 0);
        return S_OK;
    }

    HRESULT Submit(const i16* pcm, int frames, i64 pts100) override {
        if (!pcm || frames <= 0) return E_INVALIDARG;
        if (!m_ptsSet) {
            m_ptsBase = pts100;
            m_ptsSet = true;
        }
        m_pending.insert(m_pending.end(), pcm, pcm + (size_t)frames * 2);
        while ((int)(m_pending.size() / 2) >= kFrameSamples) {
            HRESULT hr = EncodeOneFrame(m_pending.data());
            if (FAILED(hr)) return hr;
            m_pending.erase(m_pending.begin(), m_pending.begin() + kFrameSamples * 2);
        }
        return S_OK;
    }

    bool Poll(EncodedPacket& out) override {
        if (m_out.empty()) return false;
        out = std::move(m_out.front());
        m_out.pop_front();
        return true;
    }

    HRESULT Drain() override {
        // 补静音把尾部样本补齐，避免丢最后不足一帧的数据
        if (!m_pending.empty()) {
            const size_t need = (size_t)kFrameSamples * 2;
            m_pending.resize(need, 0);
            EncodeOneFrame(m_pending.data());
            m_pending.clear();
        }
        m_enc->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        DrainOutput();
        return S_OK;
    }

private:
    void Stop() {
        if (m_enc) {
            m_enc->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            m_enc->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        }
    }

    HRESULT EncodeOneFrame(const i16* pcm) {
        // 帧时间戳由帧序号推导，不依赖调用方传入（避免与补齐逻辑相互干扰）
        const i64 pts =
            m_ptsBase + (i64)m_frameIndex * kFrameSamples * 10000000LL / fmt::kAacSampleRate;
        ++m_frameIndex;
        ComPtr<IMFMediaBuffer> buf;
        HRESULT hr = MFCreateMemoryBuffer((DWORD)(kFrameSamples * 2 * sizeof(i16)),
                                          buf.GetAddressOf());
        if (FAILED(hr)) return hr;
        BYTE* p = nullptr;
        if (FAILED(buf->Lock(&p, nullptr, nullptr))) return E_FAIL;
        std::memcpy(p, pcm, (size_t)kFrameSamples * 2 * sizeof(i16));
        buf->Unlock();
        buf->SetCurrentLength((DWORD)(kFrameSamples * 2 * sizeof(i16)));

        ComPtr<IMFSample> sample;
        MFCreateSample(sample.GetAddressOf());
        sample->AddBuffer(buf.Get());
        sample->SetSampleTime(pts);
        sample->SetSampleDuration(10000000LL * kFrameSamples / fmt::kAacSampleRate);

        for (int attempt = 0; attempt < 4; ++attempt) {
            hr = m_enc->ProcessInput(0, sample.Get(), 0);
            if (hr != MF_E_NOTACCEPTING) break;
            DrainOutput();
        }
        if (FAILED(hr)) {
            SS_LOG_ERROR("aac: ProcessInput %s", FormatHr(hr).c_str());
            return hr;
        }
        DrainOutput();
        return S_OK;
    }

    void DrainOutput() {
        for (;;) {
            MFT_OUTPUT_STREAM_INFO info{};
            if (FAILED(m_enc->GetOutputStreamInfo(0, &info))) return;
            const DWORD cap = info.cbSize ? info.cbSize : 8192;
            ComPtr<IMFSample> sample;
            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(MFCreateSample(sample.GetAddressOf()))) return;
            if (FAILED(MFCreateMemoryBuffer(cap, buf.GetAddressOf()))) return;
            sample->AddBuffer(buf.Get());

            MFT_OUTPUT_DATA_BUFFER ob{};
            ob.dwStreamID = 0;
            ob.pSample = sample.Get();
            DWORD status = 0;
            HRESULT hr = m_enc->ProcessOutput(0, 1, &ob, &status);
            if (ob.pEvents) ob.pEvents->Release();
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return;
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) continue;
            if (FAILED(hr)) {
                SS_LOG_ERROR("aac: ProcessOutput %s", FormatHr(hr).c_str());
                return;
            }

            ComPtr<IMFMediaBuffer> contiguous;
            if (FAILED(sample->ConvertToContiguousBuffer(contiguous.GetAddressOf()))) return;
            BYTE* p = nullptr;
            DWORD len = 0;
            if (FAILED(contiguous->Lock(&p, nullptr, &len))) return;
            EncodedPacket pkt;
            pkt.data.assign(p, p + len);
            contiguous->Unlock();
            LONGLONG t = 0;
            sample->GetSampleTime(&t);
            pkt.pts100 = pkt.dts100 = (i64)t;
            pkt.keyframe = true;
            m_out.push_back(std::move(pkt));
        }
    }

    ComPtr<IMFTransform> m_enc;
    std::vector<i16> m_pending;
    std::deque<EncodedPacket> m_out;
    u64 m_frameIndex = 0;
    i64 m_ptsBase = 0;
    bool m_ptsSet = false;
};

}  // namespace

std::unique_ptr<IAudioEncoder> CreateMfAacEncoder() { return std::make_unique<MfAacEncoder>(); }

}  // namespace ss
