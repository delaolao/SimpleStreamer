#pragma once
// 采集接口（§4.1–4.3）。实现可替换，语义不得变更。
#include "ss/common.h"
#include "ss/error.h"
#include "ss/media.h"
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ss {

using ErrorSink = std::function<void(ErrCode code, const std::wstring& detail)>;

// 视频源：桌面 / 摄像头 / 测试图案。
// 语义：TryGetLatest 只返回"新内容"帧；无新帧返回 false（不是错误）。
//       实现内部为"单槽覆盖"，不排队；可从任意线程调用。
class IVideoSource {
public:
    virtual ~IVideoSource() = default;
    // 采集与合成必须共用同一个 D3D11 设备（纹理不能跨设备直接使用）
    virtual HRESULT AttachDevice(ID3D11Device* device) { (void)device; return S_OK; }
    virtual void    Stop() = 0;
    virtual bool    TryGetLatest(RawFrame& out) = 0;
    virtual void    SetErrorSink(ErrorSink sink) = 0;
    virtual const wchar_t* Name() const = 0;
    // 诊断：源侧累计产出帧数
    virtual u64     FrameCount() const = 0;
    // 因资源"在用"而丢掉的帧数（诊断用，默认 0）
    virtual u64     SkippedFrames() const { return 0; }
    // 混音器诊断：两路子源"喂不上数据"的次数
    virtual std::wstring MixDiag() const { return L""; }
};

class IDesktopSource : public IVideoSource {
public:
    virtual HRESULT EnumerateMonitors(std::vector<MonitorInfo>& out) = 0;
    virtual HRESULT Start(int monitorIndex, int fpsCap) = 0;   // E100 / E105
};

class ICameraSource : public IVideoSource {
public:
    virtual HRESULT Enumerate(std::vector<CameraInfo>& out) = 0;
    // 请求 1280x720@30 NV12；converted=true 表示使用了原生格式，管线内需转换
    virtual HRESULT Start(const std::wstring& deviceId, bool& converted) = 0;
    // 摄像头失联中（画面冻结、正在自动重连）
    virtual bool Lost() const { return false; }
    // true = 停止时线程卡死被放弃，上层必须泄漏本对象（不能析构）
    virtual bool Abandoned() const { return false; }
};

// 音频源：固定对外 48 kHz / 2ch / 16-bit；内部完成重采样与声道复制。
class IAudioSource {
public:
    virtual ~IAudioSource() = default;
    virtual HRESULT Enumerate(std::vector<AudioDevice>& out) = 0;
    virtual HRESULT Start(const std::wstring& deviceId) = 0;   // E102 / E103
    virtual void    Stop() = 0;
    // 阻塞至多 timeoutMs，返回实际读到的帧数（0 = 超时）
    virtual int     Read(i16* dst, int frames, u32 timeoutMs) = 0;
    virtual void    SetErrorSink(ErrorSink sink) = 0;
    // 诊断信息：采集格式与累计丢样本数
    virtual void    GetStats(std::wstring& formatDesc, u64& droppedSamples) = 0;
};

// ---- 工厂 ----
std::unique_ptr<IDesktopSource> CreateWgcDesktopSource();
std::unique_ptr<ICameraSource>  CreateMfCameraSource();
std::unique_ptr<IAudioSource>   CreateWasapiAudioSource();
// 两路混音；子源必须已 Start()。任一可为 nullptr
std::unique_ptr<IAudioSource>   CreateMixedAudioSource(std::unique_ptr<IAudioSource> a,
                                                        std::unique_ptr<IAudioSource> b);
// 静音音轨：无可用采集设备时的兜底（很多服务端强制要求音频轨）
std::unique_ptr<IAudioSource>   CreateSilentAudioSource();

}  // namespace ss
