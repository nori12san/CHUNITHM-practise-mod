/*
 * chusan_restart.c - in-game "restart current song" mod for CHUNITHM NEW/MATE.
 *
 * This is a standalone 32-bit DLL that is injected into chusanApp.exe in
 * addition to the normal chusanhook/duolinguo injection.
 *
 * The state-machine logic (hooking the PlayMusic update function and the
 * PartyWait update function, then forcing Load state) is ported from the
 * RestartSong feature of AppleChu:
 *   https://github.com/MuNET-OSS/AppleChu
 *   packages/applechu/src/gameplay/restart_song.rs (Apache-2.0)
 * See THIRD_PARTY_NOTICES.md and licenses/AppleChu-LICENSE.txt.
 *
 * MinHook (BSD-2-Clause) is used for the two inline hooks.
 */

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "MinHook.h"

#define INI_FILE_NAME  "chusan_restart.ini"
#define LOG_FILE_NAME  "chusan_restart.log"

/* Offsets inside the game's music state object. Confirmed for 2.50.0. */
#define CURRENT_STATE_OFFSET 0x10
#define PENDING_STATE_OFFSET 0x14
#define LOAD_STATE           0
#define PLAY_STATE           15
#define PARTY_WAIT_STATE     16

/* Default: the main-row '0' key (VK_0 = 0x30). Keys 1/2/3 are taken by
 * segatools' test/service/coin bindings; the optional [ir] keys are
 * 0x34..0x39. */
#define DEFAULT_HOTKEY       0x30

/* ------------------------------------------------------------------------- */
/* Patterns (verified to match this game's chusanApp.exe 2.50.0)             */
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

/* Fallback RVAs for known versions, matching AppleChu's list. */
static const uint32_t KNOWN_PLAY_UPDATE_RVAS[] = { 0x9D42D0, 0x9F5200 };
static const uint32_t KNOWN_PARTY_WAIT_UPDATE_RVAS[] = { 0x9D3BD0, 0x9F4AA0 };

typedef struct {
    const uint8_t *bytes;
    const char *mask;
    size_t length;
} Signature;

/* ------------------------------------------------------------------------- */
/* Globals                                                                   */
/* ------------------------------------------------------------------------- */

typedef void *(__fastcall *update_fn_t)(void *self, void *edx);

static update_fn_t g_play_original = NULL;
static update_fn_t g_party_wait_original = NULL;

static volatile LONG g_restart_active = 0;
static volatile LONG g_key_down = 0;
static int g_hotkey = DEFAULT_HOTKEY;
#ifdef CHUSAN_RESTART_TEST
/* Unit tests use this instead of the real OS keyboard state. */
static volatile LONG g_test_key_down = 0;

__declspec(dllexport) void __cdecl chusan_restart_test_set_key(int down)
{
    InterlockedExchange(&g_test_key_down, down ? 1 : 0);
}
#endif

static char g_log_path[MAX_PATH] = { 0 };
static CRITICAL_SECTION g_log_lock;
static volatile LONG g_log_ready = 0;
static volatile LONG g_hooks_ready = 0;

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
    prefix = snprintf(message, sizeof(message),
                      "[%04u-%02u-%02u %02u:%02u:%02u.%03u] ",
                      (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
                      (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond,
                      (unsigned)st.wMilliseconds);
    if (prefix < 0) prefix = 0;
    if ((size_t)prefix >= sizeof(message)) prefix = (int)sizeof(message) - 1;

    va_start(args, fmt);
    vsnprintf(message + prefix, sizeof(message) - (size_t)prefix, fmt, args);
    va_end(args);

    len = strlen(message);
    if (len + 2 < sizeof(message)) {
        message[len++] = '\r';
        message[len++] = '\n';
        message[len] = '\0';
    }

    h = CreateFileA(g_log_path, FILE_APPEND_DATA,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        WriteFile(h, message, (DWORD)len, &written, NULL);
        CloseHandle(h);
    }

    LeaveCriticalSection(&g_log_lock);
}

/* ------------------------------------------------------------------------- */
/* Paths / configuration                                                      */
/* ------------------------------------------------------------------------- */

static int get_dll_paths(char *ini_path, size_t ini_path_size)
{
    HMODULE self;
    char module_path[MAX_PATH];
    DWORD n;
    char *slash;

    self = NULL;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)(uintptr_t)&get_dll_paths, &self)) {
        return 0;
    }

    n = GetModuleFileNameA(self, module_path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return 0;

    slash = strrchr(module_path, '\\');
    if (!slash)
        slash = strrchr(module_path, '/');
    if (!slash)
        return 0;
    *slash = '\0';

    snprintf(g_log_path, sizeof(g_log_path), "%s\\%s", module_path, LOG_FILE_NAME);
    if (ini_path && ini_path_size > 0)
        snprintf(ini_path, ini_path_size, "%s\\%s", module_path, INI_FILE_NAME);
    return 1;
}

