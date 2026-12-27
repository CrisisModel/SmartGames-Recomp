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
static bool     g_saved_fullscreen = false;
static int      g_window_scale = 2;       /* 1, 2, or 3 (persisted in display.ini) */
static bool     g_smooth_scaling = false; /* Fast crisp scaling by default (<0.2ms/frame) */
static bool     g_hires_fonts = false;    /* Optional native ClearType Hi-Res Font overlay */
static char     g_disp_ini_path[MAX_PATH] = {0};
static WINDOWPLACEMENT g_prev_wp = { sizeof(WINDOWPLACEMENT) };
static DWORD    g_prev_style = 0;
static HMENU    g_prev_menu = NULL;

static void display_init_ini_path(void) {
    if (g_disp_ini_path[0]) return;
    char dir[MAX_PATH] = {0};
    GetModuleFileNameA(NULL, dir, MAX_PATH);
    char* slash = strrchr(dir, '\\');
    if (slash) *slash = '\0';
    snprintf(g_disp_ini_path, sizeof(g_disp_ini_path), "%s\\display.ini", dir);
}

static void display_load_settings(void) {
    display_init_ini_path();
    int sc = (int)GetPrivateProfileIntA("Display", "Scale", 2, g_disp_ini_path);
    if (sc < 1) sc = 1;
    if (sc > 4) sc = 4;
    g_window_scale     = sc;
    g_smooth_scaling   = GetPrivateProfileIntA("Display", "SmoothScaling", 0, g_disp_ini_path) != 0;
    if (!g_hires_fonts) {
        g_hires_fonts  = GetPrivateProfileIntA("Display", "HiResFonts", 0, g_disp_ini_path) != 0;
    }
    g_saved_fullscreen = GetPrivateProfileIntA("Display", "Fullscreen", 0, g_disp_ini_path) != 0;
}

static void display_save_settings(void) {
    display_init_ini_path();
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", g_window_scale);
    WritePrivateProfileStringA("Display", "Scale", buf, g_disp_ini_path);
    WritePrivateProfileStringA("Display", "SmoothScaling", g_smooth_scaling ? "1" : "0", g_disp_ini_path);
    WritePrivateProfileStringA("Display", "HiResFonts", g_hires_fonts ? "1" : "0", g_disp_ini_path);
    WritePrivateProfileStringA("Display", "Fullscreen", g_fullscreen ? "1" : "0", g_disp_ini_path);
}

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

/* ---------------- Optional Hi-Res ClearType Font Overlay ---------------- */
#define MAX_HIRES_GLYPHS 2048
#define MAX_GLYPH_W      36
#define MAX_GLYPH_H      36

typedef struct HiResGlyph {
    bool     used;
    int16_t  x, y;        /* screen-space top-left in 636x438 */
    int16_t  y_page;      /* vertical page offset in primary DIB (0 or GAME_H) */
    uint8_t  w, h;        /* glyph cell dimensions in game pixels */
    uint8_t  ch;          /* ASCII character */
    uint8_t  color_idx;   /* 8-bit palette index */
    uint32_t fg_hash;     /* FNV-1a hash of DIB pixels AFTER draw_char_bf */
    uint8_t  bg[MAX_GLYPH_W * MAX_GLYPH_H]; /* clean 8-bit background BEFORE draw_char_bf */
} HiResGlyph;

static HiResGlyph g_hires_glyphs[MAX_HIRES_GLYPHS];
static int        g_hires_glyph_count = 0;

/* Pending capture state for in-flight draw_char_bf call */
static bool    g_pending_active = false;
static int     g_pending_x, g_pending_y, g_pending_w, g_pending_h;
static uint8_t g_pending_ch, g_pending_color;
static bool    g_pending_has_p1 = false;
static uint8_t g_pending_bg0[MAX_GLYPH_W * MAX_GLYPH_H];
static uint8_t g_pending_bg1[MAX_GLYPH_W * MAX_GLYPH_H];

/* Cached native ClearType HFONTs keyed by (pixel_height, bold) */
#define MAX_FONT_CACHE 24
typedef struct FontCacheEntry {
    int   px_h;
    bool  bold;
    HFONT hfont;
    TEXTMETRICA tm;
} FontCacheEntry;
static FontCacheEntry g_font_cache[MAX_FONT_CACHE];
static int            g_font_cache_count = 0;

static GuestDIB* find_dib(uint32_t hbmp);

static uint32_t dib_rect_snapshot_and_hash(const GuestDIB* dib, int x, int sy_base, int w, int h, uint8_t* out_buf) {
    uint32_t hash = 2166136261u;
    for (int row = 0; row < h; row++) {
        int sy = sy_base + row;
        int mem_row = dib->top_down ? sy : (dib->height - 1 - sy);
        const uint8_t* line = g_mem + dib->bits_va + (size_t)mem_row * (size_t)dib->stride;
        for (int col = 0; col < w; col++) {
            uint8_t v = line[x + col];
            if (out_buf) out_buf[row * w + col] = v;
            hash ^= v;
            hash *= 16777619u;
        }
    }
    return hash;
}

