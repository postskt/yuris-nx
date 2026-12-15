// forensics.hpp — 取证/诊断工具单元（从 main.cpp 迁出，上级裁定 2026-11-21）
// 内容: ①堆取证日志（YURIS_HEAPLOG=1）②env 开关便捷读取。
// 铁律（实测踩坑, 勿改）:
//   - operator new/delete 覆写必须全程序唯一一份（本单元 .cpp 提供）。
//   - 日志路径严禁 malloc/stdio: fprintf→operator new→自旋锁重入会自死锁。
//   - 全部常量/零初始化: 静态局部动态初始化会经 operator new 重入死锁。
//   - __builtin_return_address(N) 不得超过真实栈深（超深=读越界段错误）。
#pragma once
#include <string>

namespace ynx::forensics {

// env 开关存在即 true（YURIS_SKIP_SDL 等）——集中于此便于审计
bool env_flag(const char* name);

} // namespace ynx::forensics
