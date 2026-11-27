#pragma once
// 错误码与映射（§4.8）。规则：任何模块只抛 ErrCode，不抛异常。
#include "ss/common.h"

namespace ss {

enum class ErrCode : int {
    None = 0,
    // 采集
    E100 = 100,  // 桌面采集初始化失败
    E101 = 101,  // 摄像头打开失败
    E102 = 102,  // 麦克风打开失败
    E103 = 103,  // 被系统隐私设置拒绝
    E104 = 104,  // 运行中设备失效
    E105 = 105,  // 无可用显示器 / 分辨率不支持
    // 编码
    E200 = 200,  // 视频编码器初始化失败
    E201 = 201,  // 音频编码器初始化失败
    // 推流
    E300 = 300,  // 连接失败
    E301 = 301,  // 握手/发布失败
    E302 = 302,  // 推流中断
    E303 = 303,  // TLS 失败
    // 其他
    E400 = 400,  // 配置损坏
    E500 = 500,  // 未分类内部错误
};

enum class WarnCode : int {
    None = 0,
    W001 = 1,  // 桌面采集暂停
    W002 = 2,  // 音频时钟校正
    W003 = 3,  // 音频丢样本
    W004 = 4,  // 重采样降级
    W005 = 5,  // 编码器参数不受支持
    W006 = 6,  // 配置项非法
    W007 = 7,  // 光标采集不可用
};

const wchar_t* ErrName(ErrCode c);       // L"E100"
const wchar_t* ErrText(ErrCode c);       // 一句话技术描述

// 面向老师的三段式文案：出了什么事 / 为什么 / 怎么办
struct ErrMessage {
    const wchar_t* title;    // "打不开摄像头"
    const wchar_t* detail;   // "摄像头可能正被其他程序占用……"
    const wchar_t* advice;   // "关掉正在使用摄像头的程序……"
};
ErrMessage ErrMessageOf(ErrCode c);
const wchar_t* WarnName(WarnCode c);     // L"W002"

// ---- HRESULT / 系统错误 -> ErrCode ----
ErrCode MapCameraOpenHr(HRESULT hr);
ErrCode MapAudioDeviceHr(HRESULT hr);
ErrCode MapSocketError(int wsaError);
ErrCode MapTlsError(long securityStatus);         // SECURITY_STATUS
ErrCode MapPublishStatus(const char* statusCode); // "NetStream.Publish.BadName" 等
ErrCode MapUnknownHr(HRESULT hr);

struct AppError {
    ErrCode code = ErrCode::None;
    HRESULT hr = S_OK;
    std::wstring detail;

    bool Ok() const { return code == ErrCode::None; }
    std::wstring StatusText() const;  // "无法打开摄像头（E101）"
};

}  // namespace ss
