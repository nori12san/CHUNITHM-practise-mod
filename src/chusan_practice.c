/*
 * chusan_practice.c - in-game practice mode mod for CHUNITHM NEW/MATE.
 *
 * A standalone 32-bit DLL injected into chusanApp.exe in addition to
 * chusanhook.dll. It provides:
 *   - hotkey 4 (0x34): enter practice mode (fade-in, show mouse-driven UI)
 *   - hotkey 5 (0x35): quick restart (replay from section-A, falls back to
 *                       full song reload while the section-seek path is being
 *                       reverse-engineered)
 *   - hotkey 6 (0x36): exit practice mode + quit the current game straight to
 *                       the result flow (which returns to song select)
 *   - a D3D9 overlay: speed slider (0.5x..1.5x), dual A/B section slider,
 *     "quick restart" and "exit" buttons, and fade-in/out animation.
 *
 * The state-machine plumbing (hooking PlayMusic update + PartyWait update and
 * forcing Load/PartyWait states) is ported from chusan_restart / AppleChu's
 * RestartSong feature (Apache-2.0). See THIRD_PARTY_NOTICES.md.
 *
 * MinHook (BSD-2-Clause) is used for all inline hooks.
 *
 * KNOWN-UNFINISHED (needs a live probe against chusanApp.exe 2.50.0):
 *   - audio playback speed (整体倍速) and section seek both require the CRI
 *     ADX2 (criAtom) player handle that lives inside the audio object at
 *     music_state+0x68. Static analysis found the object but not the exact
 *     criAtomExPlayer_SetFrequencyRatio / Seek entry points. A probe mode
 *     (ini: [practice] probe=1) hex-dumps the music + audio objects on first
 *     entry so those addresses can be finalized. The call sites are isolated
 *     in apply_speed() and seek_to() below.
 */

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d9.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "MinHook.h"

#define INI_FILE_NAME  "chusan_practice.ini"
#define LOG_FILE_NAME  "chusan_practice.log"

/* ------------------------------------------------------------------------- */
/* Game state offsets (confirmed for CHUNITHM MATE 2.50.0)                   */
/* ------------------------------------------------------------------------- */
#define CURRENT_STATE_OFFSET  0x10
#define PENDING_STATE_OFFSET  0x14
#define LOAD_STATE            0
#define PLAY_STATE            15
#define PARTY_WAIT_STATE      16
#define PARTY_END_STATE       17

/* Sound handle slots (music object fields verified by disassembly). */
#define SOUND_HANDLE_OFFSET   0x54C

/* Music object fields found by static disassembly of 0xDD42D0 / 0xDD3BD0. */
#define AUDIO_OBJ_OFFSET      0x68  /* audio/CRI object pointer */
#define DURATION_OFFSET       0x88  /* 64-bit song end time */
#define CURTIME_OFFSET        0x548 /* 64-bit current time */

/* Default hotkeys: 4/5/6 (0x34..0x36). Keys 1/2/3 are taken by segatools'
 * test/service/coin; 0 (0x30) is chusan_restart's default and is left free. */
#define DEFAULT_HOTKEY_ENTER   0x34
#define DEFAULT_HOTKEY_RESTART 0x35
#define DEFAULT_HOTKEY_EXIT    0x36

#define SPEED_MIN 0.5f
#define SPEED_MAX 1.5f
#define FADE_MS_DEFAULT 600

/* ------------------------------------------------------------------------- */
/* Signature patterns (identical to chusan_restart; verified 2.50.0)         */
/* ------------------------------------------------------------------------- */
static const uint8_t PLAY_UPDATE_PATTERN[] = {
    0x53, 0x56, 0x57, 0x6A, 0x01, 0x8B, 0xF1, 0xE8, 0, 0, 0, 0, 0x6A, 0x00, 0x8B, 0xCE, 0xE8, 0, 0, 0, 0,
    0x8B, 0x1D, 0, 0, 0, 0, 0x8B, 0xCB
};
static const char PLAY_UPDATE_MASK[] = "xxxxxxxx????xxxxx????xx????xx";

static const uint8_t PLAY_UPDATE_255_PATTERN[] = {
    0x53, 0x55, 0x56, 0x57, 0x6A, 0x01, 0x8B, 0xF1, 0xE8, 0, 0, 0, 0, 0x6A, 0x00, 0x8B, 0xCE, 0xE8, 0, 0, 0, 0,
    0x8B, 0x2D, 0, 0, 0, 0, 0x8B, 0xCD
};
static const char PLAY_UPDATE_255_MASK[] = "xxxxxxxxx????xxxxx????xx????xx";

static const uint8_t PARTY_WAIT_UPDATE_PATTERN[] = {
    0x83, 0xEC, 0x08, 0x53, 0x56, 0x57, 0x6A, 0x01, 0x8B, 0xF1, 0xE8, 0, 0, 0, 0, 0x6A, 0x01, 0x8B, 0xCE
};
static const char PARTY_WAIT_UPDATE_MASK[] = "xxxxxxxxxxx????xxxx";

static const uint32_t KNOWN_PLAY_UPDATE_RVAS[]      = { 0x9D42D0, 0x9F5200 };
static const uint32_t KNOWN_PARTY_WAIT_UPDATE_RVAS[] = { 0x9D3BD0, 0x9F4AA0 };

typedef struct { const uint8_t *bytes; const char *mask; size_t length; } Signature;

/* ------------------------------------------------------------------------- */
/* D3D9 / D3DX opaque types and function pointers (loaded at runtime)        */
/* ------------------------------------------------------------------------- */
struct ID3DXFont;
struct ID3DXSprite;
typedef struct ID3DXFont  ID3DXFont;
typedef struct ID3DXSprite ID3DXSprite;

typedef IDirect3D9* (WINAPI *Direct3DCreate9_t)(UINT sdk_version);
typedef HRESULT (STDMETHODCALLTYPE *CreateDevice_t)(
    IDirect3D9 *self, UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
    DWORD BehaviorFlags, D3DPRESENT_PARAMETERS *pp, IDirect3DDevice9 **out);
typedef HRESULT (STDMETHODCALLTYPE *Reset_t)(IDirect3DDevice9 *self, D3DPRESENT_PARAMETERS *pp);
typedef HRESULT (STDMETHODCALLTYPE *EndScene_t)(IDirect3DDevice9 *self);
typedef void (__cdecl *cgD3D9SetDevice_t)(IDirect3DDevice9 *device);

/* Game-side functions used for speed / duration / exit. */
typedef void (__thiscall *music_finish_fn_t)(void *self, int flag);
typedef void (__thiscall *music_play_start_fn_t)(void *self);
typedef void *(__cdecl *sound_lookup_fn_t)(uint32_t *handle_ptr);
typedef int64_t (__thiscall *sound_length_fn_t)(void *self);
typedef unsigned char (__thiscall *sound_posrate_fn_t)(void *self, void *out64, void *out32);
typedef unsigned char (__thiscall *sound_two64_fn_t)(void *self, void *out1, void *out2);
typedef void (__thiscall *sound_setrate_fn_t)(void *self, float rate);
typedef float (__thiscall *sound_getrate_fn_t)(void *self);
typedef void *(__thiscall *drv_lookup_fn_t)(void *self, uint32_t handle);
typedef int (__thiscall *stopwatch_elapsed_fn_t)(void *self);
typedef void (__cdecl *player_set_start_time_fn_t)(void *player, uint32_t lo_ms, uint32_t hi_ms);
typedef uint64_t (__cdecl *fmt_convert_fn_t)(void *fmt, uint32_t lo, uint32_t hi);
typedef int32_t (__cdecl *stream_seek_fn_t)(void *stream, uint32_t pos);
typedef void (__cdecl *player_update_fn_t)(void *player);
typedef void (__thiscall *sound_play_fn_t)(void *self);
typedef HANDLE (WINAPI *CreateFileA_t)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES,
                                       DWORD, DWORD, HANDLE);
typedef HANDLE (WINAPI *CreateFileW_t)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES,
                                       DWORD, DWORD, HANDLE);

/* D3DX (from d3dx9_43.dll, already loaded by the game). */
typedef HRESULT (WINAPI *D3DXCreateFontA_t)(
    IDirect3DDevice9 *dev, INT height, UINT width, UINT weight, UINT mip,
    BOOL italic, DWORD charset, DWORD outprec, DWORD quality, DWORD pitchfam,
    LPCSTR face, ID3DXFont **out);
typedef HRESULT (WINAPI *D3DXCreateTextureFromFileA_t)(
    IDirect3DDevice9 *dev, LPCSTR file, IDirect3DTexture9 **out);
typedef INT (STDMETHODCALLTYPE *DrawTextW_t)(
    ID3DXFont *font, ID3DXSprite *sprite, LPCWSTR text, INT count, RECT *rect,
    DWORD format, D3DCOLOR color);

/* ID3DXFont vtable (d3dx9core.h): 0 QueryInterface, 1 AddRef, 2 Release,
 * 3 GetDevice, 4 GetDescA, 5 GetDescW, 6 GetTextMetricsA, 7 GetTextMetricsW,
 * 8 GetDC, 9 GetGlyphData, 10 PreloadCharacters, 11 PreloadGlyphs,
 * 12 PreloadTextA, 13 PreloadTextW, 14 DrawTextA, 15 DrawTextW,
 * 16 OnLostDevice, 17 OnResetDevice. */
#define ID3DXFONT_DRAWTEXTW_INDEX 15

/* ------------------------------------------------------------------------- */
/* Globals                                                                   */
/* ------------------------------------------------------------------------- */
typedef void *(__fastcall *update_fn_t)(void *self, void *edx);

static update_fn_t g_play_original = NULL;
static update_fn_t g_party_wait_original = NULL;

/* D3D9 chain */
static Direct3DCreate9_t    g_orig_Direct3DCreate9 = NULL;
static CreateDevice_t       g_orig_CreateDevice    = NULL;
static EndScene_t           g_orig_EndScene        = NULL;
static Reset_t              g_orig_Reset           = NULL;
static IDirect3DDevice9    *g_device               = NULL;
static cgD3D9SetDevice_t    g_orig_cgD3D9SetDevice = NULL;
static uintptr_t            g_game_base            = 0;

/* D3DX helpers */
static D3DXCreateFontA_t          g_D3DXCreateFontA          = NULL;
static D3DXCreateTextureFromFileA_t g_D3DXCreateTextureFromFileA = NULL;
static ID3DXFont                *g_font                     = NULL;
static IDirect3DTexture9        *g_tex_panel                = NULL;
static IDirect3DTexture9        *g_tex_track                = NULL;
static IDirect3DTexture9        *g_tex_fill                 = NULL;
static IDirect3DTexture9        *g_tex_thumb                = NULL;

/* UI / practice state */
static volatile LONG g_practice_active = 0;  /* 1 while practice mode is on */
static volatile LONG g_in_play         = 0;  /* 1 only while the game is actively in Play state (15) */
static volatile LONG g_exit_pending    = 0;  /* 1 = fade-out finished, quit now */
static volatile LONG g_restart_pending = 0;  /* 1 = quick restart requested   */
static volatile LONG g_fading_in      = 0;
static volatile LONG g_fading_out     = 0;
static DWORD g_fade_start_ms  = 0;
static DWORD g_fade_ms        = FADE_MS_DEFAULT;

static float  g_speed          = 1.0f;   /* 0.5 .. 1.5 */
static float  g_section_a      = 0.0f;   /* 0 .. 1     */
static float  g_section_b      = 1.0f;   /* 0 .. 1     */
static float  g_fade_alpha     = 0.0f;   /* 1 = fully black overlay */
static float  g_speed_applied  = -1.0f;
static uint32_t g_speed_handle = 0;
static int64_t  g_song_duration_ms = 0;
static DWORD    g_duration_last_try_ms = 0;
static uint32_t g_duration_handle = 0;

/* Chart timeline speed scaling: the chart clock is a real-time stopwatch at
 * music+0xAC (getter 0x101A7A0 -> elapsed ms), not the audio position. */
static stopwatch_elapsed_fn_t g_stopwatch_original = NULL;
static void *g_play_music = NULL;
static double g_chart_scaled_ms = 0.0;
static int g_chart_last_raw_ms = 0;
static int g_chart_clock_ready = 0;
static int g_chart_hook_calls = 0;
static volatile LONG g_section_end_hit = 0;   /* chart clock frozen at section B */
static volatile LONG g_chart_frozen = 0;      /* 1 = chart clock frozen (key 4 / pause) */
static volatile LONG g_result_note = 0;       /* show practice watermark on result */
static DWORD g_result_note_until = 0;

/* Section A quick restart (seek): target start time in ms for the next audio
 * Play and the chart base ([music+0x84]) to apply when Play state is entered. */
static volatile LONG g_audio_start_ms = -1;
static volatile LONG g_audio_seek_started = 0; /* engine start handler consumed the pending start time */
static volatile LONG g_chart_base_ms = 0;
static volatile LONG g_chart_base_pending = 0;
static sound_play_fn_t g_sound_play_original = NULL;
static int g_chart_zero_pending = 0;    /* next clock (re)init starts scaled at 0 */
static DWORD g_audio_pending_since = 0; /* timeout guard for seek sync freeze */

static int g_hotkey_enter   = DEFAULT_HOTKEY_ENTER;
static int g_hotkey_restart = DEFAULT_HOTKEY_RESTART;
static int g_hotkey_exit    = DEFAULT_HOTKEY_EXIT;
static int g_probe          = 0;

/* Mouse */
static POINT g_mouse          = { 0, 0 };
static LONG  g_mouse_down     = 0;
static LONG  g_was_mouse_down = 0;
static int   g_dragging_speed = 0;
static int   g_dragging_a     = 0;
static int   g_dragging_b     = 0;
static DWORD g_last_mouse_move_ms = 0;
static volatile long g_ui_visible = 0;

/* Resolution scaling. The UI is authored in a 1280x720 virtual space; the game
 * runs at 1920x1080 (or other), so drawing coordinates are scaled up and mouse
 * coordinates are scaled down. 1280x720 and 1920x1080 are both 16:9, but the
 * two axes are scaled independently so other aspect ratios still line up. */
#define UI_VIRTUAL_W 1280.0f
#define UI_VIRTUAL_H 720.0f
static float g_scale_x = 1.0f;
static float g_scale_y = 1.0f;
static HWND  g_hwnd    = NULL;

/* Logging */
static char g_log_path[MAX_PATH] = { 0 };
static CRITICAL_SECTION g_log_lock;
static volatile LONG g_log_ready = 0;
static volatile LONG g_hooks_ready = 0;
static volatile LONG g_d3d_ready = 0;

static volatile LONG g_key_enter_down = 0;
static volatile LONG g_key_restart_down = 0;
static volatile LONG g_key_exit_down = 0;
static volatile LONG g_restart_active_shadow = 0;

/* Chart file tracking (CreateFile hooks) + speed probe scheduling. */
static CreateFileA_t g_orig_CreateFileA = NULL;
static CreateFileW_t g_orig_CreateFileW = NULL;
static CRITICAL_SECTION g_chart_lock;
static volatile LONG g_chart_lock_ready = 0;
static char g_chart_path[MAX_PATH] = { 0 };
static DWORD g_last_speed_probe_ms = 0;
static DWORD g_last_speed_reassert_ms = 0;
static DWORD g_start_probe_at = 0;