static FontCacheEntry* get_cached_hires_font(HDC hdc, int px_h, bool bold) {
    if (px_h < 6) px_h = 6;
    if (px_h > 240) px_h = 240;
    for (int i = 0; i < g_font_cache_count; i++) {
        if (g_font_cache[i].px_h == px_h && g_font_cache[i].bold == bold) {
            return &g_font_cache[i];
        }
    }
    int slot = g_font_cache_count;
    if (slot >= MAX_FONT_CACHE) {
        slot = 0;
        if (g_font_cache[0].hfont) DeleteObject(g_font_cache[0].hfont);
    } else {
        g_font_cache_count++;
    }
    HFONT hf = CreateFontA(
        -px_h, 0, 0, 0,
        bold ? FW_BOLD : FW_SEMIBOLD,
        FALSE, FALSE, FALSE,
        ANSI_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
        "Arial"
    );
    g_font_cache[slot].px_h  = px_h;
    g_font_cache[slot].bold  = bold;
    g_font_cache[slot].hfont = hf;
    HGDIOBJ old = SelectObject(hdc, hf);
    GetTextMetricsA(hdc, &g_font_cache[slot].tm);
    SelectObject(hdc, old);
    return &g_font_cache[slot];
}

int display_hires_glyph_begin(int x, int y, int w, int h, uint8_t ch, uint8_t color_idx) {
    if (g_pending_active) return -1;
    if (ch < 33 || ch > 126) return -1;
    if (w < 2 || h < 6 || w > MAX_GLYPH_W || h > MAX_GLYPH_H) return -1;
    if (x < 0 || y < 0 || x + w > GAME_W || y + h > GAME_H) return -1;
    GuestDIB* dib = g_primary_dib_handle ? find_dib(g_primary_dib_handle) : NULL;
    if (!dib || !dib->bits_va || x + w > dib->width || y + h > dib->height) return -1;

    g_pending_active = true;
    g_pending_x = x;
    g_pending_y = y;
    g_pending_w = w;
    g_pending_h = h;
    g_pending_ch = ch;
    g_pending_color = color_idx;
    dib_rect_snapshot_and_hash(dib, x, y, w, h, g_pending_bg0);
    g_pending_has_p1 = (dib->height >= GAME_H + y + h);
    if (g_pending_has_p1) {
        dib_rect_snapshot_and_hash(dib, x, y + GAME_H, w, h, g_pending_bg1);
    }
    return 1;
}

void display_hires_glyph_end(int token) {
    if (token <= 0 || !g_pending_active) return;
    g_pending_active = false;

    GuestDIB* dib = g_primary_dib_handle ? find_dib(g_primary_dib_handle) : NULL;
    if (!dib || !dib->bits_va) return;

    int x = g_pending_x, y = g_pending_y, w = g_pending_w, h = g_pending_h;
    int match_page = -1;
    uint32_t fg_hash = 0;
    uint8_t* chosen_bg = NULL;

    /* Detect whether draw_char_bf actually painted pixels into page 0 or page 1 of primary DIB */
    uint8_t cur[MAX_GLYPH_W * MAX_GLYPH_H];
    uint32_t h0 = dib_rect_snapshot_and_hash(dib, x, y, w, h, cur);
    if (memcmp(cur, g_pending_bg0, (size_t)(w * h)) != 0) {
        match_page = 0;
        fg_hash = h0;
        chosen_bg = g_pending_bg0;
    } else if (g_pending_has_p1) {
        uint32_t h1 = dib_rect_snapshot_and_hash(dib, x, y + GAME_H, w, h, cur);
        if (memcmp(cur, g_pending_bg1, (size_t)(w * h)) != 0) {
            match_page = GAME_H;
            fg_hash = h1;
            chosen_bg = g_pending_bg1;
        }
    }
    if (match_page < 0) return; /* Drew to an offscreen buffer or clipped completely */

    /* Evict any previously recorded glyph on the same page overlapping this cell */
    int free_slot = -1;
    for (int i = 0; i < MAX_HIRES_GLYPHS; i++) {
        HiResGlyph* g = &g_hires_glyphs[i];
        if (!g->used) {
            if (free_slot < 0) free_slot = i;
            continue;
        }
        if (g->y_page == match_page &&
            g->x < x + w && (g->x + g->w) > x &&
            g->y < y + h && (g->y + g->h) > y) {
            g->used = false;
            g_hires_glyph_count--;
            if (free_slot < 0) free_slot = i;
        }
    }
    if (free_slot < 0) {
        /* Table full: evict oldest slot 0 */
        free_slot = 0;
        if (g_hires_glyphs[0].used) g_hires_glyph_count--;
    }

    HiResGlyph* dst = &g_hires_glyphs[free_slot];
    dst->used      = true;
    dst->x         = (int16_t)x;
    dst->y         = (int16_t)y;
    dst->y_page    = (int16_t)match_page;
    dst->w         = (uint8_t)w;
    dst->h         = (uint8_t)h;
    dst->ch        = g_pending_ch;
    dst->color_idx = g_pending_color;
    dst->fg_hash   = fg_hash;
    memcpy(dst->bg, chosen_bg, (size_t)(w * h));
    g_hires_glyph_count++;
}

