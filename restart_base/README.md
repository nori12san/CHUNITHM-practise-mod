[Uploading README.md…]()
# CHUNITHM 局内快速重启 mod（chusan_restart）

本mod由deepseekharness制作
供那些下载的chunithm hdd内不包含duolinguo.dll文件的用户进行使用（如果你有也可以装，防止你重启时误触1号键进入自检，但是速度肯定没有duolinguo快）
如果你有这个文件，请按数字键2进行快速重启（这谁能自己摸索出来我给他一次，我打了三个月都不知道我服了）
由于我没有“没有duolinguo.dll的hdd”，因此教程内关于start.bat的修改可能不同

在歌曲进行中按数字键0（默认热键），立即放弃当前这局的结算流程，让游戏回到这一track刚开始时的状态

本人不会代码，用大d老师搓一个本质上是自用的，但是和群友交流的时候才知道按2能重启，气死我了
所以有bug我也不修（能跑就行）

## 当前状态

- 仅在chunithm mate版本中进行过测试，并没有在xversex，mate plus版本中测试过
- 已构建：`chusan_restart.dll`（32 位 PE，machine `0x014C`）。
- 已通过 mock 目标测试：无热键时不触发、模拟热键按下后进入 PartyWait、随后进入
  Load、无待处理重启时仍调用原函数。
- 默认热键改为 0（`0x30`）

## 文件

| 文件 | 说明 |
| --- | --- |
| `chusan_restart.dll` | 注入 `chusanApp.exe` 的 32 位 DLL |
| `chusan_restart.ini` | 热键配置 |
| `src/chusan_restart.c` | mod 源码 |
| `build.bat` | 构建 DLL 的脚本（需要 Zig） |
| `tests/` | mock 游戏函数与单元测试 |
| `LICENSE`、`licenses/` | 本项目的 Apache-2.0 许可与第三方许可 |
| `THIRD_PARTY_NOTICES.md` | AppleChu / MinHook 署名 |

## 安装教程

> 安装前请先备份 `start.bat`。

