/**
 * Rocky - recompiled game entry point, Vulkan runtime.
 *
 * The boot of main.c, against ngbrecomp's xboxrecomp fork: xemu's NV2A model
 * and Vulkan renderer execute the title's pushbuffers on the GPU (instead of
 * the CPU rasteriser), guest threads run on one virtual CPU, and audio and
 * input go through SDL2. Adapted from ngbrecomp's src/main.c.
 *
 * Game data: a "game" directory next to the executable (default.xbe and
 * the rest of the disc), RKY_GAME_DIR, or argv[1].
 * Saves: RKY_SAVE_DIR, else RECOMPLAUNCHER_DATA (RecompLauncher), else
 * userdata/ with a portable.txt, else %LOCALAPPDATA%/RockyRecompiled.
 *
 * Renderer: RKY_RENDERER=xemu (default, a window), null (no window).
 */

#if defined(_WIN32)
#include <windows.h>
#include <dbghelp.h>
#include <mmsystem.h>
#include <unistd.h>
#include <pthread.h>
#else
#define _GNU_SOURCE
#include <pthread.h>
#include <unistd.h>
#include "platform/win32_compat.h"
#endif
#include "platform/vcpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>

#include <xbox/xboxrecomp.h>
#include "usb/ohci.h"
#include "nv2a_vk_runtime.h"
#include "nv2a_window.h"
#include "settings.h"
#include "install.h"
#include "mods.h"
#include "pcpatch.h"
#include "launcher.h"
#include "update.h"

extern void rky_options_init(RkySettings *s);
#define SDL_MAIN_HANDLED   /* our own main(), not SDL_main */
#include <SDL.h>

extern void xbox_InputInit(void);

extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
extern ptrdiff_t g_xbox_mem_offset;

#define RKY_ENTRY_POINT 0x0009AE9Cu

extern void xbe_entry_point(void);
extern int recomp_dispatch_init(void);

static char s_game_dir[4096];
static bool s_headless;
static RkySettings s_settings;

/* Create a directory and its parents (the save folder on first run). */
static void rky_mkdirs(const char *path)
{
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char c = *p;
            *p = 0;
            CreateDirectoryA(buf, NULL);
            *p = c;
        }
    }
    CreateDirectoryA(buf, NULL);
}

/* ── Crash reporting ───────────────────────────────────────── */

static void print_host_symbol(FILE *out, void *rip)
{
#if defined(_WIN32)
    char buf[sizeof(SYMBOL_INFO) + 256];
    SYMBOL_INFO *sym = (SYMBOL_INFO *)buf;
    DWORD64 disp = 0;

    memset(buf, 0, sizeof(buf));
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    if (SymFromAddr(GetCurrentProcess(), (DWORD64)(uintptr_t)rip, &disp, sym))
        fprintf(out, "  in %s+0x%llX\n", sym->Name, (unsigned long long)disp);
#else
    (void)out;
    (void)rip;
#endif
}

static void print_guest_stack(FILE *out)
{
    const uint32_t *sp;
    int i, shown = 0;

    if (!g_xbox_mem_offset || !g_esp)
        return;
    sp = (const uint32_t *)((uintptr_t)g_xbox_mem_offset + g_esp);
    fprintf(out, "  guest stack (return addresses, innermost first):\n");
    for (i = 0; i < 256 && shown < 24; i++) {
        uint32_t v = sp[i];
        if (v > g_xbox_code_lo && v < g_xbox_code_hi) {
            fprintf(out, "    [esp+%-4d] 0x%08X\n", i * 4, v);
            shown++;
        }
    }
}

/* The emulated APU's registers are unmapped under RECOMP_AC97_READY and
 * every access arrives here. */
typedef struct MCPXAPUState MCPXAPUState;
extern MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr);
extern MCPXAPUState *g_apu_state;
extern bool apu_hook_handle_mmio(PCONTEXT ctx, uintptr_t fault_addr,
                                 uint32_t fault_xbox_va, int is_write);