static int read_hotkey(const char *ini_path)
{
    char buf[64];
    char *p;
    char *end;
    int base;
    long value;

    buf[0] = '\0';
    GetPrivateProfileStringA("restart", "hotkey", "", buf, sizeof(buf), ini_path);

    p = buf;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p == '\0')
        return DEFAULT_HOTKEY;

    base = 10;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        base = 16;
        p += 2;
    }

    end = NULL;
    value = strtol(p, &end, base);
    /* Reject empty values, out-of-range values, and invalid text. */
    if (end == p || value <= 0 || value > 0xFF)
        return DEFAULT_HOTKEY;
    return (int)value;
}

/* ------------------------------------------------------------------------- */
/* Game module and signature scanning                                         */
/* ------------------------------------------------------------------------- */

typedef struct {
    uintptr_t base;
    size_t size;
    uintptr_t text_base;
    size_t text_size;
} GameModule;

static int get_game_module(GameModule *game)
{
    HMODULE module;
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS *nt;
    IMAGE_SECTION_HEADER *section;
    WORD i;

    module = GetModuleHandleA(NULL);
    if (!module)
        return 0;

    dos = (IMAGE_DOS_HEADER *)module;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return 0;

    nt = (IMAGE_NT_HEADERS *)((uint8_t *)module + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return 0;
#ifdef _WIN64
    return 0; /* This mod is 32-bit only. */
#endif
    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC)
        return 0;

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

    for (i = 0; i < sig->length; i++) {
        if (sig->mask[i] == 'x' && address[i] != sig->bytes[i])
            return 0;
    }
    return 1;
}

static uintptr_t find_in_region(uintptr_t base, size_t size, const Signature *sig)
{
    const uint8_t *start = (const uint8_t *)base;
    size_t limit;
    size_t i;

    if (base == 0 || sig->length == 0 || size < sig->length)
        return 0;

    limit = size - sig->length;
    for (i = 0; i <= limit; i++) {
        if (start[i] == sig->bytes[0] && matches_signature(start + i, sig))
            return base + i;
    }
    return 0;
}

static uintptr_t find_update_function(const GameModule *game,
                                      const Signature *signatures, size_t signature_count,
                                      const uint32_t *known_rvas, size_t rva_count)
{
    size_t i;

    /* Prefer a signature scan in .text so the mod follows the game code if a
     * future update shifts it. */
    for (i = 0; i < signature_count; i++) {
        uintptr_t hit = find_in_region(game->text_base, game->text_size, &signatures[i]);
        if (hit)
            return hit;
    }

    /* If no signature matches, accept a known RVA only when the bytes there
     * still match the expected signature. */
    for (i = 0; i < rva_count; i++) {
        uintptr_t address = game->base + known_rvas[i];
        size_t j;
        if (address < game->text_base ||
            address + signatures[0].length > game->text_base + game->text_size)
            continue;
        for (j = 0; j < signature_count; j++) {
            if (matches_signature((const uint8_t *)address, &signatures[j]))
                return address;
        }
    }

    return 0;
}

