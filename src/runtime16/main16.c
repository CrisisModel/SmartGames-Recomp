#include "cpu16.h"
#include "../runtime/display.h"
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

extern void host16_init_paths(void);
extern void host16_audio_set_muted(bool muted);
extern void host16_audio_set_debug(bool dbg);
extern void host16_audio_get_stats(uint32_t* sub, uint32_t* done, uint32_t* audible);

static bool g_smoke_mode = false;
static char g_smoke_dir[MAX_PATH] = {0};

static void send_game_click(HWND hw, int gx, int gy) {
    int wx, wy;
    display_game_to_win(gx, gy, &wx, &wy);
    PostMessageA(hw, WM_MOUSEMOVE, 0, MAKELPARAM(wx, wy));
    Sleep(40);
    PostMessageA(hw, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(wx, wy));
    Sleep(80);
    PostMessageA(hw, WM_LBUTTONUP, 0, MAKELPARAM(wx, wy));
}

static void send_game_type(HWND hw, const char* text) {
    for (const char* p = text; *p; p++) {
        WPARAM vk = (WPARAM)toupper((unsigned char)*p);
        PostMessageA(hw, WM_KEYDOWN, vk, 1);
        PostMessageA(hw, WM_CHAR, (WPARAM)(unsigned char)*p, 1);
        PostMessageA(hw, WM_KEYUP, vk, 0xC0000001u);
        Sleep(40);
    }
}

static DWORD WINAPI smoke_thread(LPVOID param) {
    (void)param;
    char path[MAX_PATH];
    const char* gid = g_sg16_game_id ? g_sg16_game_id : "sg1";

    /* Wait until window + first frames render */
    for (int i = 0; i < 120 && display_get_frame_count() < 2; i++) Sleep(100);
    Sleep(800);
    HWND hw = display_get_main_hwnd();
    if (!hw) {
        fprintf(stderr, "[SMOKE16] No main window created!\n");
        ExitProcess(2);
    }

    /* 1. Capture Splash screen */
    snprintf(path, sizeof(path), "%s\\01_splash.bmp", g_smoke_dir);
    display_save_bmp(path);
    uint32_t s1, d1, a1;
    host16_audio_get_stats(&s1, &d1, &a1);
    fprintf(stderr, "[SMOKE16] 01_splash: frames=%u audio_sub=%u done=%u audible=%u\n",
            display_get_frame_count(), s1, d1, a1);
    fflush(stderr);

    /* Click splash to advance to Sign-In screen */
    send_game_click(hw, 318, 220);
    Sleep(1600);

    /* 2. Capture Sign-In screen */
    snprintf(path, sizeof(path), "%s\\02_signin.bmp", g_smoke_dir);
    display_save_bmp(path);

    if (strcmp(gid, "sgwp") == 0) {
        send_game_click(hw, 95, 315);
        Sleep(700);
    } else if (strcmp(gid, "sgsj") == 0) {
        send_game_click(hw, 318, 200);
        Sleep(150);
        send_game_type(hw, "Tester");
        Sleep(200);
        send_game_click(hw, 265, 267);
        Sleep(1500);
    } else {
        send_game_click(hw, 555, 290);
        Sleep(700);
    }

    if (strcmp(gid, "sgsj") != 0) {
        HWND dlg = GetLastActivePopup(hw);
        if (dlg && dlg != hw) {
            HWND ed = FindWindowExA(dlg, NULL, "Edit", NULL);
            if (ed) SetWindowTextA(ed, "Tester");
            Sleep(150);
            PostMessageA(dlg, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), (LPARAM)GetDlgItem(dlg, IDOK));
            Sleep(1500);
        } else {
            send_game_type(hw, "Tester");
            Sleep(150);
            PostMessageA(hw, WM_KEYDOWN, VK_RETURN, 1);
            PostMessageA(hw, WM_CHAR, '\r', 1);
            PostMessageA(hw, WM_KEYUP, VK_RETURN, 0xC0000001u);
            Sleep(600);
            send_game_click(hw, 265, 267);
            Sleep(600);
            send_game_click(hw, 300, 220);
            Sleep(1500);
        }
    }

    /* 3. Capture Main Puzzle Menu */
    snprintf(path, sizeof(path), "%s\\03_menu.bmp", g_smoke_dir);
    display_save_bmp(path);

    /* 4. Enter first puzzle and verify tutorial/info popup */
    if (strcmp(gid, "sgwp") == 0) {
        send_game_click(hw, 120, 60);  /* Crossed Words */
    } else if (strcmp(gid, "sgsj") == 0) {
        send_game_click(hw, 210, 50);  /* Car Jam */
    } else {
        send_game_click(hw, 180, 115); /* Word Melt */
    }
    Sleep(1400);

    HWND pop = GetLastActivePopup(hw);
    if (pop && pop != hw) {
        RECT rMain, rPop;
        GetWindowRect(hw, &rMain);
        GetWindowRect(pop, &rPop);
        fprintf(stderr, "[SMOKE16] Popup main=(%ld,%ld,%ld,%ld) pop=(%ld,%ld,%ld,%ld)\n",
                rMain.left, rMain.top, rMain.right, rMain.bottom,
                rPop.left, rPop.top, rPop.right, rPop.bottom);
        fflush(stderr);
        PostMessageA(pop, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), (LPARAM)GetDlgItem(pop, IDOK));
        Sleep(500);
    } else {
        send_game_click(hw, 310, 326);
        Sleep(500);
    }

    snprintf(path, sizeof(path), "%s\\04_puzzle.bmp", g_smoke_dir);
    display_save_bmp(path);

    uint32_t s2, d2, a2;
    host16_audio_get_stats(&s2, &d2, &a2);
    fprintf(stderr, "[SMOKE16] Final: frames=%u audio_sub=%u done=%u audible=%u\n",
            display_get_frame_count(), s2, d2, a2);
    fflush(stderr);

    PostMessageA(hw, WM_CLOSE, 0, 0);
    Sleep(600);
    ExitProcess(0);
    return 0;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    (void)hInstance; (void)hPrevInstance; (void)nCmdShow;

    timeBeginPeriod(1);

    if (lpCmdLine) {
        if (strstr(lpCmdLine, "--mute")) {
            host16_audio_set_muted(true);
        }
        if (strstr(lpCmdLine, "--hires-fonts")) {
            display_set_hires_fonts(true);
        }
        const char* sm = strstr(lpCmdLine, "--smoke-audio");
        if (sm) {
            g_smoke_mode = true;
            host16_audio_set_debug(true);
            sm += strlen("--smoke-audio");
            while (*sm == ' ') sm++;
            if (*sm) {
                int i = 0;
                while (sm[i] && sm[i] != ' ' && i < MAX_PATH - 1) { g_smoke_dir[i] = sm[i]; i++; }
                g_smoke_dir[i] = '\0';
            } else {
                strcpy(g_smoke_dir, "smoke_sg1");
            }
            CreateDirectoryA(g_smoke_dir, NULL);
        }
    }

    display_init();
    host16_init_paths();
    cpu16_init();

    if (g_smoke_mode) {
        CreateThread(NULL, 0, smoke_thread, NULL, 0, NULL);
    }

    /* Enter recompiled Win16 startup at g_ne_entry_cs:g_ne_entry_ip */
    PUSH16_16(&g_ctx16, 0x0000u);
    PUSH16_16(&g_ctx16, 0x0000u);
    recomp16_call(&g_ctx16, g_ne_entry_cs, g_ne_entry_ip);

    timeEndPeriod(1);
    return 0;
}
