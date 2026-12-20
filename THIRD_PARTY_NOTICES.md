# Third-Party Notices

本项目的部分代码与工具来自以下第三方项目，其许可证随附于 `restart_base/licenses/`。

## MinHook

内联 Hook 由 MinHook 1.3.3 提供：

- Project: https://github.com/TsudaKageyu/minhook
- License: BSD 2-Clause
- 完整许可证文本：`restart_base/licenses/MinHook-LICENSE.txt`

## AppleChu

`src/chusan_practice.c` 中的快速重开状态机逻辑（PlayMusic update / PartyWait update 模式、`0x10` 当前状态 / `0x14` 待切换状态偏移与状态转换）参考/移植自 AppleChu 的 RestartSong 功能：

- Project: https://github.com/MuNET-OSS/AppleChu
- Source: `packages/applechu/src/gameplay/restart_song.rs`
- License: Apache License 2.0
- 完整许可证文本：`restart_base/licenses/AppleChu-LICENSE.txt`

`restart_base/` 目录为其参考源码快照，遵循其自带的 LICENSE 与 THIRD_PARTY_NOTICES。

## 字体与商标

- 界面字体使用 Windows 系统自带的 Microsoft YaHei，不随本项目分发。
- CHUNITHM 及相关名称、素材为 SEGA 的商标与版权财产；本项目是不相关的非官方 mod，不包含任何游戏本体文件或音乐素材。
