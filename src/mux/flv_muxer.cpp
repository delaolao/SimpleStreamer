#include "ss/icodec.h"
#include "ss/amf0.h"
#include "ss/log.h"

#include <cstdio>

namespace ss {

namespace {

void PushU24(std::vector<u8>& v, u32 x) {
    v.push_back((u8)(x >> 16));
    v.push_back((u8)(x >> 8));
    v.push_back((u8)(x));
}

void PushU32(std::vector<u8>& v, u32 x) {
    v.push_back((u8)(x >> 24));
    v.push_back((u8)(x >> 16));
    v.push_back((u8)(x >> 8));
    v.push_back((u8)(x));
}

// FLV tag: 11 字节头 + 数据 + 4 字节 PreviousTagSize
std::vector<u8> MakeTag(u8 type, u32 timestampMs, const std::vector<u8>& body) {
    std::vector<u8> t;
    t.reserve(11 + body.size() + 4);
    t.push_back(type);
    PushU24(t, (u32)body.size());
    PushU24(t, timestampMs & 0xFFFFFF);
    t.push_back((u8)((timestampMs >> 24) & 0xFF));
    PushU24(t, 0);   // stream id
    t.insert(t.end(), body.begin(), body.end());
    PushU32(t, (u32)(11 + body.size()));
    return t;
}

}  // namespace

class FlvMuxer final : public IFlvMuxer {
public:
    void SetVideoConfig(const std::vector<u8>& avcC, u32 w, u32 h, u32 fps) override {
        m_avcC = avcC;
        m_w = w;
        m_h = h;
        m_fps = fps;
    }

    void SetAudioConfig(const std::vector<u8>& asc, u32 sampleRate, u32 channels) override {
        m_asc = asc;
        m_sampleRate = sampleRate;
        m_channels = channels;
    }

    std::vector<u8> Header() override {
        std::vector<u8> h;
        h.push_back('F');
        h.push_back('L');
        h.push_back('V');
        h.push_back(1);                              // version
        h.push_back((m_asc.empty() ? 0x01 : 0x05));  // flags: 有音频则 0x01，有视频则 0x04
        PushU32(h, 9);                               // header size
        PushU32(h, 0);                               // PreviousTagSize0
        return h;
    }

    void SetBitrateHint(u32 videoKbps, u32 audioKbps) override {
        m_videoKbps = videoKbps;
        m_audioKbps = audioKbps;
    }

    std::vector<u8> Metadata() override {
        Amf0Writer w;
        w.String("@setDataFrame");
        w.String("onMetaData");
        w.BeginEcmaArray(11);
        w.Key("duration");
        w.Number(0.0);
        w.Key("width");
        w.Number((double)m_w);
        w.Key("height");
        w.Number((double)m_h);
        w.Key("framerate");
        w.Number((double)m_fps);
        w.Key("videocodecid");
        w.Number(7);   // AVC
        w.Key("audiocodecid");
        w.Number(m_asc.empty() ? 0.0 : 10.0);   // AAC
        w.Key("audiosamplerate");
        w.Number((double)m_sampleRate);
        w.Key("audiosamplesize");
        w.Number(16);
        w.Key("stereo");
        w.Boolean(m_channels >= 2);
        w.Key("videodatarate");
        w.Number((double)m_videoKbps);
        w.Key("audiodatarate");
        w.Number((double)m_audioKbps);
        w.EndObject();
        return MakeTag(18, 0, w.Data());
    }

    std::vector<u8> VideoTag(const EncodedPacket& p) override {
        const u32 ts = (u32)(p.dts100 / 10000);
        std::vector<u8> body;
        if (p.isConfig) {
            // AVC sequence header：'17' + AVCPacketType 0 + 3 字节 CTS=0 + avcC
            body.reserve(5 + p.data.size());
            body.push_back(0x17);
            body.push_back(0x00);
            body.push_back(0);
            body.push_back(0);
            body.push_back(0);
            body.insert(body.end(), p.data.begin(), p.data.end());
        } else {
            body.reserve(5 + p.data.size());
            body.push_back(p.keyframe ? 0x17 : 0x27);
            body.push_back(0x01);
            const i32 cts = (i32)(p.cts100 / 10000);   // 3 字节有符号
            body.push_back((u8)((cts >> 16) & 0xFF));
            body.push_back((u8)((cts >> 8) & 0xFF));
            body.push_back((u8)(cts & 0xFF));
            body.insert(body.end(), p.data.begin(), p.data.end());
        }
        return MakeTag(9, ts, body);
    }

    std::vector<u8> AudioTag(const EncodedPacket& p) override {
        const u32 ts = (u32)(p.dts100 / 10000);
        std::vector<u8> body;
        body.reserve(2 + p.data.size());
        body.push_back(0xAF);                    // AAC + 48kHz + 16bit + stereo
        body.push_back(p.isConfig ? 0x00 : 0x01);
        body.insert(body.end(), p.data.begin(), p.data.end());
        return MakeTag(8, ts, body);
    }

private:
    std::vector<u8> m_avcC;
    std::vector<u8> m_asc;
    u32 m_w = 0, m_h = 0, m_fps = 30;
    u32 m_sampleRate = 48000;
    u32 m_channels = 2;
    u32 m_videoKbps = 1200;
    u32 m_audioKbps = 128;
};

std::unique_ptr<IFlvMuxer> CreateFlvMuxer() { return std::make_unique<FlvMuxer>(); }

}  // namespace ss
