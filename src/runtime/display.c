#include "display.h"
#ifdef RUNTIME16
#include "../runtime16/cpu16.h"
#else
#include "cpu.h"
#endif
#include <stdio.h>
#include <string.h>

static HWND     g_main_hwnd = NULL;
static uint32_t g_guest_wndproc = 0;
static HICON    g_app_icon = NULL;
static HMENU    g_disp_submenu = NULL;
static HMENU    g_last_guest_menu = NULL;

static bool     g_fullscreen = false;
static bool     g_smooth_scaling = false; /* Fast crisp scaling by default (<0.2ms/frame) */
static WINDOWPLACEMENT g_prev_wp = { sizeof(WINDOWPLACEMENT) };
static DWORD    g_prev_style = 0;
static HMENU    g_prev_menu = NULL;

/* Persistent native 32-bit DIBSection front buffer (top-down 636x438) for fast StretchBlt */
static HDC      g_front_hdc = NULL;
static HBITMAP  g_front_hbmp = NULL;
static uint32_t* g_front_bgra = NULL;
static uint32_t g_front_fallback[GAME_H * GAME_W];
static uint32_t g_frame_count = 0;
static bool     g_front_dirty = false;
static bool     g_bars_dirty = true;
static DWORD    g_last_present_ms = 0;

/* Synthetic GDI handles (0x50000000+ for mem DCs, 0x60000000+ for DIBs) */
#define MAX_MEM_DCS 16
#define MAX_DIBS    16

typedef struct MemDC {
    bool     used;
    uint32_t handle;
    uint32_t selected_dib;
} MemDC;

static MemDC    g_mem_dcs[MAX_MEM_DCS];
static GuestDIB g_dibs[MAX_DIBS];
static bool     g_dib_used[MAX_DIBS];
static uint32_t g_primary_dib_handle = 0;
static int      g_last_src_y_offset = 0;

/* Global active palette (synced from SetDIBColorTable / CreatePalette) */
static uint32_t g_global_palette[256];