#define APU_TRAP_BASE 0xFE800000u
#define APU_TRAP_END  0xFE880000u

/* ── Bring-up: guest memory write watch ────────────────────── */

/* RKY_WATCH=0xVA[@ms]: after ms milliseconds (default 0), write-protect the
 * guest page holding VA and report every write that changes a dword in that
 * page: the host function that wrote (a lifted sub_XXXXXXXX), the old and new
 * value, and the guest stack. RKY_WATCH_VALUE=0xV reports only writes that
 * store V. The write is let through by stepping over it with the page
 * unprotected. For finding who corrupts a structure. */
static uint32_t s_watch_va, s_watch_value;
static int s_watch_filter;
static volatile LONG s_watch_stepping;
static void *s_watch_rip;
static uint32_t s_watch_before[1024];

static void *watch_host(uint32_t va)
{
    return (void *)((uintptr_t)g_xbox_mem_offset + va);
}

static void watch_protect(void)
{
    DWORD old;
    VirtualProtect(watch_host(s_watch_va & ~0xFFFu), 0x1000, PAGE_READONLY, &old);
}

static DWORD WINAPI watch_arm_thread(LPVOID ms)
{
    Sleep((DWORD)(uintptr_t)ms);
    fprintf(stderr, "[WATCH] armed on the page of 0x%08X\n", s_watch_va);
    watch_protect();
    return 0;
}

static void watch_init(void)
{
    const char *e = getenv("RKY_WATCH"), *at, *v = getenv("RKY_WATCH_VALUE");
    if (!e)
        return;
    s_watch_va = (uint32_t)strtoul(e, NULL, 16);
    if (v) {
        s_watch_value = (uint32_t)strtoul(v, NULL, 16);
        s_watch_filter = 1;
    }
    at = strchr(e, '@');
    CloseHandle(CreateThread(NULL, 0, watch_arm_thread,
                             (LPVOID)(uintptr_t)(at ? atoi(at + 1) : 0), 0, NULL));
}

/* 1: handled (continue execution). One write is stepped over at a time; a
 * write from another thread meanwhile waits on the page fault. */
static int watch_exception(PEXCEPTION_POINTERS ep, uint32_t xbox_va, int is_write)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode, old;
    uint32_t page = s_watch_va & ~0xFFFu;

    if (code == EXCEPTION_SINGLE_STEP && s_watch_stepping) {
        const uint32_t *now = (const uint32_t *)watch_host(page);
        ep->ContextRecord->EFlags &= ~0x100u;
        for (int i = 0; i < 1024; i++) {
            if (now[i] == s_watch_before[i] || (s_watch_filter && now[i] != s_watch_value))
                continue;
            fprintf(stderr, "[WATCH] 0x%08X: %08X -> %08X\n", page + i * 4,
                    s_watch_before[i], now[i]);
            print_host_symbol(stderr, s_watch_rip);
            fprintf(stderr, "  Xbox regs: eax=%08X ecx=%08X edx=%08X ebx=%08X esi=%08X edi=%08X\n",
                    g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi);
            print_guest_stack(stderr);
            break;
        }
        watch_protect();
        InterlockedExchange(&s_watch_stepping, 0);
        return 1;
    }
    if (code == EXCEPTION_ACCESS_VIOLATION && s_watch_va && is_write &&
        (xbox_va & ~0xFFFu) == page) {
        if (InterlockedCompareExchange(&s_watch_stepping, 1, 0) != 0) {
            Sleep(0);   /* another thread is stepping its write: retry */
            return 1;
        }
        memcpy(s_watch_before, watch_host(page), sizeof s_watch_before);
        s_watch_rip = (void *)(uintptr_t)ep->ContextRecord->Rip;
        VirtualProtect(watch_host(page), 0x1000, PAGE_READWRITE, &old);
        ep->ContextRecord->EFlags |= 0x100u;   /* trap after the write */
        return 1;
    }
    return 0;
}

