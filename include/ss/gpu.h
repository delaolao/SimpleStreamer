#pragma once
// 全局 D3D11 立即上下文互斥。
// 立即上下文不是线程安全的，而采集（摄像头上传）、合成、编码回读分属不同线程，
// 因此所有对它的调用都必须经 GpuGuard 串行化。
#include <mutex>

namespace ss {

void SetGpuLock(std::mutex* m);

class GpuGuard {
public:
    GpuGuard();
    ~GpuGuard();
    GpuGuard(const GpuGuard&) = delete;
    GpuGuard& operator=(const GpuGuard&) = delete;

private:
    std::unique_lock<std::mutex> m_lk;
};

}  // namespace ss