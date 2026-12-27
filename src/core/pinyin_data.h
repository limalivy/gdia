#pragma once
// 拼音数据表接口。实现在 pinyin_data.cpp（生成文件，见 tools/gen_pinyin.py）。
// 只被 core/pinyin.cpp 使用；业务代码请用 py::canMatch / py::matches。

namespace gdia {
namespace py {

// CJK 基本区覆盖范围
constexpr unsigned short kCharFirst = 0x4E00;
constexpr unsigned short kCharCount = 20902;   // U+9FA5 - U+4E00 + 1
constexpr unsigned short kNoSyllable = 0xFFFF;

// 音节表：无声调拼音，'\0' 分隔；返回的 len 含结尾那个 '\0'
const char* syllablePool(unsigned* len);
// 每字一个音节下标：下标 i 对应 U+kCharFirst + i
const unsigned short* charTable();

}  // namespace py
}  // namespace gdia