static LONG CALLBACK veh_handler(PEXCEPTION_POINTERS ep)
{
    uintptr_t fault_addr;
    uint32_t xbox_va;
    int is_write;

#if defined(_WIN32) && XBOX_HAS_VCPU
    vcpu_win_unredirect(ep);
#endif
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_SINGLE_STEP)
        return watch_exception(ep, 0, 0) ? EXCEPTION_CONTINUE_EXECUTION
                                         : EXCEPTION_CONTINUE_SEARCH;
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;

    fault_addr = ep->ExceptionRecord->ExceptionInformation[1];
    is_write = ep->ExceptionRecord->ExceptionInformation[0] ? 1 : 0;
    xbox_va = (uint32_t)(fault_addr - (uintptr_t)g_xbox_mem_offset);

    if (watch_exception(ep, xbox_va, is_write))
        return EXCEPTION_CONTINUE_EXECUTION;

    if (g_apu_state && xbox_va >= APU_TRAP_BASE && xbox_va < APU_TRAP_END
            && apu_hook_handle_mmio(ep->ContextRecord, fault_addr, xbox_va, is_write))
        return EXCEPTION_CONTINUE_EXECUTION;
    if (xbox_OhciOwnsAddress(xbox_va) &&
        xbox_OhciHandleMmio(ep->ContextRecord, xbox_va))
        return EXCEPTION_CONTINUE_EXECUTION;

    fprintf(stderr, "[CRASH] Access violation at RIP=0x%llX, fault addr=0x%llX (%s)\n",
            (unsigned long long)ep->ContextRecord->Rip,
            (unsigned long long)fault_addr, is_write ? "write" : "read");
    fprintf(stderr, "  Xbox VA of fault: 0x%08X\n", xbox_va);
    fprintf(stderr, "  Xbox regs: eax=%08X ecx=%08X edx=%08X ebx=%08X\n",
            g_eax, g_ecx, g_edx, g_ebx);
    fprintf(stderr, "             esi=%08X edi=%08X esp=%08X\n", g_esi, g_edi, g_esp);
    print_host_symbol(stderr, (void *)(uintptr_t)ep->ContextRecord->Rip);
    print_guest_stack(stderr);
    fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void save_dir_path(char *out, size_t n);

/* Nothing handled the exception: the game is going down. Write crash.txt
 * beside log.txt, say where it is, and end the process. */
static LONG WINAPI crash_filter(PEXCEPTION_POINTERS ep)
{
    static volatile LONG once;
    char path[4200], msg[4600];
    FILE *f;

    if (InterlockedExchange(&once, 1))
        return EXCEPTION_EXECUTE_HANDLER;
    save_dir_path(path, sizeof path - 16);
    strcat(path, "/crash.txt");
    f = fopen(path, "w");
    if (f) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        fprintf(f, "Rocky Recompiled %s crashed, %04d-%02d-%02d %02d:%02d:%02d\n\n",
                RKY_VERSION, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        fprintf(f, "Exception 0x%08lX at 0x%llX",
                ep->ExceptionRecord->ExceptionCode,
                (unsigned long long)ep->ContextRecord->Rip);
        if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
            uintptr_t a = ep->ExceptionRecord->ExceptionInformation[1];
            fprintf(f, ", %s of 0x%llX",
                    ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                    (unsigned long long)a);
            if (a - (uintptr_t)g_xbox_mem_offset < 0x10000000u)
                fprintf(f, " (Xbox 0x%08X)", (uint32_t)(a - (uintptr_t)g_xbox_mem_offset));
        }
        fprintf(f, "\n");
        print_host_symbol(f, (void *)(uintptr_t)ep->ContextRecord->Rip);
        fprintf(f, "  Xbox regs: eax=%08X ecx=%08X edx=%08X ebx=%08X\n",
                g_eax, g_ecx, g_edx, g_ebx);
        fprintf(f, "             esi=%08X edi=%08X esp=%08X\n", g_esi, g_edi, g_esp);
        print_guest_stack(f);
        fprintf(f, "\nPlease attach this file and log.txt (same folder) to a bug report.\n");
        fclose(f);
    }
    fprintf(stderr, "[CRASH] report written to %s\n", path);
    fflush(stderr);
    snprintf(msg, sizeof msg,
             "The game crashed and has to close.\n\n"
             "A report was saved to:\n%s\n\n"
             "Please attach it and log.txt from the same folder to a bug report.",
             path);
    if (!rky_recomplauncher())   /* it shows the log itself */
        MessageBoxA(NULL, msg, "Rocky Recompiled", MB_OK | MB_ICONERROR);
    return EXCEPTION_EXECUTE_HANDLER;
}

