#pragma once
// 推流接口（§4.7）
#include "ss/common.h"
#include "ss/error.h"
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ss {

enum class StreamState { Idle, Connecting, Publishing, Failed };

using StreamErrorSink = std::function<void(ErrCode code, const std::wstring& detail)>;

class IStreamer {
public:
    virtual ~IStreamer() = default;
    // url/key 已经过 ParseRtmpTarget 校验；timeoutMs 覆盖连接+握手
    virtual HRESULT Connect(const std::string& url, const std::string& key,
                            u32 timeoutMs) = 0;                        // E300/E301/E303
    virtual HRESULT Publish(const std::string& streamName) = 0;        // E301
    virtual HRESULT Send(const std::vector<u8>& flvTag) = 0;           // E302
    virtual void    Close() = 0;
    virtual StreamState State() const = 0;
    virtual void    SetErrorSink(StreamErrorSink sink) = 0;
};

std::unique_ptr<IStreamer> CreateRtmpStreamer();

}  // namespace ss
