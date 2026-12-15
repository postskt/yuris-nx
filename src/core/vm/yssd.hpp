// yssd.hpp — 原版 YSSD 窗口存档（.sd）编解码（fill15 / T37）
// 结构（金样本实证, 见 docs/yssd.md）:
//   文件头 0x1010: magic "YSSD", ver=0x1E0, nwin, 0x400, 首个窗口偏移;
//                 +20 起 nwin-1 个 u32 窗口偏移（0=空）; 0x1010 前补零。
//   窗口记录: u32 DNO, u16 flag, u16 ivar, u32 csize, u32 usize, payload
//     flag=0x100 单变量: payload=zlib 流 → 形状头 + 数据
//     flag=0x102 容器:   payload=(u16 0x100, u16 ivar, u32 cs, u32 us, zlib)*
//     flag=0x101 图像:   payload=zlib 流 → [u32 A][u32 B][A+B bytes]（存档缩略图）
//   形状头: u32 typ(1=int64,2=f64,3=cp932 字符串序列), u32 ndim, u32 dims[ndim],
//           u32 nbytes, data。typ3 每元素 = u32 len + len 字节（含空串 0）。
#pragma once
#include "vm.hpp"

namespace ynx::vm {

// 解析 .sd 原始字节（fill35: 失败返回 false + err，不 throw）
bool yssd_parse(const Bytes& raw, YssdFile& out, std::string* err = nullptr);
// 序列化为原版布局（窗口按传入顺序写, 调用方保证 DNO 升序；失败返回 false + err）
bool yssd_serialize(const YssdFile& f, Bytes& out, std::string* err = nullptr);
// 元素个数（dims 空 = 1）
size_t yssd_count(const std::vector<uint32_t>& dims);
// 形状头尺寸（12 + 4*ndim）
size_t yssd_shape_header_size(size_t ndim);

} // namespace ynx::vm