/* ------------------------------------------------------------------------- */
/* Logging                                                                   */
/* ------------------------------------------------------------------------- */
static void log_line(const char *fmt, ...)
{
    char message[1024];
    SYSTEMTIME st;
    int prefix;
    va_list args;
    HANDLE h;
    DWORD written = 0;
    size_t len;

    if (!InterlockedCompareExchange(&g_log_ready, 0, 0) || g_log_path[0] == '\0')
        return;
    EnterCriticalSection(&g_log_lock);
    GetLocalTime(&st);
    prefix = snprintf(message, sizeof(message), "[%02u:%02u:%02u.%03u] ",
                      (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond,
                      (unsigned)st.wMilliseconds);
    if (prefix < 0) prefix = 0;
    if ((size_t)prefix >= sizeof(message)) prefix = (int)sizeof(message) - 1;
    va_start(args, fmt);
    vsnprintf(message + prefix, sizeof(message) - (size_t)prefix, fmt, args);
    va_end(args);
    len = strlen(message);
    if (len + 2 < sizeof(message)) { message[len++] = '\r'; message[len++] = '\n'; message[len] = '\0'; }
    h = CreateFileA(g_log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) { WriteFile(h, message, (DWORD)len, &written, NULL); CloseHandle(h); }
    LeaveCriticalSection(&g_log_lock);
}

/* ------------------------------------------------------------------------- */
/* Paths / config                                                            */
/* ------------------------------------------------------------------------- */
static int get_dll_paths(char *ini_path, size_t ini_path_size)
{
    HMODULE self = NULL;
    char module_path[MAX_PATH];
    DWORD n;
    char *slash;

    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)(uintptr_t)&get_dll_paths, &self))
        return 0;
    n = GetModuleFileNameA(self, module_path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return 0;
    slash = strrchr(module_path, '\\');
    if (!slash) slash = strrchr(module_path, '/');
    if (!slash) return 0;
    *slash = '\0';
    snprintf(g_log_path, sizeof(g_log_path), "%s\\%s", module_path, LOG_FILE_NAME);
    if (ini_path && ini_path_size > 0)
        snprintf(ini_path, ini_path_size, "%s\\%s", module_path, INI_FILE_NAME);
    return 1;
}

static int read_int(const char *ini_path, const char *section, const char *key, int def)
{
    char buf[64];
    char *p, *end;
    int base;
    long value;
    buf[0] = '\0';
    GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), ini_path);
    p = buf;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') return def;
    base = 10;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { base = 16; p += 2; }
    end = NULL;
    value = strtol(p, &end, base);
    if (end == p) return def;
    return (int)value;
}

static float read_float(const char *ini_path, const char *section, const char *key, float def)
{
    char buf[64];
    char *end;
    float value;
    buf[0] = '\0';
    GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), ini_path);
    if (buf[0] == '\0') return def;
    end = NULL;
    value = (float)strtod(buf, &end);
    if (end == buf) return def;
    return value;
}

/* ------------------------------------------------------------------------- */
/* Game module + signature scanning (ported from chusan_restart)             */
/* ------------------------------------------------------------------------- */
typedef struct { uintptr_t base; size_t size; uintptr_t text_base; size_t text_size; } GameModule;

static int get_game_module(GameModule *game)
{
    HMODULE module;
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS *nt;
    IMAGE_SECTION_HEADER *section;
    WORD i;

    module = GetModuleHandleA(NULL);
    if (!module) return 0;
    dos = (IMAGE_DOS_HEADER *)module;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    nt = (IMAGE_NT_HEADERS *)((uint8_t *)module + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
#ifdef _WIN64
    return 0;
#endif
    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) return 0;
    game->base = (uintptr_t)module;
    game->size = nt->OptionalHeader.SizeOfImage;
    game->text_base = 0;
    game->text_size = 0;
    section = IMAGE_FIRST_SECTION(nt);
    for (i = 0; i < nt->FileHeader.NumberOfSections; i++, section++) {
        if (memcmp(section->Name, ".text", 5) == 0) {
            game->text_base = game->base + section->VirtualAddress;
            game->text_size = section->Misc.VirtualSize;
            break;
        }
    }
    return game->text_base != 0 && game->text_size != 0;
}

static int matches_signature(const uint8_t *address, const Signature *sig)
{
    size_t i;
    for (i = 0; i < sig->length; i++)
        if (sig->mask[i] == 'x' && address[i] != sig->bytes[i]) return 0;
    return 1;
}

static uintptr_t find_in_region(uintptr_t base, size_t size, const Signature *sig)
{
    const uint8_t *start = (const uint8_t *)base;
    size_t limit, i;
    if (base == 0 || sig->length == 0 || size < sig->length) return 0;
    limit = size - sig->length;
    for (i = 0; i <= limit; i++)
        if (start[i] == sig->bytes[0] && matches_signature(start + i, sig))
            return base + i;
    return 0;
}

static uintptr_t find_update_function(const GameModule *game,
                                      const Signature *signatures, size_t signature_count,
                                      const uint32_t *known_rvas, size_t rva_count)
{
    size_t i;
    for (i = 0; i < signature_count; i++) {
        uintptr_t hit = find_in_region(game->text_base, game->text_size, &signatures[i]);
        if (hit) return hit;
    }
    for (i = 0; i < rva_count; i++) {
        uintptr_t address = game->base + known_rvas[i];
        size_t j;
        if (address < game->text_base ||
            address + signatures[0].length > game->text_base + game->text_size)
            continue;
        for (j = 0; j < signature_count; j++)
            if (matches_signature((const uint8_t *)address, &signatures[j]))
                return address;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Hotkey edge detection                                                     */
/* ------------------------------------------------------------------------- */
static int key_edge(volatile LONG *state, int vk)
{
    LONG is_down = ((GetAsyncKeyState(vk) & 0x8000) != 0) ? 1 : 0;
    LONG was = InterlockedExchange(state, is_down);
    return is_down && !was;
}

/* ------------------------------------------------------------------------- */
/* State field helpers                                                       */
/* ------------------------------------------------------------------------- */
static int32_t read_state(const void *self, size_t offset)
{
    return *(const volatile int32_t *)((const uint8_t *)self + offset);
}
static void write_state(void *self, size_t offset, int32_t value)
{
    *(volatile int32_t *)((uint8_t *)self + offset) = value;
}

/* Convert a VA from the 2.50.0 static analysis (image base 0x400000) into a
 * runtime address for the actual loaded image. */
static uintptr_t game_va(uint32_t va)
{
    return g_game_base + (uintptr_t)(va - 0x400000u);
}

/* ------------------------------------------------------------------------- */
/* Hex dump helper (probe mode)                                              */
/* ------------------------------------------------------------------------- */
static void hex_dump(const char *label, const void *addr, size_t n)
{
    const uint8_t *p = (const uint8_t *)addr;
    char line[128];
    size_t off;
    for (off = 0; off < n; off += 16) {
        size_t k;
        int pos = snprintf(line, sizeof(line), "  %04X: ", (unsigned)off);
        for (k = 0; k < 16 && off + k < n; k++)
            pos += snprintf(line + pos, sizeof(line) - (size_t)pos, "%02X ", p[off + k]);
        for (; k < 16; k++)
            pos += snprintf(line + pos, sizeof(line) - (size_t)pos, "   ");
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos, " ");
        for (k = 0; k < 16 && off + k < n; k++) {
            unsigned char c = p[off + k];
            line[pos++] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
            if ((size_t)pos >= sizeof(line)) break;
        }
        line[pos] = '\0';
        log_line("%s%s", label, line);
    }
}

/* ------------------------------------------------------------------------- */
/* UNFINISHED: audio speed (整体倍速)                                         */
/* ------------------------------------------------------------------------- */
/* The music timeline is audio-synced (CRI ADX2). The Sound object returned
 * by 0xA9BCF0(&slot) wraps a driver-side handle at +4; driver lookup
 * (driver vt+0x0C, 0x125EC20) returns an entry whose +0x0C points at the
 * player object. The player's requested frequency ratio lives at +0x194
 * (consumed by the engine's per-frame update; 0x1321CA2 applies it to the
 * voice). +0x18C is the currently applied ratio, +0x190 the maximum.
 * Sound vt+0x54 (0x125A100) is NOT playback speed - it sets the volume. */
static void probe_speed_state(uint32_t handle, const char *why);
static int ptr_readable(const void *p, size_t n);
static void set_player_start_time(void *obj, uint32_t ms);
static int force_audio_seek(void *obj, uint32_t ms);
static void record_freq_candidate(void *player);
static void complete_audio_seek_sync(void);

/* Sound slot -> Sound object + driver-side handle ([sound+4]). */
static void *music_sound_by_slot(uint32_t slot, uint32_t *drv_handle)
{
    sound_lookup_fn_t lookup;
    void *sound;
    uint32_t h = slot;
    if (!g_game_base) return NULL;
    lookup = (sound_lookup_fn_t)game_va(0xA9BCF0u);
    if (!lookup) return NULL;
    sound = lookup(&h);
    if (!sound || !ptr_readable(sound, 8)) return NULL;
    if (drv_handle) *drv_handle = *(const uint32_t *)((const uint8_t *)sound + 4);
    return sound;
}

/* driver handle -> entry -> leaf (player object) */
static void *driver_leaf_for(uint32_t drv_handle, void **entry_out)
{
    void *mgr, *drv, *entry, *leaf = NULL;
    void **dvt;
    drv_lookup_fn_t look;
    if (entry_out) *entry_out = NULL;
    if (!g_game_base || !drv_handle) return NULL;
    mgr = *(void **)(uintptr_t)game_va(0x1CB7378u);
    if (!mgr || !ptr_readable(mgr, 8)) return NULL;
    drv = *(void **)((const uint8_t *)mgr + 4);
    if (!drv || !ptr_readable(drv, 8)) return NULL;
    dvt = *(void ***)drv;
    if (!dvt || !ptr_readable(&dvt[0x0C / 4], 4)) return NULL;
    look = (drv_lookup_fn_t)dvt[0x0C / 4];
    if (!look) return NULL;
    entry = look(drv, drv_handle);
    if (entry_out) *entry_out = entry;
    if (entry && ptr_readable(entry, 0x10))
        leaf = *(void **)((const uint8_t *)entry + 0x0C);
    return (leaf && ptr_readable(leaf, 0x1A4)) ? leaf : NULL;
}

/* The frequency-ratio fields live either on the leaf itself or on the
 * player object it links at +0xB4. Pick whichever passes a sanity check. */
static int freq_fields_ok(const void *obj)
{
    const uint8_t *p = (const uint8_t *)obj;
    float cur, maxr;
    if (!obj || !ptr_readable(obj, 0x1A4)) return 0;
    cur = *(const float *)(p + 0x18C);
    maxr = *(const float *)(p + 0x190);
    if (!(cur > 0.01f && cur < 16.0f)) return 0;
    if (!(maxr > 0.01f && maxr < 16.0f)) return 0;
    return 1;
}

static void *freq_object_of_leaf(void *leaf)
{
    void *second = NULL;
    if (!leaf) return NULL;
    if (ptr_readable((const uint8_t *)leaf + 0xB4, 4))
        second = *(void **)((const uint8_t *)leaf + 0xB4);
    if (freq_fields_ok(leaf)) return leaf;
    if (freq_fields_ok(second)) return second;
    return NULL;
}

/* Official set-frequency-ratio helper (cdecl: 0x131F167(player, ratio)).
 * Writes +0x194 and fires the +0x20C callback, which propagates the ratio
 * into the active voices immediately. */
typedef void (__cdecl *freq_set_fn_t)(void *player, float ratio);

static void set_freq_ratio(void *obj, float speed)
{
    freq_set_fn_t set = (freq_set_fn_t)game_va(0x131F167u);
    if (set && ptr_readable(obj, 0x214)) {
        set(obj, speed);
    } else {
        *(volatile float *)((uint8_t *)obj + 0x194) = speed;
    }
}

/* ------------------------------------------------------------------------- */
/* Runtime search for CRI AtomPlayer objects (practice speed)                */
/* ------------------------------------------------------------------------- */
/* The music Sound object's driver chain does not expose the AtomPlayer that
 * carries the frequency-ratio fields (+0x18C current, +0x190 max, +0x194
 * requested, +0x186 state word, +0x1B0 limit, +0x20C callback). Those
 * objects are created in the CRI voice layer and cannot be reached from the
 * music handle statically. We find them by scanning private readable memory
 * for the constructor defaults. */
#define FREQ_SCAN_MAX 256
static uint32_t g_freq_cands[FREQ_SCAN_MAX];
static uint32_t g_freq_idle[64];
static int g_freq_cand_count = 0;
static int g_freq_cand_total = 0;
static uint32_t g_freq_scan_handle = 0;
static DWORD g_freq_scan_ms = 0;
static freq_set_fn_t g_orig_freq_set = NULL;
static int g_freq_hook_calls = 0;

static int freq_candidate_ok(const uint8_t *p)
{
    uint16_t state;
    uint32_t self = (uint32_t)(uintptr_t)p;
    float cur, maxr;
    /* structural marker of the CRI player pool: [p+0x5C] == p + 0x230 */
    if (*(const uint32_t *)(p + 0x5C) != self + 0x230u) return 0;
    state = *(const uint16_t *)(p + 0x186);
    if (state > 8) return 0;
    cur = *(const float *)(p + 0x18C);
    maxr = *(const float *)(p + 0x190);
    if (!(cur > 0.01f && cur < 8.0f)) return 0;
    if (!(maxr > 0.01f && maxr < 8.0f)) return 0;
    return 1;
}

/* Collect AtomExPlayer pointers from engine hooks instead of scanning memory:
 * the active player pool is small and stable, and every active player passes
 * through the reset (0x131EEFB), update callback (0x1320AED) and frequency
 * setter (0x131F167) each time it is (re)used. Memory scanning took 15 s per
 * slot change and blocked the game thread (stutter + crash reports). */
static void record_freq_candidate(void *player)
{
    uint32_t cand;
    int i;
    if (!player || !ptr_readable(player, 0x1B4)) return;
    if (!freq_candidate_ok((const uint8_t *)player)) return;
    cand = (uint32_t)(uintptr_t)player;
    for (i = 0; i < g_freq_cand_count; i++)
        if (g_freq_cands[i] == cand) return;
    if (g_freq_cand_count >= FREQ_SCAN_MAX) return;
    g_freq_cands[g_freq_cand_count++] = cand;
    g_freq_cand_total++;
}

static void scan_freq_candidates(uint32_t slot)
{
    SYSTEM_INFO si;
    MEMORY_BASIC_INFORMATION mbi;
    uintptr_t addr = 0;
    size_t scanned = 0;
    DWORD t0 = GetTickCount();
    int count = 0;
    int idle_count = 0;
    int total = 0;
    int hist[9] = { 0 };

    g_freq_cand_count = 0;
    g_freq_scan_handle = slot;
    g_freq_scan_ms = t0;
    GetSystemInfo(&si);
    while (addr < (uintptr_t)si.lpMaximumApplicationAddress) {
        const uint8_t *base;
        SIZE_T off, sz;
        if (!VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi))) break;
        addr = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (mbi.State != MEM_COMMIT) continue;
        if (mbi.Type != MEM_PRIVATE) continue;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) continue;
        if (mbi.RegionSize > 0x4000000u) continue;
        base = (const uint8_t *)mbi.BaseAddress;
        sz = mbi.RegionSize;
        for (off = 0; off + 0x1B4 <= sz; off += 4) {
            if (freq_candidate_ok(base + off)) {
                uint16_t st = *(const uint16_t *)(base + off + 0x186);
                uint32_t cand = (uint32_t)(uintptr_t)(base + off);
                total++;
                if (st <= 8) hist[st]++;
                if (st != 0) {
                    if (count < FREQ_SCAN_MAX) g_freq_cands[count++] = cand;
                } else {
                    if (idle_count < (int)(sizeof(g_freq_idle) / sizeof(g_freq_idle[0])))
                        g_freq_idle[idle_count++] = cand;
                }
            }
        }
        scanned += sz;
    }
    for (int i = 0; i < idle_count && count < FREQ_SCAN_MAX; i++)
        g_freq_cands[count++] = g_freq_idle[i];
    g_freq_cand_count = count;
    g_freq_cand_total = total;
    log_line("freq scan: slot=0x%X candidates=%d total=%d scanned=%uKB in %u ms", slot, count,
             total, (unsigned)(scanned / 1024), (unsigned)(GetTickCount() - t0));
    log_line("freq scan states: 0=%d 1=%d 2=%d 3=%d 4=%d 5=%d 6=%d 7=%d 8=%d",
             hist[0], hist[1], hist[2], hist[3], hist[4], hist[5], hist[6], hist[7], hist[8]);
    int logged_active = 0, logged_idle = 0;
    for (int i = 0; i < count; i++) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)g_freq_cands[i];
        if (!ptr_readable(p, 0x214)) continue;
        {
            uint16_t st = *(const uint16_t *)(p + 0x186);
            if (st == 0) { if (logged_idle >= 3) continue; logged_idle++; }
            else { if (logged_active >= 40) continue; logged_active++; }
        }
        log_line("  cand[%d] %p state=%u cur=%.3f max=%.3f req=%.3f lim=%08X e4=%u b8=%d link=%p dc=%p cb=%p ctx=%p",
                 i, p, (unsigned)*(const uint16_t *)(p + 0x186),
                 *(const float *)(p + 0x18C), *(const float *)(p + 0x190),
                 *(const float *)(p + 0x194), *(const uint32_t *)(p + 0x1B0),
                 (unsigned)p[0xE4], *(const int32_t *)(p + 0xB8),
                 *(void *const *)(p + 0x5C), *(void *const *)(p + 0xDC),
                 *(void *const *)(p + 0x20C), *(void *const *)(p + 0x210));
    }
}

