#pragma once
// 媒体基础类型（§4）。接口只依赖这些结构，便于 L1 用假源替换。
#include "ss/common.h"
#include <d3d11.h>
#include <memory>
#include <string>
#include <vector>

namespace ss {

struct MonitorInfo {
    int     index = 0;
    std::wstring deviceName;
    RECT    boundsPx{0, 0, 0, 0};   // 物理像素
    UINT    dpi = 96;
    bool    isPrimary = false;
    int     Width() const { return boundsPx.right - boundsPx.left; }
    int     Height() const { return boundsPx.bottom - boundsPx.top; }
};

struct CameraInfo {
    std::wstring id;            // MF_DEVSOURCE_ATTRIBUTE_SYMBOLIC_LINK
    std::wstring name;
};

struct AudioDevice {
    std::wstring id;
    std::wstring name;
    bool isDefault = false;
};

// 帧的生命周期锚点：WGC 的帧必须在管线用完纹理后才能 Close，
// 由实现的析构函数负责，避免跨模块 include WGC 头。
struct IFrameOwner {
    virtual ~IFrameOwner() = default;
};

// 一帧原始画面。纹理由源线程发布、管线线程消费，靠引用计数保活。
// GPU 侧"这一帧还在被谁用"的信号。
// 生产者（采集）创建，消费者（合成器）在读完该帧的命令之后 MarkUsed；
// 生产者下次覆写同一张纹理前问 Ready()，没就绪就换一张，全忙则丢帧。
class GpuFence {
public:
    virtual ~GpuFence() = default;
    virtual void MarkUsed(ID3D11DeviceContext* ctx) = 0;
    virtual bool Ready(ID3D11DeviceContext* ctx) = 0;
    // "上膛"= 消费者确实用过这张纹理、标记还没被 GPU 越过。
    // 被新帧顶掉、从没被读过的纹理始终是未上膛状态，可以立刻复用。
    virtual bool Armed() const = 0;
    virtual void Disarm() = 0;
};

std::shared_ptr<GpuFence> CreateGpuFence(ID3D11Device* dev);

struct RawFrame {
    ComPtr<ID3D11Texture2D> tex;
    std::shared_ptr<IFrameOwner> owner;   // WGC: 持有 CaptureFrame 并在析构时 Close
    std::shared_ptr<GpuFence> fence;      // 采集纹理的"在用"信号（合成器读完要 MarkUsed）
    i64  qpc100 = 0;                      // 采集侧时间（仅诊断，不用于 PTS）
    u32  width = 0;
    u32  height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    bool valid = false;

    void Reset() {
        tex.Reset();
        owner.reset();
        fence.reset();
        qpc100 = 0;
        width = height = 0;
        format = DXGI_FORMAT_UNKNOWN;
        valid = false;
    }
};

struct EncodedPacket {
    std::vector<u8> data;
    i64  pts100 = 0;            // 100ns
    i64  dts100 = 0;
    i64  cts100 = 0;      // CompositionTime = pts - dts（B 帧重排时为非 0）
    bool keyframe = false;
    bool isConfig = false;      // sequence header（avcC / ASC）
};

// 编码输出格式常量（避免各模块各写一份）
namespace fmt {
constexpr int kAacObjectTypeLc = 2;
constexpr int kAacSampleRate  = 48000;
constexpr int kAacChannels    = 2;
// AAC-LC / 48000 / 2ch 的 2 字节 AudioSpecificConfig
constexpr u8 kAsc48000Stereo[2] = {0x11, 0x90};
}  // namespace fmt

}  // namespace ss