/* The game cannot run on this computer as it is: say why, then end. Under
 * RecompLauncher the exit code says it (recomplauncher.json). */
static void give_up(int code, const char *msg)
{
    static volatile LONG once;
    if (InterlockedExchange(&once, 1))
        Sleep(INFINITE);          /* another thread is saying it already */
    fprintf(stderr, "[EXIT %d] %s\n", code, msg);
    fflush(stderr);
    if (!rky_recomplauncher() && !s_headless)
        MessageBoxA(NULL, msg, "Rocky Recompiled", MB_OK | MB_ICONERROR);
    _exit(code);
}

/* The renderer's (nv2a_vk/xemu/pgraph/pgraph.c): it could not start. */
void nv2a_vk_fatal(int memory, const char *why)
{
    char msg[1024];
    snprintf(msg, sizeof msg, "%s\n\n(%s)",
             memory ? "There is not enough graphics memory to run the game. Close other "
                      "programs, or lower Render Scale in PC Options."
                    : "The game needs a graphics card and driver with Vulkan. "
                      "Update the graphics driver, then try again.", why);
    give_up(memory ? RKY_EXIT_NO_VRAM : RKY_EXIT_NO_GPU, msg);
}

/* ── Paths ─────────────────────────────────────────────────── */

static void exe_dir(char *out, size_t n)
{
    char *slash;
#if defined(_WIN32)
    DWORD len = GetModuleFileNameA(NULL, out, (DWORD)n);
    if (!len || len >= n) { out[0] = 0; return; }
    for (char *p = out; *p; p++) if (*p == '\\') *p = '/';
#else
    ssize_t len = readlink("/proc/self/exe", out, n - 1);
    if (len <= 0) { out[0] = 0; return; }
    out[len] = 0;
#endif
    slash = strrchr(out, '/');
    if (slash) slash[1] = 0; else out[0] = 0;
}

static void save_dir_path(char *out, size_t n)
{
    const char *env = getenv("RKY_SAVE_DIR");
    if (env && *env) { snprintf(out, n, "%s", env); return; }
    env = rky_recomplauncher_data();
    if (env) { snprintf(out, n, "%s", env); return; }
#if defined(_WIN32)
    {
        /* Portable: a portable.txt beside the exe keeps saves, the installed
         * game files and log.txt in userdata/ beside it (a USB stick). */
        char p[4096];
        exe_dir(p, sizeof p);
        strncat(p, "portable.txt", sizeof p - strlen(p) - 1);
        if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
            exe_dir(out, n);
            strncat(out, "userdata", n - strlen(out) - 1);
            return;
        }
    }
    {
        const char *base = getenv("LOCALAPPDATA");
        snprintf(out, n, "%s/RockyRecompiled", base && *base ? base : ".");
    }
#else
    {
        const char *home = getenv("HOME");
        snprintf(out, n, "%s/.local/share/RockyRecompiled", home && *home ? home : ".");
    }
#endif
}

static bool load_file(const char *path, void **out_data, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    long size;
    void *data;

    if (!f)
        return false;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || !(data = malloc((size_t)size))) {
        fclose(f);
        return false;
    }
    if (fread(data, 1, (size_t)size, f) != (size_t)size) {
        free(data);
        fclose(f);
        return false;
    }
    fclose(f);
    *out_data = data;
    *out_size = (size_t)size;
    return true;
}