static void apply_freq_to_candidates(float speed, const char *why)
{
    int i, applied = 0;
    static DWORD last_log = 0;
    DWORD now = GetTickCount();
    int music_only = 0;
    /* The music track is the 48 kHz / align<=1 player; the 44.1 kHz players
     * are sound effects/voices. Prefer the music player when it is present so
     * we do not touch unrelated audio (which caused audible artifacts when
     * every active player was re-set every 250 ms). */
    for (i = 0; i < g_freq_cand_count; i++) {
        uint8_t *p = (uint8_t *)(uintptr_t)g_freq_cands[i];
        /* Count regardless of state: at Sound::Play time the music player is
         * still idle (state 0) for a frame or two; if we only counted active
         * music players we would fall back to all active voices/SEs. */
        if (*(const uint32_t *)(p + 0x140) == 48000u &&
            *(const uint32_t *)(p + 0x178) <= 1u) {
            music_only++;
        }
    }
    for (i = 0; i < g_freq_cand_count; i++) {
        uint8_t *p = (uint8_t *)(uintptr_t)g_freq_cands[i];
        float cur, req;
        if (*(const uint16_t *)(p + 0x186) == 0) continue;  /* idle object */
        if (music_only == 0) continue;  /* never touch 44.1 kHz voices/SEs */
        if (!(*(const uint32_t *)(p + 0x140) == 48000u &&
              *(const uint32_t *)(p + 0x178) <= 1u))
            continue;
        cur = *(const float *)(p + 0x18C);
        req = *(const float *)(p + 0x194);
        /* Already at the requested rate: skip the engine call entirely.
         * The engine clears +0x194 to 0 after consuming a request, so the
         * pending field must NOT be part of this check or we would re-issue
         * set_freq_ratio every 250 ms (audible tearing). */
        (void)req;
        if (cur > speed - 0.0005f && cur < speed + 0.0005f) {
            applied++;
            continue;
        }
        if (speed > 1.0f && *(float *)(p + 0x190) < speed - 0.001f)
            *(volatile float *)(p + 0x190) = 2.0f;  /* allow ratio above 1.0 */
        set_freq_ratio(p, speed);
        applied++;
    }
    if (applied > 0 && now - last_log >= 1000) {
        last_log = now;
        log_line("apply_freq_candidates[%s]: speed=%.3f applied=%d/%d", why, speed,
                 applied, g_freq_cand_count);
    }
}

static void __cdecl hooked_freq_set(void *player, float ratio)
{
    if (player && ptr_readable(player, 0x214)) {
        const uint8_t *p = (const uint8_t *)player;
        record_freq_candidate(player);
        if (g_freq_hook_calls < 60) {
            g_freq_hook_calls++;
            log_line("freq_set[%d]: player=%p ratio=%.3f state=%u cur=%.3f max=%.3f cb=%p",
                     g_freq_hook_calls, player, ratio,
                     (unsigned)*(const uint16_t *)(p + 0x186),
                     *(const float *)(p + 0x18C), *(const float *)(p + 0x190),
                     *(void *const *)(p + 0x20C));
        }
        if (g_practice_active && g_in_play && ratio > 0.999f && ratio < 1.001f) {
            if (g_speed > 1.0f && *(float *)(p + 0x190) < g_speed - 0.001f)
                *(volatile float *)((uint8_t *)player + 0x190) = 2.0f;
            ratio = g_speed;
        }
    }
    if (g_orig_freq_set) g_orig_freq_set(player, ratio);
}

/* Log candidate start-time state a moment after it was written, to see whether
 * the AtomExPlayer update consumed it (fills +0x1A8 / seeks the stream). */
static void probe_start_state(void)
{
    int i;
    for (i = 0; i < g_freq_cand_count; i++) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)g_freq_cands[i];
        if (*(const uint16_t *)(p + 0x186) == 0) continue;
        log_line("start probe: cand %p state=%u t1A0=%d t1A8=%d t1AC=%d t13C=%d t140=%d t150=%d t178=%d t110=%d t1BC=%p b8=%d",
                 p, (unsigned)*(const uint16_t *)(p + 0x186),
                 (int)*(const int32_t *)(p + 0x1A0),
                 (int)*(const int32_t *)(p + 0x1A8),
                 (int)*(const int32_t *)(p + 0x1AC),
                 (int)*(const int32_t *)(p + 0x13C),
                 (int)*(const int32_t *)(p + 0x140),
                 (int)*(const int32_t *)(p + 0x150),
                 (int)*(const int32_t *)(p + 0x178),
                 (int)*(const int32_t *)(p + 0x110),
                 *(void *const *)(p + 0x1BC),
                 (int)*(const int32_t *)(p + 0xB8));
    }
}

static void install_freq_hook(void)
{
    if (g_orig_freq_set || !g_game_base) return;
    if (MH_CreateHook((LPVOID)game_va(0x131F167u), (LPVOID)&hooked_freq_set,
                      (LPVOID *)&g_orig_freq_set) == MH_OK) {
        MH_EnableHook((LPVOID)game_va(0x131F167u));
        log_line("frequency setter hooked @ 0x%08X", (unsigned)game_va(0x131F167u));
    } else {
        log_line("MH_CreateHook(freq setter) failed");
    }
}

static void apply_speed(void *music, float speed)
{
    uint32_t slot, drv_handle = 0;
    void *sound, *leaf, *obj;

    if (!music || !g_game_base) return;
    slot = *(volatile uint32_t *)((uint8_t *)music + SOUND_HANDLE_OFFSET);
    if (slot == 0 || slot == 0xFFFFFFFFu) {
        log_line("apply_speed: invalid sound handle 0x%X", slot);
        return;
    }
    sound = music_sound_by_slot(slot, &drv_handle);
    if (!sound) {
        log_line("apply_speed: sound lookup failed for slot 0x%X", slot);
        return;
    }
    leaf = driver_leaf_for(drv_handle, NULL);
    obj = freq_object_of_leaf(leaf);
    if (!obj) {
        static DWORD last_miss = 0;
        DWORD now = GetTickCount();
        apply_freq_to_candidates(speed, "apply-fallback");
        g_speed_applied = speed;
        g_speed_handle = slot;
        if (now - last_miss >= 1000) {
            last_miss = now;
            log_line("apply_speed: freq object not found (slot=0x%X drv_handle=0x%X sound=%p leaf=%p cands=%d)",
                     slot, drv_handle, sound, leaf, g_freq_cand_count);
            if (leaf && ptr_readable(leaf, 0x1A4)) {
                const uint8_t *lp = (const uint8_t *)leaf;
                log_line("  leaf raw: vt=%p f18c=%08X f190=%08X f194=%08X f198=%08X b4=%p 5c=%p dc=%p 18c=%.3f 190=%.3f 194=%.3f",
                         *(void *const *)lp,
                         *(const uint32_t *)(lp + 0x18C), *(const uint32_t *)(lp + 0x190),
                         *(const uint32_t *)(lp + 0x194), *(const uint32_t *)(lp + 0x198),
                         *(void *const *)(lp + 0xB4), *(void *const *)(lp + 0x5C),
                         *(void *const *)(lp + 0xDC),
                         *(const float *)(lp + 0x18C), *(const float *)(lp + 0x190),
                         *(const float *)(lp + 0x194));
                if (ptr_readable(lp + 0xB4, 4)) {
                    void *second = *(void *const *)(lp + 0xB4);
                    if (second && ptr_readable(second, 0x220)) {
                        const uint8_t *sp = (const uint8_t *)second;
                        log_line("  leaf+b4 raw: p=%p v0=%08X v4=%08X st=%u f18c=%.3f f190=%.3f f194=%.3f f198=%.3f f5c=%p fdc=%p fcb=%p fctx=%p a8=%p",
                                 second, *(const uint32_t *)(sp), *(const uint32_t *)(sp + 4),
                                 (unsigned)*(const uint16_t *)(sp + 0x186),
                                 *(const float *)(sp + 0x18C), *(const float *)(sp + 0x190),
                                 *(const float *)(sp + 0x194), *(const float *)(sp + 0x198),
                                 *(void *const *)(sp + 0x5C), *(void *const *)(sp + 0xDC),
                                 *(void *const *)(sp + 0x20C), *(void *const *)(sp + 0x210),
                                 *(void *const *)(sp + 0xA8));
                    }
                }
            }
        }
        return;
    }
    log_line("apply_speed: slot=0x%X drv_handle=0x%X sound=%p leaf=%p obj=%p cur=%.3f req=%.3f max=%.3f",
             slot, drv_handle, sound, leaf, obj,
             *(const float *)((const uint8_t *)obj + 0x18C),
             *(const float *)((const uint8_t *)obj + 0x194),
             *(const float *)((const uint8_t *)obj + 0x190));
    set_freq_ratio(obj, speed);
    g_speed_applied = speed;
    g_speed_handle = slot;
    probe_speed_state(slot, "apply");
}

/* Re-assert the requested ratio if the engine changed the applied ratio. */
static void reassert_speed(void *music)
{
    uint32_t slot, drv_handle = 0;
    void *sound, *leaf, *obj;
    float cur;
    if (!music || !g_game_base) return;
    slot = *(volatile uint32_t *)((uint8_t *)music + SOUND_HANDLE_OFFSET);
    if (slot == 0 || slot == 0xFFFFFFFFu) return;
    sound = music_sound_by_slot(slot, &drv_handle);
    if (!sound) return;
    leaf = driver_leaf_for(drv_handle, NULL);
    obj = freq_object_of_leaf(leaf);
    if (!obj) {
        apply_freq_to_candidates(g_speed, "reassert-fallback");
        return;
    }
    cur = *(const float *)((const uint8_t *)obj + 0x18C);
    if (cur < g_speed - 0.001f || cur > g_speed + 0.001f)
        set_freq_ratio(obj, g_speed);
}

