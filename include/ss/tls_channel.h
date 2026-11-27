#pragma once
// SChannel 客户端 TLS 通道（rtmps，§4.7）。
// 职责单一：在已建立的 TCP 连接上跑完 TLS 握手，之后按「明文」读写。
// 证书与主机名校验一律交给系统（SCH_CRED_AUTO_CRED_VALIDATION + 目标名），
// 按 §4.7 的要求**不提供「忽略证书错误」选项**，也不得静默降级为明文。
//
// 底层 socket 的收发由调用方以 RawIo 注入，复用其超时/select 逻辑，避免两套实现。
#include "ss/common.h"

#include <functional>
#include <memory>

namespace ss {

class TlsChannel {
public:
    // 底层未加密收发（加密前的字节）
    struct RawIo {
        // 写满全部字节；false = 失败
        std::function<bool(const void*, size_t)> send;
        // > 0 字节数 / 0 对端关闭 / -1 超时或错误
        std::function<int(void*, int, u32)> recv;
    };

    TlsChannel();
    ~TlsChannel();
    TlsChannel(const TlsChannel&) = delete;
    TlsChannel& operator=(const TlsChannel&) = delete;

    // 完成客户端握手。host 同时用于 SNI 与证书主机名校验，二者缺一不可。
    // forceShortIo 为 true 时使用较短的读超时（关闭阶段用）。
    bool Handshake(const RawIo& io, const std::string& host, u32 timeoutMs);

    bool Send(const void* data, size_t n);

    // > 0 明文字节数 / 0 对端关闭 / -1 超时或错误
    int Recv(void* buf, int n, u32 timeoutMs);

    // 已有解密待读的明文（供 FIONREAD 式门控使用）
    bool PendingPlain() const;
    bool PeerClosed() const;

    // SECURITY_STATUS：握手或收发失败的最后一次状态码
    long LastStatus() const;
    // 面向用户的细节文案（中文，可直接进日志/错误弹窗）
    std::wstring const& LastDetail() const;
    // 握手成功后的实际协议串，如 "TLS 1.3 / AES256-GCM"
    std::wstring const& ProtocolInfo() const;

    // 尽力发送 close_notify（失败忽略，随后由 socket 层发 FIN）
    void Shutdown();
    // 释放安全上下文与凭据
    void Reset();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}  // namespace ss
