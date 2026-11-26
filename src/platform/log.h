#pragma once
namespace gdia {

// 日志：写 %TEMP%\gdia.log，带时间戳、每行 flush（跨线程安全）。
// 全项目只用这两个函数，不要 printf / OutputDebugString。
void logInit();
void logf(const char* fmt, ...);

}  // namespace gdia
