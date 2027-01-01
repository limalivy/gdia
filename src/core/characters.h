#pragma once
#include <cstddef>

namespace gdia::text {
constexpr char lowerAscii(char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

// 根据首字节估计长度，由调用处检查剩余空间和续字节。
constexpr size_t utf8Length(unsigned char c) {
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}
}  // namespace gdia::text