1. 把 `chusan_restart.dll` 和 `chusan_restart.ini` 复制到 `D:\CHUNITHM\bin\`。
2. 编辑 `CHUNITHM\bin\start.bat`，找到以下内容

rem check if duolinguo.dll exists

if exist "duolinguo.dll" (

   echo Found duolinguo.dll, injecting...
    
   inject_x86.exe -d -k chusanhook.dll -k duolinguo.dll chusanApp.exe
    
) else (

   rem echo duolinguo.dll not found. Proceeding without it...
    
   inject_x86.exe -d -k chusanhook.dll chusanApp.exe
    
)

   在两处-k chusanhook.dll chusanApp.exe后添加“ -k chusan_restart.dll chusanApp.exe”（去掉引号，包括空格）
   
4. 运行 `start.bat`。
5. 检查 `D:\CHUNITHM\bin\chusan_restart.log`。出现这行文字表示安装成功：ready: quick restart is active
  

## 如何使用

- 默认热键是**主键盘 0**（VK `0x30`）。在歌曲进行中按一次即可。
- 仅当游戏处于进行中（PLAY 状态）时会响应；在菜单、结算等状态按下不会做任何事。
- 热键使用按下边沿（按住不放不会连续触发），与 AppleChu 的 `RestartSong` 一致。

## 配置热键
找到`chusan_restart.ini`：
[restart]
hotkey=0x30

- `hotkey` 是 Windows 虚拟键码，可用十进制或 `0x` 开头的十六进制。
- 默认 `0x30` 对应主键盘 0；提供的 `segatools.ini` 默认配置未绑定该键。
- 不要使用 1/2/3（`0x31`/`0x32`/`0x33`）：当前 `segatools.ini` 的 `[io3]` 用它们
  绑定 test/service/coin。
- 如果启用了 `segatools.ini` 中默认被注释的 `[ir]` 接收器绑定（`0x34`..`0x39`）
  或 `[slider]` 绑定，请确认自定义热键不与这些已启用键冲突。
- ini 的读取位置是 DLL 所在目录。

## 工作原理

逻辑移植自 AppleChu 的 `RestartSong`（Apache-2.0），并用 MinHook 在 32 位游戏里
安装两个内联 hook：

- `PlayMusic update`（CHUNITHM MATE 2.50.0 的 RVA `0x9D42D0`，VA `0xDD42D0`）
- `PartyWait update`（CHUNITHM MATE 2.50.0 的 RVA `0x9D3BD0`，VA `0xDD3BD0`）

状态对象中：

- `state+0x10`：当前状态；`0` = Load，`15` = PLAY，`16` = PartyWait。
- `state+0x14`：pending 状态（小于 0 表示无待处理值）。

流程：

1. 在 PLAY 状态调用原函数后，若热键刚按下且 `pending < 0`，把 `pending` 写为 16。
2. 进入 PartyWait 状态前，若 `pending` 是 16，则把 `pending` 写为 0，并跳过
   PartyWait 的原始更新函数（不进入这首歌的结算/结束流程）。
3. 游戏重新加载当前歌曲，即回到这局开始时的状态。

游戏版本变化时，优先依赖签名扫描；扫描失败时才会尝试已知 RVA，并且仍会校验
签名。已知 RVA 回退表来自 AppleChu，包含 `0x9D42D0`/`0x9F5200` 和
`0x9D3BD0`/`0x9F4AA0`。

## 构建与测试

需要 Zig 0.15.2（只用于编译，运行时不需要）：

```bat
set "ZIG=...\zig.exe"
chunithm_restart\build.bat
```

测试：

```bat
chunithm_restart\tests\build_test.bat
chunithm_restart\tests\run_test.bat
```

`build_test.bat` 会构建一个带 `CHUSAN_RESTART_TEST` 的测试版 DLL，它提供一个
模拟热键状态的导出函数，因为无交互桌面环境下 `keybd_event` 不会被
`GetAsyncKeyState` 看到。正式版 `chusan_restart.dll` 不包含该测试导出，仍然用
真实的 `GetAsyncKeyState` 检测按键。

## 卸载

1. 从 `D:\CHUNITHM\bin\start.bat` 的两处 `inject_x86.exe` 命令中删除
   `-k chusan_restart.dll`。
2. 删除 `D:\CHUNITHM\bin\chusan_restart.dll`、`chusan_restart.ini` 和
   `chusan_restart.log`。
3. 或者从备份恢复 `start.bat`。

## 已知限制与注意事项

- 只支持 32 位 `chusanApp.exe`，面向 CHUNITHM MATE 2.50.0。
- 首次使用请用确认，并查看 `chusan_restart.log`。
- 如果在歌曲进行中触发后游戏出现异常，先删除 DLL 的注入参数，恢复原来的
  `start.bat`。
- 本 mod 不修改游戏数据文件，也不联网；它只在游戏进程内存中安装两个 hook 并
  维护一个热键状态。
- `duolinguo.dll` 的“快速重启”相关 hook 目标为 VA `0xDD1500`，与本 mod
  的两个目标不同，二者可以共存（已做静态地址对比，未做实际联机/对战测试）。

## 许可

- 本项目的状态机逻辑移植自 AppleChu，按 Apache License 2.0 提供，详见 `LICENSE`
  和 `THIRD_PARTY_NOTICES.md`。
- MinHook 按 BSD 2-Clause 使用，详见 `licenses/MinHook-LICENSE.txt`。

## 声明

本项目是非官方 mod，与 SEGA、CHUNITHM 的版权所有者或运营方无关。本仓库不包含
游戏本体、游戏数据或在线服务。使用前请自行确认符合所在地法律和游戏的用户协议，
使用本 mod 的风险由使用者自行承担。
