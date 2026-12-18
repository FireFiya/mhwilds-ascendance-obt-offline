Monster Hunter Wilds: Ascendance OBT 离线启动包
================================================

一、使用方法
1. 把本压缩包里的所有内容解压到 demo 根目录。
   解压后，demo 根目录应该同时有：
     MonsterHunterWilds.exe
     Play_Offline.exe
     Play_Offline.cmd
     mhws_offline\
   其中 Play_Offline.exe / Play_Offline.cmd 必须和 MonsterHunterWilds.exe 在同一级目录。
2. 先完全退出正在运行的游戏，然后双击 Play_Offline.exe（推荐），也可以双击 Play_Offline.cmd。
3. 等待约 40 秒进入标题画面，选择“开始游戏”，再选择“单人在线”。
4. 如果出错，请保留并发送 mhws_offline\steam_shim_calls.log。

二、Steam 与手柄
1. 启动器会自动给游戏传入游戏自带的切换参数：
     /HID/UseISteamInput:False
   游戏会跳过 SteamInput006，直接使用本地/系统手柄输入（XInput/DirectInput/HID）。
   因此不需要启用或配置 Steam Input，也不需要把游戏伪装成已发行状态。
2. 可以把 Play_Offline.exe 添加到 Steam 作为“非 Steam 游戏”后启动，方便在大屏模式或手柄菜单中打开。
3. 不要直接启动 Steam 库里的原测试条目；测试期结束后 Steam 可能以“游戏尚未发行”为由拦截。
4. REFramework / 模组加载器：本 MOD 本身不需要 dinput8.dll，但可以与 REFramework 共存。
   请使用适配本 OBT Demo 的官方 REFramework 版本（推荐 Nightly 01471 或更新版本）的 dinput8.dll，
   放到 demo 根目录（与 MonsterHunterWilds.exe 同级），再通过 Play_Offline.exe 启动。
   进入游戏后按 Insert 打开或关闭 REFramework 菜单。
   不要使用其他游戏或早期版本的 dinput8.dll，旧版可能导致无响应或崩溃；
   如果之前装过旧版 REFramework，建议先删除 demo 根目录下的 _storage_ 缓存和旧日志。
   本发布包不包含 dinput8.dll，需要自行下载对应的 REFramework。
5. 手柄插入后应能被游戏直接识别；如果仍无反应，可先检查 Windows 是否识别到该控制器，
   再查看 mhws_offline\steam_shim_calls.log 启动阶段是否出现：
     INJECT game_args=/HID/UseISteamInput:False
     NATIVE INPUT mode active; real SteamInput bridge disabled
   若日志里没有这两行，说明启动器没有正确更新或被旧压缩包覆盖。

三、这个包是什么
- 这是一个进程内离线兼容层，运行方式类似 MOD：只需要解压到游戏目录，
  不需要启动本地服务器，不需要 Python，不需要修改 hosts，也不需要安装证书。
- 包内不包含、也不会替换原版 steam_api64.dll；请保持 demo 目录里的
  steam_api64.dll 为原版文件。
- 所有登录、大厅、通知 WebSocket 等响应都由 mhws_steam_shim.dll 在本机进程内处理。
- 游戏账号、存档和网络仍由离线兼容层接管；手柄使用游戏自身的本地输入路径。
- 当前只适合单人离线研究使用，不具备真实联机功能。

四、存档位置
- 启动包会自动识别 Steam 安装位置和当前 Steam 账号，存档写入该账号自己的：
    <Steam>\userdata\<账号ID>\3065170\remote\win64_save
- 如果本机找不到可用的 Steam userdata / 账号目录（例如完全脱离 Steam 运行），
  则回退到游戏目录下的：
    mhws_offline_save\3065170\remote\win64_save

五、文件说明
Play_Offline.exe                 根目录图形启动器（推荐；也可添加到 Steam 非 Steam 游戏）
Play_Offline.cmd                 根目录命令行启动器（备用）
mhws_offline\inject_launcher.exe 进程启动与内存兼容层加载器（传入本地手柄参数）
mhws_offline\mhws_steam_shim.dll 离线兼容层（Steam、存档、网络响应、假 WebSocket）
mhws_offline\assets\             离线回放所需的少量本地响应资源
mhws_offline\steam_shim_calls.log 运行日志（首次运行后生成）

六、卸载
删除 demo 根目录下的 Play_Offline.exe、Play_Offline.cmd 和 mhws_offline 文件夹即可。
存档位于上面的 userdata 目录，不会因为删除启动包而丢失。
