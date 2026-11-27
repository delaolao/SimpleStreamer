#pragma once
// 编码与封装接口（§4.5–4.6）
#include "ss/common.h"
#include "ss/error.h"
#include "ss/media.h"
#include <d3d11.h>
#include <memory>
#include <vector>

namespace ss {

// 视频编码：输入 NV12 纹理，输出 AVCC（4 字节长度前缀）数据
class IVideoEncoder {
public:
    virtual ~IVideoEncoder() = default;
    // 编码器需要设备做 GPU 回读（M2 走内存缓冲，M4 可换 DXGI 表面零拷贝）
    virtual HRESULT AttachDevice(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
        (void)dev;
        (void)ctx;
        return S_OK;
    }
    // 成功时 outAvcC 为 AVCDecoderConfigurationRecord，必须在首个视频 tag 前送出
    virtual HRESULT Init(u32 w, u32 h, u32 fps, u32 bitrateKbps,
                         std::vector<u8>& outAvcC) = 0;   // E200
    virtual HRESULT Submit(ID3D11Texture2D* nv12, i64 pts100) = 0;
    // 非阻塞取包；true = 取到，false = 暂时没有
    virtual bool    Poll(EncodedPacket& out) = 0;
    virtual HRESULT Drain() = 0;
};

// 音频编码：输入 48k/2ch/16-bit PCM
class IAudioEncoder {
public:
    virtual ~IAudioEncoder() = default;
    // 成功时 outAsc 为 2 字节 AudioSpecificConfig
    virtual HRESULT Init(u32 bitrateKbps, std::vector<u8>& outAsc) = 0;   // E201
    virtual HRESULT Submit(const i16* pcm, int frames, i64 pts100) = 0;
    virtual bool    Poll(EncodedPacket& out) = 0;
    virtual HRESULT Drain() = 0;
};

// FLV 封装（§4.6）。字节级契约见文档，L0 用黄金样本断言。
class IFlvMuxer {
public:
    virtual ~IFlvMuxer() = default;
    virtual void SetVideoConfig(const std::vector<u8>& avcC, u32 w, u32 h, u32 fps) = 0;
    virtual void SetAudioConfig(const std::vector<u8>& asc, u32 sampleRate, u32 channels) = 0;
    // onMetaData 里的 videodatarate / audiodatarate
    virtual void SetBitrateHint(u32 videoKbps, u32 audioKbps) = 0;
    virtual std::vector<u8> Header() = 0;
    virtual std::vector<u8> Metadata() = 0;
    virtual std::vector<u8> VideoTag(const EncodedPacket& p) = 0;
    virtual std::vector<u8> AudioTag(const EncodedPacket& p) = 0;
};

// ---- 工厂 ----
std::unique_ptr<IVideoEncoder> CreateMfH264Encoder();
std::unique_ptr<IAudioEncoder> CreateMfAacEncoder();
std::unique_ptr<IFlvMuxer>     CreateFlvMuxer();

}  // namespace ss
