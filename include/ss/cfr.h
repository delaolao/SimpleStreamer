#pragma once
// CFR 整形器（§3.5）：以绝对截止时刻驱动，PTS 由 tick 序号决定，绝不使用到达时间
#include "ss/common.h"

namespace ss {

class CfrPacer {
public:
    ~CfrPacer();
    CfrPacer() = default;
    CfrPacer(const CfrPacer&) = delete;
    CfrPacer& operator=(const CfrPacer&) = delete;

    bool Init(int fps);
    void Close();

    // 阻塞到下一个 tick 的绝对截止时刻，返回 tick 序号（从 0 开始）
    i64 WaitNext();

    i64 Pts100(i64 tick) const { return tick * 10000000LL / (i64)m_fps; }
    int Fps() const { return m_fps; }
    i64 Ticks() const { return m_tick; }
    i64 SkippedTicks() const { return m_skipped; }

private:
    int  m_fps = 30;
    i64  m_tick = 0;
    i64  m_t0 = 0;
    i64  m_skipped = 0;
    HANDLE m_timer = nullptr;
    bool m_timePeriod = false;
};

}  // namespace ss