static void set_default(const char *name, const char *value)
{
    if (getenv(name))
        return;
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 0);
#endif
}

/* ── Bring-up: GPU and interrupt state ─────────────────────── */

/* RKY_STATE_LOG=<seconds>: every that many seconds, one line for the GPU's
 * command queue and interrupts and one for the kernel's interrupt counts --
 * whether a stalled title waits on commands the GPU never saw, on a GPU that
 * stopped, or on an interrupt nothing serviced. */
extern void nv2a_debug_state(char *buf, int n);
extern void xbox_kernel_debug_counts(char *buf, int n, uint32_t watch_va);

static DWORD WINAPI state_log_thread(LPVOID arg)
{
    char a[512], b[512];
    for (;;) {
        Sleep((DWORD)(uintptr_t)arg * 1000);
        nv2a_debug_state(a, sizeof a);
        xbox_kernel_debug_counts(b, sizeof b, 0);
        fprintf(stderr, "%s\n%s\n", a, b);
    }
    return 0;
}

/* ── Boot (guest thread) ───────────────────────────────────── */

static void *guest_main(void *unused)
{
    char xbe_path[4200];
    void *xbe_data = NULL;
    size_t xbe_size = 0;

    (void)unused;
#if XBOX_HAS_VCPU
    vcpu_attach(VCPU_PRIO_NORMAL);
#endif
    snprintf(xbe_path, sizeof(xbe_path), "%s/default.xbe", s_game_dir);
    if (!load_file(xbe_path, &xbe_data, &xbe_size)) {
        fprintf(stderr, "Cannot read %s\n"
                        "Put the game's files in a 'game' directory next to the "
                        "executable, or pass its path.\n", xbe_path);
        exit(1);
    }
    printf("XBE loaded: %zu bytes\n", xbe_size);

    if (!xbox_MemoryLayoutInit(xbe_data, xbe_size)) {
        fprintf(stderr, "Failed to initialize the Xbox memory layout.\n");
        exit(1);
    }
    g_xbox_mem_offset = xbox_GetMemoryOffset();

    {
        Nv2aVkOptions o = { .headless = s_headless };
        if (xbox_Nv2aVkStart(&o) != 0) {
            fprintf(stderr, "Cannot start the GPU.\n");
            exit(1);
        }
    }

    if (getenv("RECOMP_AC97_READY")) {
        g_apu_state = mcpx_apu_init_standalone((uint8_t *)xbox_GetMemoryBase());
        fprintf(stderr, "[BOOT] emulated APU %s\n",
                g_apu_state ? "up" : "FAILED to initialise");
    }

    xbox_kernel_init();
    {
        extern void xbox_path_init(const char *game_dir, const char *save_dir);
        char save_dir[4096];
        save_dir_path(save_dir, sizeof(save_dir));
        printf("Save directory: %s\n", save_dir);
        xbox_path_init(s_game_dir, save_dir);
    }
    xbox_kernel_bridge_init();
    xbox_OhciInit();
    g_esp = XBOX_STACK_TOP;

    if (!recomp_dispatch_init())
        fprintf(stderr, "[BOOT] flat dispatch unavailable\n");
    xbox_WatchdogStart();

    printf("Entry point: 0x%08X, ESP: 0x%08X\nStarting game...\n",
           RKY_ENTRY_POINT, g_esp);
    xbe_entry_point();

    printf("Game returned.\n");
    exit(0);
    return NULL;
}

/* ── Display ───────────────────────────────────────────────── */

