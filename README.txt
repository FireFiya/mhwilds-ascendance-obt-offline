Monster Hunter Wilds: Ascendance OBT 离线启动包
================================================

一、使用方法
1. 把本压缩包里的所有内容解压到 demo 根目录。
   解压后，demo 根目录应该同时有：
     MonsterHunterWilds.exe
     Start_Offline.exe
     Close_Offline.cmd
     mhws_offline\
   其中 Start_Offline.exe 必须和 MonsterHunterWilds.exe 在同一级目录。
2. 先完全退出正在运行的游戏，然后双击 Start_Offline.exe。
3. 等待约 40 秒进入标题画面，选择“开始游戏”，再选择“单人在线”。
4. 每次启动前会自动把存档备份到 mhws_offline\save_backups\（默认保留最近 10 份）。
5. 如果出错，请保留并发送 mhws_offline\launcher.log 和 mhws_offline\steam_shim_calls.log。

二、Steam 与手柄
1. 启动器会自动给游戏传入游戏自带的切换参数：
     /HID/UseISteamInput:False
   游戏会跳过 SteamInput006，直接使用本地/系统手柄输入（XInput/DirectInput/HID）。
   因此不需要启用或配置 Steam Input，也不需要从 Steam 启动。
2. 如果手柄没有被游戏识别（例如部分非 Xbox 手柄），可以把 Start_Offline.exe 添加到 Steam
   作为“非 Steam 游戏”后从 Steam 启动，由 Steam Input 转换手柄。
   Start_Offline.exe 会保持后台等待到游戏退出，以维持 Steam 对该游戏会话的识别。
3. 不要直接启动 Steam 库里的原测试条目；测试期结束后 Steam 可能以“游戏尚未发行”为由拦截。
4. 启动阶段 mhws_offline\steam_shim_calls.log 应出现：
     INJECT game_args=/HID/UseISteamInput:False
     NATIVE INPUT mode active; real SteamInput bridge disabled

三、REFramework / 模组加载器
- 本 MOD 本身不需要 dinput8.dll，但可以与 REFramework 共存。
- 请使用适配本 OBT Demo 的官方 REFramework 版本（推荐 Nightly 01471 或更新版本）的 dinput8.dll，
  放到 demo 根目录（与 MonsterHunterWilds.exe 同级），再通过 Start_Offline.exe 启动。
- 进入游戏后按 Insert 打开或关闭 REFramework 菜单。
- 不要使用其他游戏或早期版本的 dinput8.dll，旧版可能导致无响应或崩溃；
  如果之前装过旧版 REFramework，建议先删除 demo 根目录下的 _storage_ 缓存和旧日志。
- 本发布包不包含 dinput8.dll，需要自行下载对应的 REFramework。

四、Start_Offline.exe 做了什么
- 调用 mhws_offline\inject_launcher.exe 启动游戏，并在后台等待到游戏退出。
- 一切正常时不会弹出任何提示，只在以下情况提示：
  - 启动前发现上次的 MonsterHunterWilds.exe 还在后台运行：询问是否强制关闭后再启动（默认“否”）。
  - 游戏进程没有启动，或 5 分钟内没有出现游戏窗口。
  - 游戏窗口关闭后，进程超过 60 秒仍未结束：提示可能卡住了（只提示，不会自动关闭游戏）。
    注意：正常退出时，游戏窗口关闭后进程可能还需要数十秒（实测约 40 秒）才会结束，属于正常现象。
  - 游戏异常结束（崩溃）：显示结束代码。
- 游戏结束后会检查本次是否有写入存档，结果记录在日志中。
- 所有过程都记录在 mhws_offline\launcher.log。
- 启动游戏前自动备份存档到 mhws_offline\save_backups\<日期_时间>\，只保留最近几份。
- 提示前等待的秒数（LingerSeconds，默认 60）和保留的备份份数（BackupKeep，默认 10，
  设为 0 则不备份）可以在 mhws_offline\launcher.ini 里修改。
- 源代码为 source\launcher\start_offline.c，可自行检查或重新编译。

五、这个包是什么
- 这是一个进程内离线兼容层，运行方式类似 MOD：只需要解压到游戏目录，
  不需要启动本地服务器，不需要 Python，不需要修改 hosts，也不需要安装证书。
- 包内不包含、也不会替换原版 steam_api64.dll；请保持 demo 目录里的
  steam_api64.dll 为原版文件。
- 所有登录、大厅、通知 WebSocket 等响应都由 mhws_steam_shim.dll 在本机进程内处理。
- 游戏账号、存档和网络仍由离线兼容层接管；手柄使用游戏自身的本地输入路径。
- 当前只适合单人离线研究使用，不具备真实联机功能。

六、存档位置
- 启动包会自动识别 Steam 安装位置和当前 Steam 账号，存档写入该账号自己的：
    <Steam>\userdata\<账号ID>\3065170\remote\win64_save
- 如果本机找不到可用的 Steam userdata / 账号目录（例如完全脱离 Steam 运行），
  则回退到游戏目录下的：
    mhws_offline_save\3065170\remote\win64_save
- 存档会先写入临时文件（.mhwstmp），写完后再替换原文件；写到一半崩溃或断电时，
  原来的存档会保留下来。
- Start_Offline.exe 每次启动前会自动备份存档到 mhws_offline\save_backups\。
  要恢复时，先退出游戏，再把备份里 <账号ID>\ 下的文件复制回上面的 win64_save 文件夹。

七、文件说明
Start_Offline.exe                根目录启动器（也可添加到 Steam 非 Steam 游戏）
Close_Offline.cmd                强制关闭残留的游戏进程（未存档的进度会丢失）
mhws_offline\inject_launcher.exe 进程启动与内存兼容层加载器（传入本地手柄参数）
mhws_offline\mhws_steam_shim.dll 离线兼容层（Steam、存档、网络响应、假 WebSocket）
mhws_offline\assets\             离线回放所需的少量本地响应资源
mhws_offline\launcher.ini        Start_Offline.exe 的设置
mhws_offline\launcher.log        Start_Offline.exe 的运行日志（首次运行后生成）
mhws_offline\save_backups\       启动前自动备份的存档（首次运行后生成）
mhws_offline\steam_shim_calls.log 运行日志（首次运行后生成）
source\                          全部源代码与构建脚本（离线兼容层出自原作者）

八、卸载
删除 demo 根目录下的 Start_Offline.exe、Close_Offline.cmd 和 mhws_offline 文件夹即可
（mhws_offline\save_backups 里有存档备份，删除前可先另存）。
存档位于上面的 userdata 目录，不会因为删除启动包而丢失。

九、原作者与修改说明
- 离线兼容层（inject_launcher、mhws_steam_shim 的源代码与 mhws_offline\assets\）
  出自原作者 Coomfu：
    https://github.com/Coomfu/mhwilds-ascendance-obt-offline
- 本仓库是上述仓库的 fork，在其基础上：
  - 以 Start_Offline.exe（含源代码 start_offline.c）与 launcher.ini 取代原版的
    Play_Offline.exe 和 Play_Offline.cmd；
  - 新增 Close_Offline.cmd；
  - 启动前自动备份存档；
  - 修改离线兼容层：存档改为先写临时文件再替换（避免写到一半损坏）、
    更严格的存档路径检查、退出阶段的追踪日志；
  - mhws_offline 里的 exe/dll 均由本仓库 source\ 用 build_all.cmd 编译。
- 原版启动器 Play_Offline.exe / Play_Offline.cmd 请到原仓库获取。
- 离线兼容层的功能与版权归原作者所有，请到原仓库关注更新。