/* ------------------------------------------------------------------------- */
/* Hotkey                                                                    */
/* ------------------------------------------------------------------------- */

static void hotkey_reset(void)
{
    InterlockedExchange(&g_key_down, 0);
}

static int hotkey_poll(void)
{
    int key = g_hotkey;
    LONG is_down;
    LONG was_down;

    if (key <= 0) {
        hotkey_reset();
        return 0;
    }

#ifdef CHUSAN_RESTART_TEST
    is_down = InterlockedCompareExchange(&g_test_key_down, 0, 0) ? 1 : 0;
#else
    /* GetAsyncKeyState's high bit means the key is currently down. */
    is_down = ((GetAsyncKeyState(key) & 0x8000) != 0) ? 1 : 0;
#endif
    was_down = InterlockedExchange(&g_key_down, is_down);
    return is_down && !was_down;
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

/* ------------------------------------------------------------------------- */
/* Hooks                                                                     */
/* ------------------------------------------------------------------------- */

static void *__fastcall hooked_play_update(void *self, void *edx)
{
    void *result;
    int32_t current;
    int32_t pending;

    (void)edx;
    if (!g_play_original || !self)
        return NULL;

    current = read_state(self, CURRENT_STATE_OFFSET);
    if (current != PLAY_STATE) {
        hotkey_reset();
        InterlockedExchange(&g_restart_active, 0);
    }

    result = g_play_original(self, NULL);

    current = read_state(self, CURRENT_STATE_OFFSET);
    pending = read_state(self, PENDING_STATE_OFFSET);
    if (current == PLAY_STATE && pending < 0 && hotkey_poll()) {
        InterlockedExchange(&g_restart_active, 1);
        write_state(self, PENDING_STATE_OFFSET, PARTY_WAIT_STATE);
        log_line("quick restart requested (hotkey 0x%02X)", (unsigned)g_hotkey);
    }

    return result;
}

static void *__fastcall hooked_party_wait_update(void *self, void *edx)
{
    int32_t current;

    (void)edx;
    if (!g_party_wait_original || !self)
        return NULL;

    current = read_state(self, CURRENT_STATE_OFFSET);
    if (current == PARTY_WAIT_STATE && InterlockedExchange(&g_restart_active, 0)) {
        /* The party-wait update normally finishes the song and enters the
         * results flow. Skip that and request Load instead, exactly like the
         * game's own retry path. */
        write_state(self, PENDING_STATE_OFFSET, LOAD_STATE);
        log_line("quick restart: entering Load state");
        return NULL;
    }

    if (current != PARTY_WAIT_STATE)
        InterlockedExchange(&g_restart_active, 0);

    return g_party_wait_original(self, NULL);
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
    uintptr_t play_target;
    uintptr_t party_target;
    MH_STATUS status;
    int play_created = 0;
    int party_created = 0;

    play_signatures[0] = play_255;
    play_signatures[1] = play;

    play_target = find_update_function(game, play_signatures, 2,
                                       KNOWN_PLAY_UPDATE_RVAS,
                                       sizeof(KNOWN_PLAY_UPDATE_RVAS) / sizeof(KNOWN_PLAY_UPDATE_RVAS[0]));
    if (!play_target) {
        log_line("failed to find PlayMusic update signature");
        return 0;
    }

    party_target = find_update_function(game, &party, 1,
                                        KNOWN_PARTY_WAIT_UPDATE_RVAS,
                                        sizeof(KNOWN_PARTY_WAIT_UPDATE_RVAS) / sizeof(KNOWN_PARTY_WAIT_UPDATE_RVAS[0]));
    if (!party_target) {
        log_line("failed to find PartyWait update signature");
        return 0;
    }

    log_line("PlayMusic update target: 0x%08X", (unsigned)play_target);
    log_line("PartyWait update target: 0x%08X", (unsigned)party_target);

    status = MH_Initialize();
    if (status != MH_OK) {
        log_line("MH_Initialize failed: %s (%d)", MH_StatusToString(status), (int)status);
        return 0;
    }

    status = MH_CreateHook((LPVOID)play_target, (LPVOID)&hooked_play_update,
                           (LPVOID *)&g_play_original);
    if (status != MH_OK) {
        log_line("MH_CreateHook(PlayMusic) failed: %s (%d)", MH_StatusToString(status), (int)status);
        goto fail;
    }
    play_created = 1;

    status = MH_CreateHook((LPVOID)party_target, (LPVOID)&hooked_party_wait_update,
                           (LPVOID *)&g_party_wait_original);
    if (status != MH_OK) {
        log_line("MH_CreateHook(PartyWait) failed: %s (%d)", MH_StatusToString(status), (int)status);
        goto fail;
    }
    party_created = 1;

    status = MH_EnableHook(MH_ALL_HOOKS);
    if (status != MH_OK) {
        log_line("MH_EnableHook failed: %s (%d)", MH_StatusToString(status), (int)status);
        goto fail;
    }

    InterlockedExchange(&g_hooks_ready, 1);
    return 1;

fail:
    MH_DisableHook(MH_ALL_HOOKS);
    if (party_created)
        MH_RemoveHook((LPVOID)party_target);
    if (play_created)
        MH_RemoveHook((LPVOID)play_target);
    g_play_original = NULL;
    g_party_wait_original = NULL;
    MH_Uninitialize();
    return 0;
}

/* ------------------------------------------------------------------------- */
/* DLL entry point                                                           */
/* ------------------------------------------------------------------------- */

static DWORD WINAPI init_thread(LPVOID parameter)
{
    char ini_path[MAX_PATH];
    char log_path[MAX_PATH];
    GameModule game;
    int configured_hotkey;
    HANDLE clear_log;

    (void)parameter;

    /* Give the loader a moment to finish mapping chusanApp.exe and the other
     * injected DLLs. The play-song functions are not used until much later. */
    Sleep(500);

    if (!get_dll_paths(ini_path, sizeof(ini_path))) {
        OutputDebugStringA("chusan_restart: could not resolve DLL path\n");
        return 0;
    }

    /* Start a fresh log for each game launch. */
    strncpy(log_path, g_log_path, sizeof(log_path) - 1);
    log_path[sizeof(log_path) - 1] = '\0';
    clear_log = CreateFileA(log_path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (clear_log != INVALID_HANDLE_VALUE)
        CloseHandle(clear_log);

    InitializeCriticalSection(&g_log_lock);
    InterlockedExchange(&g_log_ready, 1);

    configured_hotkey = read_hotkey(ini_path);
    g_hotkey = configured_hotkey;
    hotkey_reset();

    log_line("chusan_restart starting (pid=%lu)", (unsigned long)GetCurrentProcessId());
    log_line("hotkey: 0x%02X (%s)", (unsigned)configured_hotkey,
             configured_hotkey == DEFAULT_HOTKEY ? "default VK_0" : "from ini");
    log_line("config: %s", ini_path);

    if (!get_game_module(&game)) {
        log_line("could not locate chusanApp.exe image / .text section");
        return 0;
    }

    log_line("game image: base=0x%08X size=0x%lX .text=0x%08X size=0x%lX",
             (unsigned)game.base, (unsigned long)game.size,
             (unsigned)game.text_base, (unsigned long)game.text_size);

    if (!install_hooks(&game)) {
        log_line("hook installation failed; quick restart is NOT active");
        return 0;
    }

    log_line("ready: quick restart is active");
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    HANDLE thread;

    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        thread = CreateThread(NULL, 0, init_thread, NULL, 0, NULL);
        if (thread != NULL)
            CloseHandle(thread);
    }
    return TRUE;
}
