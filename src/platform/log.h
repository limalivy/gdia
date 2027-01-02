#pragma once
#include <chrono>

#ifndef GDIB_DEBUG_TRACE
#define GDIB_DEBUG_TRACE 0
#endif

namespace gdia {

inline constexpr const char* kBuildMode = GDIB_DEBUG_TRACE ? "Debug" : "Release";

// 日志写入 %TEMP%\gdib.log，每行记录时间、游戏主线程与当前线程，并立即刷新。
// Release 构建仅保留关键生命周期/状态切换/存取结果与错误告警日志；
// 调试日志、性能采样与细粒度调用跟踪统一走下方宏，仅在 Debug 构建中编入。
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

#if GDIB_DEBUG_TRACE
class TraceScope {
public:
    TraceScope(const char* tag, const char* detail)
        : tag_(tag), detail_(detail), started_(PerfClock::now()) {
        logf("TRACE [%s] enter %s", tag_, detail_);
    }
    ~TraceScope() {
        logf("TRACE [%s] exit %s (%.3fms)", tag_, detail_, perfMs(PerfClock::now() - started_));
    }
    TraceScope(const TraceScope&) = delete;
    TraceScope& operator=(const TraceScope&) = delete;

private:
    const char* tag_;
    const char* detail_;
    PerfClock::time_point started_;
};
#endif

}  // namespace gdia

#if GDIB_DEBUG_TRACE
#define GDIB_DBG_LOG(fmt, ...) ::gdia::logf("DBG " fmt, ##__VA_ARGS__)
#define GDIB_TRACE(tag, fmt, ...) ::gdia::logf("TRACE [" tag "] " fmt, ##__VA_ARGS__)
#define GDIB_PERF_MEM(phase, elapsedMs, ...) ::gdia::logPerfMem(phase, elapsedMs, ##__VA_ARGS__)
#define GDIB_TRACE_CONCAT_IMPL(a, b) a##b
#define GDIB_TRACE_CONCAT(a, b) GDIB_TRACE_CONCAT_IMPL(a, b)
#define GDIB_TRACE_SCOPE(tag, detail) ::gdia::TraceScope GDIB_TRACE_CONCAT(gdibTraceScope_, __LINE__)(tag, detail)
#else
#define GDIB_DBG_LOG(fmt, ...) ((void)0)
#define GDIB_TRACE(tag, fmt, ...) ((void)0)
#define GDIB_PERF_MEM(phase, elapsedMs, ...) ((void)0)
#define GDIB_TRACE_SCOPE(tag, detail) ((void)0)
#endif
