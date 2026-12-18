# Monster Hunter Wilds: Ascendance OBT Offline（Start_Offline 版）

让已结束测试的《Monster Hunter Wilds: Ascendance - OBT Version》Steam Demo（AppID `3065170`）通过进程内离线兼容层以单人离线方式运行。

本仓库是 [Coomfu/mhwilds-ascendance-obt-offline](https://github.com/Coomfu/mhwilds-ascendance-obt-offline) 的 fork：离线兼容层沿用原作者的版本，启动器换成自行编写、附带源代码的 `Start_Offline.exe`，额外提供残留进程处理、崩溃提示、存档写入确认与运行日志。不启动本地服务、不修改 `hosts`、不安装证书，也不会替换或修改原版 `steam_api64.dll`。

## 下载

- 本仓库没有 Releases，请在仓库首页点击 **Code** → **Download ZIP**。
- 将压缩包内容解压到 `MonsterHunterWilds.exe` 所在的 demo 根目录（`source\` 文件夹不需要复制）。
- 详细玩家说明见 `README.txt`。

## 快速开始

1. 完全退出正在运行的游戏，并建议先备份存档（见下方“存档位置”）。
2. 确保 `Start_Offline.exe`、`Close_Offline.cmd`、`mhws_offline\` 与 `MonsterHunterWilds.exe` 位于同一级目录。
3. 双击 `Start_Offline.exe`。
4. 等待约 40 秒进入标题画面，选择 **开始游戏** → **单人在线**。
5. 如需排查问题，请查看 `mhws_offline\launcher.log` 与 `mhws_offline\steam_shim_calls.log`。

> 不要直接启动 Steam 库中的原测试条目，测试期结束后 Steam 可能以“游戏尚未发行”为由拦截。

## Start_Offline.exe

与原版 `Play_Offline.exe` 一样调用 `mhws_offline\inject_launcher.exe` 启动游戏并等待到游戏退出，在此基础上：

- 一切正常时不弹出任何提示。
- 启动前发现上次残留的 `MonsterHunterWilds.exe`：询问是否强制关闭后再启动（默认“否”）。
- 确认游戏进程与窗口确实出现。
- 游戏窗口关闭后进程超过 60 秒仍未结束时提示可能卡住（只提示，不会自动关闭游戏）。正常退出时窗口关闭后进程可能还需要数十秒（实测约 40 秒）才结束，属正常现象。
- 游戏崩溃时显示结束代码。
- 游戏结束后检查本次是否写入存档。
- 全部过程记录在 `mhws_offline\launcher.log`；提示秒数可在 `mhws_offline\launcher.ini` 修改。
- 残留进程也可以用 `Close_Offline.cmd` 手动关闭（未存档的进度会丢失）。

## 手柄支持

- 启动器会自动向游戏传入自带的本地手柄参数：`/HID/UseISteamInput:False`。
- 游戏会跳过已被替换的 `SteamInput006` 路径，直接使用自身的本地输入模式（XInput / DirectInput / HID），不需要从 Steam 启动。
- 如果手柄没有被游戏识别，可将 `Start_Offline.exe` 添加为 Steam 非 Steam 游戏后从 Steam 启动，由 Steam Input 转换。
- 日志启动阶段应出现：

```text
INJECT game_args=/HID/UseISteamInput:False
NATIVE INPUT mode active; real SteamInput bridge disabled
```

## REFramework / 模组加载器

- 本 MOD 本身不需要 `dinput8.dll`，但可以与 REFramework 共存；原作者已确认 **REFramework Nightly 01471**（revision `8dc5fef4b7dd53d30543c7df84d231e776b5e518`）可配合正常运行。
- 将适配本 OBT Demo 的官方 `dinput8.dll` 放到 demo 根目录（与 `MonsterHunterWilds.exe` 同级），然后照常运行 `Start_Offline.exe`。
- 进入游戏后按 `Insert` 打开或关闭 REFramework 菜单。
- 不要使用其他游戏或早期版本的 `dinput8.dll`，旧版可能导致无响应或 `UpdateTransform` 崩溃。如果之前装过旧版 REFramework，建议先删除 demo 根目录下的 `_storage_` 缓存和旧 `re2_framework_log*.txt`。
- 本仓库不包含 `dinput8.dll`。

## 工作原理

- `Start_Offline.exe` 检查目录结构、处理残留进程，启动 `mhws_offline\inject_launcher.exe` 并等待游戏结束。
- `inject_launcher.exe` 以本地手柄参数启动 `MonsterHunterWilds.exe`，在游戏进程内加载 `mhws_steam_shim.dll`，并重定向主程序导入表中的 Steam API 调用。
- `mhws_steam_shim.dll` 在进程内提供 Steam API 兼容、存档映射、离线 HTTP 回放、假 WebSocket，以及 demo 测试期限检查的兼容处理。
- 所有兼容逻辑均在本机进程内完成：不依赖远程服务器，没有后台服务、本地监听端口、`hosts` 修改或证书安装，也不会上传用户文件。
- 仅用于单人离线和已结束 demo 的兼容性研究，不具备真实联机功能。

## 存档位置

- 默认使用当前 Steam 账号的目录：

```text
<Steam>\userdata\<账号ID>\3065170\remote\win64_save
```

- 如果找不到可用的 Steam `userdata` 目录，则回退到：

```text
<demo目录>\mhws_offline_save\3065170\remote\win64_save
```

存档写入时会先清空原文件再写入，写到一半崩溃或断电可能导致存档损坏，**建议游玩前自行备份 `3065170` 文件夹**。删除 MOD 文件不会删除存档。

## 仓库结构

```text
Start_Offline.exe          启动器
start_offline.c            启动器源代码
Close_Offline.cmd          强制关闭残留进程
README.txt                 玩家使用说明
mhws_offline/
  inject_launcher.exe      原作者：加载器
  mhws_steam_shim.dll      原作者：离线兼容层
  assets/                  原作者：离线响应资源
  launcher.ini             启动器设置
source/                    原作者：离线兼容层源代码与构建脚本
```

## 从源码构建

- `Start_Offline.exe`：

```bat
cl /O2 /utf-8 start_offline.c /link /SUBSYSTEM:WINDOWS advapi32.lib user32.lib
```

  或使用 zig：`zig cc -target x86_64-windows-gnu -O2 -s -Wl,--subsystem,windows start_offline.c -o Start_Offline.exe -ladvapi32 -luser32`

- 离线兼容层（`inject_launcher.exe`、`mhws_steam_shim.dll`）：需要 Windows 10/11 x64、Visual Studio 2022 Build Tools（含“使用 C++ 的桌面开发”工作负载）和 Windows SDK，详见 [source/BUILDING.md](source/BUILDING.md)。

```bat
cd source
build_all.cmd
```

## 原作者与修改说明

- 离线兼容层（`mhws_offline\inject_launcher.exe`、`mhws_offline\mhws_steam_shim.dll`、`mhws_offline\assets\`）、`source\` 下的源代码及原版说明均出自原作者 **Coomfu**：<https://github.com/Coomfu/mhwilds-ascendance-obt-offline>
- 本 fork 的修改：
  - 以 `Start_Offline.exe`（含源代码 `start_offline.c`）与 `launcher.ini` 取代原版的 `Play_Offline.exe` 和 `Play_Offline.cmd`；
  - 新增 `Close_Offline.cmd`。
- 原版启动器请到原仓库获取；离线兼容层的功能与版权归原作者所有，请到原仓库关注更新。

## 说明

本项目是非官方爱好者兼容项目，与 Capcom 或 Valve/Steam 无关联。仅用于已结束 demo 的离线保存与兼容性研究，请使用自己合法持有的游戏副本。
