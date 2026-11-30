#include "ss/cfr.h"
#include "ss/log.h"

#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")

namespace ss {

CfrPacer::~CfrPacer() { Close(); }

bool CfrPacer::Init(int fps) {
    Close();
    if (fps <= 0) fps = 30;
    m_fps = fps;
    m_tick = 0;
    m_skipped = 0;
    m_t0 = QpcNow100ns();

    // 高精度定时器（Win10 1803+）；失败则退回 timeBeginPeriod(1)
    m_timer = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                       TIMER_ALL_ACCESS);
    if (!m_timer) {
        ::timeBeginPeriod(1);
        m_timePeriod = true;
        m_timer = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    if (!m_timer) {
        SS_LOG_ERROR("cfr: 创建定时器失败");
        return false;
    }
    SS_LOG_INFO("cfr: fps=%d, 高精度定时器=%d", m_fps, m_timePeriod ? 0 : 1);
    return true;
}

void CfrPacer::Close() {
    if (m_timer) {
        ::CloseHandle(m_timer);
        m_timer = nullptr;
    }
    if (m_timePeriod) {
        ::timeEndPeriod(1);
        m_timePeriod = false;
    }
}

i64 CfrPacer::WaitNext() {
    if (!m_timer) return m_tick++;

    const i64 unit = 10000000LL / m_fps;
    i64 target = m_t0 + Pts100(m_tick);
    const i64 now = QpcNow100ns();

    // 落后于墙钟时直接跳过 tick（真的丢帧），保证 PTS 始终跟随墙钟。
    // 否则编码/合成偶发超时会让流的时间线越走越慢，直播端表现为"慢动作"。
    if (now - target > unit) {
        const i64 behind = (now - target) / unit;
        if (behind > 0) {
            m_skipped += behind;
            m_tick += behind;
            target = m_t0 + Pts100(m_tick);
        }
    }

    const i64 remain = target - now;
    if (remain > 0) {
        LARGE_INTEGER due;
        due.QuadPart = -remain;   // 负数 = 相对时间（100ns）
        if (::SetWaitableTimer(m_timer, &due, 0, nullptr, nullptr, FALSE)) {
            ::WaitForSingleObject(m_timer, (DWORD)(remain / 10000 + 2));   // 100ns → ms
        }
    }
    return m_tick++;
}

}  // namespace ss