/* Turn settings.ini's display choices into the window, the picture shape and
 * the render scale, now that the monitor is known.
 *
 *   window   windowed: the configured size (native = the monitor's), shrunk
 *            to fit the monitor; fullscreen: the monitor.
 *   aspect   the configured shape; auto = the window's (the monitor's in
 *            fullscreen). Never narrower than the original 4:3: a 5:4 screen
 *            gets 4:3 with bars, not a cropped view.
 *   scale    render_scale, or the smallest multiple of 640x480 that covers
 *            the picture on both axes (capped by max_render_scale).
 *
 * The shape goes to the game (rky_aspect: a wider horizontal view) and to the
 * presenter; the scale to the GPU model through NV2A_SCALE, unless the
 * environment already set it. */
static void resolve_display(const RkySettings *st, int *win_w, int *win_h,
                            double *aspect_out)
{
    extern float rky_aspect;   /* recomp_manual.c */
    SDL_DisplayMode dm;
    int mon_w = 1920, mon_h = 1080, out_w, out_h, pic_w, pic_h, scale;
    double aspect;
    char buf[8];

    if (SDL_WasInit(SDL_INIT_VIDEO) || SDL_InitSubSystem(SDL_INIT_VIDEO) == 0) {
        if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0)
            mon_w = dm.w, mon_h = dm.h;
    }
    if (st->mode != RKY_WINDOWED || !st->width || !st->height) {
        out_w = mon_w;
        out_h = mon_h;
    } else {
        out_w = st->width;
        out_h = st->height;
        if (out_w > mon_w || out_h > mon_h) {   /* keep the shape, fit the screen */
            double k = (double)mon_w / out_w < (double)mon_h / out_h
                     ? (double)mon_w / out_w : (double)mon_h / out_h;
            out_w = (int)(out_w * k);
            out_h = (int)(out_h * k);
        }
    }
    aspect = st->aspect > 0 ? st->aspect : (double)out_w / out_h;
    if (aspect < 4.0 / 3.0) aspect = 4.0 / 3.0;
    if (aspect > 4.0) aspect = 4.0;

    pic_w = out_w;
    pic_h = (int)(out_w / aspect);
    if (pic_h > out_h) {
        pic_h = out_h;
        pic_w = (int)(out_h * aspect);
    }
    scale = st->render_scale ? st->render_scale
                             : rky_settings_auto_scale(pic_w, pic_h, st->max_render_scale);
    snprintf(buf, sizeof buf, "%d", scale);
    if (!getenv("NV2A_SCALE")) {
#if defined(_WIN32)
        _putenv_s("NV2A_SCALE", buf);
#else
        setenv("NV2A_SCALE", buf, 0);
#endif
    }
    scale = atoi(getenv("NV2A_SCALE"));
    rky_aspect = (float)aspect;
    *win_w = out_w;
    *win_h = out_h;
    *aspect_out = aspect;
    printf("Display: monitor %dx%d, %s %dx%d, picture %dx%d (%.3f:1), "
           "render %dx%d (scale %d)\n",
           mon_w, mon_h, st->mode == RKY_WINDOWED ? "window" : "fullscreen",
           out_w, out_h, pic_w, pic_h, aspect, 640 * scale, 480 * scale, scale);
}

/* Both streams to one new file. Both append: with one at its own position,
 * each wrote over the other's lines. */
static void open_log(const char *path)
{
    FILE *f = fopen(path, "w");
    if (f)
        fclose(f);
    if (freopen(path, "a", stdout))
        freopen(path, "a", stderr);
}

/* ── Entry (host main thread: window and events) ───────────── */

