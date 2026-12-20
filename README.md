# CHUNITHM 局内练习模式 mod（chusan_practice）

在 `chusanApp.exe`（CHUNITHM MATE 2.50.0，32 位，segatools 环境）中注入的 DLL，为游戏加入局内练习模式：可调倍速、段落选区、鼠标 UI、快速重开、退出结算。

本mod由deepseekharness制作



用于在局内实际练习谱面，搭配慢速播放等功能

本mod仅在CHUNITHM MATE版本上进行测试，其他版本并未进行过测试，在其他版本使用时可能会出现bug

段落重开时谱面会直接跳到段落选择点前 2 秒的缓冲位置，同时note会闪现（没有做出类似astrodx谱面流动的效果，工程量可能比这一整个mod花的时间还多）；选择点之前的音符在 2 秒预卷中可能被判 MISS。

音频 seek 基于 CRI AtomEx 起音偏移，精度约毫秒级，实机可能有轻微偏差。

`assets/` 中的 PNG 为占位素材，当前构建不加载；界面为纯色绘制 + 系统字体（Microsoft YaHei）。

由于中二节奏的谱面流速和bpm相关，没办法像maimaidx那样即使降速也保持谱面流速不变

使用该mod前，请在设置内将"根据分数评级强制结束"（游戏设定往左按两个）设定为OFF，避免bug发生

> 非官方 mod，仅用于个人练习/研究。请使用自己合法拥有的游戏与账号，与 SEGA / CHUNITHM 官方无关。


## 功能介绍

| 功能 | 说明 |
| --- | --- |
| 数字键 4 | 进入练习模式 |
| 数字键 5 | 快速重开：从滑块选区范围内进行重开 |
| 数字键 6 | 退出练习模式，具备防speed hack本局以 0 分进入结算 |
| 鼠标 | 拖动倍速滑块（提供0.50x–1.50x之间的倍速变化）、段落 A/B 双滑块、快速重开 / 退出按钮 |
| 倍速 | 音频频率比 + 谱面时钟同步缩放（0.5x–1.5x） |
| 段落 | A 点开始（音频 seek + 2 秒预卷），播到 B 点结束；B=100% 时播放完整曲目 |
| 总时长 | 解析谱面 `.c2s` 的 `T_FINAL_MSEC`，显示 `mm:ss` |

## 如何安装

1. 将 `chusan_practice.dll` 与 `chusan_practice.ini` 复制到游戏 `bin` 目录（默认 `D:\CHUNITHM\bin\`）。
2. 在 `start.bat` 中所有 `inject_x86.exe ... chusanApp.exe` 行、`chusanApp.exe` 之前加入 `-k chusan_practice.dll`，参考如下：

```
   rem check if duolinguo.dll exists
   
