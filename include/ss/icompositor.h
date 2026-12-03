#pragma once
// 视频合成（§4.4）：桌面为底（letterbox），摄像头以画中画叠加，输出 NV12
#include "ss/common.h"
#include "ss/media.h"
#include <d3d11.h>
#include <memory>

namespace ss {

class IVideoCompositor {
public:
    virtual ~IVideoCompositor() = default;
    virtual HRESULT Init(ID3D11Device* dev, ID3D11DeviceContext* ctx,
                         u32 outW, u32 outH, bool pipEnabled) = 0;
    // desktop 必须非空；camera 可为空（画中画关闭或摄像头尚未出帧）
    // cameraFence 可为空；非空时合成器在用完 camera 纹理后必须 MarkUsed，
    // 采集方据此判断能否安全覆写该纹理。
    virtual HRESULT Compose(ID3D11Texture2D* desktop, ID3D11Texture2D* camera,
                            ID3D11Texture2D** outNv12, GpuFence* cameraFence = nullptr,
                            bool cameraLost = false) = 0;
};

std::unique_ptr<IVideoCompositor> CreateD3DCompositor();

}  // namespace ss
