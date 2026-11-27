#include "ss/gpu.h"

namespace ss {

namespace {
std::mutex* g_lock = nullptr;
std::mutex g_fallback;
}  // namespace

void SetGpuLock(std::mutex* m) { g_lock = m; }

GpuGuard::GpuGuard() : m_lk(g_lock ? *g_lock : g_fallback) {}
GpuGuard::~GpuGuard() = default;

}  // namespace ss