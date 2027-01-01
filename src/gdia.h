#pragma once
// GDIB 构建标识。各模块的运行接口由各自的头文件声明。

namespace gdia {

#define GDIB_STRINGIFY_IMPL(x) #x
#define GDIB_STRINGIFY(x) GDIB_STRINGIFY_IMPL(x)
#ifdef GDIB_GIT_COMMIT_RAW
inline constexpr const char* kBuildGitCommit = GDIB_STRINGIFY(GDIB_GIT_COMMIT_RAW);
#else
inline constexpr const char* kBuildGitCommit = "unknown";
#endif

}  // namespace gdia
