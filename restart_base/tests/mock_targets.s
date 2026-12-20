/* Mock CHUNITHM "PlayMusic update" and "PartyWait update" functions used to
 * test the hooks without launching the game.
 *
 * The first bytes of each function deliberately match the same signatures
 * that chusan_restart.c scans for.  The functions do no real work except
 * bumping _dummy_calls once per call through the signature's call sites.
 */

.intel_syntax noprefix
.text

.globl _dummy_stub
_dummy_stub:
    inc DWORD PTR [_dummy_calls]
    ret 4

.globl _fake_play_update
_fake_play_update:
    # Emit the exact instruction encodings the game uses. GNU as would encode
    # `mov esi, ecx` as 89 CE instead of the pattern's 8B F1.
    .byte 0x53, 0x56, 0x57, 0x6a, 0x01, 0x8b, 0xf1
    call _dummy_stub
    .byte 0x6a, 0x00, 0x8b, 0xce
    call _dummy_stub
    .byte 0x8b, 0x1d
    .long _dummy_global
    .byte 0x8b, 0xcb
    pop edi
    pop esi
    pop ebx
    xor eax, eax
    ret

.globl _fake_party_wait_update
_fake_party_wait_update:
    .byte 0x83, 0xec, 0x08, 0x53, 0x56, 0x57, 0x6a, 0x01, 0x8b, 0xf1
    call _dummy_stub
    .byte 0x6a, 0x01, 0x8b, 0xce
    add esp, 4          # discard the mock's placeholder push
    pop edi
    pop esi
    pop ebx
    add esp, 8
    xor eax, eax
    ret

.data
.align 4
.globl _dummy_global
_dummy_global:
    .long 0
