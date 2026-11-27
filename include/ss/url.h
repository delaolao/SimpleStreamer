#pragma once
// RTMP 目标解析与拼接（§4.7）。唯一实现，禁止调用方自行拼接。
#include "ss/common.h"

namespace ss {

struct RtmpTarget {
    bool ok = false;

    std::string scheme;      // "rtmp" | "rtmps"（已小写）
    std::string host;        // 原样大小写
    std::string hostLower;   // 用于连接/DNS
    int         port = 1935;
    bool        portExplicit = false;

    std::string app;          // 不含首尾 '/'
    std::string streamName;   // 最后一段
    std::string target;       // 完整拼接结果（日志中需脱敏）

    std::string error;        // ok=false 时的中文提示（UTF-8，无错误码）
};

// 规则：
//   u=trim(url) k=trim(key)
//   k 非空：若 u 不以 '/' 结尾则补 '/'，target = u + k
//   k 为空：target = rstrip(u, '/')
// 校验：scheme ∈ {rtmp,rtmps}、host 非空、port 合法、streamName 非空
RtmpTarget ParseRtmpTarget(const std::string& url, const std::string& key);

}  // namespace ss
