#include <winsock2.h>  // 必须先于 windows.h（error.h 会带入），否则 winsock.h 冲突
#include "ss/error.h"

#include <cstring>

namespace ss {

namespace {

// 这些常量不引入 mfapi.h / audioclient.h，避免 infra 层依赖媒体头
constexpr HRESULT kAccessDenied        = (HRESULT)0x80070005L;
constexpr HRESULT kInvalidArg          = (HRESULT)0x80070057L;
constexpr HRESULT kNotFound            = (HRESULT)0x80070490L;
constexpr HRESULT kMfAttrNotFound      = (HRESULT)0xC00D36E6L;
constexpr HRESULT kAudclntDevInvalid   = (HRESULT)0x88890004L;
constexpr HRESULT kAudclntDevInUse     = (HRESULT)0x8889000AL;
constexpr HRESULT kAudclntSvcNotRun    = (HRESULT)0x88890010L;

bool Contains(const char* s, const char* sub) {
    return s && sub && std::strstr(s, sub) != nullptr;
}

}  // namespace

const wchar_t* ErrName(ErrCode c) {
    switch (c) {
        case ErrCode::None: return L"OK";
        case ErrCode::E100: return L"E100";
        case ErrCode::E101: return L"E101";
        case ErrCode::E102: return L"E102";
        case ErrCode::E103: return L"E103";
        case ErrCode::E104: return L"E104";
        case ErrCode::E105: return L"E105";
        case ErrCode::E200: return L"E200";
        case ErrCode::E201: return L"E201";
        case ErrCode::E300: return L"E300";
        case ErrCode::E301: return L"E301";
        case ErrCode::E302: return L"E302";
        case ErrCode::E303: return L"E303";
        case ErrCode::E400: return L"E400";
        case ErrCode::E500: return L"E500";
    }
    return L"E500";
}

const wchar_t* ErrText(ErrCode c) {
    switch (c) {
        case ErrCode::None: return L"正常";
        case ErrCode::E100: return L"无法采集桌面画面";
        case ErrCode::E101: return L"无法打开摄像头";
        case ErrCode::E102: return L"无法打开麦克风";
        case ErrCode::E103: return L"设备被系统隐私设置拒绝，请在「设置→隐私」中允许桌面应用访问摄像头/麦克风";
        case ErrCode::E104: return L"设备已断开，画面已冻结";
        case ErrCode::E105: return L"未找到可采集的显示器";
        case ErrCode::E200: return L"视频编码器不可用";
        case ErrCode::E201: return L"音频编码器不可用";
        case ErrCode::E300: return L"无法连接推流服务器";
        case ErrCode::E301: return L"服务器未确认推流";
        case ErrCode::E302: return L"推流已中断，请重新开始";
        case ErrCode::E303: return L"安全连接失败";
        case ErrCode::E400: return L"配置读取失败，已使用默认值";
        case ErrCode::E500: return L"发生内部错误，详见 app.log";
    }
    return L"发生内部错误";
}

// 面向老师的三段式文案表。
// 写作原则：不出现 HRESULT / 错误码术语；每一条都给出"现在就能做"的动作。
ErrMessage ErrMessageOf(ErrCode c) {
    switch (c) {
        case ErrCode::None:
            return {L"正常", L"", L""};

        case ErrCode::E100:
            return {L"无法开始屏幕采集",
                    L"程序没能捕获到屏幕画面。常见原因是另一个录屏或会议程序正独占着屏幕捕获。",
                    L"请先关闭 OBS、会议软件、录屏工具后重试；如果正在用远程桌面或虚拟机，"
                    L"建议改在本机运行本程序。"};

        case ErrCode::E101:
            return {L"打不开摄像头",
                    L"摄像头可能正被其他程序占用，或者没有插好。",
                    L"请关闭正在使用摄像头的程序（会议、直播、浏览器页面），确认摄像头已连接；"
                    L"如果暂时不用摄像头，可以把「摄像头」改成「不使用摄像头」。"};

        case ErrCode::E102:
            return {L"打不开麦克风",
                    L"麦克风可能被其他程序占用，或设备已被禁用。",
                    L"请在系统「设置 → 系统 → 声音」里确认麦克风可用；或改用「系统声音」，"
                    L"先保证画面能推出去。"};

        case ErrCode::E103:
            return {L"Windows 拒绝了权限",
                    L"系统的隐私设置不允许本程序访问摄像头或麦克风。",
                    L"请打开「设置 → 隐私和安全性 → 摄像头 / 麦克风」，把「允许桌面应用访问」"
                    L"打开，然后重新启动本程序。"};

        case ErrCode::E104:
            return {L"设备中途断开",
                    L"摄像头或麦克风在推流过程中被拔出、被禁用，或被其他程序抢走了。",
                    L"请重新连接设备，点「停止」，再点「开始推流」。"};

        case ErrCode::E105:
            return {L"找不到可用的屏幕",
                    L"程序没有检测到显示器，或所选分辨率不被支持。",
                    L"请确认显示器已连接；如果用远程桌面，请在本机运行；也可以换一个显示器再试。"};

        case ErrCode::E200:
            return {L"视频编码器启动失败",
                    L"显卡驱动或系统媒体组件异常，无法把画面编码成视频。",
                    L"请更新显卡驱动后重试；如果仍然失败，可以设置环境变量"
                    L" SS_FORCE_SW_ENCODER=1，强制使用软件编码器。"};

        case ErrCode::E201:
            return {L"音频编码器启动失败",
                    L"系统音频组件异常。",
                    L"请重启本程序；如果急着开播，可以先不勾选麦克风和系统声音，保证画面能推出去。"};

        case ErrCode::E300:
            return {L"连不上服务器",
                    L"无法连接到推流地址。可能是地址写错、服务器没启动，或者网络不通。",
                    L"请核对地址（形如 rtmp://服务器地址:1935/live）；确认本机能打开直播页面；"
                    L"如果是单位网络，可能需要请网管放行 1935 端口。"};

        case ErrCode::E301:
            return {L"服务器没有确认推流",
                    L"已经连上服务器，但服务器没有确认开始推流。常见原因是密钥不对、"
                    L"这一路流已经有人在推，或者服务器对发布流程有更严格的要求。",
                    L"请核对密钥（注意不要把首尾空格复制进去）；确认没有第二个程序或另一台"
                    L"电脑在推同一个流。地址和密钥都确认无误仍失败时，把 app.log 最后几行"
                    L"发给技术支持。"};

        case ErrCode::E302:
            return {L"推流中断了",
                    L"连接在推流过程中断开，通常是网络波动或服务器重启。",
                    L"请点「停止」再点「开始推流」重连；如果用无线网，尽量改用网线；"
                    L"反复中断请联系网管。"};

        case ErrCode::E303:
            return {L"加密连接失败",
                    L"服务器证书校验没有通过。",
                    L"请确认服务器证书有效且未过期；内网自签名证书暂不支持。"};

        case ErrCode::E400:
            return {L"配置文件损坏",
                    L"config.ini 无法解析，本次已按默认设置运行。",
                    L"一般不影响使用；如需恢复，可以删除程序目录下的 config.ini 后重新设置。"};

        case ErrCode::E500:
            return {L"出现未预期的错误",
                    L"程序内部发生了错误。",
                    L"请重试一次；如果反复出现，请把程序目录下的 app.log 发给技术支持。"};
    }
    return {L"出现未预期的错误", L"程序内部发生了错误。",
            L"请重试一次；如果反复出现，请把 app.log 发给技术支持。"};
}
const wchar_t* WarnName(WarnCode c) {
    switch (c) {
        case WarnCode::None: return L"W000";
        case WarnCode::W001: return L"W001";
        case WarnCode::W002: return L"W002";
        case WarnCode::W003: return L"W003";
        case WarnCode::W004: return L"W004";
        case WarnCode::W005: return L"W005";
        case WarnCode::W006: return L"W006";
        case WarnCode::W007: return L"W007";
    }
    return L"W000";
}

ErrCode MapCameraOpenHr(HRESULT hr) {
    if (hr == kAccessDenied) return ErrCode::E103;
    if (hr == kMfAttrNotFound || hr == kNotFound || hr == kInvalidArg) return ErrCode::E101;
    return ErrCode::E101;
}

ErrCode MapAudioDeviceHr(HRESULT hr) {
    if (hr == kAudclntDevInvalid) return ErrCode::E104;
    if (hr == kAccessDenied) return ErrCode::E103;
    if (hr == kAudclntDevInUse || hr == kAudclntSvcNotRun) return ErrCode::E102;
    return ErrCode::E102;
}

ErrCode MapSocketError(int wsaError) {
    switch (wsaError) {
        case WSAECONNREFUSED:      // 10061
        case WSAETIMEDOUT:         // 10060
        case WSAHOST_NOT_FOUND:    // 11001
        case WSATRY_AGAIN:         // 11002
        case WSANO_DATA:           // 11004
        case WSAENETUNREACH:       // 10051
        case WSAEHOSTUNREACH:      // 10065
            return ErrCode::E300;
        case WSAECONNRESET:        // 10054
        case WSAECONNABORTED:      // 10053
            return ErrCode::E302;
        default:
            return ErrCode::E300;
    }
}

ErrCode MapTlsError(long securityStatus) {
    (void)securityStatus;
    return ErrCode::E303;
}

ErrCode MapPublishStatus(const char* statusCode) {
    if (!statusCode) return ErrCode::E500;
    if (std::strcmp(statusCode, "NetStream.Publish.Start") == 0) return ErrCode::None;
    if (Contains(statusCode, "BadName") || Contains(statusCode, "Failed") ||
        Contains(statusCode, "Denied") || Contains(statusCode, "Rejected")) {
        return ErrCode::E301;
    }
    return ErrCode::E500;
}

ErrCode MapUnknownHr(HRESULT hr) {
    (void)hr;
    return ErrCode::E500;
}

std::wstring AppError::StatusText() const {
    if (code == ErrCode::None) return ErrText(ErrCode::None);
    std::wstring s = ErrText(code);
    s += L"（";
    s += ErrName(code);
    s += L"）";
    return s;
}

}  // namespace ss
