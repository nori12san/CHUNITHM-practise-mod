# Third-party notices

## AppleChu

The restart state-machine logic in `src/chusan_restart.c` (the `PlayMusic update`
and `PartyWait update` patterns, the `0x10` current-state / `0x14` pending-state
offsets, and the state transitions) is ported from the `RestartSong` feature of
AppleChu:

- Project: https://github.com/MuNET-OSS/AppleChu
- Source: `packages/applechu/src/gameplay/restart_song.rs`
- License: Apache License 2.0

The full license text is in `licenses/AppleChu-LICENSE.txt`.

## MinHook

Inline hooking is provided by MinHook 1.3.3:

- Project: https://github.com/TsudaKageyu/minhook
- License: BSD 2-Clause

The full license text is in `licenses/MinHook-LICENSE.txt`.
