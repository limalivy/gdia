#pragma once
#include <chrono>

namespace gdia {

// 日志写入 %TEMP%\gdia.log，每行记录时间、游戏主线程与当前线程，并立即刷新。
void logInit();
void logf(const char* fmt, ...);

using PerfClock = std::chrono::steady_clock;
inline double perfMs(PerfClock::duration elapsed) {
    return std::chrono::duration<double, std::milli>(elapsed).count();
}

}  // namespace gdia