static void sync_hires_glyphs_for_rect(const GuestDIB* dib, int x_dst, int y_dst, int w, int h, int y_page) {
    if (g_hires_glyph_count <= 0 || !dib || dib->handle != g_primary_dib_handle) return;
    int x2 = x_dst + w, y2 = y_dst + h;
    for (int i = 0; i < MAX_HIRES_GLYPHS; i++) {
        HiResGlyph* g = &g_hires_glyphs[i];
        if (!g->used || g->y_page != y_page) continue;
        if (g->x >= x2 || (g->x + g->w) <= x_dst || g->y >= y2 || (g->y + g->h) <= y_dst) continue;

        /* Verify whether the game still has this exact glyph in vscreen */
        uint8_t cur[MAX_GLYPH_W * MAX_GLYPH_H];
        uint32_t cur_hash = dib_rect_snapshot_and_hash(dib, g->x, g->y + g->y_page, g->w, g->h, cur);
        if (cur_hash != g->fg_hash) {
            g->used = false;
            g_hires_glyph_count--;
            continue;
        }
        /* When Hi-Res Fonts are ON, restore clean background pixels in g_front_bgra
           only where draw_char_bf painted foreground pixels! */
        if (g_hires_fonts) {
            for (int row = 0; row < g->h; row++) {
                int dy = g->y + row;
                if (dy < y_dst || dy >= y2 || dy < 0 || dy >= GAME_H) continue;
                uint32_t* dst_line = g_front_bgra + (size_t)dy * GAME_W;
                for (int col = 0; col < g->w; col++) {
                    int dx = g->x + col;
                    if (dx < x_dst || dx >= x2 || dx < 0 || dx >= GAME_W) continue;
                    uint8_t bg_idx = g->bg[row * g->w + col];
                    if (cur[row * g->w + col] != bg_idx) {
                        dst_line[dx] = dib->palette[bg_idx];
                    }
                }
            }
        }
    }
}