static int ptr_readable(const void *p, size_t n)
{
    MEMORY_BASIC_INFORMATION mbi;
    const uint8_t *q = (const uint8_t *)p;
    if (!p) return 0;
    while (n > 0) {
        SIZE_T chunk;
        if (!VirtualQuery(q, &mbi, sizeof(mbi))) return 0;
        if (mbi.State != MEM_COMMIT) return 0;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return 0;
        chunk = (SIZE_T)((const uint8_t *)mbi.BaseAddress + mbi.RegionSize - q);
        if (chunk == 0) return 0;
        if (chunk > n) chunk = n;
        q += chunk; n -= chunk;
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Chart file tracking: capture the .c2s path the game opens so the total    */
/* song length can be parsed from T_FINAL_MSEC.                              */
/* ------------------------------------------------------------------------- */
static int path_has_ext(const char *path, const char *ext)
{
    size_t lp = strlen(path), le = strlen(ext);
    if (lp < le) return 0;
    return _stricmp(path + lp - le, ext) == 0;
}

static void note_chart_path(const char *path)
{
    if (!path || !*path) return;
    if (!path_has_ext(path, ".c2s")) return;
    if (!InterlockedCompareExchange(&g_chart_lock_ready, 0, 0)) return;
    EnterCriticalSection(&g_chart_lock);
    if (_stricmp(g_chart_path, path) != 0) {
        strncpy(g_chart_path, path, sizeof(g_chart_path) - 1);
        g_chart_path[sizeof(g_chart_path) - 1] = '\0';
        log_line("chart file opened: %s", g_chart_path);
    }
    LeaveCriticalSection(&g_chart_lock);
}

static int get_chart_path_copy(char *out, size_t cap)
{
    int ok = 0;
    if (!cap) return 0;
    out[0] = '\0';
    if (!InterlockedCompareExchange(&g_chart_lock_ready, 0, 0)) return 0;
    EnterCriticalSection(&g_chart_lock);
    if (g_chart_path[0]) {
        strncpy(out, g_chart_path, cap - 1);
        out[cap - 1] = '\0';
        ok = 1;
    }
    LeaveCriticalSection(&g_chart_lock);
    return ok;
}

static HANDLE WINAPI hooked_CreateFileA(LPCSTR name, DWORD access, DWORD share,
                                        LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                        DWORD flags, HANDLE tmpl)
{
    note_chart_path(name);
    return g_orig_CreateFileA(name, access, share, sa, disp, flags, tmpl);
}

static HANDLE WINAPI hooked_CreateFileW(LPCWSTR name, DWORD access, DWORD share,
                                        LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                        DWORD flags, HANDLE tmpl)
{
    if (name) {
        char buf[MAX_PATH * 2];
        int n = WideCharToMultiByte(CP_ACP, 0, name, -1, buf, (int)sizeof(buf), NULL, NULL);
        if (n > 0) note_chart_path(buf);
    }
    return g_orig_CreateFileW(name, access, share, sa, disp, flags, tmpl);
}

static int64_t parse_chart_duration_ms(const char *path)
{
    HANDLE h;
    DWORD size, got = 0;
    char *buf;
    const char *p;
    int64_t value = 0;

    h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    size = GetFileSize(h, NULL);
    if (size == INVALID_FILE_SIZE || size == 0 || size > (8u << 20)) {
        CloseHandle(h);
        return 0;
    }
    buf = (char *)malloc((size_t)size + 1);
    if (!buf) { CloseHandle(h); return 0; }
    if (!ReadFile(h, buf, size, &got, NULL)) got = 0;
    CloseHandle(h);
    buf[got] = '\0';
    p = strstr(buf, "T_FINAL_MSEC");
    if (p) {
        p += 12;
        while (*p == ' ' || *p == '\t' || *p == '=' || *p == ':') p++;
        while (*p >= '0' && *p <= '9') { value = value * 10 + (*p - '0'); p++; }
    }
    free(buf);
    if (value > 0) log_line("chart duration: %I64d ms (%s)", value, path);
    return value;
}

typedef void *(__thiscall *drv_lookup_t)(void *self, uint32_t handle);

/* Detect the total song length (ms) from the CRI Sound object.
 * NOTE: Sound vt+0x48 (0x1259800) returns the CURRENT playback position in
 * milliseconds (it climbs ~1000/s), not the total length, so it is only used
 * for diagnostics. Candidate sources logged here: Sound vt+0x50 (two int64)
 * and the internal leaf-node fields at +0xB0..+0xC8. */
static int64_t detect_song_duration_ms(void *music)
{
    uint32_t handle;
    void *sound;
    void **vt;
    sound_lookup_fn_t lookup;
    sound_length_fn_t getlen;
    sound_posrate_fn_t getpos;
    int64_t len = 0;
    int64_t pos = 0;
    int32_t rate = 0;
    int64_t out1 = -1, out2 = -1;

    if (!music || !g_game_base) return 0;
    {
        char cpath[MAX_PATH];
        if (get_chart_path_copy(cpath, sizeof(cpath))) {
            int64_t d = parse_chart_duration_ms(cpath);
            if (d > 0) return d;
        }
    }
    handle = *(volatile uint32_t *)((uint8_t *)music + SOUND_HANDLE_OFFSET);
    if (handle == 0 || handle == 0xFFFFFFFFu) return 0;
    lookup = (sound_lookup_fn_t)game_va(0xA9BCF0u);
    sound = lookup(&handle);
    if (!sound) return 0;
    vt = *(void ***)sound;
    if (!vt) return 0;

    getlen = (sound_length_fn_t)vt[0x48 / 4];
    if (getlen) len = getlen(sound);
    getpos = (sound_posrate_fn_t)vt[0x4C / 4];
    if (getpos) getpos(sound, &pos, &rate);
    {
        sound_two64_fn_t gettwo = (sound_two64_fn_t)vt[0x50 / 4];
        if (gettwo && ptr_readable(vt, 0x54)) gettwo(sound, &out1, &out2);
    }
    log_line("duration probe: handle=0x%X cur_ms=%I64d pos=%I64d rate=%d two64=%I64d,%I64d",
             handle, len, pos, (int)rate, out1, out2);

    /* Extra probe: driver leaf / frequency object fields (guarded reads only). */
    {
        void *leaf, *obj;
        const uint8_t *op;
        uint32_t drv_handle = *(volatile uint32_t *)((const uint8_t *)sound + 4);
        leaf = driver_leaf_for(drv_handle, NULL);
        obj = freq_object_of_leaf(leaf);
        log_line("duration probe extra: leaf=%p obj=%p drv_handle=0x%X", leaf, obj, drv_handle);
        if (obj && ptr_readable(obj, 0x1A4)) {
            op = (const uint8_t *)obj;
            log_line("duration probe freq: cur=%.3f req=%.3f max=%.3f applied=%.3f lim=%.3f b8=%d",
                     *(const float *)(op + 0x18C), *(const float *)(op + 0x194),
                     *(const float *)(op + 0x190), *(const float *)(op + 0x198),
                     *(const float *)(op + 0x19C), *(const int32_t *)(op + 0xB8));
        }
    }

    (void)len; (void)pos; (void)rate;
    return 0;
}

/* Runtime diagnostics for the rate chain (enable with probe=1 in the ini). */
static void probe_speed_state(uint32_t slot, const char *why)
{
    uint32_t drv_handle = 0;
    void *sound, *entry = NULL, *leaf, *obj;
    const uint8_t *ep, *op;
    int64_t cur_ms = -1;

    if (!g_game_base || !g_probe) return;
    sound = music_sound_by_slot(slot, &drv_handle);
    if (!sound) {
        log_line("speed probe[%s]: sound unavailable (slot=0x%X)", why, slot);
        return;
    }
    {
        void **svt = *(void ***)sound;
        if (svt && ptr_readable(&svt[0x48 / 4], 4)) {
            sound_length_fn_t gl = (sound_length_fn_t)svt[0x48 / 4];
            if (gl) cur_ms = gl(sound);
        }
    }
    leaf = driver_leaf_for(drv_handle, &entry);
    obj = freq_object_of_leaf(leaf);
    log_line("speed probe[%s]: slot=0x%X drv_handle=0x%X sound=%p entry=%p leaf=%p obj=%p cur_ms=%I64d",
             why, slot, drv_handle, sound, entry, leaf, obj, cur_ms);
    if (entry && ptr_readable(entry, 0x54)) {
        ep = (const uint8_t *)entry;
        log_line("speed probe[%s]: entry rate=%.3f pend=%u leaffield=%p",
                 why, *(const float *)(ep + 0x4C), (unsigned)ep[0x50],
                 *(void *const *)(ep + 0x0C));
    }
    if (obj && ptr_readable(obj, 0x1A4)) {
        op = (const uint8_t *)obj;
        log_line("speed probe[%s]: freq cur=%.3f req=%.3f max=%.3f applied=%.3f lim=%.3f link=%p dc=%p",
                 why, *(const float *)(op + 0x18C), *(const float *)(op + 0x194),
                 *(const float *)(op + 0x190), *(const float *)(op + 0x198),
                 *(const float *)(op + 0x19C), *(void *const *)(op + 0x5C),
                 *(void *const *)(op + 0xDC));
    }
}

/* Resolve the AtomExPlayer-like object carrying the frequency fields for the
 * currently playing music sound. */
static void *music_freq_object_for(void *music)
{
    uint32_t slot, h = 0;
    void *sound, *leaf;
    if (!music || !g_game_base) return NULL;
    slot = *(volatile uint32_t *)((uint8_t *)music + SOUND_HANDLE_OFFSET);
    if (slot == 0 || slot == 0xFFFFFFFFu) return NULL;
    sound = music_sound_by_slot(slot, &h);
    if (!sound) return NULL;
    leaf = driver_leaf_for(h, NULL);
    return freq_object_of_leaf(leaf);
}

/* 0x131F70C (cdecl: player, lo_ms, hi_ms) writes the player's playback start
 * time at [player+0x1A0]; the AtomEx player update (0x1321198) consumes it. */
static void set_player_start_time(void *obj, uint32_t ms)
{
    player_set_start_time_fn_t fn = (player_set_start_time_fn_t)game_va(0x131F70Cu);
    if (!obj || !fn || !ptr_readable(obj, 0x1A4)) return;
    fn(obj, ms, 0);
}

/* Replicate the engine's seek sequence from 0x1321198 (0x1321410..0x13214BE)
 * directly, because the state-driven consumer of [player+0x1A0] is not running
 * for the music player. This calls the same helpers the engine would call:
 *   samples = ms * rate / 1000, aligned to [obj+0x178]
 *   conv = 0x13203F4(obj+0x138, samples_lo, samples_hi)
 *   0x406D7F(stream, conv)   // stream = [[obj+0x5C]+8]
 *   [obj+0x1A8]=samples_lo, [obj+0x1AC]=samples_hi, [obj+0x1A0]=ms
 * Returns 1 when the stream seek was issued. */
static int force_audio_seek(void *obj, uint32_t ms)
{
    uint8_t *p = (uint8_t *)obj;
    uint32_t rate, align, stream;
    uint64_t samples, conv;
    fmt_convert_fn_t conv_fn;
    stream_seek_fn_t seek_fn;
    if (!obj || !g_game_base || !ptr_readable(obj, 0x1B4)) return 0;
    rate = *(const uint32_t *)(p + 0x140);
    align = *(const uint32_t *)(p + 0x178);
    if (rate == 0) return 0;
    samples = (uint64_t)ms * (uint64_t)rate / 1000u;
    if (align > 0) samples = (samples / align) * align;
    if (!ptr_readable(*(void *const *)(p + 0x5C), 0x10)) return 0;
    stream = *(const uint32_t *)(*(const uint8_t *const *)(p + 0x5C) + 8);
    if (!stream) return 0;
    conv_fn = (fmt_convert_fn_t)game_va(0x13203F4u);
    seek_fn = (stream_seek_fn_t)game_va(0x406D7Fu);
    if (!conv_fn || !seek_fn) return 0;
    conv = conv_fn(p + 0x138, (uint32_t)samples, (uint32_t)(samples >> 32));
    if ((int64_t)conv < 0) {
        log_line("force_audio_seek: convert failed (ms=%u samples=%I64u conv=%I64u)",
                 ms, samples, (int64_t)conv);
        return 0;
    }
    seek_fn((void *)(uintptr_t)stream, (uint32_t)conv);
    *(volatile uint32_t *)(p + 0x1A8) = (uint32_t)samples;
    *(volatile uint32_t *)(p + 0x1AC) = (uint32_t)(samples >> 32);
    *(volatile uint32_t *)(p + 0x1A0) = ms;
    /* Do NOT call the engine's state-10 handler (0x1321198) manually from
     * here: doing so while the player is already in the playing state
     * corrupts the engine state machine (stutter/crash, delayed restart).
     * The natural state-10 handler is hooked instead and injects +0x1A0 for
     * the music player before starting it. */
    log_line("force_audio_seek: obj=%p stream=%08X ms=%u rate=%u align=%u samples=%I64u conv=%I64u ret_1A8=%d ret_1AC=%d",
             obj, stream, ms, rate, align, (int64_t)samples, (int64_t)conv,
             (int)*(volatile int32_t *)(p + 0x1A8),
             (int)*(volatile int32_t *)(p + 0x1AC));
    return 1;
}

/* Section A quick restart (段落跳转): compute the target ms from the chart
 * duration, queue it for the next Sound::Play and for the chart base write. */
static void seek_to(void *music, float fraction)
{
    int32_t target_ms = 0;
    int32_t start_ms = 0;
    if (fraction < 0.0f) fraction = 0.0f;
    if (fraction > 1.0f) fraction = 1.0f;
    if (g_song_duration_ms > 0) {
        int64_t t = (int64_t)((double)g_song_duration_ms * (double)fraction + 0.5);
        if (t > g_song_duration_ms - 50) t = g_song_duration_ms - 50;
        if (t < 0) t = 0;
        target_ms = (int32_t)t;
    }
    /* Pre-roll: when the section does not start at 0%, begin 2 seconds of
     * chart/audio before A so the player has time to get ready. */
    start_ms = target_ms;
    if (target_ms > 0) {
        start_ms = target_ms - 2000;
        if (start_ms < 0) start_ms = 0;
    }
    InterlockedExchange(&g_chart_base_ms, start_ms);
    InterlockedExchange(&g_chart_base_pending, 1);
    InterlockedExchange(&g_audio_seek_started, 0);
    g_chart_clock_ready = 0;
    g_chart_zero_pending = 1;
    (void)music;
    if (start_ms > 0) {
        /* Hold the chart timeline at A until the audio seek has actually been
         * issued, so chart and music start their section together. The audio
         * seek itself is injected by the state-10 handler hook. */
        InterlockedExchange(&g_audio_start_ms, start_ms);
        InterlockedExchange(&g_chart_frozen, 1);
        g_audio_pending_since = GetTickCount();
        log_line("seek_to: fraction=%.3f start=%d ms (section A=%d, pre-roll 2000, duration=%I64d) chart frozen until audio seek",
                 (double)fraction, start_ms, target_ms, g_song_duration_ms);
    } else {
        InterlockedExchange(&g_audio_start_ms, -1);
        InterlockedExchange(&g_chart_frozen, 0);
        log_line("seek_to: fraction=%.3f start=0 ms (section A=%d, pre-roll 2000, duration=%I64d)",
                 (double)fraction, target_ms, g_song_duration_ms);
    }
}

/* ------------------------------------------------------------------------- */
/* Probe: dump music + audio object on first entry                           */
/* ------------------------------------------------------------------------- */
static void probe_objects(void *music)
{
    uint8_t *audio_obj = *(uint8_t **)((uint8_t *)music + AUDIO_OBJ_OFFSET);
    log_line("=== PROBE: music object = 0x%08X ===", (unsigned)(uintptr_t)music);
    hex_dump("  M ", music, 0x600);
    if (audio_obj) {
        log_line("=== PROBE: audio object = 0x%08X (music+0x68) ===", (unsigned)(uintptr_t)audio_obj);
        hex_dump("  A ", audio_obj, 0x400);
    } else {
        log_line("=== PROBE: audio object is NULL ===");
    }
}

/* ------------------------------------------------------------------------- */
/* UI helpers                                                                */
/* ------------------------------------------------------------------------- */
static void draw_quad(IDirect3DDevice9 *dev, float x0, float y0, float x1, float y1, D3DCOLOR color)
{
    struct { float x, y, z, rhw; D3DCOLOR c; } verts[4];
    x0 *= g_scale_x; y0 *= g_scale_y; x1 *= g_scale_x; y1 *= g_scale_y;
    verts[0].x = x0; verts[0].y = y0; verts[0].z = 0; verts[0].rhw = 1; verts[0].c = color;
    verts[1].x = x1; verts[1].y = y0; verts[1].z = 0; verts[1].rhw = 1; verts[1].c = color;
    verts[2].x = x0; verts[2].y = y1; verts[2].z = 0; verts[2].rhw = 1; verts[2].c = color;
    verts[3].x = x1; verts[3].y = y1; verts[3].z = 0; verts[3].rhw = 1; verts[3].c = color;
    dev->lpVtbl->SetTexture(dev, 0, NULL);
    dev->lpVtbl->SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    dev->lpVtbl->DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, verts, sizeof(verts[0]));
}

static void draw_text_ex(IDirect3DDevice9 *dev, const char *text, RECT *rect, D3DCOLOR color, DWORD fmt)
{
    DrawTextW_t draw = NULL;
    RECT s;
    void **vtbl;
    wchar_t wbuf[256];
    int wlen;
    if (!g_font || !text) return;
    vtbl = *(void ***)g_font;
    if (!vtbl) return;
    wlen = MultiByteToWideChar(CP_UTF8, 0, text, -1, wbuf, (int)(sizeof(wbuf) / sizeof(wbuf[0])));
    if (wlen <= 0) return;
    s.left   = (LONG)(rect->left   * g_scale_x);
    s.top    = (LONG)(rect->top    * g_scale_y);
    s.right  = (LONG)(rect->right  * g_scale_x);
    s.bottom = (LONG)(rect->bottom * g_scale_y);
    draw = (DrawTextW_t)vtbl[ID3DXFONT_DRAWTEXTW_INDEX];
    if (draw)
        draw(g_font, NULL, wbuf, -1, &s, fmt, color);
}

static void draw_text(IDirect3DDevice9 *dev, const char *text, RECT *rect, D3DCOLOR color)
{
    draw_text_ex(dev, text, rect, color, DT_LEFT | DT_TOP | DT_NOCLIP);
}

static void format_mmss(char *out, size_t cap, int64_t ms)
{
    int total_sec, m, s;
    if (ms < 0) ms = 0;
    total_sec = (int)(ms / 1000);
    m = total_sec / 60;
    s = total_sec % 60;
    snprintf(out, cap, "%d:%02d", m, s);
}

/* Bounding boxes for the two sliders and two buttons, in overlay space. */
#define PANEL_X0 40.0f
#define PANEL_Y0 40.0f
#define PANEL_W  560.0f
#define PANEL_H  300.0f

#define SPEED_TRACK_X0 (PANEL_X0 + 40.0f)
#define SPEED_TRACK_X1 (PANEL_X0 + PANEL_W - 40.0f)
#define SPEED_TRACK_Y  (PANEL_Y0 + 80.0f)

#define SECT_TRACK_Y   (PANEL_Y0 + 170.0f)

#define BTN_RESTART_X0 (PANEL_X0 + 40.0f)
#define BTN_RESTART_X1 (PANEL_X0 + 280.0f)
#define BTN_RESTART_Y0 (PANEL_Y0 + 230.0f)
#define BTN_RESTART_Y1 (PANEL_Y0 + 280.0f)

#define BTN_EXIT_X0 (PANEL_X0 + 300.0f)
#define BTN_EXIT_X1 (PANEL_X0 + 540.0f)
#define BTN_EXIT_Y0 (PANEL_Y0 + 230.0f)
#define BTN_EXIT_Y1 (PANEL_Y0 + 280.0f)

#define THUMB_R 8.0f

static int point_in_rect(float x, float y, float x0, float y0, float x1, float y1)
{
    return x >= x0 && x <= x1 && y >= y0 && y <= y1;
}

static float speed_thumb_x(void)  { return SPEED_TRACK_X0 + (SPEED_TRACK_X1 - SPEED_TRACK_X0) * ((g_speed - SPEED_MIN) / (SPEED_MAX - SPEED_MIN)); }
static float thumb_a_x(void)      { return SPEED_TRACK_X0 + (SPEED_TRACK_X1 - SPEED_TRACK_X0) * g_section_a; }
static float thumb_b_x(void)      { return SPEED_TRACK_X0 + (SPEED_TRACK_X1 - SPEED_TRACK_X0) * g_section_b; }

/* ------------------------------------------------------------------------- */
/* D3D9 overlay: draw panel, sliders, buttons, fade                          */
/* ------------------------------------------------------------------------- */
static void overlay_begin(IDirect3DDevice9 *dev, DWORD *saved, DWORD *src, DWORD *dst,
                          DWORD *zen, DWORD *light, DWORD *cull,
                          void **vs, void **ps, DWORD *fog, DWORD *scissor,
                          void **decl, DWORD *fvf, void **tex0)
{
    dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, saved);
    dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND, src);
    dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND, dst);
    dev->lpVtbl->GetRenderState(dev, D3DRS_ZENABLE, zen);
    dev->lpVtbl->GetRenderState(dev, D3DRS_LIGHTING, light);
    dev->lpVtbl->GetRenderState(dev, D3DRS_CULLMODE, cull);
    dev->lpVtbl->GetRenderState(dev, D3DRS_FOGENABLE, fog);
    dev->lpVtbl->GetRenderState(dev, D3DRS_SCISSORTESTENABLE, scissor);
    dev->lpVtbl->GetVertexShader(dev, (IDirect3DVertexShader9 **)vs);
    dev->lpVtbl->GetPixelShader(dev, (IDirect3DPixelShader9 **)ps);
    dev->lpVtbl->GetVertexDeclaration(dev, (IDirect3DVertexDeclaration9 **)decl);
    dev->lpVtbl->GetFVF(dev, fvf);
    dev->lpVtbl->GetTexture(dev, 0, (IDirect3DBaseTexture9 **)tex0);

    dev->lpVtbl->SetRenderState(dev, D3DRS_ALPHABLENDENABLE, TRUE);
    dev->lpVtbl->SetRenderState(dev, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->lpVtbl->SetRenderState(dev, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->lpVtbl->SetRenderState(dev, D3DRS_ZENABLE, FALSE);
    dev->lpVtbl->SetRenderState(dev, D3DRS_LIGHTING, FALSE);
    dev->lpVtbl->SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    dev->lpVtbl->SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
    dev->lpVtbl->SetRenderState(dev, D3DRS_SCISSORTESTENABLE, FALSE);
    dev->lpVtbl->SetVertexShader(dev, NULL);
    dev->lpVtbl->SetPixelShader(dev, NULL);
}

static void overlay_end(IDirect3DDevice9 *dev, DWORD saved, DWORD src, DWORD dst,
                        DWORD zen, DWORD light, DWORD cull,
                        void *vs, void *ps, DWORD fog, DWORD scissor,
                        void *decl, DWORD fvf, void *tex0)
{
    dev->lpVtbl->SetRenderState(dev, D3DRS_ALPHABLENDENABLE, saved);
    dev->lpVtbl->SetRenderState(dev, D3DRS_SRCBLEND, src);
    dev->lpVtbl->SetRenderState(dev, D3DRS_DESTBLEND, dst);
    dev->lpVtbl->SetRenderState(dev, D3DRS_ZENABLE, zen);
    dev->lpVtbl->SetRenderState(dev, D3DRS_LIGHTING, light);
    dev->lpVtbl->SetRenderState(dev, D3DRS_CULLMODE, cull);
    dev->lpVtbl->SetRenderState(dev, D3DRS_FOGENABLE, fog);
    dev->lpVtbl->SetRenderState(dev, D3DRS_SCISSORTESTENABLE, scissor);
    dev->lpVtbl->SetVertexShader(dev, (IDirect3DVertexShader9 *)vs);
    dev->lpVtbl->SetPixelShader(dev, (IDirect3DPixelShader9 *)ps);
    if (decl)
        dev->lpVtbl->SetVertexDeclaration(dev, (IDirect3DVertexDeclaration9 *)decl);
    else
        dev->lpVtbl->SetFVF(dev, fvf);
    dev->lpVtbl->SetTexture(dev, 0, (IDirect3DBaseTexture9 *)tex0);
}

static void render_overlay(IDirect3DDevice9 *dev)
{
    float fx = (float)g_mouse.x / g_scale_x;
    float fy = (float)g_mouse.y / g_scale_y;
    char buf[64];
    DWORD saved, src, dst, zen, light, cull, fog, scissor, fvf;
    void *vs, *ps, *decl, *tex0;
    static int trace = 1;

    if (InterlockedCompareExchange(&g_practice_active, 0, 0) == 0) {
        if (InterlockedCompareExchange(&g_result_note, 0, 0) &&
            (int)(GetTickCount() - g_result_note_until) < 0) {
            DWORD s_saved, s_src, s_dst, s_zen, s_light, s_cull, s_fog, s_scissor, s_fvf;
            void *s_vs, *s_ps, *s_decl, *s_tex0;
            RECT rn;
            overlay_begin(dev, &s_saved, &s_src, &s_dst, &s_zen, &s_light, &s_cull,
                          &s_vs, &s_ps, &s_fog, &s_scissor, &s_decl, &s_fvf, &s_tex0);
            draw_quad(dev, 20.0f, 20.0f, 560.0f, 74.0f, 0xB0000000);
            rn.left = 32; rn.top = 30; rn.right = 560; rn.bottom = 74;
            draw_text(dev, "练习模式 PRACTICE MODE - 0分结算", &rn, 0xFFFFE0A0);
            overlay_end(dev, s_saved, s_src, s_dst, s_zen, s_light, s_cull,
                        s_vs, s_ps, s_fog, s_scissor, s_decl, s_fvf, s_tex0);
        }
        return;
    }
    /* UI hidden during a hidden playback run (key 5 hides it until section end
     * or key 4 shows it again). */
    if (!InterlockedCompareExchange(&g_ui_visible, 0, 0))
        return;

    if (trace) log_line("render: enter (font=%p)", (void *)g_font);
    overlay_begin(dev, &saved, &src, &dst, &zen, &light, &cull, &vs, &ps, &fog, &scissor,
                  &decl, &fvf, &tex0);
    if (trace) log_line("render: overlay_begin done");

    /* Panel background */
    draw_quad(dev, PANEL_X0, PANEL_Y0, PANEL_X0 + PANEL_W, PANEL_Y0 + PANEL_H, 0xC0000000);

    /* Title */
    {
        RECT r; r.left = (LONG)PANEL_X0 + 20; r.top = (LONG)PANEL_Y0 + 10;
        r.right = (LONG)(PANEL_X0 + PANEL_W); r.bottom = (LONG)(PANEL_Y0 + 50);
        draw_text(dev, "练习模式  PRACTICE MODE", &r, 0xFFE0E0E0);
    }

    /* Speed slider track + fill + thumb */
    draw_quad(dev, SPEED_TRACK_X0, SPEED_TRACK_Y - 3, SPEED_TRACK_X1, SPEED_TRACK_Y + 3, 0xFF404040);
    draw_quad(dev, SPEED_TRACK_X0, SPEED_TRACK_Y - 3, speed_thumb_x(), SPEED_TRACK_Y + 3, 0xFF00C0FF);
    draw_quad(dev, speed_thumb_x() - THUMB_R, SPEED_TRACK_Y - THUMB_R,
              speed_thumb_x() + THUMB_R, SPEED_TRACK_Y + THUMB_R, 0xFFFFFFFF);

    snprintf(buf, sizeof(buf), "倍速 SPEED  %.2fx", g_speed);
    {
        RECT r; r.left = (LONG)SPEED_TRACK_X0; r.top = (LONG)(SPEED_TRACK_Y - 40);
        r.right = (LONG)SPEED_TRACK_X1; r.bottom = (LONG)(SPEED_TRACK_Y - 10);
        draw_text(dev, buf, &r, 0xFFE0E0E0);
    }

    /* Section dual slider: A..B range highlight + two thumbs */
    draw_quad(dev, SPEED_TRACK_X0, SECT_TRACK_Y - 3, SPEED_TRACK_X1, SECT_TRACK_Y + 3, 0xFF404040);
    draw_quad(dev, thumb_a_x(), SECT_TRACK_Y - 3, thumb_b_x(), SECT_TRACK_Y + 3, 0xFFFF8C00);
    draw_quad(dev, thumb_a_x() - THUMB_R, SECT_TRACK_Y - THUMB_R,
              thumb_a_x() + THUMB_R, SECT_TRACK_Y + THUMB_R, 0xFFFFFFFF);
    draw_quad(dev, thumb_b_x() - THUMB_R, SECT_TRACK_Y - THUMB_R,
              thumb_b_x() + THUMB_R, SECT_TRACK_Y + THUMB_R, 0xFFFFFFFF);

    if (g_song_duration_ms > 0) {
        char ta[16], tb[16], tt[16];
        format_mmss(ta, sizeof(ta), (int64_t)(g_section_a * (double)g_song_duration_ms));
        format_mmss(tb, sizeof(tb), (int64_t)(g_section_b * (double)g_song_duration_ms));
        format_mmss(tt, sizeof(tt), g_song_duration_ms);
        snprintf(buf, sizeof(buf), "段落 SECTION  A %s  -  B %s  /  %s", ta, tb, tt);
        {
            RECT r; r.left = (LONG)SPEED_TRACK_X0; r.top = (LONG)(SECT_TRACK_Y - 40);
            r.right = (LONG)SPEED_TRACK_X1; r.bottom = (LONG)(SECT_TRACK_Y - 10);
            draw_text(dev, buf, &r, 0xFFE0E0E0);
        }
        /* Left/right endpoint time labels (0:00 .. total). */
        {
            RECT l, rr;
            l.left = (LONG)SPEED_TRACK_X0; l.top = (LONG)(SECT_TRACK_Y + 12);
            l.right = (LONG)(SPEED_TRACK_X0 + 100); l.bottom = (LONG)(SECT_TRACK_Y + 40);
            draw_text_ex(dev, "0:00", &l, 0xFFB0B0B0, DT_LEFT | DT_TOP | DT_NOCLIP);
            rr.left = (LONG)(SPEED_TRACK_X1 - 120); rr.top = (LONG)(SECT_TRACK_Y + 12);
            rr.right = (LONG)SPEED_TRACK_X1; rr.bottom = (LONG)(SECT_TRACK_Y + 40);
            draw_text_ex(dev, tt, &rr, 0xFFB0B0B0, DT_RIGHT | DT_TOP | DT_NOCLIP);
        }
    } else {
        snprintf(buf, sizeof(buf), "段落 SECTION  A --:--  -  B --:--");
        {
            RECT r; r.left = (LONG)SPEED_TRACK_X0; r.top = (LONG)(SECT_TRACK_Y - 40);
            r.right = (LONG)SPEED_TRACK_X1; r.bottom = (LONG)(SECT_TRACK_Y - 10);
            draw_text(dev, buf, &r, 0xFFE0E0E0);
        }
    }

    /* Buttons */
    {
        D3DCOLOR rc = 0xFF0060C0, xc = 0xFFC00000;
        if (point_in_rect(fx, fy, BTN_RESTART_X0, BTN_RESTART_Y0, BTN_RESTART_X1, BTN_RESTART_Y1)) rc = 0xFF00A0FF;
        if (point_in_rect(fx, fy, BTN_EXIT_X0, BTN_EXIT_Y0, BTN_EXIT_X1, BTN_EXIT_Y1)) xc = 0xFFFF4040;
        draw_quad(dev, BTN_RESTART_X0, BTN_RESTART_Y0, BTN_RESTART_X1, BTN_RESTART_Y1, rc);
        draw_quad(dev, BTN_EXIT_X0, BTN_EXIT_Y0, BTN_EXIT_X1, BTN_EXIT_Y1, xc);
    }
    {
        RECT r; r.left = (LONG)(BTN_RESTART_X0 + 20); r.top = (LONG)(BTN_RESTART_Y0 + 15);
        r.right = (LONG)BTN_RESTART_X1; r.bottom = (LONG)BTN_RESTART_Y1;
        draw_text(dev, "快速重开  RESTART (5)", &r, 0xFFFFFFFF);
    }
    {
        RECT r; r.left = (LONG)(BTN_EXIT_X0 + 20); r.top = (LONG)(BTN_EXIT_Y0 + 15);
        r.right = (LONG)BTN_EXIT_X1; r.bottom = (LONG)BTN_EXIT_Y1;
        draw_text(dev, "退出并结算  EXIT (6)", &r, 0xFFFFFFFF);
    }

    /* Fade overlay (drawn last, on top) */
    if (g_fade_alpha > 0.001f) {
        struct { float x, y, z, rhw; D3DCOLOR c; } v[4];
        unsigned a = (unsigned)(g_fade_alpha * 255.0f);
        D3DCOLOR col = D3DCOLOR_ARGB(a, 0, 0, 0);
        v[0].x = 0; v[0].y = 0; v[0].z = 0; v[0].rhw = 1; v[0].c = col;
        v[1].x = UI_VIRTUAL_W * g_scale_x; v[1].y = 0; v[1].z = 0; v[1].rhw = 1; v[1].c = col;
        v[2].x = 0; v[2].y = UI_VIRTUAL_H * g_scale_y; v[2].z = 0; v[2].rhw = 1; v[2].c = col;
        v[3].x = UI_VIRTUAL_W * g_scale_x; v[3].y = UI_VIRTUAL_H * g_scale_y; v[3].z = 0; v[3].rhw = 1; v[3].c = col;
        dev->lpVtbl->SetTexture(dev, 0, NULL);
        dev->lpVtbl->SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
        dev->lpVtbl->DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0]));
    }

    if (trace) log_line("render: draws done");
    overlay_end(dev, saved, src, dst, zen, light, cull, vs, ps, fog, scissor, decl, fvf, tex0);
    if (trace) { log_line("render: overlay_end done"); trace = 0; }
}

