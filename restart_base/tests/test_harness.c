/*
 * Test harness for chusan_restart.dll.
 *
 * It loads the mod into a normal 32-bit process whose .text contains two mock
 * update functions with the exact CHUNITHM signatures.  The mod's hooks must
 * find those functions, hook them, and implement the hotkey/state flow.
 *
 * This never touches the game or its files.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

volatile LONG dummy_calls = 0;

#define CURRENT_OFFSET 0x10
#define PENDING_OFFSET 0x14
#define PLAY_STATE     15
#define PARTY_WAIT     16

typedef void (__cdecl *set_key_fn)(int);

static void call_fake_play(void *state)
{
    __asm__ __volatile__(
        "movl %0, %%ecx\n\t"
        "call _fake_play_update\n\t"
        :
        : "r"(state)
        : "eax", "ecx", "edx", "memory", "cc"
    );
}

static void call_fake_party(void *state)
{
    __asm__ __volatile__(
        "movl %0, %%ecx\n\t"
        "call _fake_party_wait_update\n\t"
        :
        : "r"(state)
        : "eax", "ecx", "edx", "memory", "cc"
    );
}

static void put_i32(unsigned char *state, size_t offset, int32_t value)
{
    memcpy(state + offset, &value, sizeof(value));
}

static int32_t get_i32(const unsigned char *state, size_t offset)
{
    int32_t value;
    memcpy(&value, state + offset, sizeof(value));
    return value;
}

static int log_says_ready(void)
{
    FILE *file;
    char buffer[4096];
    size_t length;

    file = fopen("chusan_restart.log", "rb");
    if (!file)
        return 0;
    length = fread(buffer, 1, sizeof(buffer) - 1, file);
    fclose(file);
    buffer[length] = '\0';
    return strstr(buffer, "ready: quick restart is active") != NULL;
}

int main(void)
{
    HMODULE mod;
    unsigned char state[64];
    LONG before;
    set_key_fn set_key;
    int failures = 0;

    mod = LoadLibraryA("chusan_restart.dll");
    if (!mod) {
        printf("FAIL: LoadLibraryA failed, error=%lu\n", (unsigned long)GetLastError());
        return 1;
    }

    /* The mod installs its hooks from a worker thread after a short delay. */
    Sleep(1500);
    printf("loaded chusan_restart.dll at %p\n", (void *)mod);

    /*
     * The test DLL is built with -DCHUSAN_RESTART_TEST, which lets it accept a
     * simulated key state.  This makes the test deterministic in a headless
     * session, where keybd_event/GetAsyncKeyState do not see injected input.
     */
    set_key = (set_key_fn)(void *)GetProcAddress(mod, "chusan_restart_test_set_key");
    if (!set_key) {
        /* Production DLL: it has no test export, so just verify that it found
         * the two mock functions and installed its hooks. */
        printf("test export not found; running production-DLL smoke test\n");
        if (log_says_ready()) {
            printf("PASS: production DLL found the targets and installed its hooks\n");
            return 0;
        }
        printf("FAIL: production DLL did not report ready\n");
        return 2;
    }

    memset(state, 0, sizeof(state));
    put_i32(state, CURRENT_OFFSET, PLAY_STATE);
    put_i32(state, PENDING_OFFSET, -1);

    /* With the key up, PlayMusic must not request a restart. */
    set_key(0);
    before = dummy_calls;
    call_fake_play(state);
    printf("play with key up: current=%d pending=%d original_calls=%ld\n",
           (int)get_i32(state, CURRENT_OFFSET),
           (int)get_i32(state, PENDING_OFFSET),
           (long)(dummy_calls - before));
    if (get_i32(state, PENDING_OFFSET) != -1) {
        printf("FAIL: PlayMusic requested a restart while the hotkey was up\n");
        failures++;
    }

    set_key(1);
    put_i32(state, CURRENT_OFFSET, PLAY_STATE);
    put_i32(state, PENDING_OFFSET, -1);

    before = dummy_calls;
    call_fake_play(state);
    printf("after play: current=%d pending=%d original_calls=%ld\n",
           (int)get_i32(state, CURRENT_OFFSET),
           (int)get_i32(state, PENDING_OFFSET),
           (long)(dummy_calls - before));

    if (get_i32(state, CURRENT_OFFSET) != PLAY_STATE ||
        get_i32(state, PENDING_OFFSET) != PARTY_WAIT ||
        dummy_calls - before != 2) {
        printf("FAIL: PlayMusic hook did not request PartyWait\n");
        failures++;
    }

    set_key(0);

    put_i32(state, CURRENT_OFFSET, PARTY_WAIT);
    put_i32(state, PENDING_OFFSET, PARTY_WAIT);
    before = dummy_calls;
    call_fake_party(state);
    printf("after party wait: current=%d pending=%d original_calls=%ld\n",
           (int)get_i32(state, CURRENT_OFFSET),
           (int)get_i32(state, PENDING_OFFSET),
           (long)(dummy_calls - before));

    if (get_i32(state, PENDING_OFFSET) != 0 || dummy_calls - before != 0) {
        printf("FAIL: PartyWait hook did not enter Load state\n");
        failures++;
    }

    /* With no restart pending, PartyWait must still call the original. */
    put_i32(state, CURRENT_OFFSET, PARTY_WAIT);
    put_i32(state, PENDING_OFFSET, 0);
    before = dummy_calls;
    call_fake_party(state);
    printf("after normal party wait: pending=%d original_calls=%ld\n",
           (int)get_i32(state, PENDING_OFFSET),
           (long)(dummy_calls - before));

    if (dummy_calls - before != 1) {
        printf("FAIL: PartyWait original was not called when no restart was pending\n");
        failures++;
    }

    if (failures == 0) {
        printf("PASS: all hook tests succeeded\n");
        return 0;
    }
    printf("FAIL: %d test(s) failed\n", failures);
    return 2;
}