if exist "duolinguo.dll" (

    echo Found duolinguo.dll, injecting...
    
    inject_x86.exe -d -k chusanhook.dll -k duolinguo.dll -k chusan_practice.dll chusanApp.exe
    
) else (

    rem echo duolinguo.dll not found. Proceeding without it...
    
    inject_x86.exe -d -k chusanhook.dll -k chusan_practice.dll chusanApp.exe
    
)
```

4. 运行 `start.bat` 进入游戏，进歌后按热键 4。

也可以在本目录运行（会复制文件并自动修补 `start.bat`，备份为 `start.bat.bak`）：

```powershell
pwsh -File install.ps1 -GameBin "D:\CHUNITHM\bin"
```

安装脚本参数：`-GameBin <路径>` 指定 bin 目录；`-NoEditStartBat` 只复制文件、不改 `start.bat`。

## 如何使用

- 按 `4`：进入练习模式（渐入动画 + 面板，谱面冻结、静音）。再按 `4` 恢复（取消冻结/静音）。
- 按 `5`：从 A 点快速重开（A 前 2 秒预卷）。重开后 UI 隐藏，播到片段末尾或再按 `4` 显示。
- 按 `6`：退出练习（渐出动画 → 0 分结算 → 回选歌）。
- 鼠标：拖动倍速滑块 / 段落 A、B 滑块，点击“快速重开”“退出练习”按钮。UI 以 1280×720 虚拟坐标绘制，按窗口大小等比缩放。
- 日志：`bin\chusan_practice.log`（UTF-8）。

## 文件

| 路径 | 说明 |
| --- | --- |
| `src/chusan_practice.c` | 全部 mod 源码（MinHook + D3D9 overlay） |
| `chusan_practice.dll` | 预编译 32 位 DLL（与源码一致，见下） |
| `chusan_practice.ini` | 配置（热键、淡入淡出时长、默认倍速/段落） |
| `build.bat` | 构建脚本（需要 Zig） |
| `install.ps1` | 一键安装到游戏目录并修补 `start.bat` |
| `assets/` | 占位素材（当前版本 UI 为纯色绘制，不加载图片） |
| `restart_base/` | 参考的 `chusan_restart` 实现与 vendored MinHook 源码、许可证 |
| `THIRD_PARTY_NOTICES.md` | 第三方许可说明 |

预编译 DLL 信息：58880 字节，SHA256 `AD224A0A32F6C22409504EF0C56C9B593DFA060B05A5210904D293625964CFCC`。

## 配置（chusan_practice.ini）

```ini
[practice]
enter=0x34        ; 进入/恢复练习模式的热键（虚拟键码，0x34 = 4）
restart=0x35      ; 快速重开（0x35 = 5）
exit=0x36         ; 退出练习（0x36 = 6）
fade_ms=600       ; 渐入/渐出动画时长（毫秒）
speed=1.0         ; 默认倍速（0.5–1.5）
section_a=0.0     ; 默认片段起点（0–1）
section_b=1.0     ; 默认片段终点（0–1）
probe=1           ; 1 = 写诊断探测日志，0 = 只写常规日志
```

热键采用单键虚拟键码（排除已占用的 1/2/3/0）；如需改用其它键可直接修改上面的值。

## 构建

需要 [Zig](https://ziglang.org/) 0.15：

```bat
set "ZIG=C:\path\to\zig.exe"
build.bat
```

`build.bat` 用 `zig cc -target x86-windows-gnu -O2 -s -shared` 编译 `src\chusan_practice.c` 与 `restart_base\vendor\minhook`，输出 `chusan_practice.dll`（需 32 位工具链，交叉编译目标已固定为 x86）。



## 开发说明（MATE 2.50.0，基址 0x400000）
  
- 游戏状态：`self+0x10` 当前状态、`self+0x14` 待切换状态；练习涉及 `0`（LOAD）、`15`（PLAY）、`16`（PARTY_WAIT）、`17`（PARTY_END）、`18`（PlayFinish）、`19`（PlayAfter）。
- 音乐对象：`music+0x54C` 音频句柄、`music+0x84` 谱面时间基准（float 毫秒）、`music+0x134` 目标帧时钟、`music+0x13c` 显示帧时钟、`music+0x140` 上帧时钟、`music+0x144` 滚动累积、`music+0x511` PlayFinish 快进标志。
- 谱面时钟更新 `0xDD7720`（`(music+0x84 + elapsed) * 0.06`，后接平滑与滚动增量）；每帧音乐更新 `0xDDA6F0`；状态初始化 `0xDD2FF0`；PlayMusic start `0xDD1500`。
- 音符场滚动对象全局 `0x1CB96CC`（`0xB442C0` 每帧滚动更新，由 `0x45A7DB` 跳板调用）；音符场判定管理器 `0x1CB9F4C`（更新 `0xC521C0`，经 `0x4286B4` 跳板）；音符设置对象 `0x1CB9F50`；平滑/节奏标志 `0x1CAE948`。
- 音频：Sound 包装由 `0xA9BCF0` 查表（槽基址 `0x1CB73A4 + handle * 0x80`），`Sound vtable = 0x19A5BB0`；**`Sound+0x54/0x58` 是音量 setter/getter（`0x125A100` / `0x1259830`），不是倍速**；`Sound::Play = 0x12599E0`。倍速通过 CRI AtomEx 播放器频率比实现：`0x131F167(player, float)` 设频率比、`0x131F290` 设上限、`0x131EEFB` 重置、`0x1321198` 为 state10 起音更新；`0x1320AED` 每帧回调里做 VirtualQuery，**不可 hook 或高频调用**（会撕裂音频）。
- 退出结算：置 `music+0x511 = 1`，把 `music+0x68` 分数对象（`0x1CB969C` 链路）的各判定计数清零，由 `0xDDA390` 走正常 0 分结算回选歌。
- 时长解析：读取 `bin\option\A001\music\musicXXXX\XXXX_0N.c2s` 中的 `T_FINAL_MSEC`。

## 第三方组件与声明

见 `THIRD_PARTY_NOTICES.md`。本仓库未包含项目自身的 LICENSE 文件；如需开源请自行添加。

## 致谢

- 参考实现：[AppleChu](https://github.com/MuNET-OSS/AppleChu) 的 RestartSong 状态机逻辑。
- 内联 Hook：[MinHook](https://github.com/TsudaKageyu/minhook)。
