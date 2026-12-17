![yuris-nx · Yu-Ris for Nintendo Switch](docs/banner.svg)

<p align="center">
  <strong>在 Nintendo Switch 上运行 Yu-Ris 视觉小说的非官方兼容引擎</strong><br>
  <sub>Unofficial Yu-Ris runtime for Nintendo Switch · C++ · libnx · SDL2</sub>
</p>

<p align="center">
  <a href="#快速开始">快速开始</a>　/　<a href="#手柄操作">手柄操作</a>　/　<a href="#兼容性">兼容性</a>　/　<a href="docs/porting.md">移植指南</a>　/　<a href="https://github.com/postskt/yuris-nx/issues">反馈问题</a>
</p>

## 引擎能力

| 模块 | 已实现的功能 |
| --- | --- |
| [脚本与资源](src/core/ystb) | 解析 YPF 资源卷和 YSTB 脚本，按需读取大型图片、音频资源卷 |
| [画面合成](src/core/gfx) | 管理背景和立绘的坐标、缩放、层级、遮罩与渐变 |
| [对白与音频](src/shell/main.cpp) | 支持 CP932 和 GBK 文本、语音播放、自动阅读、快进与历史对白 |
| [存读档](src/core/vm/serialize.cpp) | 保存和恢复脚本状态，支持存档缩略图与历史回跳 |

## 快速开始

> [!IMPORTANT]
> 本仓库提供引擎源码。运行前请自行准备有权使用的游戏数据、对应的 `config.json` 和字体。不同作品需要分别配置。

**1 · 构建 NRO**

在 devkitPro 环境中安装 devkitA64、libnx 和 Switch 版 SDL2、SDL2_image、SDL2_mixer、SDL2_ttf 及其依赖。确认已设置 `DEVKITPRO` 和 `PATH`，然后运行

```sh
git clone https://github.com/postskt/yuris-nx.git
cd yuris-nx
make -f Makefile.switch -j4 NO_ICON=1
```

**2 · 准备 SD 卡**

将构建生成的 `yuris-nx.nro` 放到下列目录。资源卷的文件名和顺序以游戏配置为准。

```text
sdmc:/switch/yuris-nx/
├── yuris-nx.nro
├── config.json
├── font.ttc
└── pac/
    └── *.ypf
```

**3 · 启动并检查**

从 Homebrew Menu 启动引擎。首次运行先检查标题菜单、首句对白和语音。启动异常时，查看同目录下的 `run.log`。准备适配新作品或构建 RomFS 版时，请阅读[移植指南](docs/porting.md)。

## 手柄操作

| 按键 | 默认操作 | 按键 | 默认操作 |
| --- | --- | --- | --- |
| 方向键 | 移动焦点或指针 | 左摇杆 | 移动指针，标题界面上下选择 |
| A / ＋ | 确认、推进对白 | B | 取消、返回 |
| L / R | 按住快进 | ZL / ZR | 向上或向下滚动 |
| X / − | 发送 Esc | Y | 发送 Page Up |

游戏脚本决定菜单、历史对白与翻页的具体响应。详见[输入映射](src/shell/main.cpp)。

### MAIDMATE 中文版适配

这套布局适用于 MAIDMATE 的 1920 × 1080 界面，使用单独的构建目录，避免复用默认版的目标文件。

```sh
make -f Makefile.switch -j4 NO_ICON=1 BUILD=build-maid TARGET=maidmate DEFINES=-DYNX_MAID_READABLE=1
```

| 剧情中按键 | 操作 | 剧情中按键 | 操作 |
| --- | --- | --- | --- |
| Y | 开关自动阅读 | X | 回听当前语音 |
| R | 按住快进 | L | 打开读档界面 |
| ZL | 查看历史对白 | ZR | 打开存档界面 |
| ＋ | 快速保存 | − | 快速读档 |
| B | 隐藏或恢复对白 | A | 确认、推进对白 |

历史页用 ZL 和 ZR 翻阅，按 B 返回。快速存读保留游戏的确认窗口，可左右选择、按 A 确认或 B 取消。

适配版在对白期间预加载后续背景，按整句宽度调整中文起笔位置。原生对白层隐藏时，渲染器也会隐藏正文和姓名。当前没有视频解码器，遇到 OP 会跳过视频并继续剧情。

## 兼容性

| 作品 | 已验证环境 | 已覆盖场景 |
| --- | --- | --- |
| MAIDMATE 中文版 | Switch 真机、Ryujinx | 真机验证启动内存修复。模拟器验证中文排版、自动阅读、语音回听、快进、切场、历史滚动与快速存读档 |
| 双子の恋は見抜けない | Ryujinx | 开场镜头、多人立绘切换、存档缩略图、历史回听与回跳 |

以上记录来自特定移植版本，未覆盖完整剧情和全部分支。新增作品时，建议先用独立存档验证一段包含换景、语音和菜单操作的剧情。

## 参与项目

- **适配新作品**　从[配置字段和测试流程](docs/porting.md)开始。
- **报告问题**　[提交 Issue](https://github.com/postskt/yuris-nx/issues/new)，附上作品版本、运行环境、复现步骤和脱敏后的日志片段。请勿上传密钥、个人存档或游戏资源。
- **第三方组件**　[miniz 许可说明](src/third/miniz/LICENSE)。本项目与 Yu-Ris 及 Nintendo 无官方关联。
