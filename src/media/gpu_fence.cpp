#include "ss/media.h"

#include <atomic>

namespace ss {

namespace {

// 实现说明（重要）：
// 最初用 ID3D11Query(EVENT) 做"GPU 是否读完"的信号，但在本工程的即时上下文里
// GetData 恒返回 S_OK + done=0（无论是否 DONOTFLUSH、是否在 End 后 Flush），
// 查询永远不完成 —— 表现为采集侧认为纹理一直"在用"，6 秒丢 196 帧。
//
// 因此改为 CPU 侧握手：合成器把读取 camera 纹理的命令录制完成后调用 MarkUsed，
// 采集侧只在确认"上一帧确实被读过"之后才复用这张纹理。
// 残余窗口是"命令已录制但 GPU 尚未执行"，用三张纹理轮换兜住（同一张至少隔 2 帧
// 才会被复用，30fps 下约 66ms）。要彻底消除需要可用的 GPU fence。
class FrameInUseImpl final : public GpuFence {
public:
    void MarkUsed(ID3D11DeviceContext*) override {
        m_used.store(true, std::memory_order_release);
    }

    bool Ready(ID3D11DeviceContext*) override {
        return m_used.load(std::memory_order_acquire);
    }

    bool Armed() const override { return m_used.load(std::memory_order_acquire); }

    void Disarm() override { m_used.store(false, std::memory_order_release); }

private:
    std::atomic<bool> m_used{false};
};

}  // namespace

std::shared_ptr<GpuFence> CreateGpuFence(ID3D11Device*) {
    return std::make_shared<FrameInUseImpl>();
}

}  // namespace ss
