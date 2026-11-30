#include "ss/audio_convert.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ss {

namespace {

inline float ClampF(float v) {
    if (v > 1.0f) return 1.0f;
    if (v < -1.0f) return -1.0f;
    return v;
}

inline i16 ToS16(float v) {
    v = ClampF(v);
    // 32767 而不是 32768：避免 +1.0 溢出成 -32768
    return (i16)(v * 32767.0f);
}

// 解码第 i 帧第 c 声道到 [-1,1]
inline float DecodeSample(const u8* frame, int c, const PcmFormat& f) {
    if (f.isFloat || f.bits == 32) {
        if (f.isFloat) {
            float v = 0;
            std::memcpy(&v, frame + (size_t)c * 4, 4);
            return v;
        }
        i32 v = 0;
        std::memcpy(&v, frame + (size_t)c * 4, 4);
        return (float)((double)v / 2147483648.0);
    }
    if (f.bits == 24) {
        const u8* p = frame + (size_t)c * 3;
        i32 v = (i32)(((u32)p[0] << 8) | ((u32)p[1] << 16) | ((u32)p[2] << 24));
        v >>= 8;   // 算术右移，保留符号
        return (float)((double)v / 8388608.0);
    }
    // 16-bit
    i16 v = 0;
    std::memcpy(&v, frame + (size_t)c * 2, 2);
    return (float)((double)v / 32768.0);
}

// 声道掩码里的位定义（ksmedia.h 的 SPEAKER_*），按位从低到高对应缓冲区里的声道顺序。
constexpr u32 kFL = 0x1, kFR = 0x2, kFC = 0x4, kLFE = 0x8, kBL = 0x10, kBR = 0x20,
              kBC = 0x100, kSL = 0x200, kSR = 0x400;

// 按掩码找出某个逻辑声道在缓冲区里的下标；找不到返回 -1。
inline int IndexOfSpeaker(u32 mask, u32 want) {
    if (!(mask & want)) return -1;
    int idx = 0;
    for (u32 b = 1; b; b <<= 1) {
        if (mask & b) {
            if (b == want) return idx;
            ++idx;
        }
    }
    return -1;
}

// 多声道下混到 L/R。
// 有通道掩码时严格按掩码取声道（5.0 / 7.1 / 侧环绕都能正确对应）；
// 没有掩码时退回标准顺序 FL, FR, FC, LFE, BL, BR。
// L = FL + 0.707·FC + 0.707·(BL|SL)，R 同理，LFE 忽略。
inline void Downmix(const u8* frame, const PcmFormat& f, float& l, float& r) {
    if (f.channelMask && (f.channels > 2)) {
        auto get = [&](u32 spk) -> float {
            const int idx = IndexOfSpeaker(f.channelMask, spk);
            return idx >= 0 ? DecodeSample(frame, idx, f) : 0.0f;
        };
        const float fl = get(kFL), fr = get(kFR), fc = get(kFC);
        const float bl = get(kBL), br = get(kBR), sl = get(kSL), sr = get(kSR);
        // 后环绕与侧环绕是两路独立内容，要相加而不是二选一
        // （用 max 会逐样本挑一个，安静的一路会把另一路盖掉）。
        // 每路仍按 -3 dB 衰减，最终由 ToS16 做限幅。
        l = fl + 0.7071f * fc + 0.7071f * (bl + sl);
        r = fr + 0.7071f * fc + 0.7071f * (br + sr);
        return;
    }
    switch (f.channels) {
        case 1:
            l = r = DecodeSample(frame, 0, f);
            return;
        case 2:
            l = DecodeSample(frame, 0, f);
            r = DecodeSample(frame, 1, f);
            return;
        default:
            break;
    }
    const float fl = DecodeSample(frame, 0, f);
    const float fr = DecodeSample(frame, 1, f);
    float mono = 0.0f;
    if (f.channels >= 3 && !(f.channels >= 5 && false)) mono = DecodeSample(frame, 2, f);
    float bl = 0.0f, br = 0.0f;
    if (f.channels >= 6) {
        bl = DecodeSample(frame, 4, f);
        br = DecodeSample(frame, 5, f);
    } else if (f.channels >= 4) {
        bl = DecodeSample(frame, 2, f);
        br = DecodeSample(frame, 3, f);
        mono = 0.0f;
    }
    l = fl + 0.7071f * mono + 0.7071f * bl;
    r = fr + 0.7071f * mono + 0.7071f * br;
}

}  // namespace

u32 AppendPcm48(const u8* data, u32 frames, const PcmFormat& fmt, ResampleState& st,
                std::vector<i16>& out) {
    if (!data || frames == 0) return 0;
    // 只支持 16/24/32-bit 整型与 float32；其它位深（如 8-bit）直接拒绝，
    // 否则会按 16-bit 解释，得到满屏噪声。
    if (fmt.isFloat ? (fmt.bits != 32) : (fmt.bits != 16 && fmt.bits != 24 && fmt.bits != 32))
        return 0;

    const u32 inBytes = (fmt.bits + 7) / 8;
    const u32 align = fmt.blockAlign ? fmt.blockAlign : fmt.channels * inBytes;
    const bool needResample = (fmt.rate != kOutRate);
    // phase 以"输入帧"为单位推进：每帧前进 inRate/outRate（44.1k→48k 时是 0.91875），
    // 小于 1 才会在同一输入帧内插出多个输出点。
    const double step = needResample ? (double)fmt.rate / (double)kOutRate : 1.0;

    const size_t before = out.size();
    out.reserve(out.size() + (size_t)frames * kOutChannels * 2);

    for (u32 i = 0; i < frames; ++i) {
        const u8* frame = data + (size_t)i * align;
        float l = 0.0f, r = 0.0f;
        Downmix(frame, fmt, l, r);

        if (!needResample) {
            out.push_back(ToS16(l));
            out.push_back(ToS16(r));
            continue;
        }

        if (!st.primed) {
            // 第一帧：直接作为插值起点，避免开头出现一段静音斜坡
            st.prevL = l;
            st.prevR = r;
            st.primed = true;
            st.phase = 0.0;
        }

        // 在 [prev, cur] 之间按输出节奏线性插值
        while (st.phase < 1.0) {
            const float a = st.prevL + (l - st.prevL) * (float)st.phase;
            const float b = st.prevR + (r - st.prevR) * (float)st.phase;
            out.push_back(ToS16(a));
            out.push_back(ToS16(b));
            st.phase += step;
        }
        st.phase -= 1.0;
        st.prevL = l;
        st.prevR = r;
    }

    return (u32)((out.size() - before) / kOutChannels);
}

}  // namespace ss