void display_init(void) {
    memset(g_front_fallback, 0, sizeof(g_front_fallback));
    g_front_bgra = g_front_fallback;

    /* Create persistent 32-bit top-down DIBSection for fast StretchBlt presentation */
    HDC screen_dc = GetDC(NULL);
    if (screen_dc) {
        g_front_hdc = CreateCompatibleDC(screen_dc);
        BITMAPINFO bmi;
        memset(&bmi, 0, sizeof(bmi));
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = GAME_W;
        bmi.bmiHeader.biHeight = -GAME_H;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = NULL;
        g_front_hbmp = CreateDIBSection(g_front_hdc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
        if (g_front_hbmp && bits) {
            SelectObject(g_front_hdc, g_front_hbmp);
            g_front_bgra = (uint32_t*)bits;
            memset(g_front_bgra, 0, GAME_W * GAME_H * sizeof(uint32_t));
        }
        ReleaseDC(NULL, screen_dc);
    }

    memset(g_mem_dcs, 0, sizeof(g_mem_dcs));
    memset(g_dibs, 0, sizeof(g_dibs));
    memset(g_dib_used, 0, sizeof(g_dib_used));
    for (int i = 0; i < 256; i++) {
        uint8_t c = (uint8_t)i;
        g_global_palette[i] = ((uint32_t)c << 16) | ((uint32_t)c << 8) | c;
    }

    /* Enable modern Per-Monitor V2 DPI awareness if available */
    HMODULE user32 = GetModuleHandleA("user32.dll");
    if (user32) {
        typedef BOOL (WINAPI *SetDpiCtxFn)(HANDLE);
        SetDpiCtxFn fn = (SetDpiCtxFn)GetProcAddress(user32, "SetProcessDpiAwarenessContext");
        if (fn) {
            fn((HANDLE)(intptr_t)-4); /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */
        } else {
            SetProcessDPIAware();
        }
    }
}

void display_set_icon_path(const char* ico_path) {
    if (ico_path && ico_path[0]) {
        g_app_icon = (HICON)LoadImageA(NULL, ico_path, IMAGE_ICON, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE);
    }
}

void display_register_guest_wndproc(const char* class_name, uint32_t wndproc_va) {
    (void)class_name;
    g_guest_wndproc = wndproc_va;
}

HWND display_get_main_hwnd(void) {
    return g_main_hwnd;
}

uint32_t display_get_frame_count(void) {
    return g_frame_count;
}

void display_set_palette_entry(int idx, uint8_t r, uint8_t g, uint8_t b) {
    if (idx >= 0 && idx < 256) {
        g_global_palette[idx] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    }
}

static void update_display_menu_checks(void) {
    if (!g_disp_submenu) return;
    CheckMenuItem(g_disp_submenu, IDM_DISP_CRISP,  MF_BYCOMMAND | (!g_smooth_scaling ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(g_disp_submenu, IDM_DISP_SMOOTH, MF_BYCOMMAND | ( g_smooth_scaling ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(g_disp_submenu, IDM_DISP_FULLSCREEN, MF_BYCOMMAND | (g_fullscreen ? MF_CHECKED : MF_UNCHECKED));
}

void display_attach_menu(HWND hwnd, HMENU hMenu) {
    if (!hwnd) return;
    g_last_guest_menu = hMenu;
    if (hMenu && !g_fullscreen) {
        /* Append modern Display submenu if not already attached */
        int cnt = GetMenuItemCount(hMenu);
        bool has_disp = false;
        for (int i = 0; i < cnt; i++) {
            char buf[64] = {0};
            GetMenuStringA(hMenu, (UINT)i, buf, sizeof(buf), MF_BYPOSITION);
            if (strcmp(buf, "&Display") == 0) {
                has_disp = true;
                break;
            }
        }
        if (!has_disp) {
            g_disp_submenu = CreatePopupMenu();
            AppendMenuA(g_disp_submenu, MF_STRING, IDM_DISP_SCALE_1X, "1x Window (636x438)");
            AppendMenuA(g_disp_submenu, MF_STRING, IDM_DISP_SCALE_2X, "2x Window (1272x876)");
            AppendMenuA(g_disp_submenu, MF_STRING, IDM_DISP_SCALE_3X, "3x Window (1908x1314)");
            AppendMenuA(g_disp_submenu, MF_SEPARATOR, 0, NULL);
            AppendMenuA(g_disp_submenu, MF_STRING, IDM_DISP_CRISP, "Crisp Pixel Scaling");
            AppendMenuA(g_disp_submenu, MF_STRING, IDM_DISP_SMOOTH, "Smooth Bilinear Scaling");
            AppendMenuA(g_disp_submenu, MF_SEPARATOR, 0, NULL);
            AppendMenuA(g_disp_submenu, MF_STRING, IDM_DISP_FULLSCREEN, "Fullscreen\tAlt+Enter / F11");
            AppendMenuA(g_disp_submenu, MF_STRING, IDM_DISP_SCREENSHOT, "Save Screenshot\tF12");
            AppendMenuA(hMenu, MF_POPUP, (UINT_PTR)g_disp_submenu, "&Display");
            update_display_menu_checks();
        }
        SetMenu(hwnd, hMenu);
        DrawMenuBar(hwnd);
    } else if (!g_fullscreen) {
        SetMenu(hwnd, NULL);
    }
}

void display_set_scale(int scale) {
    if (!g_main_hwnd) return;
    if (g_fullscreen) display_toggle_fullscreen();
    if (scale < 1) scale = 1;
    if (scale > 4) scale = 4;

    RECT work;
    SystemParametersInfoA(SPI_GETWORKAREA, 0, &work, 0);
    int max_w = (work.right - work.left) - 40;
    int max_h = (work.bottom - work.top) - 80;

    int cw = GAME_W * scale;
    int ch = GAME_H * scale;
    if (cw > max_w || ch > max_h) {
        double sx = (double)max_w / GAME_W;
        double sy = (double)max_h / GAME_H;
        double s = sx < sy ? sx : sy;
        if (s < 1.0) s = 1.0;
        cw = (int)(GAME_W * s);
        ch = (int)(GAME_H * s);
    }

    RECT rc = { 0, 0, cw, ch };
    DWORD style = (DWORD)GetWindowLongPtrA(g_main_hwnd, GWL_STYLE);
    BOOL has_menu = (GetMenu(g_main_hwnd) != NULL);
    AdjustWindowRect(&rc, style, has_menu);
    int ww = rc.right - rc.left;
    int wh = rc.bottom - rc.top;
    int x = work.left + ((work.right - work.left) - ww) / 2;
    int y = work.top + ((work.bottom - work.top) - wh) / 2;
    SetWindowPos(g_main_hwnd, NULL, x, y, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
    InvalidateRect(g_main_hwnd, NULL, TRUE);
}

void display_toggle_fullscreen(void) {
    if (!g_main_hwnd) return;
    if (!g_fullscreen) {
        g_prev_style = (DWORD)GetWindowLongPtrA(g_main_hwnd, GWL_STYLE);
        g_prev_menu = GetMenu(g_main_hwnd);
        GetWindowPlacement(g_main_hwnd, &g_prev_wp);

        MONITORINFO mi = { sizeof(MONITORINFO) };
        GetMonitorInfoA(MonitorFromWindow(g_main_hwnd, MONITOR_DEFAULTTONEAREST), &mi);

        SetMenu(g_main_hwnd, NULL);
        SetWindowLongPtrA(g_main_hwnd, GWL_STYLE, (LONG_PTR)(WS_POPUP | WS_VISIBLE));
        SetWindowPos(g_main_hwnd, HWND_TOP,
                     mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_fullscreen = true;
    } else {
        SetWindowLongPtrA(g_main_hwnd, GWL_STYLE, (LONG_PTR)g_prev_style);
        if (g_prev_menu) SetMenu(g_main_hwnd, g_prev_menu);
        SetWindowPlacement(g_main_hwnd, &g_prev_wp);
        SetWindowPos(g_main_hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_fullscreen = false;
    }
    update_display_menu_checks();
    InvalidateRect(g_main_hwnd, NULL, TRUE);
}

HWND display_create_main_window(const char* class_name, const char* title, DWORD style, int w, int h, HMENU hMenu) {
    (void)style; (void)w; (void)h;
    /* Upgrade to modern resizable overlapped window sized cleanly to 2x (auto-fitted) */
    DWORD modern_style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;

    RECT work;
    SystemParametersInfoA(SPI_GETWORKAREA, 0, &work, 0);
    int max_w = (work.right - work.left) - 40;
    int max_h = (work.bottom - work.top) - 90;
    int cw = GAME_W * 2;
    int ch = GAME_H * 2;
    if (cw > max_w || ch > max_h) {
        double sx = (double)max_w / GAME_W;
        double sy = (double)max_h / GAME_H;
        double s = sx < sy ? sx : sy;
        if (s < 1.0) s = 1.0;
        cw = (int)(GAME_W * s);
        ch = (int)(GAME_H * s);
    }

    RECT rc = { 0, 0, cw, ch };
    AdjustWindowRect(&rc, modern_style, TRUE);
    int ww = rc.right - rc.left;
    int wh = rc.bottom - rc.top;
    int x = work.left + ((work.right - work.left) - ww) / 2;
    int y = work.top + ((work.bottom - work.top) - wh) / 2;

    const char* win_title = (title && title[0]) ? title : "Smart Games Puzzle Challenge 2 (Modern PC Recomp)";
    HWND hwnd = CreateWindowExA(
        0,
        class_name,
        win_title,
        modern_style,
        x, y, ww, wh,
        NULL, hMenu, GetModuleHandleA(NULL), NULL
    );
    if (hwnd) {
        g_main_hwnd = hwnd;
        if (g_app_icon) {
            SendMessageA(hwnd, WM_SETICON, ICON_BIG, (LPARAM)g_app_icon);
            SendMessageA(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)g_app_icon);
        }
        if (hMenu) display_attach_menu(hwnd, hMenu);
    }
    return hwnd;
}

void display_get_viewport(RECT* out_vp) {
    RECT cr = { 0, 0, GAME_W, GAME_H };
    if (g_main_hwnd) {
        GetClientRect(g_main_hwnd, &cr);
    }
    int cw = cr.right - cr.left;
    int ch = cr.bottom - cr.top;
    if (cw <= 0 || ch <= 0) {
        out_vp->left = 0; out_vp->top = 0; out_vp->right = GAME_W; out_vp->bottom = GAME_H;
        return;
    }
    /* Preserve 4:3 (640x480) aspect ratio */
    double sx = (double)cw / (double)GAME_W;
    double sy = (double)ch / (double)GAME_H;
    double s = sx < sy ? sx : sy;
    int vw = (int)(GAME_W * s + 0.5);
    int vh = (int)(GAME_H * s + 0.5);
    if (vw < 1) vw = 1;
    if (vh < 1) vh = 1;
    int vx = (cw - vw) / 2;
    int vy = (ch - vh) / 2;
    out_vp->left = vx;
    out_vp->top = vy;
    out_vp->right = vx + vw;
    out_vp->bottom = vy + vh;
}

void display_win_to_game(int wx, int wy, int* gx, int* gy) {
    RECT vp;
    display_get_viewport(&vp);
    int vw = vp.right - vp.left;
    int vh = vp.bottom - vp.top;
    int x = (int)(((double)(wx - vp.left) * GAME_W) / (double)vw);
    int y = (int)(((double)(wy - vp.top) * GAME_H) / (double)vh);
    if (x < 0) x = 0;
    if (x >= GAME_W) x = GAME_W - 1;
    if (y < 0) y = 0;
    if (y >= GAME_H) y = GAME_H - 1;
    *gx = x;
    *gy = y;
}

void display_game_to_win(int gx, int gy, int* wx, int* wy) {
    RECT vp;
    display_get_viewport(&vp);
    int vw = vp.right - vp.left;
    int vh = vp.bottom - vp.top;
    *wx = vp.left + (int)(((double)gx * vw) / (double)GAME_W);
    *wy = vp.top + (int)(((double)gy * vh) / (double)GAME_H);
}

/* Synthetic GDI handles (16-bit safe in RUNTIME16, 32-bit in PE32) */
#ifdef RUNTIME16
#define MEM_DC_TAG   0x5000u
#define MEM_DC_MASK  0xFF00u
#define DIB_TAG      0x6000u
#define DIB_MASK     0xFF00u
#define HANDLE_IDX(h) ((h) & 0xFFu)
#else
#define MEM_DC_TAG   0x50000000u
#define MEM_DC_MASK  0xFFFF0000u
#define DIB_TAG      0x60000000u
#define DIB_MASK     0xFFFF0000u
#define HANDLE_IDX(h) ((h) & 0xFFFFu)
#endif

static MemDC* find_mem_dc(uint32_t hdc) {
    if ((hdc & MEM_DC_MASK) != MEM_DC_TAG) return NULL;
    uint32_t idx = HANDLE_IDX(hdc);
    if (idx < MAX_MEM_DCS && g_mem_dcs[idx].used) return &g_mem_dcs[idx];
    return NULL;
}

static GuestDIB* find_dib(uint32_t hbmp) {
    if ((hbmp & DIB_MASK) != DIB_TAG) return NULL;
    uint32_t idx = HANDLE_IDX(hbmp);
    if (idx < MAX_DIBS && g_dib_used[idx]) return &g_dibs[idx];
    return NULL;
}

bool display_is_mem_dc(uint32_t hdc) {
    return find_mem_dc(hdc) != NULL;
}

uint32_t display_create_mem_dc(void) {
    for (int i = 0; i < MAX_MEM_DCS; i++) {
        if (!g_mem_dcs[i].used) {
            g_mem_dcs[i].used = true;
            g_mem_dcs[i].handle = MEM_DC_TAG | (uint32_t)i;
            g_mem_dcs[i].selected_dib = 0;
            return g_mem_dcs[i].handle;
        }
    }
    return 0;
}

void display_delete_dc(uint32_t hdc) {
    MemDC* dc = find_mem_dc(hdc);
    if (dc) dc->used = false;
}

uint32_t display_create_dib_section(uint32_t hdc, uint32_t pbmi_va, uint32_t ppv_bits_va) {
    (void)hdc;
    int32_t biWidth  = (int32_t)MEM32(pbmi_va + 4);
    int32_t biHeight = (int32_t)MEM32(pbmi_va + 8);
    uint16_t biBitCount = MEM16(pbmi_va + 14);
    (void)biBitCount;

    int w = biWidth > 0 ? biWidth : -biWidth;
    int h = biHeight > 0 ? biHeight : -biHeight;
    bool top_down = (biHeight < 0);
    int stride = (w + 3) & ~3;
    uint32_t total_bytes = (uint32_t)(stride * h);
    uint32_t bits_va = 0;
    uint16_t bits_sel = 0;
#ifdef RUNTIME16
    bits_sel = ldt_alloc_mem(total_bytes, true);
    if (!bits_sel) return 0;
    bits_va = ldt_seg_base(bits_sel);
    if (ppv_bits_va) {
        W_MEM16(ppv_bits_va + 0, 0u);
        W_MEM16(ppv_bits_va + 2, bits_sel);
    }
#else
    bits_va = guest_alloc(total_bytes, true);
    if (!bits_va) return 0;
    if (ppv_bits_va) {
        W_MEM32(ppv_bits_va, bits_va);
    }
#endif

    for (int i = 0; i < MAX_DIBS; i++) {
        if (!g_dib_used[i]) {
            g_dib_used[i] = true;
            g_dibs[i].handle = DIB_TAG | (uint32_t)i;
            g_dibs[i].bits_va = bits_va;
            g_dibs[i].bits_sel = bits_sel;
            g_dibs[i].width = w;
            g_dibs[i].height = h;
            g_dibs[i].stride = stride;
            g_dibs[i].top_down = top_down;
            memcpy(g_dibs[i].palette, g_global_palette, sizeof(g_global_palette));
            /* Also seed initial color table if present in BITMAPINFO (WinGCreateBitmap) */
            if (MEM32(pbmi_va) >= 40u) {
                bool any_nz = false;
                for (int c = 0; c < 256; c++) {
                    if (MEM32(pbmi_va + 40u + (uint32_t)c * 4u) != 0) { any_nz = true; break; }
                }
                if (any_nz) {
                    for (int c = 0; c < 256; c++) {
                        uint8_t b = MEM8(pbmi_va + 40u + (uint32_t)c * 4u + 0);
                        uint8_t g = MEM8(pbmi_va + 40u + (uint32_t)c * 4u + 1);
                        uint8_t r = MEM8(pbmi_va + 40u + (uint32_t)c * 4u + 2);
                        g_dibs[i].palette[c] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
                    }
                }
            }
            if (w >= GAME_W && h >= GAME_H) {
                g_primary_dib_handle = g_dibs[i].handle;
            }
            return g_dibs[i].handle;
        }
    }
    return 0;
}

uint32_t display_select_object(uint32_t hdc, uint32_t hobj) {
    MemDC* dc = find_mem_dc(hdc);
    if (!dc) return 0;
    uint32_t prev = dc->selected_dib;
    if (find_dib(hobj)) {
        dc->selected_dib = hobj;
    }
    return prev;
}

bool display_delete_object(uint32_t hobj) {
    GuestDIB* dib = find_dib(hobj);
    if (!dib) return false;
#ifdef RUNTIME16
    if (dib->bits_sel) ldt_free_mem(dib->bits_sel);
#else
    if (dib->bits_va) guest_free(dib->bits_va);
#endif
    uint32_t idx = HANDLE_IDX(hobj);
    g_dib_used[idx] = false;
    if (g_primary_dib_handle == hobj) g_primary_dib_handle = 0;
    return true;
}

static void convert_dib_rect_to_front(const GuestDIB* dib, int x_dst, int y_dst, int w, int h, int x_src, int y_src) {
    if (!dib || !dib->bits_va) return;
    for (int row = 0; row < h; row++) {
        int dy = y_dst + row;
        int sy = y_src + row;
        if (dy < 0 || dy >= GAME_H || sy < 0 || sy >= dib->height) continue;
        int mem_row = dib->top_down ? sy : (dib->height - 1 - sy);
        const uint8_t* src_line = g_mem + dib->bits_va + (size_t)mem_row * (size_t)dib->stride;
        uint32_t* dst_line = g_front_bgra + (size_t)dy * GAME_W;
        for (int col = 0; col < w; col++) {
            int dx = x_dst + col;
            int sx = x_src + col;
            if (dx < 0 || dx >= GAME_W || sx < 0 || sx >= dib->width) continue;
            dst_line[dx] = dib->palette[src_line[sx]];
        }
    }
}

uint32_t display_set_dib_color_table(uint32_t hdc, uint32_t start, uint32_t count, uint32_t colors_va) {
    GuestDIB* dib = NULL;
    MemDC* dc = find_mem_dc(hdc);
    if (dc && dc->selected_dib) dib = find_dib(dc->selected_dib);
    if (!dib && g_primary_dib_handle) dib = find_dib(g_primary_dib_handle);

    uint32_t applied = 0;
    for (uint32_t i = 0; i < count && (start + i) < 256; i++) {
        /* RGBQUAD in guest memory: { B, G, R, Reserved } */
        uint8_t b = MEM8(colors_va + i * 4 + 0);
        uint8_t g = MEM8(colors_va + i * 4 + 1);
        uint8_t r = MEM8(colors_va + i * 4 + 2);
        uint32_t bgra = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        g_global_palette[start + i] = bgra;
        if (dib) dib->palette[start + i] = bgra;
        applied++;
    }
    /* Re-composite the full screen with the updated palette and mark dirty */
    if (dib) {
        convert_dib_rect_to_front(dib, 0, 0, GAME_W, GAME_H, 0, g_last_src_y_offset);
        g_front_dirty = true;
        DWORD now = GetTickCount();
        if (now - g_last_present_ms >= 16) {
            display_present(NULL);
        }
    }
    return applied;
}

void display_refresh_palette(void) {
    GuestDIB* dib = g_primary_dib_handle ? find_dib(g_primary_dib_handle) : NULL;
    if (dib) {
        memcpy(dib->palette, g_global_palette, sizeof(g_global_palette));
        convert_dib_rect_to_front(dib, 0, 0, GAME_W, GAME_H, 0, g_last_src_y_offset);
        g_front_dirty = true;
    }
}

bool display_bitblt(uint32_t hdc_dst, int x_dst, int y_dst, int w, int h, uint32_t hdc_src, int x_src, int y_src) {
    (void)hdc_dst;
    MemDC* src_dc = find_mem_dc(hdc_src);
    if (!src_dc || !src_dc->selected_dib) return false;
    GuestDIB* dib = find_dib(src_dc->selected_dib);
    if (!dib) return false;

    /* Track vertical page offset if DMAWIN blits from top/bottom half of double-height vscreen */
    if (y_dst == 0 && h == GAME_H) {
        g_last_src_y_offset = y_src;
    }

    convert_dib_rect_to_front(dib, x_dst, y_dst, w, h, x_src, y_src);
    g_frame_count++;
    g_front_dirty = true;

    /* Coalesce multiple dirty-rect BitBlts per frame; only present synchronously if
       an animation/dissolve hasn't returned to PeekMessageA within 16ms. */
    DWORD now = GetTickCount();
    if (now - g_last_present_ms >= 16) {
        display_present(NULL);
    }
    return true;
}

bool display_stretch_dibits(uint32_t hdc_dst, int x_dst, int y_dst, int w_dst, int h_dst,
                            int x_src, int y_src, int w_src, int h_src,
                            uint32_t bits_va, uint32_t pbmi_va) {
    (void)hdc_dst; (void)w_dst; (void)h_dst;
    if (!bits_va || !pbmi_va) return false;
    int32_t biWidth  = (int32_t)MEM32(pbmi_va + 4);
    int32_t biHeight = (int32_t)MEM32(pbmi_va + 8);
    int w = biWidth > 0 ? biWidth : -biWidth;
    int h = biHeight > 0 ? biHeight : -biHeight;
    bool top_down = (biHeight < 0);
    int stride = (w + 3) & ~3;

    /* Note: StretchDIBits ySrc is bottom-up for bottom-up DIBs */
    for (int row = 0; row < h_src; row++) {
        int dy = y_dst + row;
        if (dy < 0 || dy >= GAME_H) continue;
        int mem_row = top_down ? (y_src + row) : (y_src + h_src - 1 - row);
        if (mem_row < 0 || mem_row >= h) continue;
        const uint8_t* src_line = g_mem + bits_va + (size_t)mem_row * (size_t)stride;
        uint32_t* dst_line = g_front_bgra + (size_t)dy * GAME_W;
        for (int col = 0; col < w_src; col++) {
            int dx = x_dst + col;
            int sx = x_src + col;
            if (dx < 0 || dx >= GAME_W || sx < 0 || sx >= w) continue;
            dst_line[dx] = g_global_palette[src_line[sx]];
        }
    }
    g_frame_count++;
    g_front_dirty = true;
    DWORD now = GetTickCount();
    if (now - g_last_present_ms >= 16) {
        display_present(NULL);
    }
    return true;
}

void display_flush_if_dirty(void) {
    if (g_front_dirty) {
        display_present(NULL);
    }
}

void display_present(HDC hdc_opt) {
    if (!g_main_hwnd) return;
    HDC hdc = hdc_opt ? hdc_opt : GetDC(g_main_hwnd);
    if (!hdc) return;

    RECT vp;
    display_get_viewport(&vp);

    /* Fill black letterbox / pillarbox bars only when window size/paint requires it */
    if (g_bars_dirty || hdc_opt != NULL) {
        RECT cr;
        GetClientRect(g_main_hwnd, &cr);
        HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
        if (vp.left > 0) {
            RECT r = { 0, 0, vp.left, cr.bottom }; FillRect(hdc, &r, black);
        }
        if (vp.right < cr.right) {
            RECT r = { vp.right, 0, cr.right, cr.bottom }; FillRect(hdc, &r, black);
        }
        if (vp.top > 0) {
            RECT r = { 0, 0, cr.right, vp.top }; FillRect(hdc, &r, black);
        }
        if (vp.bottom < cr.bottom) {
            RECT r = { 0, vp.bottom, cr.right, cr.bottom }; FillRect(hdc, &r, black);
        }
        g_bars_dirty = false;
    }

    int vw = vp.right - vp.left;
    int vh = vp.bottom - vp.top;

    if (g_front_hdc && g_front_hbmp) {
        if (vw == GAME_W && vh == GAME_H) {
            BitBlt(hdc, vp.left, vp.top, GAME_W, GAME_H, g_front_hdc, 0, 0, SRCCOPY);
        } else {
            SetStretchBltMode(hdc, g_smooth_scaling ? HALFTONE : COLORONCOLOR);
            if (g_smooth_scaling) SetBrushOrgEx(hdc, 0, 0, NULL);
            StretchBlt(hdc, vp.left, vp.top, vw, vh, g_front_hdc, 0, 0, GAME_W, GAME_H, SRCCOPY);
        }
    } else {
        BITMAPINFO bmi;
        memset(&bmi, 0, sizeof(bmi));
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = GAME_W;
        bmi.bmiHeader.biHeight = -GAME_H;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        SetStretchBltMode(hdc, g_smooth_scaling ? HALFTONE : COLORONCOLOR);
        StretchDIBits(hdc, vp.left, vp.top, vw, vh, 0, 0, GAME_W, GAME_H, g_front_bgra, &bmi, DIB_RGB_COLORS, SRCCOPY);
    }

    g_front_dirty = false;
    g_last_present_ms = GetTickCount();

    if (!hdc_opt) ReleaseDC(g_main_hwnd, hdc);
}

bool display_save_bmp(const char* path) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    uint32_t row_bytes = GAME_W * 3;
    uint32_t img_size = row_bytes * GAME_H;
    uint32_t file_size = 54 + img_size;
    uint8_t hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &file_size, 4);
    uint32_t off = 54; memcpy(hdr + 10, &off, 4);
    uint32_t bsz = 40; memcpy(hdr + 14, &bsz, 4);
    int32_t w = GAME_W, h = GAME_H;
    memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4);
    uint16_t planes = 1, bpp = 24;
    memcpy(hdr + 26, &planes, 2); memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &img_size, 4);
    fwrite(hdr, 1, 54, f);
    uint8_t row[GAME_W * 3];
    for (int y = GAME_H - 1; y >= 0; y--) {
        const uint32_t* src = g_front_bgra + (size_t)y * GAME_W;
        for (int x = 0; x < GAME_W; x++) {
            uint32_t p = src[x];
            row[x * 3 + 0] = (uint8_t)(p & 0xFF);
            row[x * 3 + 1] = (uint8_t)((p >> 8) & 0xFF);
            row[x * 3 + 2] = (uint8_t)((p >> 16) & 0xFF);
        }
        fwrite(row, 1, row_bytes, f);
    }
    fclose(f);
    return true;
}

/* Native Host Window Procedure -> translates modern window events into guest MainWndProc */
#ifdef RUNTIME16
extern LRESULT host16_dispatch_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, uint32_t wndproc_far);
extern void    host16_audio_on_wom_done(WPARAM wParam, LPARAM lParam, uint32_t* out_wp, uint32_t* out_lp);
extern void    host16_on_main_window_resized(void);
#else
extern uint32_t host_hwnd_to_guest(HWND hwnd);
extern void     audio_on_wom_done(WPARAM wParam, LPARAM lParam, uint32_t* out_wp, uint32_t* out_lp);
#endif

LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    /* Modern Display hotkeys & menu commands */
    if (msg == WM_KEYDOWN && wParam == VK_F11) {
        display_toggle_fullscreen();
        return 0;
    }
    if (msg == WM_SYSKEYDOWN && wParam == VK_RETURN && (lParam & (1 << 29))) {
        display_toggle_fullscreen();
        return 0;
    }
    if (msg == WM_KEYDOWN && wParam == VK_F12) {
        char buf[64];
        snprintf(buf, sizeof(buf), "screenshot_%u.bmp", g_frame_count);
        display_save_bmp(buf);
        return 0;
    }
    if (msg == WM_COMMAND) {
        UINT id = LOWORD(wParam);
        if (id >= IDM_DISP_SCALE_1X && id <= IDM_DISP_SCREENSHOT) {
            switch (id) {
                case IDM_DISP_SCALE_1X: display_set_scale(1); break;
                case IDM_DISP_SCALE_2X: display_set_scale(2); break;
                case IDM_DISP_SCALE_3X: display_set_scale(3); break;
                case IDM_DISP_FULLSCREEN: display_toggle_fullscreen(); break;
                case IDM_DISP_CRISP: g_smooth_scaling = false; update_display_menu_checks(); display_present(NULL); break;
                case IDM_DISP_SMOOTH: g_smooth_scaling = true; update_display_menu_checks(); display_present(NULL); break;
                case IDM_DISP_SCREENSHOT: {
                    char buf[64];
                    snprintf(buf, sizeof(buf), "screenshot_%u.bmp", g_frame_count);
                    display_save_bmp(buf);
                    break;
                }
            }
            return 0;
        }
    }

    if (msg == WM_ERASEBKGND) {
        return 1;
    }

    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        display_present(hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    if (msg == WM_SIZE) {
        g_bars_dirty = true;
#ifdef RUNTIME16
        host16_on_main_window_resized();
#endif
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }

    /* Remap mouse coordinates from scaled window space to 640x480 game space */
    LPARAM guest_lp = lParam;
    WPARAM guest_wp = wParam;
    if (msg == WM_MOUSEMOVE || msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ||
        msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP ||
        msg == WM_RBUTTONDBLCLK || msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) {
        int wx = (int)(short)LOWORD(lParam);
        int wy = (int)(short)HIWORD(lParam);
        int gx, gy;
        display_win_to_game(wx, wy, &gx, &gy);
        guest_lp = MAKELPARAM(gx, gy);
    } else if (msg == MM_WOM_DONE) {
        uint32_t gwp = 0, glp = 0;
#ifdef RUNTIME16
        host16_audio_on_wom_done(wParam, lParam, &gwp, &glp);
#else
        audio_on_wom_done(wParam, lParam, &gwp, &glp);
#endif
        guest_wp = gwp;
        guest_lp = glp;
    }

    /* Forward relevant messages to recompiled guest MainWndProc */
    if (g_guest_wndproc && (
        msg == WM_CREATE || msg == WM_DESTROY || msg == WM_CLOSE || msg == WM_QUERYENDSESSION ||
        msg == WM_COMMAND || msg == WM_SYSCOMMAND ||
        msg == WM_VSCROLL || msg == WM_HSCROLL ||
        msg == WM_ACTIVATE || msg == WM_ACTIVATEAPP || msg == WM_SETFOCUS || msg == WM_KILLFOCUS ||
        msg == WM_MOUSEMOVE || msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK ||
        msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_RBUTTONDBLCLK ||
        msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_CHAR || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP ||
        msg == WM_SETCURSOR || msg == WM_TIMER ||
        msg == MM_WOM_DONE || msg == MM_MCINOTIFY)) {
#ifdef RUNTIME16
        return host16_dispatch_wndproc(hwnd, msg, guest_wp, guest_lp, g_guest_wndproc);
#else
        uint32_t args[4] = {
            host_hwnd_to_guest(hwnd),
            (uint32_t)msg,
            (uint32_t)guest_wp,
            (uint32_t)guest_lp
        };
        return (LRESULT)(int32_t)call_guest_stdcall(&g_ctx, g_guest_wndproc, 4, args);
#endif
    }

    return DefWindowProcA(hwnd, msg, wParam, lParam);
}
