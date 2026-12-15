# yuris-nx

面向 Nintendo Switch 的非官方 Yu-Ris 兼容运行时。包含 YPF 资源读取、YSTB 脚本解释、画面合成、音频、手柄输入和存读档。不同游戏的脚本和菜单实现可能需要额外适配。

## 构建

安装 devkitPro 的 devkitA64、libnx 和 Switch 版 SDL2、SDL2_image、SDL2_mixer、SDL2_ttf 及其依赖。在配置好 DEVKITPRO 和 PATH 的 shell 里运行

    make -f Makefile.switch -j4 NO_ICON=1

输出 yuris-nx.nro。将自备的 config.json 和 pac/ 放在 SD 卡的 /switch/yuris-nx/ 下，配置字段见 src/core/config.hpp。启动日志位于同一目录的 run.log。请为不同游戏使用独立的数据和存档目录。

## RomFS 构建

    make -f Makefile.switch -j4 NO_ICON=1 BUILD=build-romfs TARGET=yuris-romfs DEFINES=-DYNX_ROMFS_BUILD=1
    python tools/package_nsp.py --help

使用 yuris-romfs.elf 和自行准备的数据目录。打包需要 devkitPro 工具、hacpack、可选的 nstool 以及自备的合法密钥。为 --stage 指定一个尚不存在的纯 ASCII 路径。打包器校验应用类型及系统调用表。更新 libnx 后应重新核对所需的系统调用。

仓库不含游戏数据、汉化补丁、字体、密钥、存档或成品游戏包。仅使用你有权使用的资源。第三方 miniz 的许可见 src/third/miniz/LICENSE。
