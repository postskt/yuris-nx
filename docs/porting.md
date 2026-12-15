[← 返回首页](../README.md)

# 新作品移植指南

建议先用 NRO 版验证资源读取和脚本执行，再构建带 RomFS 的版本。这样切换配置时无需重新封包。

## 数据目录与存档隔离

默认目录为 `sdmc:/switch/yuris-nx/`。引擎按以下顺序查找游戏数据。

1. 默认目录中 `root.txt` 首行指定的路径，须以 `sdmc:` 开头。例如 `sdmc:/switch/my-game`。
2. 成功挂载的 RomFS。
3. 默认 SD 卡目录。

> [!WARNING]
> `root.txt` 只切换数据目录。存档、截图、临时文件和运行日志仍使用编译时的 `YNX_SD_ROOT`。为不同作品分别设置该宏，测试时使用独立目录。详见 [Switch 启动代码](../src/platform/switch/main_nx.cpp)。

## 准备配置

请从与作品版本匹配的配置开始。仓库没有附带游戏专用参数。下面是 [Config::load](../src/core/config.hpp) 所需的基本字段。

| 字段 | 类型 | 用途 |
| --- | --- | --- |
| `engine_version` | 整数 | 作品使用的引擎版本 |
| `ystb_key` | 整数或数字字符串 | 该作品的脚本参数，保留在本地 |
| `ystb_encrypted` | 布尔值 | 标明脚本是否加密 |
| `yscm_path` | 字符串 | 卷内的命令表路径，JSON 中的反斜杠需转义 |
| `volumes` | 字符串数组 | 相对于游戏根目录的资源卷路径，保留装载顺序 |

可选的 `text_encoding` 支持 `cp932` 和 `gbk`。如果中文显示异常，先确认脚本编码与字体覆盖范围。对体积较大的图片和音频卷，可按实际卷名配置 `lazy_volumes`，在日志中确认按需读取是否生效。

## 构建 RomFS 版本

在仓库根目录执行以下命令。独立的构建目录可以避免复用 NRO 版目标文件。

```sh
make -f Makefile.switch -j4 NO_ICON=1 BUILD=build-romfs TARGET=yuris-romfs DEFINES=-DYNX_ROMFS_BUILD=1
python tools/package_nsp.py --help
```

将 `yuris-romfs.elf` 与自备的游戏数据目录交给[打包工具](../tools/package_nsp.py)。需要 devkitPro 工具、hacpack 和合法取得的密钥。使用 `--verify` 时还需要 nstool。

- 为每款作品选择独立的 Title ID，避免覆盖已安装的应用。
- 为 `--stage` 指定尚不存在的纯 ASCII 路径，输出文件放在暂存目录外。
- 更新 libnx 后重新核对系统调用表。打包工具会检查两处权限表和应用类型。结构校验通过后仍需进行真机启动测试。

## 首轮验证

| 场景 | 检查内容 |
| --- | --- |
| 冷启动 | 核对日志中的数据根目录、可用内存、资源卷加载和标题菜单 |
| 连续对白 | 对比文本编码、首字出现时间、语音起点和快进退出后的响应 |
| 画面切换 | 对照原版观察旧立绘退场、新立绘位置、遮罩、前后层级和对白框恢复时机 |
| 菜单与存档 | 新建测试档，检查缩略图、重启读档、返回标题后的导航、历史回听和回跳 |

## 排查启动问题

先保存本次 `run.log`，再次启动会覆盖它。若主日志创建失败，再检查 `sdmc:/yuris-nx.log`。

- **配置读取失败**　核对 `root=`、`config.json` 和 `pac/`，检查旧的 `root.txt` 是否仍指向另一款作品。
- **第 0 帧出现 std::bad_alloc**　对比 `mem total`、`used` 和资源卷装载记录。安装版若只有几十 MB 总额度，优先核对 NPDM 的应用类型。
- **没有启动日志**　记录最新崩溃报告中的程序 ID、异常类型和模块偏移。使用同一次构建保留的 ELF 定位，避免混用旧版本地址。
