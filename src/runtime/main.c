#include "cpu.h"
#include "display.h"
#include "audio.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>

extern void host_init_paths(void);
typedef void (*SmokePollFn)(void);
extern void host_set_smoke_poll(SmokePollFn fn);

/* Optional automated verification / smoke-test mode (--smoke-test <dir>) */
static char     g_smoke_dir[MAX_PATH] = {0};
static DWORD    g_smoke_start_ms = 0;
static int      g_smoke_stage = 0;

static void smoke_click(int gx, int gy) {
    HWND hw = display_get_main_hwnd();
    if (!hw) return;
    int wx, wy;
    display_game_to_win(gx, gy, &wx, &wy);
    LPARAM lp = MAKELPARAM(wx, wy);
    PostMessageA(hw, WM_MOUSEMOVE, 0, lp);
    PostMessageA(hw, WM_LBUTTONDOWN, MK_LBUTTON, lp);
    PostMessageA(hw, WM_LBUTTONUP, 0, lp);
}

static void smoke_type(const char* s) {
    HWND hw = display_get_main_hwnd();
    if (!hw) return;
    for (const char* p = s; *p; p++) {
        PostMessageA(hw, WM_CHAR, (WPARAM)(unsigned char)*p, 1);
    }
}

static void smoke_poll(void) {
    if (!g_smoke_dir[0]) return;
    DWORD now = GetTickCount();
    if (g_smoke_start_ms == 0) g_smoke_start_ms = now;
    DWORD elapsed = now - g_smoke_start_ms;
    bool is_sg3 = (g_guest_module_count > 0 && _stricmp(g_guest_modules[0].name, "sgpc3.exe") == 0);

    if (is_sg3) {
        if (g_smoke_stage == 0 && display_get_frame_count() > 2 && elapsed >= 2500) {
            char path[MAX_PATH]; snprintf(path, sizeof(path), "%s\\01_splash.bmp", g_smoke_dir);
            display_save_bmp(path);
            fprintf(stdout, "[SMOKE-SG3] Saved %s (frames=%u)\n", path, display_get_frame_count()); fflush(stdout);
            smoke_click(318, 220); /* Dismiss 1st splash */
            g_smoke_stage = 1;
        } else if (g_smoke_stage == 1 && elapsed >= 4500) {
            smoke_click(318, 220); /* Dismiss 2nd splash if still up */
            g_smoke_stage = 2;
        } else if (g_smoke_stage == 2 && elapsed >= 6500) {
            char path[MAX_PATH]; snprintf(path, sizeof(path), "%s\\02_signin.bmp", g_smoke_dir);
            display_save_bmp(path);
            fprintf(stdout, "[SMOKE-SG3] Saved %s (frames=%u)\n", path, display_get_frame_count()); fflush(stdout);
            smoke_type("Player");
            g_smoke_stage = 3;
        } else if (g_smoke_stage == 3 && elapsed >= 7500) {
            HWND hw = display_get_main_hwnd();
            if (hw) PostMessageA(hw, WM_CHAR, '\r', 1);
            smoke_click(184, 270);
            g_smoke_stage = 4;
        } else if (g_smoke_stage == 4 && elapsed >= 10000) {
            char path[MAX_PATH]; snprintf(path, sizeof(path), "%s\\03_puzzle_menu.bmp", g_smoke_dir);
            display_save_bmp(path);
            uint32_t sub = 0, comp = 0, aud = 0;
            audio_get_stats(&sub, &comp, &aud);
            fprintf(stdout, "[SMOKE-SG3] Saved %s (frames=%u, audio_sub=%u, audio_done=%u, audible_bufs=%u)\n",
                    path, display_get_frame_count(), sub, comp, aud); fflush(stdout);
            smoke_click(80, 70); /* Launch top-left puzzle */
            g_smoke_stage = 5;
        } else if (g_smoke_stage == 5 && elapsed >= 13000) {
            smoke_click(532, 267); /* Dismiss Puzzle Info */
            g_smoke_stage = 6;
        } else if (g_smoke_stage == 6 && elapsed >= 15000) {
            char path[MAX_PATH]; snprintf(path, sizeof(path), "%s\\04_puzzle1.bmp", g_smoke_dir);
            display_save_bmp(path);
            fprintf(stdout, "[SMOKE-SG3] Saved %s (frames=%u)\n", path, display_get_frame_count()); fflush(stdout);
            smoke_click(572, 412); /* Return to Puzzle Menu via MSVC longjmp! */
            g_smoke_stage = 7;
        } else if (g_smoke_stage == 7 && elapsed >= 17500) {
            smoke_click(560, 70); /* Launch top-right puzzle */
            g_smoke_stage = 8;
        } else if (g_smoke_stage == 8 && elapsed >= 20000) {
            smoke_click(532, 267);
            g_smoke_stage = 9;
        } else if (g_smoke_stage == 9 && elapsed >= 22000) {
            char path[MAX_PATH]; snprintf(path, sizeof(path), "%s\\05_puzzle2.bmp", g_smoke_dir);
            display_save_bmp(path);
            fprintf(stdout, "[SMOKE-SG3] Saved %s (frames=%u)\n", path, display_get_frame_count()); fflush(stdout);
            ExitProcess(0);
        } else if (elapsed >= 30000) {
            ExitProcess(0);
        }
        return;
    }

    if (g_smoke_stage == 0 && display_get_frame_count() > 2 && elapsed >= 1500) {
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s\\01_splash.bmp", g_smoke_dir);
        display_save_bmp(path);
        fprintf(stdout, "[SMOKE] Saved %s (frames=%u)\n", path, display_get_frame_count());
        fflush(stdout);
        smoke_click(318, 220); /* Dismiss splash */
        g_smoke_stage = 1;
    } else if (g_smoke_stage == 1 && elapsed >= 4200) {
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s\\02_signin.bmp", g_smoke_dir);
        display_save_bmp(path);
        fprintf(stdout, "[SMOKE] Saved %s (frames=%u)\n", path, display_get_frame_count());
        fflush(stdout);
        /* Type player name and click purple checkmark button (around 188, 275 in 636x438) */
        smoke_type("Player");
        g_smoke_stage = 2;
    } else if (g_smoke_stage == 2 && elapsed >= 5200) {
        /* Click checkmark button or press Enter */
        HWND hw = display_get_main_hwnd();
        if (hw) PostMessageA(hw, WM_CHAR, '\r', 1);
        smoke_click(188, 275);
        g_smoke_stage = 3;
    } else if (g_smoke_stage == 3 && elapsed >= 7800) {
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s\\03_puzzle_menu.bmp", g_smoke_dir);
        display_save_bmp(path);
        uint32_t sub = 0, comp = 0, aud = 0;
        audio_get_stats(&sub, &comp, &aud);
        fprintf(stdout, "[SMOKE] Saved %s (frames=%u, audio_sub=%u, audio_done=%u, audible_bufs=%u)\n",
                path, display_get_frame_count(), sub, comp, aud);
        fflush(stdout);
        /* Click first puzzle tile (top-left of grid, ~95, 130) to launch a real .PDL puzzle! */
        smoke_click(95, 130);
        g_smoke_stage = 4;
    } else if (g_smoke_stage == 4 && elapsed >= 10000) {
        /* Dismiss Puzzle Information dialog (purple check at ~532, 267) */
        smoke_click(532, 267);
        g_smoke_stage = 5;
    } else if (g_smoke_stage == 5 && elapsed >= 11500) {
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s\\04_pipeline_board.bmp", g_smoke_dir);
        display_save_bmp(path);
        fprintf(stdout, "[SMOKE] Saved %s (frames=%u)\n", path, display_get_frame_count());
        fflush(stdout);
        /* Click Puzzle Menu button (purple puzzle piece at ~572, 412) -> triggers Borland longjmp! */
        smoke_click(572, 412);
        g_smoke_stage = 6;
    } else if (g_smoke_stage == 6 && elapsed >= 14000) {
        /* Click Polf (golf flag at ~585, 145) -> tests heavy x87 FPU puzzle! */
        smoke_click(585, 145);
        g_smoke_stage = 7;
    } else if (g_smoke_stage == 7 && elapsed >= 16500) {
        smoke_click(532, 267); /* Dismiss Polf Puzzle Info */
        g_smoke_stage = 8;
    } else if (g_smoke_stage == 8 && elapsed >= 18000) {
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s\\05_polf_board.bmp", g_smoke_dir);
        display_save_bmp(path);
        fprintf(stdout, "[SMOKE] Saved %s (frames=%u)\n", path, display_get_frame_count());
        fflush(stdout);
        /* Return to Puzzle Menu -> launch Word Pyramid (bottom-right ABC blocks ~585, 340) */
        smoke_click(572, 412);
        g_smoke_stage = 9;
    } else if (g_smoke_stage == 9 && elapsed >= 20500) {
        smoke_click(585, 340);
        g_smoke_stage = 10;
    } else if (g_smoke_stage == 10 && elapsed >= 23000) {
        smoke_click(532, 267); /* Dismiss Word Pyramid Puzzle Info */
        g_smoke_stage = 11;
    } else if (g_smoke_stage == 11 && elapsed >= 24500) {
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s\\06_wpyramid_board.bmp", g_smoke_dir);
        display_save_bmp(path);
        fprintf(stdout, "[SMOKE] Saved %s (frames=%u)\n", path, display_get_frame_count());
        fflush(stdout);
        g_smoke_stage = 12;
        ExitProcess(0);
    } else if (elapsed >= 32000) {
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s\\timeout.bmp", g_smoke_dir);
        display_save_bmp(path);
        fprintf(stdout, "[SMOKE] Timeout exit (frames=%u)\n", display_get_frame_count());
        fflush(stdout);
        ExitProcess(0);
    }
}