int main(int argc, char **argv)
{
    const char *r;

#if defined(_WIN32)
    timeBeginPeriod(1);
    /* A GUI program: output that was redirected stays where it was sent;
     * started from a console it goes there; otherwise to log.txt in the
     * save folder, so a player has something to attach to a bug report. */
    {
        HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
        int prepare = 0;
        for (int i = 1; i < argc; i++)
            prepare |= !strcmp(argv[i], "--prepare");
        if (rky_recomplauncher() && rky_recomplauncher_data() && !prepare) {
            /* RecompLauncher adds the newest .log in this folder to a report. */
            char log[4200], prev[4200];
            save_dir_path(log, sizeof log - 32);
            strcat(log, "/logs");
            rky_mkdirs(log);
            snprintf(prev, sizeof prev, "%s/rocky-previous.log", log);
            strcat(log, "/rocky.log");
            MoveFileExA(log, prev, MOVEFILE_REPLACE_EXISTING);
            open_log(log);
        } else if (err == NULL || err == INVALID_HANDLE_VALUE ||
            GetFileType(err) == FILE_TYPE_UNKNOWN) {
            if (AttachConsole(ATTACH_PARENT_PROCESS)) {
                freopen("CONOUT$", "w", stdout);
                freopen("CONOUT$", "w", stderr);
            } else {
                char log[4200];
                save_dir_path(log, sizeof log - 16);
                rky_mkdirs(log);
                strcat(log, "/log.txt");
                open_log(log);
            }
        }
    }
#endif
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    r = getenv("RKY_RENDERER");
    s_headless = r && !strcmp(r, "null");
    /* The GPU model raises vblank from its CRTC; the APU and the controller
     * ports need their models. Each can still be overridden. */
    set_default("RECOMP_AC97_READY", "1");
    set_default("RECOMP_USB", "1");
    /* DirectSound's GP DSP command doorbell: nothing runs the DSP, so
     * acknowledge its commands (found from GPSADDR; patches/ngbrecomp-0001). */
    set_default("RECOMP_APU_DSP_ACK", "auto");

    printf("=== Rocky - Static Recompilation %s (Vulkan) ===\n",
           RKY_VERSION);
    {
        /* Settings, then the game's files (src/install.c) and the launcher
         * (src/launcher.c), then mods.
         *   <folder>          the game's files are there
         *   --install <image> install without asking (scripted setups)
         *   --play            no launcher
         *   --launcher        the launcher even when settings skip it
         *   --prepare [--game=<image or folder>]
         *                     RecompLauncher's setup step (rky_prepare), then quit */
        extern int rky_skip_intro, rky_hud_43;   /* recomp_manual.c */
        char exe[4096], save[4096];
        const char *arg = NULL, *install_src = NULL, *prepare_src = NULL;
        int play = 0, prepare = 0, force_launcher = 0, have_game;
        exe_dir(exe, sizeof exe);
        save_dir_path(save, sizeof save);
        rky_mkdirs(save);
        rky_update_cleanup(exe);
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--install") && i + 1 < argc)
                install_src = argv[++i];
            else if (!strcmp(argv[i], "--play"))
                play = 1;
            else if (!strcmp(argv[i], "--launcher"))
                force_launcher = 1;
            else if (!strcmp(argv[i], "--prepare"))
                prepare = 1;
            else if (!strncmp(argv[i], "--game=", 7))
                prepare_src = argv[i] + 7;
            else if (!strcmp(argv[i], "--update")) {
                /* Check GitLab and install a newer release, then quit
                 * (scripted updates; the launcher does the same). */
                int st;
                if (rky_recomplauncher()) {
                    printf("RecompLauncher keeps this up to date.\n");
                    return 0;
                }
                rky_update_check();
                while ((st = rky_update_state()) == RKY_UPD_CHECKING) Sleep(50);
                if (st == RKY_UPD_AVAILABLE) {
                    printf("Updating to %s...\n", rky_update_latest());
                    rky_update_install(exe);
                    while ((st = rky_update_state()) == RKY_UPD_DOWNLOADING) Sleep(50);
                }
                printf("%s\n", st == RKY_UPD_READY ? "Updated; start Rocky.exe again."
                             : st == RKY_UPD_CURRENT ? "This is the newest version."
                             : rky_update_error());
                return st == RKY_UPD_FAILED;
            }
            else if (argv[i][0] != '-')
                arg = argv[i];
        }
        if (prepare)
            return rky_prepare(prepare_src, save);
        rky_settings_load(&s_settings, exe, save);
        printf("Settings: %s\n", s_settings.path);
        rky_mods_init(exe, save);        /* src/mods.c: mods/<name>/ (listed in the launcher) */
        if (install_src) {
            if (!rky_install(install_src, save, s_game_dir, sizeof s_game_dir, NULL, NULL)) {
                fprintf(stderr, "Install failed: %s\n", rky_install_error());
                return 1;
            }
            printf("Installed to %s\n", s_game_dir);
            have_game = play = 1;
        } else {
            have_game = rky_find_game(arg, save, exe, s_game_dir, sizeof s_game_dir);
        }
        if (!play && (force_launcher || !s_settings.skip_launcher)) {
            if (!rky_launcher_run(&s_settings, exe, save, s_game_dir, sizeof s_game_dir, have_game))
                return 0;
            rky_settings_load(&s_settings, exe, save);   /* what the launcher changed */
            rky_mods_init(exe, save);
        } else if (!have_game && rky_recomplauncher()) {
            give_up(RKY_EXIT_NO_GAME, "The game files are not installed. Set the game up again in RecompLauncher.");
        } else if (!have_game && !rky_first_run(save, s_game_dir, sizeof s_game_dir)) {
            return 0;
        }
        {
            /* Big Picture mode: a television and a controller. Not saved. */
            const char *mode = getenv("RECOMPLAUNCHER_MODE");
            if (rky_recomplauncher() && mode && !strcmp(mode, "bigpicture") &&
                s_settings.mode == RKY_WINDOWED)
                s_settings.mode = RKY_BORDERLESS;
        }
        rky_settings_apply_env(&s_settings);
        rky_skip_intro = s_settings.skip_intro;
        rky_hud_43 = !s_settings.hud_stretch;
        rky_options_init(&s_settings);   /* src/options_menu.c: F1 */
        rky_pcpatch_init(s_game_dir, save);   /* src/pcpatch.c: PC wording */
        rky_mods_finish(save);
    }
    printf("Game directory: %s\n", s_game_dir);