/* ------------------------------------------------------------------------- */
/* Mouse handling (called once per EndScene)                                 */
/* ------------------------------------------------------------------------- */
static void update_mouse(void)
{
    POINT p;
    GetCursorPos(&p);
    if (g_hwnd) ScreenToClient(g_hwnd, &p);
    if (p.x != g_mouse.x || p.y != g_mouse.y) {
        g_mouse = p;
        g_last_mouse_move_ms = GetTickCount();
    }

    {
        LONG down = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ? 1 : 0;
        LONG was = InterlockedExchange(&g_was_mouse_down, down);
        int clicked = down && !was;
        float fx = (float)p.x / g_scale_x, fy = (float)p.y / g_scale_y;

        /* Only accept interaction while practice UI is active AND the game is
         * actually in the Play state (15). This stops clicks made on the
         * reload screen from being queued as a restart (endless restart loop). */
        if (!InterlockedCompareExchange(&g_practice_active, 0, 0) ||
            !InterlockedCompareExchange(&g_in_play, 0, 0) ||
            !InterlockedCompareExchange(&g_ui_visible, 0, 0)) {
            g_dragging_speed = 0;
            g_dragging_a = 0;
            g_dragging_b = 0;
            return;
        }

        if (down) {
            if (g_dragging_speed || point_in_rect(fx, fy, speed_thumb_x() - 12, SPEED_TRACK_Y - 12,
                                                  speed_thumb_x() + 12, SPEED_TRACK_Y + 12))
                g_dragging_speed = 1;
            else if (g_dragging_a || point_in_rect(fx, fy, thumb_a_x() - 12, SECT_TRACK_Y - 12,
                                                   thumb_a_x() + 12, SECT_TRACK_Y + 12))
                g_dragging_a = 1;
            else if (g_dragging_b || point_in_rect(fx, fy, thumb_b_x() - 12, SECT_TRACK_Y - 12,
                                                   thumb_b_x() + 12, SECT_TRACK_Y + 12))
                g_dragging_b = 1;
        } else {
            g_dragging_speed = 0;
            g_dragging_a = 0;
            g_dragging_b = 0;
        }

        if (g_dragging_speed) {
            float t = (fx - SPEED_TRACK_X0) / (SPEED_TRACK_X1 - SPEED_TRACK_X0);
            if (t < 0) t = 0; if (t > 1) t = 1;
            g_speed = SPEED_MIN + t * (SPEED_MAX - SPEED_MIN);
        }
        if (g_dragging_a) {
            float t = (fx - SPEED_TRACK_X0) / (SPEED_TRACK_X1 - SPEED_TRACK_X0);
            if (t < 0) t = 0; if (t > 1) t = 1;
            if (t > g_section_b) t = g_section_b;
            g_section_a = t;
        }
        if (g_dragging_b) {
            float t = (fx - SPEED_TRACK_X0) / (SPEED_TRACK_X1 - SPEED_TRACK_X0);
            if (t < 0) t = 0; if (t > 1) t = 1;
            if (t < g_section_a) t = g_section_a;
            g_section_b = t;
        }

        if (clicked) {
            if (point_in_rect(fx, fy, BTN_RESTART_X0, BTN_RESTART_Y0, BTN_RESTART_X1, BTN_RESTART_Y1)) {
                InterlockedExchange(&g_restart_pending, 1);
                log_line("mouse: quick restart button");
            } else if (point_in_rect(fx, fy, BTN_EXIT_X0, BTN_EXIT_Y0, BTN_EXIT_X1, BTN_EXIT_Y1)) {
                InterlockedExchange(&g_exit_pending, 1);
                log_line("mouse: exit button");
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/* D3D9 chain: Direct3DCreate9 -> CreateDevice -> EndScene/Reset              */
/* ------------------------------------------------------------------------- */
static HRESULT STDMETHODCALLTYPE hooked_CreateDevice(
    IDirect3D9 *self, UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
    DWORD BehaviorFlags, D3DPRESENT_PARAMETERS *pp, IDirect3DDevice9 **out);
static HRESULT STDMETHODCALLTYPE hooked_Reset(IDirect3DDevice9 *self, D3DPRESENT_PARAMETERS *pp);
static HRESULT STDMETHODCALLTYPE hooked_EndScene(IDirect3DDevice9 *self);
static void ensure_ui_resources(void);
static void hook_device(IDirect3DDevice9 *device);

static IDirect3D9 *WINAPI hooked_Direct3DCreate9(UINT sdk)
{
    IDirect3D9 *d3d9 = g_orig_Direct3DCreate9(sdk);
    log_line("Direct3DCreate9 called (sdk=%u, result=0x%08X)",
             (unsigned)sdk, (unsigned)(uintptr_t)d3d9);
    if (d3d9) {
        void **vtbl = *(void ***)d3d9;
        CreateDevice_t create = (CreateDevice_t)vtbl[16];
        if (!g_orig_CreateDevice) {
            MH_CreateHook((LPVOID)create, (LPVOID)&hooked_CreateDevice, (LPVOID *)&g_orig_CreateDevice);
            MH_EnableHook((LPVOID)create);
        }
    }
    return d3d9;
}

static HRESULT STDMETHODCALLTYPE hooked_CreateDevice(
    IDirect3D9 *self, UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
    DWORD BehaviorFlags, D3DPRESENT_PARAMETERS *pp, IDirect3DDevice9 **out)
{
    HRESULT hr = g_orig_CreateDevice(self, Adapter, DeviceType, hFocusWindow,
                                     BehaviorFlags, pp, out);
    if (SUCCEEDED(hr) && out && *out) {
        if (pp) {
            g_scale_x = (pp->BackBufferWidth  > 0) ? (float)pp->BackBufferWidth  / UI_VIRTUAL_W : 1.0f;
            g_scale_y = (pp->BackBufferHeight > 0) ? (float)pp->BackBufferHeight / UI_VIRTUAL_H : 1.0f;
        }
        g_hwnd = hFocusWindow;
        hook_device(*out);
    }
    return hr;
}

/* Fallback capture point: the game also registers its D3D9 device with Cg via
 * cgD3D9SetDevice (cgD3D9.dll, __cdecl). If Direct3DCreate9 was somehow missed
 * (e.g. this DLL was injected into an already-running game), this still hands
 * us the device pointer. */
static void __cdecl hooked_cgD3D9SetDevice(IDirect3DDevice9 *device)
{
    hook_device(device);
    if (g_orig_cgD3D9SetDevice) g_orig_cgD3D9SetDevice(device);
}

static void hook_device(IDirect3DDevice9 *device)
{
    void **vtbl;
    EndScene_t es;
    Reset_t rst;
    D3DVIEWPORT9 vp;
    D3DDEVICE_CREATION_PARAMETERS cp;

    if (!device) return;
    g_device = device;
    memset(&vp, 0, sizeof(vp));
    memset(&cp, 0, sizeof(cp));

    if (device->lpVtbl->GetCreationParameters(device, &cp) == D3D_OK && cp.hFocusWindow)
        g_hwnd = cp.hFocusWindow;
    if (device->lpVtbl->GetViewport(device, &vp) == D3D_OK && vp.Width > 0 && vp.Height > 0) {
        g_scale_x = (float)vp.Width  / UI_VIRTUAL_W;
        g_scale_y = (float)vp.Height / UI_VIRTUAL_H;
    }
    log_line("overlay device hooked: viewport %ux%u (scale %.3f x %.3f)",
             (unsigned)vp.Width, (unsigned)vp.Height, g_scale_x, g_scale_y);

    vtbl = *(void ***)device;
    es  = (EndScene_t)vtbl[42];
    rst = (Reset_t)vtbl[16];
    if (!g_orig_EndScene)
        MH_CreateHook((LPVOID)es, (LPVOID)&hooked_EndScene, (LPVOID *)&g_orig_EndScene);
    if (!g_orig_Reset)
        MH_CreateHook((LPVOID)rst, (LPVOID)&hooked_Reset, (LPVOID *)&g_orig_Reset);
    MH_EnableHook(MH_ALL_HOOKS);
    InterlockedExchange(&g_d3d_ready, 1);
}

static HRESULT STDMETHODCALLTYPE hooked_Reset(IDirect3DDevice9 *self, D3DPRESENT_PARAMETERS *pp)
{
    if (pp) {
        g_scale_x = (pp->BackBufferWidth  > 0) ? (float)pp->BackBufferWidth  / UI_VIRTUAL_W : 1.0f;
        g_scale_y = (pp->BackBufferHeight > 0) ? (float)pp->BackBufferHeight / UI_VIRTUAL_H : 1.0f;
    }
    return g_orig_Reset(self, pp);
}

static HRESULT STDMETHODCALLTYPE hooked_EndScene(IDirect3DDevice9 *self)
{
    ensure_ui_resources();
    update_mouse();
    /* Draw INSIDE the game's own scene (before original EndScene). This is the
     * proven non-crashing path. The black screen was fixed by disabling the
     * game's bound vertex/pixel shaders (Cg) in overlay_begin, so our XYZRHW
     * quads go through the fixed-function pipeline instead of the game's
     * shader/post-process passes. */
    render_overlay(self);
    return g_orig_EndScene(self);
}

/* ------------------------------------------------------------------------- */
/* D3DX helpers (lazy init, loaded from d3dx9_43.dll)                        */
/* ------------------------------------------------------------------------- */
static void ensure_ui_resources(void)
{
    HMODULE d3dx;
    static int font_fail_logged = 0;
    if (g_font || !g_device) return;
    d3dx = GetModuleHandleA("d3dx9_43.dll");
    if (!d3dx) d3dx = LoadLibraryA("d3dx9_43.dll");
    if (!d3dx) { log_line("d3dx9_43.dll unavailable; UI text disabled"); return; }
    g_D3DXCreateFontA = (D3DXCreateFontA_t)(uintptr_t)GetProcAddress(d3dx, "D3DXCreateFontA");
    g_D3DXCreateTextureFromFileA = (D3DXCreateTextureFromFileA_t)(uintptr_t)
        GetProcAddress(d3dx, "D3DXCreateTextureFromFileA");
    if (g_D3DXCreateFontA) {
        int font_h = (int)(20.0f * g_scale_y + 0.5f);
        HRESULT hr;
        if (font_h < 12) font_h = 12;
        hr = g_D3DXCreateFontA(g_device, font_h, 0, FW_NORMAL, 1, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, DEFAULT_QUALITY,
                               DEFAULT_PITCH | FF_DONTCARE, "Microsoft YaHei", &g_font);
        if (g_font)
            log_line("D3DX font created (height=%d)", font_h);
        else if (!font_fail_logged) {
            font_fail_logged = 1;
            log_line("D3DXCreateFontA failed: hr=0x%08X", (unsigned)hr);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Practice mode entry / exit / restart                                      */
/* ------------------------------------------------------------------------- */
static void set_music_volume(void *music, float vol);

static void enter_practice(void *music)
{
    int was_active = (int)InterlockedExchange(&g_practice_active, 1);
    if (!was_active) {
        InterlockedExchange(&g_ui_visible, 1);
        InterlockedExchange(&g_fading_in, 1);
        InterlockedExchange(&g_fading_out, 0);
        g_fade_alpha = 1.0f;
        InterlockedExchange(&g_exit_pending, 0);
        InterlockedExchange(&g_section_end_hit, 0);
        g_fade_start_ms = GetTickCount();
        log_line("practice mode ON (speed=%.3f, A=%.3f B=%.3f)",
                 g_speed, g_section_a, g_section_b);
        if (g_probe) probe_objects(music);
        apply_speed(music, g_speed);
    } else {
        /* Hidden playback: key 4 re-shows the UI and pauses the chart again. */
        InterlockedExchange(&g_ui_visible, 1);
        InterlockedExchange(&g_fading_in, 0);
        InterlockedExchange(&g_fading_out, 0);
        g_fade_alpha = 0.0f;
        log_line("practice: key 4 -> show UI, freeze timeline");
    }
    /* Requirement: entering practice (key 4) freezes the chart timeline while
     * the player adjusts speed and section with the mouse. The audio is muted
     * so nothing runs ahead; key 5 restarts playback (reload) and unpauses. */
    g_chart_zero_pending = 0;
    InterlockedExchange(&g_chart_frozen, 1);
    set_music_volume(music, 0.0f);
}

static void request_exit(void)
{
    if (InterlockedCompareExchange(&g_practice_active, 0, 0) == 0) return;
    InterlockedExchange(&g_fading_out, 1);
    InterlockedExchange(&g_fading_in, 0);
    g_fade_start_ms = GetTickCount();
    log_line("practice mode exit requested (fade-out then quit)");
}

/* ------------------------------------------------------------------------- */
/* Practice settlement: never record a real score from a practice run        */
/* ------------------------------------------------------------------------- */
/* Score object chain (2.50.0):                                               */
/*   playdata = *(void**)0x1CB969C                                            */
/*   base     = *(uint8_t**)(playdata + 4) + 0x1830                           */
/*   score    = base + 0x18   (0x46D2D2 -> 0x423777)                           */
/* Score getters read +0x2FC (score), +0x300, +0x304 (combo), +0x308 (max),    */
/* +0x30C and per-type arrays at +0x8,+0x9C,+0x130,+0x1C4,+0x258.             */
static uint8_t *score_object_ptr(void)
{
    void *playdata;
    uint8_t *base;
    if (!g_game_base) return NULL;
    playdata = *(void * const *)(uintptr_t)game_va(0x1CB969Cu);
    if (!playdata || !ptr_readable(playdata, 8)) return NULL;
    base = *(uint8_t * const *)((const uint8_t *)playdata + 4);
    if (!base || !ptr_readable(base + 0x1830, 0x314u + 0x20u)) return NULL;
    return base + 0x1830 + 0x18;
}

static int zero_practice_score(const char *why)
{
    static const uint32_t offs[5] = { 0x8, 0x9C, 0x130, 0x1C4, 0x258 };
    uint8_t *p = score_object_ptr();
    int i, j, n = 0;
    if (!p) {
        log_line("zero_score[%s]: score object unavailable", why);
        return 0;
    }
    log_line("zero_score[%s]: obj=%p score=%u combo=%u maxcombo=%u",
             why, p, (unsigned)*(const uint32_t *)(p + 0x2FC),
             (unsigned)*(const uint32_t *)(p + 0x304),
             (unsigned)*(const uint32_t *)(p + 0x308));
    for (i = 0; i < 5; i++) {
        for (j = 0; j < 5; j++) {
            *(volatile uint32_t *)(p + offs[i] + (uint32_t)j * 4u) = 0;
            n++;
        }
    }
    for (j = 0; j < 10; j++) {
        *(volatile uint32_t *)(p + 0x2E8 + (uint32_t)j * 4u) = 0;
        n++;
    }
    log_line("zero_score[%s]: cleared %d dwords", why, n);
    return 1;
}

/* Sound vt+0x54 (0x125A100) sets playback volume (not speed). */
static void set_sound_volume(void *sound, float vol)
{
    sound_setrate_fn_t setv;
    if (!sound || !g_game_base) return;
    setv = (sound_setrate_fn_t)(*(void ***)sound)[0x54 / 4];
    if (setv) setv(sound, vol);
}

static void set_music_volume(void *music, float vol)
{
    uint32_t slot;
    void *sound;
    sound_setrate_fn_t setv;
    if (!music || !g_game_base) return;
    slot = *(volatile uint32_t *)((uint8_t *)music + SOUND_HANDLE_OFFSET);
    if (slot == 0 || slot == 0xFFFFFFFFu) return;
    sound = music_sound_by_slot(slot, NULL);
    if (!sound) return;
    setv = (sound_setrate_fn_t)(*(void ***)sound)[0x54 / 4];
    if (setv) setv(sound, vol);
}

/* Current playback position (ms) of the music Sound, via Sound vt+0x48
 * (0x1259800 -> driver gettime). Returns -1 when unavailable. */
static int64_t music_current_ms(void)
{
    uint32_t slot, h = 0;
    void *sound;
    if (!g_play_music || !g_game_base) return -1;
    slot = *(volatile uint32_t *)((uint8_t *)g_play_music + SOUND_HANDLE_OFFSET);
    if (slot == 0 || slot == 0xFFFFFFFFu) return -1;
    sound = music_sound_by_slot(slot, &h);
    if (!sound) return -1;
    {
        void **svt = *(void ***)sound;
        if (svt && ptr_readable(&svt[0x48 / 4], 4)) {
            sound_length_fn_t gl = (sound_length_fn_t)svt[0x48 / 4];
            if (gl) return gl(sound);
        }
    }
    return -1;
}

static void finish_exit(void *music)
{
    /* Mirror the game's natural single-player song-end path:
     *   0xDD4392: push 1; mov ecx, esi; call 0x44AACF; mov [esi+0x14], 0x11
     * That means call 0xDDA390(self, 1) then set pending = 17 (PartyEnd),
     * which proceeds to result flow -> song select. */
    if (g_game_base && music) {
        music_finish_fn_t finish = (music_finish_fn_t)game_va(0xDDA390u);
        /* PlayFinish (state 18, 0xDD3E10) blocks at 0xDD3E40 while
         * byte [music+0x511] == 0 (it waits for Sound/movie to drain).
         * Set the flag so the exit proceeds to PartyEnd -> result flow. */
        *(volatile uint8_t *)((uint8_t *)music + 0x511) = 1;
        log_line("finish_exit: set music+0x511=1");
        zero_practice_score("exit");
        InterlockedExchange(&g_result_note, 1);
        g_result_note_until = GetTickCount() + 10000u;
        InterlockedExchange(&g_section_end_hit, 0);
        InterlockedExchange(&g_chart_frozen, 0);
        InterlockedExchange(&g_chart_base_pending, 0);
        InterlockedExchange(&g_audio_start_ms, -1);
        finish(music, 1);
    }
    InterlockedExchange(&g_in_play, 0);
    InterlockedExchange(&g_restart_pending, 0);
    write_state(music, PENDING_STATE_OFFSET, PARTY_END_STATE);
    InterlockedExchange(&g_practice_active, 0);
    InterlockedExchange(&g_exit_pending, 0);
    InterlockedExchange(&g_fading_in, 0);
    InterlockedExchange(&g_fading_out, 0);
    g_fade_alpha = 0.0f;
    InterlockedExchange(&g_ui_visible, 0);
    log_line("practice mode exited: entering result flow");
}

/* ------------------------------------------------------------------------- */
/* Chart timeline speed scaling                                              */
/* ------------------------------------------------------------------------- */
/* 0xDD7720 (called each frame from 0xDDA6F0) computes the chart time:
 *   [music+0x134] = ([music+0x84] + elapsed_ms) * 0.06f
 * where elapsed_ms comes from the stopwatch at music+0xAC (0x101A7A0), which
 * is real wall-clock time. Audio frequency-ratio speed changes therefore
 * never moved the notes. Hook the stopwatch getter and, for the music's own
 * stopwatch only, return the integral of speed over real elapsed time so the
 * chart timeline follows the sped-up/slowed audio continuously. */
static int __fastcall hooked_stopwatch_elapsed(void *self)
{
    int raw;
    if (!g_stopwatch_original) return 0;
    raw = g_stopwatch_original(self);
    if (!self || !g_play_music ||
        (uint8_t *)self != (uint8_t *)g_play_music + 0xAC)
        return raw;
    if (g_chart_hook_calls < 20) {
        g_chart_hook_calls++;
        log_line("chart clock: raw=%d speed=%.3f active=%d in_play=%d",
                 raw, g_speed,
                 (int)InterlockedCompareExchange(&g_practice_active, 0, 0),
                 (int)InterlockedCompareExchange(&g_in_play, 0, 0));
    }
    if (!InterlockedCompareExchange(&g_practice_active, 0, 0)) {
        g_chart_clock_ready = 0;
        return raw;
    }
    if (!g_chart_clock_ready || raw < g_chart_last_raw_ms) {
        g_chart_clock_ready = 1;
        g_chart_last_raw_ms = raw;
        if (g_chart_zero_pending) {
            /* After a section-A seek the scaled elapsed time starts at 0 so
             * the chart timeline is exactly base (A) when playback resumes. */
            g_chart_zero_pending = 0;
            g_chart_scaled_ms = 0.0;
        } else {
            g_chart_scaled_ms = (double)raw;
        }
        return (int)g_chart_scaled_ms;
    }
    if (InterlockedCompareExchange(&g_chart_frozen, 0, 0)) {
        /* Paused for adjustment (key 4): consume real time but keep the chart
         * timeline completely still. Audio is muted in enter_practice(). */
        g_chart_last_raw_ms = raw;
        return (int)g_chart_scaled_ms;
    }
    {
        int delta = raw - g_chart_last_raw_ms;
        g_chart_last_raw_ms = raw;
        g_chart_scaled_ms += (double)delta * (double)g_speed;
    }
    if (g_chart_scaled_ms < 0.0) g_chart_scaled_ms = 0.0;
    if (g_song_duration_ms > 0 && g_play_music) {
        /* Absolute chart time = base ([music+0x84], set to A on seek) +
         * scaled elapsed time; compare B against the absolute time. */
        double base_ms = (double)*(volatile float *)((uint8_t *)g_play_music + 0x84);
        double total_ms = base_ms + g_chart_scaled_ms;
        double b_ms = (double)g_song_duration_ms * (double)g_section_b;
        if (b_ms > 0.0 && total_ms >= b_ms) {
            g_chart_scaled_ms = b_ms - base_ms;
            if (g_chart_scaled_ms < 0.0) g_chart_scaled_ms = 0.0;
            if (!InterlockedExchange(&g_section_end_hit, 1)) {
                log_line("section B reached: chart clock frozen at %.0f ms (base=%.0f scaled=%.0f B=%.3f)",
                         b_ms, base_ms, g_chart_scaled_ms, (double)g_section_b);
                set_music_volume(g_play_music, 0.0f);
            }
            /* Section playback finished: bring the practice UI back. */
            InterlockedExchange(&g_ui_visible, 1);
        } else if (b_ms > 0.0 && InterlockedCompareExchange(&g_section_end_hit, 0, 0) &&
                   total_ms < b_ms - 1.0) {
            InterlockedExchange(&g_section_end_hit, 0);
            log_line("section B moved past: chart clock resumes");
            set_music_volume(g_play_music, 1.0f);
        }
    }
    return (int)g_chart_scaled_ms;
}

static void install_chart_clock_hook(void)
{
    if (g_stopwatch_original || !g_game_base) return;
    if (MH_CreateHook((LPVOID)game_va(0x101A7A0u), (LPVOID)&hooked_stopwatch_elapsed,
                      (LPVOID *)&g_stopwatch_original) == MH_OK) {
        MH_EnableHook((LPVOID)game_va(0x101A7A0u));
        log_line("chart stopwatch hooked @ 0x%08X", (unsigned)game_va(0x101A7A0u));
    } else {
        log_line("MH_CreateHook(chart stopwatch) failed");
    }
}

/* Called once the section-A audio seek has actually been written to the
 * playing player. Unfreezes the chart timeline (from scaled=0, i.e. at A) and
 * restores audio volume; both sides then start their section together. */
static void complete_audio_seek_sync(void)
{
    InterlockedExchange(&g_audio_start_ms, -1);
    InterlockedExchange(&g_audio_seek_started, 0);
    InterlockedExchange(&g_chart_frozen, 0);
    g_chart_clock_ready = 0;
    g_chart_zero_pending = 1;
    g_audio_pending_since = 0;
    if (g_play_music) set_music_volume(g_play_music, 1.0f);
    log_line("audio seek applied: chart unfrozen from A, audio unmuted (audio pos=%I64d ms)",
             music_current_ms());
}

typedef void (__cdecl *player_state10_fn_t)(void *player);
static player_state10_fn_t g_player_state10_original = NULL;

/* AtomExPlayer state-10 ("start") handler, 0x1321198, invoked by the engine's
 * own state machine (cdecl void(player)). Inject the pending section-A start
 * time into [player+0x1A0] right before the original handler reads it, so the
 * engine itself performs the seek and voice start in the normal order. */
static void __cdecl hooked_player_state10(void *player)
{
    if (player && ptr_readable(player, 0x1B4)) {
        uint8_t *p = (uint8_t *)player;
        int32_t target = InterlockedCompareExchange(&g_audio_start_ms, 0, 0);
        record_freq_candidate(player);
        if (target >= 0 &&
            *(const uint32_t *)(p + 0x140) == 48000u &&
            *(const uint32_t *)(p + 0x178) <= 1u) {
            set_player_start_time(player, (uint32_t)target);
            InterlockedExchange(&g_audio_seek_started, 1);
        }
    }
    if (g_player_state10_original) g_player_state10_original(player);
    /* Do not complete the sync here (audio-system internal state handler):
     * calling volume setters / logging in this path causes audible tearing.
     * hooked_play_update() completes it on the next game frame. */
}

static void install_player_state10_hook(void)
{
    if (g_player_state10_original || !g_game_base) return;
    if (MH_CreateHook((LPVOID)game_va(0x1321198u), (LPVOID)&hooked_player_state10,
                      (LPVOID *)&g_player_state10_original) == MH_OK) {
        MH_EnableHook((LPVOID)game_va(0x1321198u));
        log_line("player start handler hooked @ 0x%08X", (unsigned)game_va(0x1321198u));
    } else {
        log_line("MH_CreateHook(player start) failed");
    }
}

/* Sound::Play (Sound vt+0x24, 0x12599E0, __thiscall no stack args).
 * A quick restart allocates a new cue player and overwrites [sound+4] with the
 * new driver handle inside Play, so the start time must be written to the
 * *new* player right after the original call returns, before the audio update
 * consumes [player+0x1A0]. */
static void __fastcall hooked_sound_play(void *self, void *edx)
{
    (void)edx;
    if (g_sound_play_original)
        g_sound_play_original(self);
    if (self && g_play_music) {
        int32_t target = InterlockedCompareExchange(&g_audio_start_ms, 0, 0);
        if (target >= 0) {
            uint32_t slot = *(volatile uint32_t *)((uint8_t *)g_play_music + SOUND_HANDLE_OFFSET);
            uint32_t h = 0;
            void *msound = (slot != 0 && slot != 0xFFFFFFFFu) ? music_sound_by_slot(slot, &h) : NULL;
            if (msound == self) {
                uint32_t new_h = *(volatile uint32_t *)((uint8_t *)self + 4);
                void *leaf = driver_leaf_for(new_h, NULL);
                void *obj = freq_object_of_leaf(leaf);
                /* Keep the fresh sound silent until its seek is in place so
                 * the player never hears the intro before jumping to A. */
                set_sound_volume(self, 0.0f);
                /* The hooked engine state-10 handler injects +0x1A0 right
                 * before the engine consumes it; nothing to pre-seed here. */
                log_line("Sound::Play hook: music sound=%p handle=0x%X pending start=%d ms (obj=%p cands=%d)",
                         self, new_h, target, obj, g_freq_cand_count);
                g_start_probe_at = GetTickCount() + 700;
            }
        }
    }
}

static void install_sound_play_hook(void)
{
    if (g_sound_play_original || !g_game_base) return;
    if (MH_CreateHook((LPVOID)game_va(0x12599E0u), (LPVOID)&hooked_sound_play,
                      (LPVOID *)&g_sound_play_original) == MH_OK) {
        MH_EnableHook((LPVOID)game_va(0x12599E0u));
        log_line("Sound::Play hooked @ 0x%08X", (unsigned)game_va(0x12599E0u));
    } else {
        log_line("MH_CreateHook(Sound::Play) failed");
    }
}

/* Candidate discovery: the engine itself hands us every AtomExPlayer pointer
 * through its own hooks, so no memory scanning is needed any more.
 *   0x131EEFB  player reset (cdecl void(player))
 *   0x1320AED  per-player update callback (cdecl void(arg1, player))
 * Both are hooked before the sound system creates its player pool. */
typedef void (__cdecl *player_reset_fn_t)(void *player);
static player_reset_fn_t g_player_reset_original = NULL;
static void __cdecl hooked_player_reset(void *player)
{
    if (g_player_reset_original) g_player_reset_original(player);
    record_freq_candidate(player);
}

static void install_player_candidate_hooks(void)
{
    if (!g_game_base) return;
    if (!g_player_reset_original) {
        if (MH_CreateHook((LPVOID)game_va(0x131EEFBu), (LPVOID)&hooked_player_reset,
                          (LPVOID *)&g_player_reset_original) == MH_OK) {
            MH_EnableHook((LPVOID)game_va(0x131EEFBu));
            log_line("player reset hooked @ 0x%08X", (unsigned)game_va(0x131EEFBu));
        } else {
            log_line("MH_CreateHook(player reset) failed");
        }
    }
    /* The per-player update callback (0x1320AED) fires for hundreds of
     * players every engine frame. Hooking it to record candidates put
     * VirtualQuery() syscalls on the audio update path and caused audible
     * tearing, so it is no longer hooked: players are recorded on reset,
     * on the frequency setter and in the state-10 start handler instead. */
}

/* ------------------------------------------------------------------------- */
/* Hooks                                                                     */
/* ------------------------------------------------------------------------- */
static void update_fade(void);

static void *__fastcall hooked_play_update(void *self, void *edx)
{
    void *result;
    int32_t current;
    int32_t pending;
    int32_t enter_ev, restart_ev, exit_ev;

    (void)edx;
    if (!g_play_original || !self) return NULL;

    current = read_state(self, CURRENT_STATE_OFFSET);
    if (current == PLAY_STATE)
        InterlockedExchange(&g_result_note, 0);
    if (current != PLAY_STATE) {
        /* Left gameplay: reset all transient practice flags. */
        InterlockedExchange(&g_in_play, 0);
        InterlockedExchange(&g_practice_active, 0);
        InterlockedExchange(&g_exit_pending, 0);
        InterlockedExchange(&g_restart_pending, 0);
        InterlockedExchange(&g_fading_in, 0);
        InterlockedExchange(&g_fading_out, 0);
        g_fade_alpha = 0.0f;
        InterlockedExchange(&g_ui_visible, 0);
        g_song_duration_ms = 0;
        g_duration_last_try_ms = 0;
        g_speed_applied = -1.0f;
        g_speed_handle = 0;
        g_duration_handle = 0;
        g_chart_clock_ready = 0;
        g_chart_zero_pending = 0;
        InterlockedExchange(&g_section_end_hit, 0);
        InterlockedExchange(&g_chart_frozen, 0);
        InterlockedExchange(&g_chart_base_pending, 0);
        InterlockedExchange(&g_audio_start_ms, -1);
        InterlockedExchange(&g_audio_seek_started, 0);
    }

    if (g_play_music != self) {
        g_play_music = self;
        g_chart_clock_ready = 0;
    }

    if (read_state(self, CURRENT_STATE_OFFSET) == PLAY_STATE &&
        InterlockedCompareExchange(&g_chart_base_pending, 0, 0)) {
        float base = (float)InterlockedCompareExchange(&g_chart_base_ms, 0, 0);
        *(volatile float *)((uint8_t *)self + 0x84) = base;
        InterlockedExchange(&g_chart_base_pending, 0);
        g_chart_clock_ready = 0;
        /* The timeout for the audio seek must be measured from the moment the
         * Play state is entered, not from the restart request (fast-path
         * transitions can take several seconds before Play begins). */
        if (InterlockedCompareExchange(&g_audio_start_ms, 0, 0) >= 0)
            g_audio_pending_since = GetTickCount();
        log_line("chart base applied: %.0f ms", (double)base);
    }

    result = g_play_original(self, NULL);

    current = read_state(self, CURRENT_STATE_OFFSET);
    pending = read_state(self, PENDING_STATE_OFFSET);

    if (current == PLAY_STATE && pending == PARTY_END_STATE &&
        InterlockedCompareExchange(&g_practice_active, 0, 0)) {
        zero_practice_score("natural-end");
        InterlockedExchange(&g_result_note, 1);
        g_result_note_until = GetTickCount() + 10000u;
    }

    if (current == PLAY_STATE) {
        /* Input is only accepted while no transition is pending. */
        InterlockedExchange(&g_in_play, (pending < 0) ? 1 : 0);

        /* Advance fade-in/out animation each game frame. */
        update_fade();

        /* Practice active: detect duration once and re-apply speed on change. */
        if (InterlockedCompareExchange(&g_practice_active, 0, 0)) {
            uint32_t h;
            DWORD now_ms = GetTickCount();
            h = *(volatile uint32_t *)((uint8_t *)self + SOUND_HANDLE_OFFSET);
            if (h != g_duration_handle) {
                g_duration_handle = h;
                g_song_duration_ms = 0;
                g_duration_last_try_ms = 0;
            }
            if (g_song_duration_ms == 0 && (g_duration_last_try_ms == 0 || now_ms - g_duration_last_try_ms > 1000)) {
                g_duration_last_try_ms = now_ms;
                g_song_duration_ms = detect_song_duration_ms(self);
                log_line("song duration: %I64d ms", g_song_duration_ms);
            }
            if (g_speed != g_speed_applied || h != g_speed_handle) {
                apply_speed(self, g_speed);
            }
            if (g_probe && now_ms - g_last_speed_probe_ms >= 1000) {
                g_last_speed_probe_ms = now_ms;
                probe_speed_state(h, "periodic");
            }
            if (now_ms - g_last_speed_reassert_ms >= 250) {
                g_last_speed_reassert_ms = now_ms;
                reassert_speed(self);
                if (g_start_probe_at && (int32_t)(now_ms - g_start_probe_at) >= 0) {
                    g_start_probe_at = 0;
                    probe_start_state();
                }
            }
            /* Section-A seek sync: retry every frame until the new music player
             * is active and the seek lands; the chart stays frozen until then
             * (with a 3 s timeout so playback can never stay stuck). */
            {
                int32_t pending_start = InterlockedCompareExchange(&g_audio_start_ms, 0, 0);
                if (pending_start >= 0) {
                    if (InterlockedCompareExchange(&g_audio_seek_started, 0, 0)) {
                        complete_audio_seek_sync();
                        g_start_probe_at = now_ms + 700;
                    } else if ((int32_t)(now_ms - g_audio_pending_since) > 3000) {
                        log_line("audio seek timeout after %u ms: unfreezing chart",
                                 (unsigned)(now_ms - g_audio_pending_since));
                        InterlockedExchange(&g_audio_start_ms, -1);
                        InterlockedExchange(&g_audio_seek_started, 0);
                        InterlockedExchange(&g_chart_frozen, 0);
                        g_chart_clock_ready = 0;
                        g_chart_zero_pending = 1;
                        set_music_volume(self, 1.0f);
                    }
                }
            }
        }

        /* Poll hotkeys (edge-triggered) only while no transition is pending. */
        if (pending < 0) {
            enter_ev   = key_edge(&g_key_enter_down,   g_hotkey_enter);
            restart_ev = key_edge(&g_key_restart_down, g_hotkey_restart);
            exit_ev    = key_edge(&g_key_exit_down,    g_hotkey_exit);

            if (enter_ev) {
                enter_practice(self);
                InterlockedExchange(&g_restart_pending, 0);
            }
            if (restart_ev && InterlockedCompareExchange(&g_practice_active, 0, 0)) {
                InterlockedExchange(&g_restart_pending, 1);
                log_line("hotkey restart (5)");
            }
            if (exit_ev && InterlockedCompareExchange(&g_practice_active, 0, 0)) {
                request_exit();
            }
        }

        /* Quick restart: mirror duolinguo.dll's fast restart: re-run the
         * game's PlayMusic start routine (0xDD1500) and jump straight to
         * state 4 (0.5s wait -> state 5 or 8 -> ... -> Play). No Load-state
         * reload, so no multi-second stutter. */
        if (InterlockedExchange(&g_restart_pending, 0)) {
            float a = g_section_a;
            InterlockedExchange(&g_in_play, 0);
            InterlockedExchange(&g_exit_pending, 0);
            InterlockedExchange(&g_fading_in, 0);
            InterlockedExchange(&g_fading_out, 0);
            g_fade_alpha = 0.0f;
            InterlockedExchange(&g_section_end_hit, 0);
            InterlockedExchange(&g_ui_visible, 0);
            g_chart_clock_ready = 0;
            log_line("quick restart: seek target A=%.3f", a);
            seek_to(self, a);
            {
                music_play_start_fn_t play_start =
                    (music_play_start_fn_t)game_va(0xDD1500u);
                if (play_start) {
                    log_line("quick restart: fast path (PlayMusic start + state 4)");
                    play_start(self);
                    write_state(self, CURRENT_STATE_OFFSET, 4);
                    /* Force speed and duration to be re-applied on the new Play. */
                    g_speed_applied = -1.0f;
                    g_speed_handle = 0;
                    g_duration_last_try_ms = 0;
                    g_duration_handle = 0;
                    g_chart_clock_ready = 0;
                } else {
                    write_state(self, PENDING_STATE_OFFSET, PARTY_WAIT_STATE);
                    InterlockedExchange(&g_restart_active_shadow, 1);
                }
            }
        }

        /* Exit: fade-out, then quit to result flow. */
        if (InterlockedCompareExchange(&g_exit_pending, 0, 0)) {
            finish_exit(self);
        }
    } else {
        InterlockedExchange(&g_in_play, 0);
    }

    return result;
}

static void *__fastcall hooked_party_wait_update(void *self, void *edx)
{
    int32_t current;
    (void)edx;
    if (!g_party_wait_original || !self) return NULL;

    current = read_state(self, CURRENT_STATE_OFFSET);
    if (current == PARTY_WAIT_STATE && InterlockedExchange(&g_restart_active_shadow, 0)) {
        /* Quick-restart path: skip the result flow and reload the song. */
        write_state(self, PENDING_STATE_OFFSET, LOAD_STATE);
        log_line("quick restart: entering Load state (reload song)");
        return NULL;
    }
    if (current != PARTY_WAIT_STATE)
        InterlockedExchange(&g_restart_active_shadow, 0);
    return g_party_wait_original(self, NULL);
}

/* ------------------------------------------------------------------------- */
/* Fade animation update (called from a lightweight per-frame source below)  */
/* ------------------------------------------------------------------------- */
static void update_fade(void)
{
    DWORD now = GetTickCount();
    DWORD elapsed = now - g_fade_start_ms;
    float t = (g_fade_ms == 0) ? 1.0f : (float)elapsed / (float)g_fade_ms;
    if (t > 1.0f) t = 1.0f;

    if (InterlockedCompareExchange(&g_fading_in, 0, 0)) {
        g_fade_alpha = 1.0f - t;
        if (t >= 1.0f) {
            InterlockedExchange(&g_fading_in, 0);
            g_fade_alpha = 0.0f;
        }
    } else if (InterlockedCompareExchange(&g_fading_out, 0, 0)) {
        g_fade_alpha = t;
        if (t >= 1.0f) {
            /* fade-out complete: trigger the actual exit next play-update. */
            InterlockedExchange(&g_fading_out, 0);
            InterlockedExchange(&g_exit_pending, 1);
            g_fade_alpha = 1.0f;
        }
    } else {
        /* No active fade (interrupted by restart/exit/state change):
         * never leave a stale intermediate alpha on screen. */
        g_fade_alpha = 0.0f;
    }
}

/* ------------------------------------------------------------------------- */
/* Hook installation                                                         */
/* ------------------------------------------------------------------------- */
static int install_hooks(const GameModule *game)
{
    Signature play_255 = { PLAY_UPDATE_255_PATTERN, PLAY_UPDATE_255_MASK, sizeof(PLAY_UPDATE_255_PATTERN) };
    Signature play = { PLAY_UPDATE_PATTERN, PLAY_UPDATE_MASK, sizeof(PLAY_UPDATE_PATTERN) };
    Signature party = { PARTY_WAIT_UPDATE_PATTERN, PARTY_WAIT_UPDATE_MASK, sizeof(PARTY_WAIT_UPDATE_PATTERN) };
    Signature play_signatures[2];
    uintptr_t play_target, party_target;
    MH_STATUS status;

    g_game_base = game->base;

    play_signatures[0] = play_255;
    play_signatures[1] = play;

    play_target = find_update_function(game, play_signatures, 2,
                                       KNOWN_PLAY_UPDATE_RVAS,
                                       sizeof(KNOWN_PLAY_UPDATE_RVAS) / sizeof(KNOWN_PLAY_UPDATE_RVAS[0]));
    if (!play_target) { log_line("failed to find PlayMusic update signature"); return 0; }
    party_target = find_update_function(game, &party, 1,
                                        KNOWN_PARTY_WAIT_UPDATE_RVAS,
                                        sizeof(KNOWN_PARTY_WAIT_UPDATE_RVAS) / sizeof(KNOWN_PARTY_WAIT_UPDATE_RVAS[0]));
    if (!party_target) { log_line("failed to find PartyWait update signature"); return 0; }

    log_line("PlayMusic update target: 0x%08X", (unsigned)play_target);
    log_line("PartyWait update target: 0x%08X", (unsigned)party_target);

    status = MH_Initialize();
    if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
        log_line("MH_Initialize failed: %s", MH_StatusToString(status));
        return 0;
    }

    if (MH_CreateHook((LPVOID)play_target, (LPVOID)&hooked_play_update, (LPVOID *)&g_play_original) != MH_OK) {
        log_line("MH_CreateHook(PlayMusic) failed"); return 0;
    }
    if (MH_CreateHook((LPVOID)party_target, (LPVOID)&hooked_party_wait_update, (LPVOID *)&g_party_wait_original) != MH_OK) {
        log_line("MH_CreateHook(PartyWait) failed"); return 0;
    }
    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        log_line("MH_EnableHook failed"); return 0;
    }

    InterlockedExchange(&g_hooks_ready, 1);
    return 1;
}

/* Install the Direct3DCreate9 hook. Idempotent and safe to call from DllMain:
 * it uses only GetModuleHandle/GetProcAddress/MinHook (no LoadLibrary), so it
 * can run before the game's main thread creates its D3D9 device. d3d9.dll is a
 * static import of chusanApp.exe, so it is already mapped when DllMain runs. */
static void install_d3d9_hook(void)
{
    HMODULE d3d9;
    Direct3DCreate9_t create9;
    MH_STATUS s;

    if (g_orig_Direct3DCreate9) return;  /* already hooked */

    d3d9 = GetModuleHandleA("d3d9.dll");
    if (!d3d9) { log_line("d3d9.dll not loaded; overlay disabled"); return; }
    create9 = (Direct3DCreate9_t)(uintptr_t)GetProcAddress(d3d9, "Direct3DCreate9");
    if (!create9) { log_line("Direct3DCreate9 not found"); return; }

    s = MH_Initialize();
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED) {
        log_line("MH_Initialize failed (d3d9): %s", MH_StatusToString(s));
        return;
    }
    s = MH_CreateHook((LPVOID)create9, (LPVOID)&hooked_Direct3DCreate9, (LPVOID *)&g_orig_Direct3DCreate9);
    if (s != MH_OK) { log_line("MH_CreateHook(Direct3DCreate9) failed: %s", MH_StatusToString(s)); return; }
    s = MH_EnableHook((LPVOID)create9);
    log_line("Direct3DCreate9 hooked @ 0x%08X (%s)",
             (unsigned)(uintptr_t)create9, MH_StatusToString(s));
}

/* Install the cgD3D9SetDevice hook (a second capture point for the device). */
static void hook_cg_setdevice(void)
{
    HMODULE cg;
    cgD3D9SetDevice_t fn;

    if (g_orig_cgD3D9SetDevice) return;  /* already hooked */
    cg = GetModuleHandleA("cgD3D9.dll");
    if (!cg) { log_line("cgD3D9.dll not loaded; Cg fallback disabled"); return; }
    fn = (cgD3D9SetDevice_t)(uintptr_t)GetProcAddress(cg, "cgD3D9SetDevice");
    if (!fn) { log_line("cgD3D9SetDevice not found"); return; }
    if (MH_CreateHook((LPVOID)fn, (LPVOID)&hooked_cgD3D9SetDevice, (LPVOID *)&g_orig_cgD3D9SetDevice) != MH_OK) {
        log_line("MH_CreateHook(cgD3D9SetDevice) failed"); return;
    }
    MH_EnableHook((LPVOID)fn);
    log_line("cgD3D9SetDevice hooked @ 0x%08X", (unsigned)(uintptr_t)fn);
}

/* Capture .c2s paths by hooking kernel32!CreateFileA/CreateFileW. */
static void install_file_hooks(void)
{
    HMODULE k = GetModuleHandleA("kernel32.dll");
    CreateFileA_t ca;
    CreateFileW_t cw;
    if (!k) return;
    ca = (CreateFileA_t)(uintptr_t)GetProcAddress(k, "CreateFileA");
    cw = (CreateFileW_t)(uintptr_t)GetProcAddress(k, "CreateFileW");
    if (ca && MH_CreateHook((LPVOID)ca, (LPVOID)&hooked_CreateFileA,
                            (LPVOID *)&g_orig_CreateFileA) == MH_OK) {
        MH_EnableHook((LPVOID)ca);
        log_line("CreateFileA hooked (chart tracking)");
    }
    if (cw && MH_CreateHook((LPVOID)cw, (LPVOID)&hooked_CreateFileW,
                            (LPVOID *)&g_orig_CreateFileW) == MH_OK) {
        MH_EnableHook((LPVOID)cw);
        log_line("CreateFileW hooked (chart tracking)");
    }
}

/* ------------------------------------------------------------------------- */
/* DLL entry point                                                           */
/* ------------------------------------------------------------------------- */
static DWORD WINAPI init_thread(LPVOID parameter)
{
    char ini_path[MAX_PATH];
    char log_path[MAX_PATH];
    GameModule game;
    HANDLE clear_log;
    float cfg_speed, cfg_a, cfg_b;

    (void)parameter;

    if (!get_dll_paths(ini_path, sizeof(ini_path))) {
        OutputDebugStringA("chusan_practice: could not resolve DLL path\n");
        return 0;
    }

    strncpy(log_path, g_log_path, sizeof(log_path) - 1);
    log_path[sizeof(log_path) - 1] = '\0';
    clear_log = CreateFileA(log_path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (clear_log != INVALID_HANDLE_VALUE) CloseHandle(clear_log);

    InitializeCriticalSection(&g_log_lock);
    InterlockedExchange(&g_log_ready, 1);
    InitializeCriticalSection(&g_chart_lock);
    InterlockedExchange(&g_chart_lock_ready, 1);

    g_hotkey_enter   = read_int(ini_path, "practice", "enter", DEFAULT_HOTKEY_ENTER);
    g_hotkey_restart = read_int(ini_path, "practice", "restart", DEFAULT_HOTKEY_RESTART);
    g_hotkey_exit    = read_int(ini_path, "practice", "exit", DEFAULT_HOTKEY_EXIT);
    g_fade_ms        = (DWORD)read_int(ini_path, "practice", "fade_ms", FADE_MS_DEFAULT);
    g_probe          = read_int(ini_path, "practice", "probe", 0);

    cfg_speed = read_float(ini_path, "practice", "speed", 1.0f);
    cfg_a     = read_float(ini_path, "practice", "section_a", 0.0f);
    cfg_b     = read_float(ini_path, "practice", "section_b", 1.0f);
    if (cfg_speed < SPEED_MIN) cfg_speed = SPEED_MIN;
    if (cfg_speed > SPEED_MAX) cfg_speed = SPEED_MAX;
    if (cfg_a < 0.0f) cfg_a = 0.0f;
    if (cfg_b > 1.0f) cfg_b = 1.0f;
    if (cfg_a > cfg_b) { float t = cfg_a; cfg_a = cfg_b; cfg_b = t; }
    g_speed = cfg_speed;
    g_section_a = cfg_a;
    g_section_b = cfg_b;

    log_line("chusan_practice starting (pid=%lu)", (unsigned long)GetCurrentProcessId());
    log_line("hotkeys: enter=0x%02X restart=0x%02X exit=0x%02X",
             (unsigned)g_hotkey_enter, (unsigned)g_hotkey_restart, (unsigned)g_hotkey_exit);
    log_line("speed=%.3f section=[%.3f, %.3f] fade_ms=%lu probe=%d",
             g_speed, g_section_a, g_section_b, (unsigned long)g_fade_ms, g_probe);
    log_line("config: %s", ini_path);

    /* D3D9 overlay hooks first (the game creates its device after boot). */
    install_d3d9_hook();
    hook_cg_setdevice();
    if (g_orig_Direct3DCreate9)
        log_line("D3D9 overlay hook active (Direct3DCreate9 captured)");
    else
        log_line("D3D9 overlay hook NOT active (d3d9.dll unavailable)");

    if (!get_game_module(&game)) {
        log_line("could not locate chusanApp.exe image / .text section");
        return 0;
    }
    log_line("game image: base=0x%08X size=0x%lX .text=0x%08X size=0x%lX",
             (unsigned)game.base, (unsigned long)game.size,
             (unsigned)game.text_base, (unsigned long)game.text_size);

    if (!install_hooks(&game)) {
        log_line("hook installation failed; practice mode is NOT active");
        return 0;
    }

    install_file_hooks();
    install_freq_hook();
    install_chart_clock_hook();
    install_sound_play_hook();
    install_player_candidate_hooks();
    install_player_state10_hook();

    log_line("ready: practice mode is active");
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    HANDLE thread;
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        /* Hook Direct3DCreate9 synchronously, before the game's main thread
         * runs and creates its D3D9 device. init_thread is a separate thread
         * and may be scheduled only after the game has already booted; this
         * early hook removes that race. (Logging is not ready yet, so a
         * failure here is silent and re-checked in init_thread.) */
        install_d3d9_hook();
        hook_cg_setdevice();
        thread = CreateThread(NULL, 0, init_thread, NULL, 0, NULL);
        if (thread != NULL) CloseHandle(thread);
    }
    return TRUE;
}
