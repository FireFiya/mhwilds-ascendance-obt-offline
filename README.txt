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
4. 如果出错，请保留并发送 mhws_offline\launcher.log 和 mhws_offline\steam_shim_calls.log。

二、用 Steam 启动（可使用 Steam 手柄配置）
1. 在 Steam 库中点击“添加游戏” -> “添加非 Steam 游戏”。
2. 点击“浏览”，选择 demo 根目录里的 Start_Offline.exe，然后添加。
3. 从 Steam 库启动这个“Start_Offline”条目。
4. 启动后 Start_Offline.exe 会保持后台等待，直到游戏退出，以维持 Steam 对该游戏会话的识别。
5. 在该非 Steam 游戏的控制器设置里即可配置 Steam Input 手柄方案。
   如果 Steam 没有识别到手柄，请确认是从 Steam 启动 Start_Offline.exe，而不是从桌面单独启动。

三、Start_Offline.exe 做了什么
- 调用 mhws_offline\inject_launcher.exe 启动游戏，并在后台等待到游戏退出（支持 Steam 手柄）。
- 一切正常时不会弹出任何提示，只在以下情况提示：
  - 启动前发现上次的 MonsterHunterWilds.exe 还在后台运行：询问是否强制关闭后再启动（默认“否”）。
  - 游戏进程没有启动，或 5 分钟内没有出现游戏窗口。
  - 游戏窗口关闭后，进程超过 30 秒仍未结束：提示可能卡住了（只提示，不会自动关闭游戏）。
  - 游戏异常结束（崩溃）：显示结束代码。
- 游戏结束后会检查本次是否有写入存档，结果记录在日志中。
- 所有过程都记录在 mhws_offline\launcher.log。
- 提示前等待的秒数可以在 mhws_offline\launcher.ini 里修改（LingerSeconds，默认 30）。
- 源代码为根目录的 start_offline.c，可自行检查或重新编译。

四、这个包是什么
- 这是一个进程内离线兼容层，运行方式类似 MOD：只需要解压到游戏目录，
  不需要启动本地服务器，不需要 Python，不需要修改 hosts，也不需要安装证书。
- 包内不包含、也不会替换原版 steam_api64.dll；请保持 demo 目录里的
  steam_api64.dll 为原版文件。
- 所有登录、大厅、通知 WebSocket 等响应都由 mhws_steam_shim.dll 在本机进程内处理。
- 当前只适合单人离线研究使用，不具备真实联机功能。

五、存档位置
- 启动包会自动识别 Steam 安装位置和当前 Steam 账号，存档写入该账号自己的：
    <Steam>\userdata\<账号ID>\3065170\remote\win64_save
- 如果本机找不到可用的 Steam userdata / 账号目录（例如完全脱离 Steam 运行），
  则回退到游戏目录下的：
    mhws_offline_save\3065170\remote\win64_save
- 建议第一次使用前先把上面的 3065170 文件夹复制一份备份。

六、文件说明
Start_Offline.exe                根目录启动器（也可添加到 Steam 非 Steam 游戏）
start_offline.c                  Start_Offline.exe 的源代码
Close_Offline.cmd                强制关闭残留的游戏进程（未存档的进度会丢失）
mhws_offline\inject_launcher.exe 进程启动与内存兼容层加载器
mhws_offline\mhws_steam_shim.dll 离线兼容层（Steam、存档、网络响应、假 WebSocket）
mhws_offline\assets\             离线回放所需的少量本地响应资源
mhws_offline\launcher.ini        Start_Offline.exe 的设置
mhws_offline\launcher.log        Start_Offline.exe 的运行日志（首次运行后生成）
mhws_offline\steam_shim_calls.log 运行日志（首次运行后生成）

七、卸载
删除 demo 根目录下的 Start_Offline.exe、start_offline.c、Close_Offline.cmd 和 mhws_offline 文件夹即可。
存档位于上面的 userdata 目录，不会因为删除启动包而丢失。

八、原作者与修改说明
- 离线兼容层（mhws_offline\inject_launcher.exe、mhws_offline\mhws_steam_shim.dll、
  mhws_offline\assets\）及原版说明均出自原作者 Coomfu：
    https://github.com/Coomfu/mhwilds-ascendance-obt-offline
- 本仓库是上述仓库的 fork，在其基础上：
  - 以 Start_Offline.exe（含源代码 start_offline.c）与 launcher.ini 取代原版的
    Play_Offline.exe 和 Play_Offline.cmd；
  - 新增 Close_Offline.cmd。
- 原版启动器 Play_Offline.exe / Play_Offline.cmd 请到原仓库获取。
- 离线兼容层的功能与版权归原作者所有，请到原仓库关注更新。