static void render_hires_glyphs(HDC hdc, const RECT* vp) {
    if (!g_hires_fonts || g_hires_glyph_count <= 0) return;
    int vw = vp->right - vp->left;
    int vh = vp->bottom - vp->top;
    if (vw <= 0 || vh <= 0) return;

    int saved = SaveDC(hdc);
    IntersectClipRect(hdc, vp->left, vp->top, vp->right, vp->bottom);
    SetBkMode(hdc, TRANSPARENT);
    SetTextAlign(hdc, TA_TOP | TA_CENTER);

    double sx = (double)vw / (double)GAME_W;
    double sy = (double)vh / (double)GAME_H;

    for (int i = 0; i < MAX_HIRES_GLYPHS; i++) {
        const HiResGlyph* g = &g_hires_glyphs[i];
        if (!g->used || g->y_page != g_last_src_y_offset) continue;

        int wx1 = vp->left + (int)(g->x * sx + 0.5);
        int wy1 = vp->top  + (int)(g->y * sy + 0.5);
        int wx2 = vp->left + (int)((g->x + g->w) * sx + 0.5);
        int wy2 = vp->top  + (int)((g->y + g->h) * sy + 0.5);
        int wh  = wy2 - wy1;
        if (wh < 4) continue;

        int px_h = (int)(wh * 0.96 + 0.5);
        bool bold = (g->h >= 18);
        FontCacheEntry* fce = get_cached_hires_font(hdc, px_h, bold);
        SelectObject(hdc, fce->hfont);

        uint32_t bgra = g_global_palette[g->color_idx];
        COLORREF col = RGB((bgra >> 16) & 0xFF, (bgra >> 8) & 0xFF, bgra & 0xFF);
        SetTextColor(hdc, col);

        int cx = (wx1 + wx2) / 2;
        int ty = wy1 - (fce->tm.tmInternalLeading / 2);
        char c = (char)g->ch;
        RECT clip = { wx1 - 2, wy1 - 2, wx2 + 2, wy2 + 2 };
        ExtTextOutA(hdc, cx, ty, ETO_CLIPPED, &clip, &c, 1, NULL);
    }

    RestoreDC(hdc, saved);
}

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

    display_load_settings();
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
    CheckMenuItem(g_disp_submenu, IDM_DISP_SCALE_1X,    MF_BYCOMMAND | ((!g_fullscreen && g_window_scale == 1) ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(g_disp_submenu, IDM_DISP_SCALE_2X,    MF_BYCOMMAND | ((!g_fullscreen && g_window_scale == 2) ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(g_disp_submenu, IDM_DISP_SCALE_3X,    MF_BYCOMMAND | ((!g_fullscreen && g_window_scale == 3) ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(g_disp_submenu, IDM_DISP_CRISP,       MF_BYCOMMAND | (!g_smooth_scaling ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(g_disp_submenu, IDM_DISP_SMOOTH,      MF_BYCOMMAND | ( g_smooth_scaling ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(g_disp_submenu, IDM_DISP_HIRES_FONTS, MF_BYCOMMAND | ( g_hires_fonts    ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(g_disp_submenu, IDM_DISP_FULLSCREEN,  MF_BYCOMMAND | ( g_fullscreen     ? MF_CHECKED : MF_UNCHECKED));
}

bool display_get_hires_fonts(void) {
    return g_hires_fonts;
}

void display_set_hires_fonts(bool enabled) {
    g_hires_fonts = enabled;
    update_display_menu_checks();
    GuestDIB* dib = g_primary_dib_handle ? find_dib(g_primary_dib_handle) : NULL;
    if (dib && dib->bits_va) {
        /* Re-composite primary DIB so low-res glyphs hide/reappear immediately */
        for (int row = 0; row < GAME_H; row++) {
            int sy = g_last_src_y_offset + row;
            if (sy < 0 || sy >= dib->height) continue;
            int mem_row = dib->top_down ? sy : (dib->height - 1 - sy);
            const uint8_t* src_line = g_mem + dib->bits_va + (size_t)mem_row * (size_t)dib->stride;
            uint32_t* dst_line = g_front_bgra + (size_t)row * GAME_W;
            for (int col = 0; col < GAME_W && col < dib->width; col++) {
                dst_line[col] = dib->palette[src_line[col]];
            }
        }
        sync_hires_glyphs_for_rect(dib, 0, 0, GAME_W, GAME_H, g_last_src_y_offset);
        display_present(NULL);
    }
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
            AppendMenuA(g_disp_submenu, MF_STRING, IDM_DISP_HIRES_FONTS, "Hi-Res Fonts (ClearType)");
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
    g_window_scale = scale;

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
    update_display_menu_checks();
    display_save_settings();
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
        g_fullscreen = false;
        HMENU restore_menu = g_prev_menu ? g_prev_menu : g_last_guest_menu;
        if (restore_menu) display_attach_menu(g_main_hwnd, restore_menu);
        SetWindowPlacement(g_main_hwnd, &g_prev_wp);
        SetWindowPos(g_main_hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    update_display_menu_checks();
    display_save_settings();
    InvalidateRect(g_main_hwnd, NULL, TRUE);
}

HWND display_create_main_window(const char* class_name, const char* title, DWORD style, int w, int h, HMENU hMenu) {
    (void)style; (void)w; (void)h;
    /* Upgrade to modern resizable overlapped window sized cleanly to saved scale (default 2x) */
    DWORD modern_style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;

    RECT work;
    SystemParametersInfoA(SPI_GETWORKAREA, 0, &work, 0);
    int max_w = (work.right - work.left) - 40;
    int max_h = (work.bottom - work.top) - 90;
    int cw = GAME_W * g_window_scale;
    int ch = GAME_H * g_window_scale;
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
        if (g_saved_fullscreen) {
            display_toggle_fullscreen();
        }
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
    sync_hires_glyphs_for_rect(dib, x_dst, y_dst, w, h, y_src - y_dst);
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

    render_hires_glyphs(hdc, &vp);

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
        if (id >= IDM_DISP_SCALE_1X && id <= IDM_DISP_HIRES_FONTS) {
            switch (id) {
                case IDM_DISP_SCALE_1X: display_set_scale(1); break;
                case IDM_DISP_SCALE_2X: display_set_scale(2); break;
                case IDM_DISP_SCALE_3X: display_set_scale(3); break;
                case IDM_DISP_FULLSCREEN: display_toggle_fullscreen(); break;
                case IDM_DISP_CRISP: g_smooth_scaling = false; update_display_menu_checks(); display_save_settings(); display_present(NULL); break;
                case IDM_DISP_SMOOTH: g_smooth_scaling = true; update_display_menu_checks(); display_save_settings(); display_present(NULL); break;
                case IDM_DISP_HIRES_FONTS: display_set_hires_fonts(!g_hires_fonts); display_save_settings(); break;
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