static int run_pdl_self_test(void) {
    /* Verify all 20 *.PDL modules attach via DllEntryPoint and export Play/do_* cleanly */
    int pdl_count = 0;
    for (uint32_t i = 0; i < g_guest_module_count; i++) {
        const char* nm = g_guest_modules[i].name;
        size_t len = strlen(nm);
        if (len > 4 && _stricmp(nm + len - 4, ".pdl") == 0) {
            fprintf(stdout, "[PDL-TEST] attaching %-14s base=0x%08X entry=0x%08X ...\n",
                    nm, g_guest_modules[i].base, g_guest_modules[i].entry_va);
            fflush(stdout);
            uint32_t dargs[3] = { g_guest_modules[i].base, DLL_PROCESS_ATTACH, 0 };
            uint32_t ok = call_guest_stdcall(&g_ctx, g_guest_modules[i].entry_va, 3, dargs);
            int exp_cnt = 0;
            for (uint32_t e = 0; e < g_guest_export_count; e++) {
                if (strcmp(g_guest_exports[e].module_name, nm) == 0) exp_cnt++;
            }
            fprintf(stdout, "[PDL-TEST] %-14s base=0x%08X attach=%u exports=%d\n", nm, g_guest_modules[i].base, ok, exp_cnt);
            fflush(stdout);
            if (!ok) return 1;
            pdl_count++;
        }
    }
    fprintf(stdout, "[PDL-TEST] All %d puzzle DLLs attached cleanly!\n", pdl_count);
    fflush(stdout);
    return (pdl_count == 20) ? 0 : 1;
}

