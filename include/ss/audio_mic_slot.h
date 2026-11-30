#pragma once
// 可开关的麦克风输入槽。
//
// 设计要点：
// 1. 它本身就是一个 IAudioSource，永远"有数据"——关闭时按实时节奏输出静音。
//    这样混音器和 AAC 编码器看到的音轨从不中断（很多服务端要求音轨一直存在）。
// 2. 开关是异步的：打开设备（约 100–300ms）在控制线程里做，音频线程从不等锁。
// 3. 设备采用"懒开"——关闭时真正释放设备，避免课前长时间占用麦克风。
#include "ss/isource.h"

#include <memory>
#include <string>

namespace ss {

class MicSlot : public IAudioSource {
public:
    enum State {
        Off = 0,       // 关闭（输出静音）
        Opening = 1,   // 正在打开设备
        On = 2,        // 采集中
        Failed = 3,    // 打开失败（保持静音，推流不受影响）
    };

    // 异步请求开关；重复请求会被合并
    virtual void SetEnabled(bool on) = 0;
    virtual int State() const = 0;
};

std::unique_ptr<MicSlot> CreateMicSlot(const std::wstring& deviceId);

}  // namespace ss