#if defined(_WIN32)
    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
    SymInitialize(GetCurrentProcess(), NULL, TRUE);
#endif
    if (getenv("RKY_STATE_LOG"))
        CloseHandle(CreateThread(NULL, 0, state_log_thread,
                                 (LPVOID)(uintptr_t)atoi(getenv("RKY_STATE_LOG")), 0, NULL));
    watch_init();
    AddVectoredExceptionHandler(1, veh_handler);
    SetUnhandledExceptionFilter(crash_filter);

    if (!s_headless) {
        int win_w, win_h;
        double aspect;
        resolve_display(&s_settings, &win_w, &win_h, &aspect);
        /* The window takes the exe's icon (resource 1, src/rocky.rc.in). */
        SDL_SetHint("SDL_WINDOWS_INTRESOURCE_ICON", "1");
        SDL_SetHint("SDL_WINDOWS_INTRESOURCE_ICON_SMALL", "1");
        if (nv2a_window_create("Rocky Recompiled", win_w, win_h,
                               s_settings.mode == RKY_WINDOWED ? 0 : 1,
                               aspect, s_settings.vsync) != 0) {
            nv2a_vk_fatal(0, "cannot open the game window");
        }
        xbox_InputInit();
    }

#if defined(_WIN32)
    CloseHandle(CreateThread(NULL, 64u << 20,
                             (LPTHREAD_START_ROUTINE)guest_main, NULL, 0, NULL));
#else
    {
        pthread_attr_t attr;
        pthread_t th;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 64u << 20);
        if (pthread_create(&th, &attr, guest_main, NULL) != 0)
            return 1;
        pthread_attr_destroy(&attr);
    }
#endif

    if (!s_headless) {
        while (nv2a_window_pump())
            usleep(2000);
        printf("Window closed.\n");
        _exit(0);
    }
    for (;;)
#if defined(_WIN32)
        Sleep(INFINITE);
#else
        pause();
#endif
}