static LONG WINAPI crash_handler(EXCEPTION_POINTERS* ep) {
    fprintf(stderr, "CRASH: code=0x%08lX host_rip=%p guest_eax=0x%08X esp=0x%08X ebp=0x%08X ret=0x%08X\n",
            ep->ExceptionRecord->ExceptionCode,
            ep->ExceptionRecord->ExceptionAddress,
            g_ctx.eax, g_ctx.esp, g_ctx.ebp,
            (g_mem && g_ctx.esp < GUEST_MEM_SIZE - 4) ? MEM32(g_ctx.esp) : 0);
    fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}

int main(int argc, char** argv) {
    SetUnhandledExceptionFilter(crash_handler);
    bool test_pdls = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--smoke-test") == 0 && i + 1 < argc) {
            strncpy(g_smoke_dir, argv[++i], MAX_PATH - 1);
            CreateDirectoryA(g_smoke_dir, NULL);
            audio_set_muted(true);
            host_set_smoke_poll(smoke_poll);
        } else if (strcmp(argv[i], "--smoke-audio") == 0 && i + 1 < argc) {
            strncpy(g_smoke_dir, argv[++i], MAX_PATH - 1);
            CreateDirectoryA(g_smoke_dir, NULL);
            audio_set_debug(true);
            host_set_smoke_poll(smoke_poll);
        } else if (strcmp(argv[i], "--test-pdls") == 0) {
            test_pdls = true;
        } else if (strcmp(argv[i], "--mute") == 0) {
            audio_set_muted(true);
        } else if (strcmp(argv[i], "--hires-fonts") == 0) {
            display_set_hires_fonts(true);
        }
    }

    timeBeginPeriod(1);
    display_init();
    host_init_paths();
    cpu_init();

    /* Initialize core statically linked DLLs (DMAWIN.DLL and SG.DLL) via DllEntryPoint */
    for (uint32_t i = 1; i < g_guest_module_count; i++) {
        if (_stricmp(g_guest_modules[i].name, "dmawin.dll") == 0 ||
            _stricmp(g_guest_modules[i].name, "sg.dll") == 0) {
            uint32_t dargs[3] = { g_guest_modules[i].base, DLL_PROCESS_ATTACH, 0 };
            call_guest_stdcall(&g_ctx, g_guest_modules[i].entry_va, 3, dargs);
        }
    }

    if (test_pdls) {
        return run_pdl_self_test();
    }

    /* Enter statically recompiled Sgpc2.exe entry point! */
    recomp_call(&g_ctx, g_guest_modules[0].entry_va);
    return 0;
}
