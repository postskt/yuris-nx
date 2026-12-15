#pragma once
// 自动生成：tools/gen_cp932_table.py（不要手改）
// CP932 → UTF-8 静态表解码（仅 shell 文本覆盖层显示用；不参与 VM/存档语义）。
#include <cstddef>
#include <cstdint>
#include <string>

namespace ynx {
std::string cp932_to_utf8_builtin(const uint8_t* p, size_t n);
}  // namespace ynx
