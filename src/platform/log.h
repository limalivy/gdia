#pragma once
#include <chrono>

namespace gdia {

// 日志写入 %TEMP%\gdib.log，每行记录时间、游戏主线程与当前线程，并立即刷新。
void logInit();
void logSetMainThreadId(unsigned long tid);
void logf(const char* fmt, ...);

struct ProcessMemSample {
    double privateMiB = 0.0;
    double workingSetMiB = 0.0;
    double peakWorkingSetMiB = 0.0;
};

bool sampleProcessMemory(ProcessMemSample& out);
void logPerfMem(const char* phase, double elapsedMs, const char* extra = nullptr);

using PerfClock = std::chrono::steady_clock;
inline double perfMs(PerfClock::duration elapsed) {
    return std::chrono::duration<double, std::milli>(elapsed).count();
}

}  // namespace gdia
