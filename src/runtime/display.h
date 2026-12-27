#pragma once

#include <windows.h>
#include <stdint.h>
#include <stdbool.h>

#define GAME_W 636
#define GAME_H 438

/* Display menu command IDs (high range unused by SGPC2) */
#define IDM_DISP_SCALE_1X    0x7F01
#define IDM_DISP_SCALE_2X    0x7F02
#define IDM_DISP_SCALE_3X    0x7F03
#define IDM_DISP_FULLSCREEN  0x7F04
#define IDM_DISP_CRISP       0x7F05
#define IDM_DISP_SMOOTH      0x7F06
#define IDM_DISP_SCREENSHOT  0x7F07
#define IDM_DISP_HIRES_FONTS 0x7F08

typedef struct GuestDIB {
    uint32_t handle;       /* synthetic HBITMAP handle */
    uint32_t bits_va;      /* guest VA of 8-bit pixel buffer */
    uint16_t bits_sel;     /* Win16 LDT selector (used when RUNTIME16) */
    int      width;
    int      height;       /* abs(biHeight) */
    int      stride;       /* 4-byte aligned row stride */
    bool     top_down;     /* true if biHeight < 0 */
    uint32_t palette[256]; /* 0x00RRGGBB (BGRA in little endian) */
} GuestDIB;

void display_init(void);
void display_set_icon_path(const char* ico_path);

/* Window & WndProc management */
void     display_register_guest_wndproc(const char* class_name, uint32_t wndproc_va);
HWND     display_create_main_window(const char* class_name, const char* title, DWORD style, int w, int h, HMENU hMenu);
HWND     display_get_main_hwnd(void);
void     display_attach_menu(HWND hwnd, HMENU hMenu);
void     display_toggle_fullscreen(void);
void     display_set_scale(int scale);
void     display_set_hires_fonts(bool enabled);
bool     display_get_hires_fonts(void);
int      display_hires_glyph_begin(int x, int y, int w, int h, uint8_t ch, uint8_t color_idx);
void     display_hires_glyph_end(int token);

/* Coordinate conversion */
void     display_win_to_game(int wx, int wy, int* gx, int* gy);
void     display_game_to_win(int gx, int gy, int* wx, int* wy);
void     display_get_viewport(RECT* out_vp);

/* GDI / DIBSection interception */
uint32_t display_create_mem_dc(void);
void     display_delete_dc(uint32_t hdc);
bool     display_is_mem_dc(uint32_t hdc);
uint32_t display_create_dib_section(uint32_t hdc, uint32_t pbmi_va, uint32_t ppv_bits_va);
uint32_t display_select_object(uint32_t hdc, uint32_t hobj);
bool     display_delete_object(uint32_t hobj);
uint32_t display_set_dib_color_table(uint32_t hdc, uint32_t start, uint32_t count, uint32_t colors_va);
bool     display_bitblt(uint32_t hdc_dst, int x_dst, int y_dst, int w, int h, uint32_t hdc_src, int x_src, int y_src);
bool     display_stretch_dibits(uint32_t hdc_dst, int x_dst, int y_dst, int w_dst, int h_dst,
                                int x_src, int y_src, int w_src, int h_src,
                                uint32_t bits_va, uint32_t pbmi_va);
void     display_present(HDC hdc_opt);
void     display_flush_if_dirty(void);
void     display_refresh_palette(void);
bool     display_save_bmp(const char* path);
uint32_t display_get_frame_count(void);
void     display_set_palette_entry(int idx, uint8_t r, uint8_t g, uint8_t b);

/* Native HostWndProc */
LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
