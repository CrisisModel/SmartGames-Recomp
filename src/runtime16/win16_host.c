#include "cpu16.h"
#include "../runtime/display.h"
#include <windows.h>
#include <mmsystem.h>
#include <commdlg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <direct.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>

/* ---------------- Globals & Configuration ---------------- */
static char g_exe_dir[MAX_PATH]  = {0};
static char g_data_dir[MAX_PATH] = {0}; /* primary data\ or OPT\ directory */
static char g_alt_dir[MAX_PATH]  = {0}; /* optional secondary CMN\ directory (e.g. SGSJ.PAK in dev tree) */
static char g_user_dir[MAX_PATH] = {0}; /* userdata_<game> */
static char g_ini_path[MAX_PATH] = {0}; /* userdata_<game>\<INI> */

static bool g_audio_muted = false;
static bool g_audio_debug = false;
static uint32_t g_stat_submitted = 0;
static uint32_t g_stat_completed = 0;
static uint32_t g_stat_nonsilent = 0;

/* Synthetic fixed 16-bit module handles */
#define HMOD_KERNEL    0x0100u
#define HINST_SELF     0x0101u
#define HMOD_WING      0x0102u
#define HMOD_DLL_BASE  0x0103u
#define MAX_RES_DLLS   16

/* Special reserved LDT segments */
static uint16_t g_psp_sel = 0;
static uint16_t g_env_sel = 0;

/* Local heap inside auto-DS (grows from 0x6000 to 0xBFFF, well below stack at 0xFF00) */
static uint16_t g_local_heap_ptr = 0x6000u;

/* DOS DTA for INT 21h FindFirst/FindNext */
static uint16_t g_dta_seg = 0;
static uint16_t g_dta_off = 0;
static HANDLE   g_dos_find = INVALID_HANDLE_VALUE;

/* ---------------- Utility: Guest String & Far Ptr Helpers ---------------- */
static inline uint32_t far_to_lin(uint32_t fp) {
    uint16_t sel = (uint16_t)(fp >> 16);
    uint16_t off = (uint16_t)(fp & 0xFFFFu);
    if (!sel) return 0;
    return SEG_ADDR(sel, off);
}

static const char* read_guest_str(uint32_t fp, char* buf, size_t sz) {
    if (!fp || !buf || sz == 0) {
        if (buf && sz) buf[0] = '\0';
        return "";
    }
    uint32_t lin = far_to_lin(fp);
    if (!lin) { buf[0] = '\0'; return ""; }
    size_t i = 0;
    while (i + 1 < sz) {
        uint8_t c = MEM8(lin + (uint32_t)i);
        buf[i] = (char)c;
        if (c == 0) break;
        i++;
    }
    buf[i] = '\0';
    return buf;
}

static char* read_guest_str_dup(uint32_t fp, size_t max_len) {
    if (!fp || max_len == 0) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    uint32_t lin = far_to_lin(fp);
    if (!lin) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    size_t len = 0;
    while (len + 1 < max_len && (lin + (uint32_t)len) < GUEST16_MEM_SIZE && MEM8(lin + (uint32_t)len) != 0) {
        len++;
    }
    char* out = (char*)malloc(len + 1);
    if (!out) return NULL;
    if (len > 0) memcpy(out, g_mem + lin, len);
    out[len] = '\0';
    return out;
}

static void write_guest_str(uint32_t fp, const char* s, size_t max_len) {
    if (!fp || !max_len) return;
    uint32_t lin = far_to_lin(fp);
    if (!lin) return;
    size_t i = 0;
    if (s) {
        while (s[i] && i + 1 < max_len) {
            W_MEM8(lin + (uint32_t)i, (uint8_t)s[i]);
            i++;
        }
    }
    W_MEM8(lin + (uint32_t)i, 0);
}

/* ---------------- Path Discovery & Portable Redirection ---------------- */
static bool file_exists(const char* p) {
    DWORD a = GetFileAttributesA(p);
    return (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY));
}

static bool dir_exists(const char* p) {
    DWORD a = GetFileAttributesA(p);
    return (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY));
}

void host16_init_paths(void) {
    GetModuleFileNameA(NULL, g_exe_dir, MAX_PATH);
    char* slash = strrchr(g_exe_dir, '\\');
    if (slash) *slash = '\0';

    /* Locate primary data directory (portable data\ next to exe, or default dev dump dir) */
    char cand[MAX_PATH];
    snprintf(cand, sizeof(cand), "%s\\data", g_exe_dir);
    if (dir_exists(cand)) {
        GetFullPathNameA(cand, MAX_PATH, g_data_dir, NULL);
    } else {
        const char* rel = g_sg16_default_data_rel ? g_sg16_default_data_rel : "";
        const char* prefixes[] = { "%s\\%s", "%s\\..\\%s", "%s" };
        for (int i = 0; i < 3 && rel[0]; i++) {
            if (i < 2) snprintf(cand, sizeof(cand), prefixes[i], g_exe_dir, rel);
            else snprintf(cand, sizeof(cand), "%s", rel);
            if (dir_exists(cand)) {
                GetFullPathNameA(cand, MAX_PATH, g_data_dir, NULL);
                break;
            }
        }
        if (!g_data_dir[0]) strncpy(g_data_dir, g_exe_dir, MAX_PATH - 1);
    }

    /* Optional sibling CMN directory (e.g., SGStratajams\SUPPORT\CMN for SGSJ.PAK in dev tree) */
    if (g_data_dir[0]) {
        char tmp[MAX_PATH];
        strncpy(tmp, g_data_dir, MAX_PATH - 1);
        tmp[MAX_PATH - 1] = '\0';
        char* last = strrchr(tmp, '\\');
        if (last && _stricmp(last + 1, "OPT") == 0) {
            strcpy(last + 1, "CMN");
            if (dir_exists(tmp)) strncpy(g_alt_dir, tmp, MAX_PATH - 1);
        }
    }

    const char* udir = g_sg16_user_dir_name ? g_sg16_user_dir_name : "userdata_sg1";
    const char* inin = g_sg16_ini_name ? g_sg16_ini_name : "SGC1.INI";
    snprintf(g_user_dir, sizeof(g_user_dir), "%s\\%s", g_exe_dir, udir);
    CreateDirectoryA(g_user_dir, NULL);
    snprintf(g_ini_path, sizeof(g_ini_path), "%s\\%s", g_user_dir, inin);

    /* Create default INI if missing (enable WinG + Sound + Music) */
    if (!file_exists(g_ini_path)) {
        FILE* f = fopen(g_ini_path, "w");
        if (f) {
            fprintf(f,
                "[Hardware]\n"
                "GraphicStrategy=2\n"
                "SoundStrategy=2\n"
                "MusicStrategy=2\n"
                "ResourceDirectory=C:\\SG1\\\n"
                "\n"
                "[Options]\n"
                "SoundOn=2\n"
                "MusicOn=2\n");
            fclose(f);
        }
    }
}

static bool find_data_file(const char* base, char* out, size_t out_sz) {
    char cand[MAX_PATH];
    const char* dirs[] = { g_data_dir, g_alt_dir, g_exe_dir };
    for (int i = 0; i < 3; i++) {
        if (!dirs[i] || !dirs[i][0]) continue;
        snprintf(cand, sizeof(cand), "%s\\%s", dirs[i], base);
        if (file_exists(cand)) { snprintf(out, out_sz, "%s", cand); return true; }
    }
    return false;
}

static void resolve_path16(const char* in_path, char* out, size_t out_sz, bool for_write) {
    if (!in_path || !in_path[0]) { out[0] = '\0'; return; }
    const char* base = strrchr(in_path, '\\');
    const char* base2 = strrchr(in_path, '/');
    if (base2 && (!base || base2 > base)) base = base2;
    base = base ? base + 1 : in_path;

    /* Redirect any game .INI file to userdata_<game>\<INI> */
    const char* dot = strrchr(base, '.');
    if (dot && _stricmp(dot, ".INI") == 0) {
        snprintf(out, out_sz, "%s", g_ini_path);
        return;
    }
    /* User saves / roster / .WIP / .DAT files live in userdata_<game> */
    if (for_write) {
        if (in_path[1] == ':' && _strnicmp(in_path, g_user_dir, strlen(g_user_dir)) == 0) {
            snprintf(out, out_sz, "%s", in_path);
        } else {
            snprintf(out, out_sz, "%s\\%s", g_user_dir, base);
        }
        return;
    }
    /* For wildcard searches (FindFirst/FindNext, e.g. *.PAK or P001*.DAT):
       pick the first directory containing a matching file. */
    if (strchr(base, '*') || strchr(base, '?')) {
        const char* dirs[] = { g_user_dir, g_data_dir, g_alt_dir, g_exe_dir };
        char cand[MAX_PATH];
        for (int i = 0; i < 4; i++) {
            if (!dirs[i] || !dirs[i][0]) continue;
            snprintf(cand, sizeof(cand), "%s\\%s", dirs[i], base);
            WIN32_FIND_DATAA fd;
            HANDLE hf = FindFirstFileA(cand, &fd);
            if (hf != INVALID_HANDLE_VALUE) {
                FindClose(hf);
                snprintf(out, out_sz, "%s", cand);
                return;
            }
        }
        snprintf(out, out_sz, "%s\\%s", g_user_dir, base);
        return;
    }
    /* For reads: check userdata_<game> first, then data/alt/exe dirs, then literal path */
    char cand[MAX_PATH];
    snprintf(cand, sizeof(cand), "%s\\%s", g_user_dir, base);
    if (file_exists(cand)) { snprintf(out, out_sz, "%s", cand); return; }
    if (find_data_file(base, out, out_sz)) return;
    snprintf(out, out_sz, "%s", in_path);
}

/* ---------------- 16-bit Handle Maps ---------------- */
#define MAX_H16 1024

static HWND     g_hwnd_tbl[MAX_H16];
static HDC      g_hdc_tbl[MAX_H16];
static HGDIOBJ  g_gdi_tbl[MAX_H16];
static HMENU    g_hmenu_tbl[MAX_H16];
static HANDLE   g_hcur_tbl[MAX_H16];

/* Track game-space rectangles of WS_CHILD controls (SCROLLBAR, BUTTON) on main_hwnd
 * so they rescale seamlessly if the user resizes the window or toggles fullscreen. */
#define MAX_CHILD16 32
typedef struct ChildCtrl16 {
    HWND hw;
    int  gx, gy, gw, gh;
} ChildCtrl16;
static ChildCtrl16 g_child16[MAX_CHILD16];

static void track_child16(HWND hw, int gx, int gy, int gw, int gh) {
    if (!hw) return;
    int free_slot = -1;
    for (int i = 0; i < MAX_CHILD16; i++) {
        if (g_child16[i].hw == hw) {
            g_child16[i].gx = gx; g_child16[i].gy = gy;
            g_child16[i].gw = gw; g_child16[i].gh = gh;
            return;
        }
        if (free_slot < 0 && (!g_child16[i].hw || !IsWindow(g_child16[i].hw))) free_slot = i;
    }
    if (free_slot >= 0) {
        g_child16[free_slot].hw = hw;
        g_child16[free_slot].gx = gx; g_child16[free_slot].gy = gy;
        g_child16[free_slot].gw = gw; g_child16[free_slot].gh = gh;
    }
}

static void untrack_child16(HWND hw) {
    if (!hw) return;
    for (int i = 0; i < MAX_CHILD16; i++) {
        if (g_child16[i].hw == hw) g_child16[i].hw = NULL;
    }
}

void host16_on_main_window_resized(void) {
    HWND main_hw = display_get_main_hwnd();
    if (!main_hw) return;
    for (int i = 0; i < MAX_CHILD16; i++) {
        HWND ch = g_child16[i].hw;
        if (!ch) continue;
        if (!IsWindow(ch) || GetParent(ch) != main_hw) {
            g_child16[i].hw = NULL;
            continue;
        }
        int x1, y1, x2, y2;
        display_game_to_win(g_child16[i].gx, g_child16[i].gy, &x1, &y1);
        display_game_to_win(g_child16[i].gx + g_child16[i].gw, g_child16[i].gy + g_child16[i].gh, &x2, &y2);
        MoveWindow(ch, x1, y1, x2 - x1, y2 - y1, TRUE);
    }
}

static void prune_dead_hwnds(void) {
    for (int i = 1; i < MAX_H16; i++) {
        if (g_hwnd_tbl[i] && !IsWindow(g_hwnd_tbl[i])) {
            g_hwnd_tbl[i] = NULL;
        }
    }
}

static void unmap_hwnd_native(HWND h) {
    if (!h) return;
    for (int i = 1; i < MAX_H16; i++) {
        if (g_hwnd_tbl[i] == h) g_hwnd_tbl[i] = NULL;
    }
}

static uint16_t map_hwnd_to_16(HWND h) {
    if (!h) return 0;
    int free_slot = -1;
    for (int i = 1; i < MAX_H16; i++) {
        if (g_hwnd_tbl[i] == h) return (uint16_t)(0x1000u + i);
        if (free_slot < 0 && (!g_hwnd_tbl[i] || !IsWindow(g_hwnd_tbl[i]))) {
            if (g_hwnd_tbl[i]) g_hwnd_tbl[i] = NULL;
            free_slot = i;
        }
    }
    if (free_slot > 0) {
        g_hwnd_tbl[free_slot] = h;
        return (uint16_t)(0x1000u + free_slot);
    }
    return 0;
}
static HWND map_16_to_hwnd(uint16_t h) {
    if (h >= 0x1001u && h < 0x1000u + MAX_H16) return g_hwnd_tbl[h - 0x1000u];
    return NULL;
}
static uint16_t map_hdc_to_16(HDC h) {
    if (!h) return 0;
    for (int i = 1; i < MAX_H16; i++) if (g_hdc_tbl[i] == h) return (uint16_t)(0x2000u + i);
    for (int i = 1; i < MAX_H16; i++) if (!g_hdc_tbl[i]) { g_hdc_tbl[i] = h; return (uint16_t)(0x2000u + i); }
    return 0;
}
static HDC map_16_to_hdc(uint16_t h) {
    if (h >= 0x2001u && h < 0x2000u + MAX_H16) return g_hdc_tbl[h - 0x2000u];
    return NULL;
}
static void unmap_hdc_16(uint16_t h) {
    if (h >= 0x2001u && h < 0x2000u + MAX_H16) g_hdc_tbl[h - 0x2000u] = NULL;
}
static uint16_t map_gdi_to_16(HGDIOBJ h) {
    if (!h) return 0;
    for (int i = 1; i < MAX_H16; i++) if (g_gdi_tbl[i] == h) return (uint16_t)(0x3000u + i);
    for (int i = 1; i < MAX_H16; i++) if (!g_gdi_tbl[i]) { g_gdi_tbl[i] = h; return (uint16_t)(0x3000u + i); }
    return 0;
}
static HGDIOBJ map_16_to_gdi(uint16_t h) {
    if (h >= 0x3001u && h < 0x3000u + MAX_H16) return g_gdi_tbl[h - 0x3000u];
    return NULL;
}
static void unmap_gdi_16(uint16_t h) {
    if (h >= 0x3001u && h < 0x3000u + MAX_H16) g_gdi_tbl[h - 0x3000u] = NULL;
}
static uint16_t map_hmenu_to_16(HMENU h) {
    if (!h) return 0;
    for (int i = 1; i < MAX_H16; i++) if (g_hmenu_tbl[i] == h) return (uint16_t)(0x4000u + i);
    for (int i = 1; i < MAX_H16; i++) if (!g_hmenu_tbl[i]) { g_hmenu_tbl[i] = h; return (uint16_t)(0x4000u + i); }
    return 0;
}
static HMENU map_16_to_hmenu(uint16_t h) {
    if (h >= 0x4001u && h < 0x4000u + MAX_H16) return g_hmenu_tbl[h - 0x4000u];
    return NULL;
}
static void unmap_hmenu_16(uint16_t h) {
    if (h >= 0x4001u && h < 0x4000u + MAX_H16) g_hmenu_tbl[h - 0x4000u] = NULL;
}
static uint16_t map_hcur_to_16(HANDLE h) {
    if (!h) return 0;
    for (int i = 1; i < MAX_H16; i++) if (g_hcur_tbl[i] == h) return (uint16_t)(0x4800u + i);
    for (int i = 1; i < MAX_H16; i++) if (!g_hcur_tbl[i]) { g_hcur_tbl[i] = h; return (uint16_t)(0x4800u + i); }
    return 0;
}
static HANDLE map_16_to_hcur(uint16_t h) {
    if (h >= 0x4801u && h < 0x4800u + MAX_H16) return g_hcur_tbl[h - 0x4800u];
    return NULL;
}
static void unmap_hcur_16(uint16_t h) {
    if (h >= 0x4801u && h < 0x4800u + MAX_H16) g_hcur_tbl[h - 0x4800u] = NULL;
}

/* ---------------- NE Resource Loader (SGC1.EXE & SGC1D1.DLL) ---------------- */
typedef struct NEResEntry {
    uint16_t type_id;
    uint16_t res_id;
    uint32_t file_off;
    uint32_t file_len;
    char     type_name[32];
    char     res_name[32];
} NEResEntry;

typedef struct NEResFile {
    bool        loaded;
    char        mod_name[64];
    FILE*       fp;
    NEResEntry* entries;
    uint32_t    count;
} NEResFile;

static NEResFile g_res_dlls[MAX_RES_DLLS];

typedef struct HrsrcRec {
    int16_t  dll_slot; /* -1 = embedded g_sg1_res[], 0..MAX_RES_DLLS-1 = g_res_dlls[slot] */
    uint32_t entry_idx;
} HrsrcRec;

#define MAX_HRSRC 8192
static HrsrcRec g_hrsrc_tbl[MAX_HRSRC];
static uint32_t g_hrsrc_count = 0;

static uint16_t alloc_hrsrc(int16_t slot, uint32_t entry_idx) {
    for (uint32_t i = 0; i < g_hrsrc_count; i++) {
        if (g_hrsrc_tbl[i].dll_slot == slot && g_hrsrc_tbl[i].entry_idx == entry_idx) {
            return (uint16_t)(i + 1u);
        }
    }
    if (g_hrsrc_count >= MAX_HRSRC) return 0;
    g_hrsrc_tbl[g_hrsrc_count].dll_slot = slot;
    g_hrsrc_tbl[g_hrsrc_count].entry_idx = entry_idx;
    g_hrsrc_count++;
    return (uint16_t)g_hrsrc_count;
}

static void load_ne_res_table(NEResFile* rf, const char* path) {
    if (rf->loaded || !path || !path[0]) return;
    rf->fp = fopen(path, "rb");
    if (!rf->fp) return;
    fseek(rf->fp, 0, SEEK_END);
    long fsz = ftell(rf->fp);
    if (fsz < 0x40) { fclose(rf->fp); rf->fp = NULL; return; }
    fseek(rf->fp, 0x3C, SEEK_SET);
    uint16_t ne_off = 0;
    fread(&ne_off, 2, 1, rf->fp);
    if (ne_off + 0x40 >= fsz) { fclose(rf->fp); rf->fp = NULL; return; }

    fseek(rf->fp, ne_off + 0x24, SEEK_SET);
    uint16_t res_rel = 0, rname_rel = 0;
    fread(&res_rel, 2, 1, rf->fp);
    fread(&rname_rel, 2, 1, rf->fp);
    uint32_t res_off = (uint32_t)ne_off + res_rel;
    uint32_t tbl_len = (rname_rel > res_rel) ? (uint32_t)(rname_rel - res_rel) : 65536u;
    if (res_off + tbl_len > (uint32_t)fsz) tbl_len = (uint32_t)fsz - res_off;

    uint8_t* buf = (uint8_t*)malloc(tbl_len);
    fseek(rf->fp, res_off, SEEK_SET);
    fread(buf, 1, tbl_len, rf->fp);

    uint16_t shift = (uint16_t)(buf[0] | (buf[1] << 8));
    /* First pass: count */
    uint32_t pos = 2, total = 0;
    while (pos + 2 <= tbl_len) {
        uint16_t rt = (uint16_t)(buf[pos] | (buf[pos+1] << 8));
        if (rt == 0) break;
        uint16_t cnt = (uint16_t)(buf[pos+2] | (buf[pos+3] << 8));
        total += cnt;
        pos += 8 + cnt * 12;
    }
    rf->entries = (NEResEntry*)calloc(total ? total : 1, sizeof(NEResEntry));
    rf->count = 0;
    pos = 2;
    while (pos + 2 <= tbl_len) {
        uint16_t rt = (uint16_t)(buf[pos] | (buf[pos+1] << 8));
        if (rt == 0) break;
        uint16_t cnt = (uint16_t)(buf[pos+2] | (buf[pos+3] << 8));
        char tname[32] = {0};
        if (!(rt & 0x8000u) && rt < tbl_len) {
            uint8_t nlen = buf[rt];
            if (nlen >= sizeof(tname)) nlen = sizeof(tname) - 1;
            memcpy(tname, buf + rt + 1, nlen);
            tname[nlen] = '\0';
        }
        pos += 8;
        for (uint16_t i = 0; i < cnt && pos + 12 <= tbl_len; i++) {
            uint16_t off = (uint16_t)(buf[pos] | (buf[pos+1] << 8));
            uint16_t len = (uint16_t)(buf[pos+2] | (buf[pos+3] << 8));
            uint16_t rid = (uint16_t)(buf[pos+6] | (buf[pos+7] << 8));
            pos += 12;
            NEResEntry* e = &rf->entries[rf->count++];
            e->type_id = rt;
            e->res_id = rid;
            e->file_off = (uint32_t)off << shift;
            e->file_len = (uint32_t)len << shift;
            strncpy(e->type_name, tname, sizeof(e->type_name) - 1);
            if (!(rid & 0x8000u) && rid < tbl_len) {
                uint8_t nlen = buf[rid];
                if (nlen >= sizeof(e->res_name)) nlen = sizeof(e->res_name) - 1;
                memcpy(e->res_name, buf + rid + 1, nlen);
                e->res_name[nlen] = '\0';
            }
        }
    }
    free(buf);

    /* Parse Borland NE RT_NAMETABLE (0x800F) to attach string names to integer-ID resources */
    for (uint32_t i = 0; i < rf->count; i++) {
        if (rf->entries[i].type_id == 0x800Fu && rf->entries[i].file_len > 0) {
            uint32_t nlen = rf->entries[i].file_len;
            uint8_t* nt = (uint8_t*)malloc(nlen);
            if (nt) {
                fseek(rf->fp, (long)rf->entries[i].file_off, SEEK_SET);
                fread(nt, 1, nlen, rf->fp);
                uint32_t p = 0;
                while (p + 7 <= nlen) {
                    uint16_t rec_len = (uint16_t)(nt[p] | (nt[p+1] << 8));
                    if (rec_len < 8 || p + rec_len > nlen) break;
                    uint16_t rtype = (uint16_t)(nt[p+2] | (nt[p+3] << 8));
                    uint16_t rid   = (uint16_t)(nt[p+4] | (nt[p+5] << 8));
                    const char* rname = (const char*)(nt + p + 7);
                    /* Match against entries */
                    for (uint32_t j = 0; j < rf->count; j++) {
                        uint16_t et = (uint16_t)(rf->entries[j].type_id & 0x7FFFu);
                        if (et == (rtype & 0x7FFFu) && rf->entries[j].res_id == rid) {
                            strncpy(rf->entries[j].res_name, rname, sizeof(rf->entries[j].res_name) - 1);
                            break;
                        }
                    }
                    p += rec_len;
                }
                free(nt);
            }
            break;
        }
    }

    rf->loaded = true;
}

static uint16_t load_ne_dll(const char* base_name) {
    /* Already loaded? */
    for (int i = 0; i < MAX_RES_DLLS; i++) {
        if (g_res_dlls[i].loaded && _stricmp(g_res_dlls[i].mod_name, base_name) == 0) {
            return (uint16_t)(HMOD_DLL_BASE + i);
        }
    }
    char path[MAX_PATH];
    if (!find_data_file(base_name, path, sizeof(path))) {
        char with_dll[MAX_PATH];
        snprintf(with_dll, sizeof(with_dll), "%s.DLL", base_name);
        if (!find_data_file(with_dll, path, sizeof(path))) return 0;
    }
    for (int i = 0; i < MAX_RES_DLLS; i++) {
        if (!g_res_dlls[i].loaded) {
            load_ne_res_table(&g_res_dlls[i], path);
            if (g_res_dlls[i].loaded) {
                strncpy(g_res_dlls[i].mod_name, base_name, sizeof(g_res_dlls[i].mod_name) - 1);
                return (uint16_t)(HMOD_DLL_BASE + i);
            }
            return 0;
        }
    }
    return 0;
}

static uint16_t ne_find_resource(uint16_t hmod, uint32_t lpName, uint32_t lpType) {
    bool type_is_id = ((lpType >> 16) == 0);
    uint16_t want_tid = (uint16_t)(lpType & 0xFFFFu);
    char want_tname[64] = {0};
    if (!type_is_id) {
        read_guest_str(lpType, want_tname, sizeof(want_tname));
        if (want_tname[0] == '#') {
            type_is_id = true;
            want_tid = (uint16_t)atoi(want_tname + 1);
        } else if (_stricmp(want_tname, "BIN") == 0) {
            type_is_id = true;
            want_tid = 0x7F01u;
        }
    }

    bool name_is_id = ((lpName >> 16) == 0);
    uint16_t want_rid = (uint16_t)(lpName & 0xFFFFu);
    char want_rname[64] = {0};
    if (!name_is_id) {
        read_guest_str(lpName, want_rname, sizeof(want_rname));
        if (want_rname[0] == '#') {
            name_is_id = true;
            want_rid = (uint16_t)atoi(want_rname + 1);
        }
    }

    /* Check embedded EXE resources (RT_DIALOG + BIN manifest) when hmod is self/0 */
    if (hmod == 0 || hmod == HINST_SELF) {
        if (type_is_id) {
            uint16_t wt = (uint16_t)(want_tid & 0x7FFFu);
            for (uint32_t i = 0; i < g_sg1_res_count; i++) {
                if (g_sg1_res[i].type_id != wt) continue;
                if ((name_is_id && g_sg1_res[i].res_id == want_rid) ||
                    (!name_is_id && g_sg1_res[i].name[0] && _stricmp(g_sg1_res[i].name, want_rname) == 0)) {
                    return alloc_hrsrc(-1, i);
                }
            }
        }
        return 0;
    }

    if (hmod < HMOD_DLL_BASE || hmod >= HMOD_DLL_BASE + MAX_RES_DLLS) return 0;
    int16_t slot = (int16_t)(hmod - HMOD_DLL_BASE);
    NEResFile* rf = &g_res_dlls[slot];
    if (!rf->loaded) return 0;

    for (uint32_t i = 0; i < rf->count; i++) {
        const NEResEntry* e = &rf->entries[i];
        bool tmatch = false;
        if (type_is_id) {
            uint16_t et = (uint16_t)(e->type_id & 0x7FFFu);
            uint16_t wt = (uint16_t)(want_tid & 0x7FFFu);
            if (et == wt) tmatch = true;
        } else if (e->type_name[0] && _stricmp(e->type_name, want_tname) == 0) {
            tmatch = true;
        }
        if (!tmatch) continue;

        bool rmatch = false;
        if (name_is_id) {
            if ((e->res_id & 0x8000u) && (uint16_t)(e->res_id & 0x7FFFu) == want_rid) rmatch = true;
        } else if (e->res_name[0] && _stricmp(e->res_name, want_rname) == 0) {
            rmatch = true;
        }
        if (rmatch) {
            return alloc_hrsrc(slot, i);
        }
    }
    return 0;
}

static uint16_t ne_load_resource(uint16_t hmod, uint16_t hrsrc) {
    (void)hmod;
    if (!hrsrc || hrsrc > g_hrsrc_count) return 0;
    HrsrcRec rec = g_hrsrc_tbl[hrsrc - 1u];
    if (rec.dll_slot < 0) {
        if (rec.entry_idx >= g_sg1_res_count) return 0;
        uint32_t len = g_sg1_res[rec.entry_idx].length;
        uint16_t sel = ldt_alloc_mem(len ? len : 16u, false);
        if (!sel) return 0;
        memcpy(g_mem + ldt_seg_base(sel), g_sg1_res_blob + g_sg1_res[rec.entry_idx].offset, len);
        return sel;
    }
    NEResFile* rf = &g_res_dlls[rec.dll_slot];
    if (!rf->loaded || rec.entry_idx >= rf->count || !rf->fp) return 0;
    const NEResEntry* e = &rf->entries[rec.entry_idx];
    uint16_t sel = ldt_alloc_mem(e->file_len ? e->file_len : 16u, false);
    if (!sel) return 0;
    fseek(rf->fp, (long)e->file_off, SEEK_SET);
    fread(g_mem + ldt_seg_base(sel), 1, e->file_len, rf->fp);
    return sel;
}

/* ---------------- Win16 -> Win32 Dialog Template Converter & Bridge ---------------- */
static uint32_t g_active_dlgproc_far = 0;
static HWND     g_active_dlg_hwnd    = NULL;

static INT_PTR CALLBACK Host16DlgProc(HWND hDlg, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (!g_active_dlgproc_far) return FALSE;
    uint16_t hdlg16 = map_hwnd_to_16(hDlg);
    uint16_t wp16 = (uint16_t)wParam;
    uint32_t lp32 = (uint32_t)lParam;

    if (msg == WM_INITDIALOG) {
        g_active_dlg_hwnd = hDlg;
        wp16 = map_hwnd_to_16((HWND)wParam);
        lp32 = 0;
    } else if (msg == WM_COMMAND) {
        wp16 = LOWORD(wParam);
        uint16_t ctrl16 = map_hwnd_to_16((HWND)lParam);
        uint16_t notif  = HIWORD(wParam);
        lp32 = ((uint32_t)notif << 16) | (uint32_t)ctrl16;
    } else if (msg == WM_VSCROLL || msg == WM_HSCROLL) {
        wp16 = LOWORD(wParam);
        uint16_t pos = HIWORD(wParam);
        uint16_t ctrl16 = map_hwnd_to_16((HWND)lParam);
        lp32 = ((uint32_t)ctrl16 << 16) | (uint32_t)pos;
    } else if (msg != WM_CLOSE && msg != WM_DESTROY) {
        return FALSE;
    }

    uint16_t cs = (uint16_t)(g_active_dlgproc_far >> 16);
    uint16_t ip = (uint16_t)(g_active_dlgproc_far & 0xFFFFu);
    uint32_t r = call_guest16_wndproc(&g_ctx16, cs, ip, hdlg16, (uint16_t)msg, wp16, lp32);
    if (msg == WM_DESTROY) {
        if (g_active_dlg_hwnd == hDlg) g_active_dlg_hwnd = NULL;
        unmap_hwnd_native(hDlg);
    }
    return (INT_PTR)(uint16_t)(r & 0xFFFFu);
}

static size_t append_wstr(uint8_t* dst, size_t off, const char* src) {
    while (*src) {
        uint16_t wc = (uint8_t)(*src++);
        dst[off++] = (uint8_t)(wc & 0xFF);
        dst[off++] = (uint8_t)(wc >> 8);
    }
    dst[off++] = 0; dst[off++] = 0;
    return off;
}

static uint8_t* convert_win16_dlgtemplate(const uint8_t* src, uint32_t src_len) {
    if (!src || src_len < 16) return NULL;
    uint8_t* out = (uint8_t*)calloc(1, 32768);
    size_t o = 0;
    size_t p = 0;

    uint32_t style = *(const uint32_t*)(src + p); p += 4;
    uint8_t  cdit  = src[p++];
    int16_t  x  = *(const int16_t*)(src + p); p += 2;
    int16_t  y  = *(const int16_t*)(src + p); p += 2;
    int16_t  cx = *(const int16_t*)(src + p); p += 2;
    int16_t  cy = *(const int16_t*)(src + p); p += 2;

    /* Ensure popup dialogs default to centered over the game window */
    DLGTEMPLATE* hdr = (DLGTEMPLATE*)(out + o);
    hdr->style = (style & DS_ABSALIGN) ? style : (style | DS_CENTER);
    hdr->dwExtendedStyle = 0;
    hdr->cdit = cdit;
    hdr->x = x; hdr->y = y; hdr->cx = cx; hdr->cy = cy;
    o += sizeof(DLGTEMPLATE);

    /* Menu */
    if (src[p] == 0xFF) {
        p++;
        uint16_t mid = *(const uint16_t*)(src + p); p += 2;
        *(uint16_t*)(out + o) = 0xFFFFu; o += 2;
        *(uint16_t*)(out + o) = mid;     o += 2;
    } else if (src[p] == 0) {
        p++;
        *(uint16_t*)(out + o) = 0; o += 2;
    } else {
        o = append_wstr(out, o, (const char*)(src + p));
        p += strlen((const char*)(src + p)) + 1;
    }
    /* Class */
    if (src[p] == 0) {
        p++;
        *(uint16_t*)(out + o) = 0; o += 2;
    } else {
        o = append_wstr(out, o, (const char*)(src + p));
        p += strlen((const char*)(src + p)) + 1;
    }
    /* Title */
    o = append_wstr(out, o, (const char*)(src + p));
    p += strlen((const char*)(src + p)) + 1;

    /* Optional font if DS_SETFONT */
    if (style & DS_SETFONT) {
        uint16_t pts = *(const uint16_t*)(src + p); p += 2;
        *(uint16_t*)(out + o) = pts; o += 2;
        o = append_wstr(out, o, (const char*)(src + p));
        p += strlen((const char*)(src + p)) + 1;
    }

    for (int i = 0; i < cdit && p + 14 <= src_len; i++) {
        o = (o + 3u) & ~3u; /* DWORD align DLGITEMTEMPLATE */
        int16_t  ix  = *(const int16_t*)(src + p); p += 2;
        int16_t  iy  = *(const int16_t*)(src + p); p += 2;
        int16_t  icx = *(const int16_t*)(src + p); p += 2;
        int16_t  icy = *(const int16_t*)(src + p); p += 2;
        uint16_t iid = *(const uint16_t*)(src + p); p += 2;
        uint32_t ist = *(const uint32_t*)(src + p); p += 4;

        DLGITEMTEMPLATE* it = (DLGITEMTEMPLATE*)(out + o);
        it->style = ist;
        it->dwExtendedStyle = 0;
        it->x = ix; it->y = iy; it->cx = icx; it->cy = icy;
        it->id = iid;
        o += sizeof(DLGITEMTEMPLATE);

        /* Class */
        if (src[p] & 0x80u) {
            uint16_t atom = src[p++];
            *(uint16_t*)(out + o) = 0xFFFFu; o += 2;
            *(uint16_t*)(out + o) = atom;    o += 2;
        } else {
            o = append_wstr(out, o, (const char*)(src + p));
            p += strlen((const char*)(src + p)) + 1;
        }
        /* Text */
        if (src[p] == 0xFF) {
            p++;
            uint16_t tid = *(const uint16_t*)(src + p); p += 2;
            *(uint16_t*)(out + o) = 0xFFFFu; o += 2;
            *(uint16_t*)(out + o) = tid;     o += 2;
        } else {
            o = append_wstr(out, o, (const char*)(src + p));
            p += strlen((const char*)(src + p)) + 1;
        }
        /* Extra creation data byte count in Win16 */
        uint8_t extra = (p < src_len) ? src[p++] : 0;
        p += extra;
        *(uint16_t*)(out + o) = 0; o += 2;
    }
    return out;
}

/* ---------------- Win16 MMSYSTEM (waveOut + mmio + MCI) ---------------- */
#define MAX_WO16   8
#define MAX_WH16   64
#define MAX_MMIO16 16

typedef struct WaveHdr16 {
    bool     used;
    uint32_t guest_far;
    uint32_t guest_lin;
    HWAVEOUT hwo;
    WAVEHDR  native;
} WaveHdr16;

static HWAVEOUT  g_wo16[MAX_WO16];
static bool      g_wo16_used[MAX_WO16];
static WaveHdr16 g_wh16[MAX_WH16];

typedef struct Mmio16 {
    bool     used;
    const uint8_t* mem_ptr;
    uint32_t mem_len;
    uint32_t pos;
    FILE*    fp;
} Mmio16;

static Mmio16 g_mmio16[MAX_MMIO16];

void host16_audio_set_muted(bool muted) { g_audio_muted = muted; }
void host16_audio_set_debug(bool dbg)   { g_audio_debug = dbg; }
void host16_audio_get_stats(uint32_t* sub, uint32_t* done, uint32_t* audible) {
    if (sub) *sub = g_stat_submitted;
    if (done) *done = g_stat_completed;
    if (audible) *audible = g_stat_nonsilent;
}

void host16_audio_on_wom_done(WPARAM wParam, LPARAM lParam, uint32_t* out_wp, uint32_t* out_lp) {
    HWAVEOUT hwo = (HWAVEOUT)wParam;
    WAVEHDR* wh  = (WAVEHDR*)lParam;
    uint16_t hwo16 = 0;
    for (int i = 1; i < MAX_WO16; i++) {
        if (g_wo16_used[i] && g_wo16[i] == hwo) { hwo16 = (uint16_t)(0x7000u + i); break; }
    }
    uint32_t wh_far = 0;
    for (int i = 0; i < MAX_WH16; i++) {
        if (g_wh16[i].used && &g_wh16[i].native == wh) {
            wh_far = g_wh16[i].guest_far;
            W_MEM32(g_wh16[i].guest_lin + 16u, (uint32_t)(wh->dwFlags & (WHDR_PREPARED | WHDR_DONE)));
            g_stat_completed++;
            break;
        }
    }
    *out_wp = hwo16;
    *out_lp = wh_far;
}

static uint16_t wo16_open(uint32_t lphwo_fp, uint16_t dev_id, uint32_t lpwfx_fp,
                          uint32_t dwCallback, uint32_t dwInstance, uint32_t dwFlags) {
    (void)dwInstance;
    uint32_t wfx_lin = far_to_lin(lpwfx_fp);
    WAVEFORMATEX wfx;
    memset(&wfx, 0, sizeof(wfx));
    wfx.wFormatTag      = MEM16(wfx_lin + 0);
    wfx.nChannels       = MEM16(wfx_lin + 2);
    wfx.nSamplesPerSec  = MEM32(wfx_lin + 4);
    wfx.nAvgBytesPerSec = MEM32(wfx_lin + 8);
    wfx.nBlockAlign     = MEM16(wfx_lin + 12);
    wfx.wBitsPerSample  = (wfx.wFormatTag == WAVE_FORMAT_PCM) ? MEM16(wfx_lin + 14) : 8;
    if (wfx.wBitsPerSample != 8 && wfx.wBitsPerSample != 16) wfx.wBitsPerSample = 8;

    UINT real_dev = (dev_id == 0xFFFFu) ? WAVE_MAPPER : (UINT)dev_id;
    DWORD cb_type = dwFlags & CALLBACK_TYPEMASK;
    DWORD_PTR real_cb = 0;
    DWORD real_flags = dwFlags & ~(DWORD)CALLBACK_TYPEMASK;

    if (cb_type == CALLBACK_WINDOW) {
        HWND hw = map_16_to_hwnd((uint16_t)(dwCallback & 0xFFFFu));
        if (!hw) hw = display_get_main_hwnd();
        real_cb = (DWORD_PTR)hw;
        real_flags |= CALLBACK_WINDOW;
    }

    HWAVEOUT hwo = NULL;
    MMRESULT mr = waveOutOpen(&hwo, real_dev, &wfx, real_cb, 0, real_flags);
    if (g_audio_debug) {
        fprintf(stderr, "[AUDIO16] waveOutOpen(dev=%u, %uHz %uch %ubit, flags=0x%X) -> mr=%u hwo=%p\n",
                dev_id, (unsigned)wfx.nSamplesPerSec, wfx.nChannels, wfx.wBitsPerSample, dwFlags, (unsigned)mr, (void*)hwo);
        fflush(stderr);
    }
    if (mr != MMSYSERR_NOERROR) return (uint16_t)mr;
    if (dwFlags & WAVE_FORMAT_QUERY) return MMSYSERR_NOERROR;

    if (g_audio_muted) {
        waveOutSetVolume(hwo, 0);
    }
    for (int i = 1; i < MAX_WO16; i++) {
        if (!g_wo16_used[i]) {
            g_wo16_used[i] = true;
            g_wo16[i] = hwo;
            uint16_t h16 = (uint16_t)(0x7000u + i);
            if (lphwo_fp) W_MEM16(far_to_lin(lphwo_fp), h16);
            return MMSYSERR_NOERROR;
        }
    }
    waveOutClose(hwo);
    return MMSYSERR_NOMEM;
}

static HWAVEOUT wo16_lookup(uint16_t h16) {
    if (h16 >= 0x7001u && h16 < 0x7000u + MAX_WO16 && g_wo16_used[h16 - 0x7000u]) {
        return g_wo16[h16 - 0x7000u];
    }
    return NULL;
}

/* ---------------- WinG Synthetic Far Thunks (CS = 0x7FF0) ---------------- */
enum {
    WING_CreateDC = 1,
    WING_RecommendDIBFormat,
    WING_CreateBitmap,
    WING_GetDIBPointer,
    WING_GetDIBColorTable,
    WING_SetDIBColorTable,
    WING_CreateHalftonePalette,
    WING_CreateHalftoneBrush,
    WING_BitBlt,
    WING_StretchBlt,
    KRNL_GlobalAlloc,
    KRNL_GlobalReAlloc,
    KRNL_GlobalFree,
    KRNL_GlobalLock,
    KRNL_GlobalUnlock,
    KRNL_GlobalSize,
    KRNL_GlobalHandle,
};

static uint32_t kernel_get_proc(const char* name) {
    uint16_t id = 0;
    if (_stricmp(name, "GlobalAlloc") == 0) id = KRNL_GlobalAlloc;
    else if (_stricmp(name, "GlobalReAlloc") == 0) id = KRNL_GlobalReAlloc;
    else if (_stricmp(name, "GlobalFree") == 0) id = KRNL_GlobalFree;
    else if (_stricmp(name, "GlobalLock") == 0) id = KRNL_GlobalLock;
    else if (_stricmp(name, "GlobalUnlock") == 0) id = KRNL_GlobalUnlock;
    else if (_stricmp(name, "GlobalSize") == 0) id = KRNL_GlobalSize;
    else if (_stricmp(name, "GlobalHandle") == 0) id = KRNL_GlobalHandle;
    if (!id) return 0;
    return (0x7FF0u << 16) | id;
}

static uint32_t wing_get_proc(const char* name) {
    uint16_t id = 0;
    if (_stricmp(name, "WinGCreateDC") == 0) id = WING_CreateDC;
    else if (_stricmp(name, "WinGRecommendDIBFormat") == 0) id = WING_RecommendDIBFormat;
    else if (_stricmp(name, "WinGCreateBitmap") == 0) id = WING_CreateBitmap;
    else if (_stricmp(name, "WinGGetDIBPointer") == 0) id = WING_GetDIBPointer;
    else if (_stricmp(name, "WinGGetDIBColorTable") == 0) id = WING_GetDIBColorTable;
    else if (_stricmp(name, "WinGSetDIBColorTable") == 0) id = WING_SetDIBColorTable;
    else if (_stricmp(name, "WinGCreateHalftonePalette") == 0) id = WING_CreateHalftonePalette;
    else if (_stricmp(name, "WinGCreateHalftoneBrush") == 0) id = WING_CreateHalftoneBrush;
    else if (_stricmp(name, "WinGBitBlt") == 0) id = WING_BitBlt;
    else if (_stricmp(name, "WinGStretchBlt") == 0) id = WING_StretchBlt;
    if (!id) return 0;
    return (0x7FF0u << 16) | id;
}

/* Helper macros for Pascal args inside thunks */
#define A16(tot, off) MEM16(SEG_ADDR(ctx->ss, (uint16_t)(sp + (tot) - (off) - 2u)))
#define A32(tot, off) MEM32(SEG_ADDR(ctx->ss, (uint16_t)(sp + (tot) - (off) - 4u)))
#define RET16(v) do { W16(ctx->eax, (uint16_t)(v)); } while (0)
#define RET32(v) do { uint32_t _rv = (uint32_t)(v); W16(ctx->eax, (uint16_t)(_rv & 0xFFFFu)); W16(ctx->edx, (uint16_t)(_rv >> 16)); } while (0)

bool win16_dispatch_synthetic_far(Cpu16Ctx* ctx, uint16_t cs_sel, uint16_t ip) {
    if (cs_sel != 0x7FF0u) return false;
    uint16_t ret_ip = POP16_16(ctx);
    uint16_t ret_cs = POP16_16(ctx);
    uint16_t sp = R16(ctx->esp);
    uint16_t arg_bytes = 0;

    switch (ip) {
        case WING_CreateDC: /* HDC WinGCreateDC(void) */
            arg_bytes = 0;
            RET16(display_create_mem_dc());
            break;
        case WING_RecommendDIBFormat: { /* BOOL WinGRecommendDIBFormat(LPBITMAPINFO) */
            arg_bytes = 4;
            uint32_t pbmi = far_to_lin(A32(4, 0));
            if (pbmi) {
                W_MEM32(pbmi + 0, 40u);
                W_MEM32(pbmi + 4, 1u);
                W_MEM32(pbmi + 8, (uint32_t)-1); /* top-down! */
                W_MEM16(pbmi + 12, 1u);
                W_MEM16(pbmi + 14, 8u);
                W_MEM32(pbmi + 16, BI_RGB);
                W_MEM32(pbmi + 20, 0u);
                W_MEM32(pbmi + 24, 0u);
                W_MEM32(pbmi + 28, 0u);
                W_MEM32(pbmi + 32, 0u);
                W_MEM32(pbmi + 36, 0u);
            }
            RET16(1);
            break;
        }
        case WING_CreateBitmap: { /* HBITMAP WinGCreateBitmap(HDC, LPBITMAPINFO, void far* far*) */
            arg_bytes = 10;
            uint16_t hdc = A16(10, 0);
            uint32_t pbmi = far_to_lin(A32(10, 2));
            uint32_t ppv  = far_to_lin(A32(10, 6));
            uint32_t hbmp = display_create_dib_section(hdc, pbmi, ppv);
            RET16(hbmp);
            break;
        }
        case WING_GetDIBPointer: { /* void far* WinGGetDIBPointer(HBITMAP, LPBITMAPINFO) */
            arg_bytes = 6;
            RET32(0);
            break;
        }
        case WING_GetDIBColorTable: { /* UINT WinGGetDIBColorTable(HDC, UINT, UINT, RGBQUAD far*) */
            arg_bytes = 10;
            uint16_t cnt = A16(10, 4);
            RET16(cnt);
            break;
        }
        case WING_SetDIBColorTable: { /* UINT WinGSetDIBColorTable(HDC, UINT, UINT, RGBQUAD far*) */
            arg_bytes = 10;
            uint16_t hdc   = A16(10, 0);
            uint16_t start = A16(10, 2);
            uint16_t cnt   = A16(10, 4);
            uint32_t cols  = far_to_lin(A32(10, 6));
            uint32_t r = display_set_dib_color_table(hdc, start, cnt, cols);
            RET16(r);
            break;
        }
        case WING_CreateHalftonePalette: { /* HPALETTE WinGCreateHalftonePalette(void) */
            arg_bytes = 0;
            HDC sdc = GetDC(NULL);
            HPALETTE hp = CreateHalftonePalette(sdc);
            ReleaseDC(NULL, sdc);
            RET16(map_gdi_to_16(hp));
            break;
        }
        case WING_CreateHalftoneBrush: { /* HBRUSH WinGCreateHalftoneBrush(HDC, COLORREF, int) */
            arg_bytes = 8;
            COLORREF cr = A32(8, 2);
            HBRUSH hb = CreateSolidBrush(cr);
            RET16(map_gdi_to_16(hb));
            break;
        }
        case WING_BitBlt: { /* BOOL WinGBitBlt(HDC dst, int x, int y, int w, int h, HDC src, int xs, int ys) */
            arg_bytes = 16;
            uint16_t hdc_dst = A16(16, 0);
            int16_t  x_dst   = (int16_t)A16(16, 2);
            int16_t  y_dst   = (int16_t)A16(16, 4);
            int16_t  w       = (int16_t)A16(16, 6);
            int16_t  h       = (int16_t)A16(16, 8);
            uint16_t hdc_src = A16(16, 10);
            int16_t  x_src   = (int16_t)A16(16, 12);
            int16_t  y_src   = (int16_t)A16(16, 14);
            bool ok = display_bitblt(hdc_dst, x_dst, y_dst, w, h, hdc_src, x_src, y_src);
            RET16(ok ? 1 : 0);
            break;
        }
        case WING_StretchBlt: { /* BOOL WinGStretchBlt(HDC dst, x, y, w, h, HDC src, xs, ys, ws, hs) */
            arg_bytes = 20;
            uint16_t hdc_dst = A16(20, 0);
            int16_t  x_dst   = (int16_t)A16(20, 2);
            int16_t  y_dst   = (int16_t)A16(20, 4);
            int16_t  w_dst   = (int16_t)A16(20, 6);
            int16_t  h_dst   = (int16_t)A16(20, 8);
            uint16_t hdc_src = A16(20, 10);
            int16_t  x_src   = (int16_t)A16(20, 12);
            int16_t  y_src   = (int16_t)A16(20, 14);
            bool ok = display_bitblt(hdc_dst, x_dst, y_dst, w_dst, h_dst, hdc_src, x_src, y_src);
            RET16(ok ? 1 : 0);
            break;
        }
        case KRNL_GlobalAlloc: { /* HGLOBAL GlobalAlloc(UINT uFlags, DWORD dwBytes) */
            arg_bytes = 6;
            uint16_t flags = A16(6, 0);
            uint32_t bytes = A32(6, 2);
            RET16(ldt_alloc_mem(bytes, (flags & GMEM_ZEROINIT) != 0));
            break;
        }
        case KRNL_GlobalReAlloc: { /* HGLOBAL GlobalReAlloc(HGLOBAL hMem, DWORD dwBytes, UINT uFlags) */
            arg_bytes = 8;
            uint16_t hmem  = A16(8, 0);
            uint32_t bytes = A32(8, 2);
            uint16_t flags = A16(8, 6);
            RET16(ldt_realloc_mem(hmem, bytes, (flags & GMEM_ZEROINIT) != 0));
            break;
        }
        case KRNL_GlobalFree: { /* HGLOBAL GlobalFree(HGLOBAL hMem) */
            arg_bytes = 2;
            uint16_t hmem = A16(2, 0);
            if (hmem) ldt_free_mem(hmem);
            RET16(0);
            break;
        }
        case KRNL_GlobalLock: { /* void far* GlobalLock(HGLOBAL hMem) */
            arg_bytes = 2;
            uint16_t hmem = A16(2, 0);
            RET32(hmem ? ((uint32_t)hmem << 16) : 0u);
            break;
        }
        case KRNL_GlobalUnlock: /* BOOL GlobalUnlock(HGLOBAL hMem) */
            arg_bytes = 2;
            RET16(0);
            break;
        case KRNL_GlobalSize: { /* DWORD GlobalSize(HGLOBAL hMem) */
            arg_bytes = 2;
            uint16_t hmem = A16(2, 0);
            RET32(ldt_size(hmem));
            break;
        }
        case KRNL_GlobalHandle: { /* DWORD GlobalHandle(UINT wMem) -> DX=sel, AX=hMem */
            arg_bytes = 2;
            uint16_t wmem = A16(2, 0);
            W16(ctx->eax, wmem);
            W16(ctx->edx, wmem);
            break;
        }
        default:
            fprintf(stderr, "[WING16] Unknown WinG call %u\n", ip);
            RET16(0);
            break;
    }

    W16(ctx->esp, (uint16_t)(sp + arg_bytes));
    ctx->ip = ret_ip;
    ctx->cs = ret_cs;
    return true;
}

/* ---------------- Host -> Guest MainWndProc Bridge (for display.c) ---------------- */
LRESULT host16_dispatch_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, uint32_t wndproc_far) {
    uint16_t hwnd16 = map_hwnd_to_16(hwnd);
    uint16_t wp16 = (uint16_t)(wParam & 0xFFFFu);
    uint32_t lp32 = (uint32_t)lParam;

    if (msg == WM_COMMAND) {
        wp16 = LOWORD(wParam);
        uint16_t ctrl16 = map_hwnd_to_16((HWND)lParam);
        uint16_t notif  = HIWORD(wParam);
        lp32 = ((uint32_t)notif << 16) | (uint32_t)ctrl16;
    } else if (msg == WM_VSCROLL || msg == WM_HSCROLL) {
        wp16 = LOWORD(wParam);
        uint16_t pos = HIWORD(wParam);
        uint16_t ctrl16 = map_hwnd_to_16((HWND)lParam);
        lp32 = ((uint32_t)ctrl16 << 16) | (uint32_t)pos;
    } else if (msg == WM_ACTIVATE) {
        wp16 = LOWORD(wParam);
        uint16_t other16 = map_hwnd_to_16((HWND)lParam);
        uint16_t iconic  = HIWORD(wParam);
        lp32 = ((uint32_t)other16 << 16) | (uint32_t)iconic;
    } else if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS) {
        wp16 = map_hwnd_to_16((HWND)wParam);
        lp32 = 0;
    } else if (msg == WM_SETCURSOR) {
        wp16 = map_hwnd_to_16((HWND)wParam);
    }

    uint16_t cs = (uint16_t)(wndproc_far >> 16);
    uint16_t ip = (uint16_t)(wndproc_far & 0xFFFFu);
    uint32_t res = call_guest16_wndproc(&g_ctx16, cs, ip, hwnd16, (uint16_t)msg, wp16, lp32);
    return (LRESULT)(int32_t)res;
}

/* ---------------- DOS File Handle Table (for INT 21h & _lopen/_hread) ---------------- */
#define MAX_FD16 64
static int g_fd16[MAX_FD16]; /* index 5..63 map to C runtime fds; 0..4 are std handles */
static bool g_fd16_init = false;

static void ensure_fd16(void) {
    if (g_fd16_init) return;
    for (int i = 0; i < MAX_FD16; i++) g_fd16[i] = -1;
    g_fd16[0] = 0; g_fd16[1] = 1; g_fd16[2] = 2;
    g_fd16_init = true;
}

static int alloc_fd16(int real_fd) {
    ensure_fd16();
    if (real_fd < 0) return -1;
    for (int i = 5; i < MAX_FD16; i++) {
        if (g_fd16[i] < 0) { g_fd16[i] = real_fd; return i; }
    }
    _close(real_fd);
    return -1;
}

static int lookup_fd16(int h) {
    ensure_fd16();
    if (h >= 0 && h < MAX_FD16) return g_fd16[h];
    return -1;
}

static void close_fd16(int h) {
    ensure_fd16();
    if (h >= 5 && h < MAX_FD16 && g_fd16[h] >= 0) {
        _close(g_fd16[h]);
        g_fd16[h] = -1;
    }
}

/* ---------------- INT 21h / INT 23h Handler ---------------- */
static void fill_dos_dta(const WIN32_FIND_DATAA* fd) {
    if (!g_dta_seg) return;
    uint32_t lin = SEG_ADDR(g_dta_seg, g_dta_off);
    memset(g_mem + lin, 0, 43);
    uint8_t attr = 0;
    if (fd->dwFileAttributes & FILE_ATTRIBUTE_READONLY)  attr |= 0x01;
    if (fd->dwFileAttributes & FILE_ATTRIBUTE_HIDDEN)    attr |= 0x02;
    if (fd->dwFileAttributes & FILE_ATTRIBUTE_SYSTEM)    attr |= 0x04;
    if (fd->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) attr |= 0x10;
    if (fd->dwFileAttributes & FILE_ATTRIBUTE_ARCHIVE)   attr |= 0x20;
    W_MEM8(lin + 21u, attr);
    W_MEM32(lin + 26u, fd->nFileSizeLow);
    const char* name = fd->cAlternateFileName[0] ? fd->cAlternateFileName : fd->cFileName;
    for (int i = 0; i < 12 && name[i]; i++) W_MEM8(lin + 30u + (uint32_t)i, (uint8_t)name[i]);
    W_MEM8(lin + 42u, 0);
}

void win16_int(Cpu16Ctx* ctx, uint8_t int_num) {
    if (int_num == 0x23u) return; /* Ctrl-C handler */
    if (int_num != 0x21u) {
        fprintf(stderr, "[INT16] Unhandled INT 0x%02X (AX=%04X)\n", int_num, R16(ctx->eax));
        return;
    }
    uint8_t ah = RH8(ctx->eax);
    uint8_t al = RL8(ctx->eax);
    ctx->cf = 0;

    switch (ah) {
        case 0x1Au: /* Set DTA DS:DX */
            g_dta_seg = ctx->ds;
            g_dta_off = R16(ctx->edx);
            break;
        case 0x2Fu: /* Get DTA -> ES:BX */
            ctx->es = g_dta_seg;
            W16(ctx->ebx, g_dta_off);
            break;
        case 0x2Au: { /* Get Date -> CX=year, DH=month, DL=day, AL=dow */
            SYSTEMTIME st;
            GetLocalTime(&st);
            W16(ctx->ecx, st.wYear);
            WH8(ctx->edx, (uint8_t)st.wMonth);
            WL8(ctx->edx, (uint8_t)st.wDay);
            WL8(ctx->eax, (uint8_t)st.wDayOfWeek);
            break;
        }
        case 0x2Cu: { /* Get Time -> CH=hour, CL=min, DH=sec, DL=hundredths */
            SYSTEMTIME st;
            GetLocalTime(&st);
            WH8(ctx->ecx, (uint8_t)st.wHour);
            WL8(ctx->ecx, (uint8_t)st.wMinute);
            WH8(ctx->edx, (uint8_t)st.wSecond);
            WL8(ctx->edx, (uint8_t)(st.wMilliseconds / 10));
            break;
        }
        case 0x30u: /* Get DOS Version -> AL=major(6), AH=minor(22) */
            WL8(ctx->eax, 6u);
            WH8(ctx->eax, 22u);
            W16(ctx->ebx, 0u);
            W16(ctx->ecx, 0u);
            break;
        case 0x39u: { /* MKDIR DS:DX */
            char raw[MAX_PATH], path[MAX_PATH];
            read_guest_str(((uint32_t)ctx->ds << 16) | R16(ctx->edx), raw, sizeof(raw));
            resolve_path16(raw, path, sizeof(path), true);
            if (!CreateDirectoryA(path, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
                ctx->cf = 1; W16(ctx->eax, 5u);
            }
            break;
        }
        case 0x3Du: { /* OPEN DS:DX, AL=mode */
            char raw[MAX_PATH], path[MAX_PATH];
            read_guest_str(((uint32_t)ctx->ds << 16) | R16(ctx->edx), raw, sizeof(raw));
            int access = al & 3;
            bool for_write = (access != 0);
            resolve_path16(raw, path, sizeof(path), for_write);
            int flags = _O_BINARY | ((access == 0) ? _O_RDONLY : (access == 1) ? _O_WRONLY : _O_RDWR);
            int fd = _open(path, flags, _S_IREAD | _S_IWRITE);
            int h = alloc_fd16(fd);
            if (h < 0) { ctx->cf = 1; W16(ctx->eax, 2u); }
            else { W16(ctx->eax, (uint16_t)h); }
            break;
        }
        case 0x3Cu: { /* CREAT DS:DX */
            char raw[MAX_PATH], path[MAX_PATH];
            read_guest_str(((uint32_t)ctx->ds << 16) | R16(ctx->edx), raw, sizeof(raw));
            resolve_path16(raw, path, sizeof(path), true);
            int fd = _open(path, _O_BINARY | _O_CREAT | _O_TRUNC | _O_RDWR, _S_IREAD | _S_IWRITE);
            int h = alloc_fd16(fd);
            if (h < 0) { ctx->cf = 1; W16(ctx->eax, 5u); }
            else { W16(ctx->eax, (uint16_t)h); }
            break;
        }
        case 0x3Eu: /* CLOSE BX */
            close_fd16(R16(ctx->ebx));
            break;
        case 0x3Fu: { /* READ BX, CX bytes -> DS:DX */
            int fd = lookup_fd16(R16(ctx->ebx));
            uint16_t cnt = R16(ctx->ecx);
            uint32_t lin = SEG_ADDR(ctx->ds, R16(ctx->edx));
            if (fd < 0) { ctx->cf = 1; W16(ctx->eax, 6u); }
            else {
                int r = _read(fd, g_mem + lin, cnt);
                if (r < 0) { ctx->cf = 1; W16(ctx->eax, 5u); }
                else W16(ctx->eax, (uint16_t)r);
            }
            break;
        }
        case 0x40u: { /* WRITE BX, CX bytes from DS:DX */
            int fd = lookup_fd16(R16(ctx->ebx));
            uint16_t cnt = R16(ctx->ecx);
            uint32_t lin = SEG_ADDR(ctx->ds, R16(ctx->edx));
            if (fd < 0) { ctx->cf = 1; W16(ctx->eax, 6u); }
            else {
                int r = _write(fd, g_mem + lin, cnt);
                if (r < 0) { ctx->cf = 1; W16(ctx->eax, 5u); }
                else W16(ctx->eax, (uint16_t)r);
            }
            break;
        }
        case 0x42u: { /* LSEEK BX, CX:DX, AL=origin -> DX:AX */
            int fd = lookup_fd16(R16(ctx->ebx));
            int32_t off = (int32_t)(((uint32_t)R16(ctx->ecx) << 16) | R16(ctx->edx));
            int origin = (al == 1) ? SEEK_CUR : (al == 2) ? SEEK_END : SEEK_SET;
            if (fd < 0) { ctx->cf = 1; W16(ctx->eax, 6u); }
            else {
                long r = _lseek(fd, off, origin);
                if (r < 0) { ctx->cf = 1; W16(ctx->eax, 25u); }
                else {
                    W16(ctx->eax, (uint16_t)((uint32_t)r & 0xFFFFu));
                    W16(ctx->edx, (uint16_t)((uint32_t)r >> 16));
                }
            }
            break;
        }
        case 0x44u: /* IOCTL (AL=00 Get Device Info) */
            if (al == 0) {
                int h = R16(ctx->ebx);
                W16(ctx->edx, (h <= 2) ? 0x0080u : 0x0000u); /* bit7=1 for console, 0 for disk file */
            }
            break;
        case 0x4Cu: /* EXIT AL */
            ExitProcess((UINT)al);
            break;
        case 0x4Eu: { /* FindFirst DS:DX, CX=attr */
            char raw[MAX_PATH], path[MAX_PATH];
            read_guest_str(((uint32_t)ctx->ds << 16) | R16(ctx->edx), raw, sizeof(raw));
            resolve_path16(raw, path, sizeof(path), false);
            if (g_dos_find != INVALID_HANDLE_VALUE) { FindClose(g_dos_find); g_dos_find = INVALID_HANDLE_VALUE; }
            WIN32_FIND_DATAA fd;
            g_dos_find = FindFirstFileA(path, &fd);
            if (g_dos_find == INVALID_HANDLE_VALUE) {
                ctx->cf = 1; W16(ctx->eax, 18u);
            } else {
                fill_dos_dta(&fd);
                W16(ctx->eax, 0u);
            }
            break;
        }
        case 0x4Fu: { /* FindNext */
            WIN32_FIND_DATAA fd;
            if (g_dos_find == INVALID_HANDLE_VALUE || !FindNextFileA(g_dos_find, &fd)) {
                if (g_dos_find != INVALID_HANDLE_VALUE) { FindClose(g_dos_find); g_dos_find = INVALID_HANDLE_VALUE; }
                ctx->cf = 1; W16(ctx->eax, 18u);
            } else {
                fill_dos_dta(&fd);
                W16(ctx->eax, 0u);
            }
            break;
        }
        default:
            fprintf(stderr, "[INT21] Unhandled AH=0x%02X AL=0x%02X\n", ah, al);
            ctx->cf = 1;
            W16(ctx->eax, 1u);
            break;
    }
}

/* ---------------- Win16 EnumWindows Bridge ---------------- */
typedef struct Enum16Ctx {
    uint16_t cs;
    uint16_t ip;
    uint32_t lParam;
} Enum16Ctx;

static BOOL CALLBACK enum_windows16_cb(HWND hwnd, LPARAM lp) {
    Enum16Ctx* ec = (Enum16Ctx*)lp;
    uint16_t h16 = map_hwnd_to_16(hwnd);
    return call_guest16_enumproc(&g_ctx16, ec->cs, ec->ip, h16, ec->lParam) ? TRUE : FALSE;
}

/* ---------------- Main Win16 API Thunk Dispatcher (All 152 Ordinals) ---------------- */
void win16_thunk(Cpu16Ctx* ctx, uint32_t thunk_id) {
    if (thunk_id >= g_win16_thunk_count) {
        fprintf(stderr, "[WIN16] Invalid thunk id %u\n", thunk_id);
        return;
    }
    const Win16ThunkEntry* te = &g_win16_thunks[thunk_id];
    const char* mod = te->module;
    uint16_t ord = te->ordinal;

    uint16_t ret_ip = POP16_16(ctx);
    uint16_t ret_cs = POP16_16(ctx);
    uint16_t sp = R16(ctx->esp);
    uint16_t arg_bytes = 0;

    if (strcmp(mod, "KERNEL") == 0) {
        switch (ord) {
            case 91: /* InitTask() -> AX=1, CX=stack_limit, ES=PSP, BX=cmdline_off, DI=hInst, SI=hPrev(0), DX=nCmdShow */
                arg_bytes = 0;
                if (!g_psp_sel) {
                    g_psp_sel = ldt_alloc_mem(256, true);
                    g_env_sel = ldt_alloc_mem(256, true);
                    /* Empty command line at PSP:0x80 */
                    uint32_t psp = ldt_seg_base(g_psp_sel);
                    W_MEM16(psp + 0x2Cu, g_env_sel);
                    W_MEM8(psp + 0x80u, 0);
                    W_MEM8(psp + 0x81u, '\r');
                    uint32_t env = ldt_seg_base(g_env_sel);
                    const char* e0 = "PATH=C:\\\0";
                    memcpy(g_mem + env, e0, 10);
                    g_mem[env + 10] = 0;
                }
                W16(ctx->eax, 1u);
                W16(ctx->ecx, 0x2000u); /* stack size */
                ctx->es = g_psp_sel;
                W16(ctx->ebx, 0x0081u); /* cmdline offset in PSP */
                W16(ctx->edi, HINST_SELF);
                W16(ctx->esi, 0u);      /* hPrevInstance = NULL */
                W16(ctx->edx, SW_SHOWNORMAL);
                break;
            case 30: /* WaitEvent(hTask) */
                arg_bytes = 2;
                RET16(0);
                break;
            case 132: /* GetWinFlags() -> DX:AX (WF_PMODE|WF_ENHANCED|WF_CPU386|WF_CPU486) */
                arg_bytes = 0;
                RET32(0x0039u); /* WF_PMODE(1) | WF_CPU386(4) | WF_CPU486(8) | WF_STANDARD(0x10) | WF_ENHANCED(0x20) */
                break;
            case 3: /* GetVersion() -> AL=3, AH=10 (Win 3.10), DX=0x0616 (DOS 6.22) */
                arg_bytes = 0;
                W16(ctx->eax, 0x0A03u);
                W16(ctx->edx, 0x0616u);
                break;
            case 5: { /* LocalAlloc(uFlags, uBytes) -> offset in DS */
                arg_bytes = 4;
                uint16_t flags = A16(4, 0);
                uint16_t bytes = A16(4, 2);
                if (bytes == 0) bytes = 4;
                bytes = (uint16_t)((bytes + 3u) & ~3u);
                uint16_t off = g_local_heap_ptr;
                g_local_heap_ptr = (uint16_t)(g_local_heap_ptr + bytes);
                if (flags & 0x0040u) { /* LMEM_ZEROINIT */
                    memset(g_mem + SEG_ADDR(ctx->ds, off), 0, bytes);
                }
                RET16(off);
                break;
            }
            case 7: /* LocalFree(hMem) */
                arg_bytes = 2;
                RET16(0);
                break;
            case 15: { /* GlobalAlloc(uFlags, dwBytes) */
                arg_bytes = 6;
                uint16_t flags = A16(6, 0);
                uint32_t bytes = A32(6, 2);
                uint16_t sel = ldt_alloc_mem(bytes, (flags & GMEM_ZEROINIT) != 0);
                RET16(sel);
                break;
            }
            case 16: { /* GlobalReAlloc(hMem, dwBytes, uFlags) */
                arg_bytes = 8;
                uint16_t hmem  = A16(8, 0);
                uint32_t bytes = A32(8, 2);
                uint16_t flags = A16(8, 6);
                uint16_t nsel = ldt_realloc_mem(hmem, bytes, (flags & GMEM_ZEROINIT) != 0);
                RET16(nsel);
                break;
            }
            case 17: { /* GlobalFree(hMem) -> NULL on success */
                arg_bytes = 2;
                uint16_t hmem = A16(2, 0);
                if (hmem) ldt_free_mem(hmem);
                RET16(0);
                break;
            }
            case 18: { /* GlobalLock(hMem) -> far ptr sel:0000 */
                arg_bytes = 2;
                uint16_t hmem = A16(2, 0);
                RET32(hmem ? ((uint32_t)hmem << 16) : 0u);
                break;
            }
            case 19: /* GlobalUnlock(hMem) -> 0 (unlocked) */
                arg_bytes = 2;
                RET16(0);
                break;
            case 20: { /* GlobalSize(hMem) -> DWORD */
                arg_bytes = 2;
                uint16_t hmem = A16(2, 0);
                RET32(ldt_size(hmem));
                break;
            }
            case 21: { /* GlobalHandle(wMem) -> DX=sel, AX=hMem */
                arg_bytes = 2;
                uint16_t wmem = A16(2, 0);
                W16(ctx->eax, wmem);
                W16(ctx->edx, wmem);
                break;
            }
            case 24: /* UnlockSegment(wSegment) -> 1 */
                arg_bytes = 2;
                RET16(1);
                break;
            case 25: /* GlobalCompact(dwMinFree) -> DWORD largest free block */
                arg_bytes = 4;
                RET32(64u * 1024u * 1024u);
                break;
            case 36: /* GetCurrentTask() */
                arg_bytes = 0;
                RET16(0x0201u);
                break;
            case 47: { /* GetModuleHandle(lpModuleName) */
                arg_bytes = 4;
                char name[MAX_PATH];
                read_guest_str(A32(4, 0), name, sizeof(name));
                if (_stricmp(name, "KERNEL") == 0 || _stricmp(name, "KERNEL.EXE") == 0 ||
                    _stricmp(name, "KRNL386") == 0 || _stricmp(name, "KRNL386.EXE") == 0) {
                    RET16(HMOD_KERNEL);
                } else if (_stricmp(name, "WING") == 0 || _stricmp(name, "WING.DLL") == 0) {
                    RET16(HMOD_WING);
                } else if (_stricmp(name, "SGC1") == 0 || _stricmp(name, "SGC1.EXE") == 0 ||
                           _stricmp(name, "SGWP1") == 0 || _stricmp(name, "SGWP1.EXE") == 0 ||
                           _stricmp(name, "SGSJ") == 0 || _stricmp(name, "SGSJ.EXE") == 0) {
                    RET16(HINST_SELF);
                } else {
                    uint16_t found = 0;
                    for (int i = 0; i < MAX_RES_DLLS; i++) {
                        if (g_res_dlls[i].loaded && _stricmp(g_res_dlls[i].mod_name, name) == 0) {
                            found = (uint16_t)(HMOD_DLL_BASE + i);
                            break;
                        }
                    }
                    RET16(found);
                }
                break;
            }
            case 48: /* GetModuleUsage(hModule) */
                arg_bytes = 2;
                RET16(1);
                break;
            case 49: { /* GetModuleFileName(hModule, lpFilename, nSize) */
                arg_bytes = 8;
                uint16_t hmod = A16(8, 0);
                uint32_t lpb  = A32(8, 2);
                uint16_t nsz  = A16(8, 6);
                char path[128];
                if (hmod >= HMOD_DLL_BASE && hmod < HMOD_DLL_BASE + MAX_RES_DLLS && g_res_dlls[hmod - HMOD_DLL_BASE].loaded) {
                    snprintf(path, sizeof(path), "C:\\SG1\\%s", g_res_dlls[hmod - HMOD_DLL_BASE].mod_name);
                } else {
                    snprintf(path, sizeof(path), "C:\\SG1\\%s.EXE", g_sg16_game_id ? g_sg16_game_id : "SGC1");
                }
                write_guest_str(lpb, path, nsz);
                RET16((uint16_t)strlen(path));
                break;
            }
            case 50: { /* GetProcAddress(hModule, lpProcName) */
                arg_bytes = 6;
                uint16_t hmod = A16(6, 0);
                uint32_t lpnm = A32(6, 2);
                uint32_t res = 0;
                if ((lpnm >> 16) != 0) {
                    char name[128];
                    read_guest_str(lpnm, name, sizeof(name));
                    if (hmod == HMOD_WING) res = wing_get_proc(name);
                    else if (hmod == HMOD_KERNEL) res = kernel_get_proc(name);
                }
                RET32(res);
                break;
            }
            case 51: { /* MakeProcInstance(lpProc, hInst) -> returns lpProc unchanged */
                arg_bytes = 6;
                uint32_t lpProc = A32(6, 0);
                RET32(lpProc);
                break;
            }
            case 52: /* FreeProcInstance(lpProc) */
                arg_bytes = 4;
                break;
            case 55: /* Catch(lpCatchBuf) */
                arg_bytes = 4;
                RET16(0);
                break;
            case 56: /* Throw(lpCatchBuf, nThrowBack) */
                arg_bytes = 6;
                break;
            case 60: { /* FindResource(hInst, lpName, lpType) */
                arg_bytes = 10;
                uint16_t hinst  = A16(10, 0);
                uint32_t lpName = A32(10, 2);
                uint32_t lpType = A32(10, 6);
                RET16(ne_find_resource(hinst, lpName, lpType));
                break;
            }
            case 61: { /* LoadResource(hInst, hResInfo) */
                arg_bytes = 4;
                uint16_t hinst = A16(4, 0);
                uint16_t hrsrc = A16(4, 2);
                RET16(ne_load_resource(hinst, hrsrc));
                break;
            }
            case 62: { /* LockResource(hResData) */
                arg_bytes = 2;
                uint16_t hres = A16(2, 0);
                RET32(hres ? ((uint32_t)hres << 16) : 0u);
                break;
            }
            case 63: { /* FreeResource(hResData) -> 0 on success */
                arg_bytes = 2;
                uint16_t hres = A16(2, 0);
                if (hres) ldt_free_mem(hres);
                RET16(0);
                break;
            }
            case 74: { /* OpenFile(lpFileName, lpReOpenBuff, wStyle) */
                arg_bytes = 10;
                char raw[MAX_PATH], path[MAX_PATH];
                read_guest_str(A32(10, 0), raw, sizeof(raw));
                uint32_t of_lin = far_to_lin(A32(10, 4));
                uint16_t style  = A16(10, 8);
                bool for_write = (style & (OF_WRITE | OF_READWRITE | OF_CREATE)) != 0;
                resolve_path16(raw, path, sizeof(path), for_write);
                if (style & OF_DELETE) {
                    RET16(DeleteFileA(path) ? 0u : 0xFFFFu);
                } else if (style & OF_EXIST) {
                    RET16(file_exists(path) ? 1u : 0xFFFFu);
                } else {
                    int flags = _O_BINARY;
                    if (style & OF_CREATE) flags |= _O_CREAT | _O_TRUNC | _O_RDWR;
                    else if ((style & 3) == OF_WRITE) flags |= _O_WRONLY;
                    else if ((style & 3) == OF_READWRITE) flags |= _O_RDWR;
                    else flags |= _O_RDONLY;
                    int fd = _open(path, flags, _S_IREAD | _S_IWRITE);
                    int h = alloc_fd16(fd);
                    if (of_lin) {
                        W_MEM8(of_lin + 0, 136);
                        W_MEM16(of_lin + 2, (h < 0) ? 2u : 0u);
                        strncpy((char*)(g_mem + of_lin + 8), path, 127);
                    }
                    RET16((h < 0) ? 0xFFFFu : (uint16_t)h);
                }
                break;
            }
            case 81: /* _lclose(hFile) */
                arg_bytes = 2;
                close_fd16(A16(2, 0));
                RET16(0);
                break;
            case 83: { /* _lcreat(lpPath, iAttr) */
                arg_bytes = 6;
                char raw[MAX_PATH], path[MAX_PATH];
                read_guest_str(A32(6, 0), raw, sizeof(raw));
                resolve_path16(raw, path, sizeof(path), true);
                int fd = _open(path, _O_BINARY | _O_CREAT | _O_TRUNC | _O_RDWR, _S_IREAD | _S_IWRITE);
                int h = alloc_fd16(fd);
                RET16((h < 0) ? 0xFFFFu : (uint16_t)h);
                break;
            }
            case 84: { /* _llseek(hFile, lOffset, iOrigin) -> LONG */
                arg_bytes = 8;
                int fd = lookup_fd16(A16(8, 0));
                int32_t off = (int32_t)A32(8, 2);
                int16_t org = (int16_t)A16(8, 6);
                long r = (fd >= 0) ? _lseek(fd, off, org) : -1L;
                RET32((uint32_t)r);
                break;
            }
            case 85: { /* _lopen(lpPath, iReadWrite) */
                arg_bytes = 6;
                char raw[MAX_PATH], path[MAX_PATH];
                read_guest_str(A32(6, 0), raw, sizeof(raw));
                uint16_t mode = A16(6, 4);
                bool for_write = ((mode & 3) != 0);
                resolve_path16(raw, path, sizeof(path), for_write);
                int flags = _O_BINARY | (((mode & 3) == 0) ? _O_RDONLY : ((mode & 3) == 1) ? _O_WRONLY : _O_RDWR);
                int fd = _open(path, flags, _S_IREAD | _S_IWRITE);
                int h = alloc_fd16(fd);
                RET16((h < 0) ? 0xFFFFu : (uint16_t)h);
                break;
            }
            case 349: { /* _hread(hFile, lpBuf, lBytes) -> LONG */
                arg_bytes = 10;
                int fd = lookup_fd16(A16(10, 0));
                uint32_t lin = far_to_lin(A32(10, 2));
                uint32_t cnt = A32(10, 6);
                if (fd < 0 || !lin) { RET32(0xFFFFFFFFu); break; }
                int r = _read(fd, g_mem + lin, cnt);
                RET32((uint32_t)r);
                break;
            }
            case 350: { /* _hwrite(hFile, lpBuf, lBytes) -> LONG */
                arg_bytes = 10;
                int fd = lookup_fd16(A16(10, 0));
                uint32_t lin = far_to_lin(A32(10, 2));
                uint32_t cnt = A32(10, 6);
                if (fd < 0 || !lin) { RET32(0xFFFFFFFFu); break; }
                int r = _write(fd, g_mem + lin, cnt);
                RET32((uint32_t)r);
                break;
            }
            case 353: { /* lstrcpyn(lpDst, lpSrc, iMaxLength) = 10 bytes -> lpDst */
                arg_bytes = 10;
                uint32_t dst_fp  = A32(10, 0);
                uint32_t src_fp  = A32(10, 4);
                int16_t  max_len = (int16_t)A16(10, 8);
                uint32_t dlin = far_to_lin(dst_fp);
                uint32_t slin = far_to_lin(src_fp);
                if (dlin && max_len > 0) {
                    int i = 0;
                    if (slin) {
                        for (; i + 1 < max_len; i++) {
                            uint8_t c = MEM8(slin + (uint32_t)i);
                            W_MEM8(dlin + (uint32_t)i, c);
                            if (c == 0) break;
                        }
                    }
                    W_MEM8(dlin + (uint32_t)i, 0);
                }
                RET32(dst_fp);
                break;
            }
            case 95: { /* LoadLibrary(lpLibFileName) -> HINSTANCE (>=32 on success!) */
                arg_bytes = 4;
                char name[MAX_PATH];
                read_guest_str(A32(4, 0), name, sizeof(name));
                const char* base = strrchr(name, '\\');
                const char* base2 = strrchr(name, '/');
                if (base2 && (!base || base2 > base)) base = base2;
                base = base ? base + 1 : name;
                if (_stricmp(base, "WING.DLL") == 0 || _stricmp(base, "WING") == 0) {
                    RET16(HMOD_WING);
                } else {
                    uint16_t hmod = load_ne_dll(base);
                    if (hmod) {
                        RET16(hmod);
                    } else {
                        fprintf(stderr, "[WIN16] LoadLibrary('%s') -> not found\n", name);
                        RET16(2u);
                    }
                }
                break;
            }
            case 96: /* FreeLibrary(hLibModule) */
                arg_bytes = 2;
                break;
            case 107: /* SetErrorMode(uMode) */
                arg_bytes = 2;
                RET16(0);
                break;
            case 127: { /* GetPrivateProfileInt(lpApp, lpKey, nDef, lpFile) */
                arg_bytes = 14;
                char app[128], key[128], rawf[MAX_PATH], path[MAX_PATH];
                read_guest_str(A32(14, 0), app, sizeof(app));
                read_guest_str(A32(14, 4), key, sizeof(key));
                int16_t defv = (int16_t)A16(14, 8);
                read_guest_str(A32(14, 10), rawf, sizeof(rawf));
                resolve_path16(rawf, path, sizeof(path), false);
                UINT v = GetPrivateProfileIntA(app, key, defv, path);
                if (_stricmp(key, "GraphicStrategy") == 0 && v != 1 && v != 2) v = 2;
                if (_stricmp(key, "SoundStrategy") == 0 && v < 2) v = 2;
                if (_stricmp(key, "SoundOn") == 0 && v == 0) v = 2;
                if (_stricmp(key, "MusicOn") == 0 && v == 0) v = 2;
                RET16((uint16_t)v);
                break;
            }
            case 128: { /* GetPrivateProfileString(app, key, def, retBuf, nSize, file) */
                arg_bytes = 22;
                char app[128], key[128], def[256], rawf[MAX_PATH], path[MAX_PATH], out[512];
                read_guest_str(A32(22, 0), app, sizeof(app));
                read_guest_str(A32(22, 4), key, sizeof(key));
                read_guest_str(A32(22, 8), def, sizeof(def));
                uint32_t ret_fp = A32(22, 12);
                uint16_t nsz    = A16(22, 16);
                read_guest_str(A32(22, 18), rawf, sizeof(rawf));
                resolve_path16(rawf, path, sizeof(path), false);
                DWORD n = GetPrivateProfileStringA(app, key, def, out, sizeof(out), path);
                if (_stricmp(key, "ResourceDirectory") == 0 && g_data_dir[0]) {
                    /* Short virtual DOS directory so 16-bit path buffers never overflow */
                    snprintf(out, sizeof(out), "C:\\SG1\\");
                    n = (DWORD)strlen(out);
                }
                write_guest_str(ret_fp, out, nsz);
                RET16((uint16_t)(n < nsz ? n : (nsz ? nsz - 1 : 0)));
                break;
            }
            case 129: { /* WritePrivateProfileString(app, key, str, file) */
                arg_bytes = 16;
                char app[128], key[128], val[512], rawf[MAX_PATH], path[MAX_PATH];
                read_guest_str(A32(16, 0), app, sizeof(app));
                read_guest_str(A32(16, 4), key, sizeof(key));
                uint32_t val_fp = A32(16, 8);
                read_guest_str(A32(16, 12), rawf, sizeof(rawf));
                resolve_path16(rawf, path, sizeof(path), true);
                BOOL ok = WritePrivateProfileStringA(app, key, val_fp ? read_guest_str(val_fp, val, sizeof(val)) : NULL, path);
                RET16(ok ? 1 : 0);
                break;
            }
            case 131: /* GetDOSEnvironment() -> far ptr env_sel:0000 */
                arg_bytes = 0;
                RET32(((uint32_t)g_env_sel << 16));
                break;
            default:
                fprintf(stderr, "[WIN16] Unhandled KERNEL!%u\n", ord);
                break;
        }
    } else if (strcmp(mod, "GDI") == 0) {
        switch (ord) {
            case 45: { /* SelectObject(hdc, hobj) */
                arg_bytes = 4;
                uint16_t hdc  = A16(4, 0);
                uint16_t hobj = A16(4, 2);
                if (display_is_mem_dc(hdc)) {
                    RET16(display_select_object(hdc, hobj));
                } else {
                    HDC rhdc = map_16_to_hdc(hdc);
                    HGDIOBJ robj = map_16_to_gdi(hobj);
                    HGDIOBJ prev = (rhdc && robj) ? SelectObject(rhdc, robj) : NULL;
                    RET16(map_gdi_to_16(prev));
                }
                break;
            }
            case 68: { /* DeleteDC(hdc) */
                arg_bytes = 2;
                uint16_t hdc = A16(2, 0);
                if (display_is_mem_dc(hdc)) {
                    display_delete_dc(hdc);
                    RET16(1);
                } else {
                    HDC rhdc = map_16_to_hdc(hdc);
                    BOOL ok = rhdc ? DeleteDC(rhdc) : FALSE;
                    unmap_hdc_16(hdc);
                    RET16(ok ? 1 : 0);
                }
                break;
            }
            case 69: { /* DeleteObject(hobj) */
                arg_bytes = 2;
                uint16_t hobj = A16(2, 0);
                if (display_delete_object(hobj)) {
                    RET16(1);
                } else {
                    HGDIOBJ robj = map_16_to_gdi(hobj);
                    BOOL ok = robj ? DeleteObject(robj) : TRUE;
                    unmap_gdi_16(hobj);
                    RET16(ok ? 1 : 0);
                }
                break;
            }
            case 80: { /* GetDeviceCaps(hdc, nIndex) */
                arg_bytes = 4;
                uint16_t hdc = A16(4, 0);
                int16_t  idx = (int16_t)A16(4, 2);
                if (idx == BITSPIXEL) RET16(8);       /* report 8-bit paletted display */
                else if (idx == PLANES) RET16(1);
                else if (idx == RASTERCAPS) RET16(0x0100u); /* RC_PALETTE */
                else if (idx == SIZEPALETTE) RET16(256);
                else if (idx == NUMRESERVED) RET16(20);
                else {
                    HDC rhdc = map_16_to_hdc(hdc);
                    HDC tmp = rhdc ? rhdc : GetDC(NULL);
                    int v = GetDeviceCaps(tmp, idx);
                    if (!rhdc) ReleaseDC(NULL, tmp);
                    RET16(v);
                }
                break;
            }
            case 87: { /* GetStockObject(fnObject) */
                arg_bytes = 2;
                int16_t fn = (int16_t)A16(2, 0);
                HGDIOBJ obj = GetStockObject(fn);
                RET16(map_gdi_to_16(obj));
                break;
            }
            case 150: /* UnrealizeObject(hobj) */
                arg_bytes = 2;
                RET16(1);
                break;
            case 360: { /* CreatePalette(lplgpl) */
                arg_bytes = 4;
                uint32_t lin = far_to_lin(A32(4, 0));
                if (lin) {
                    uint16_t cnt = MEM16(lin + 2);
                    for (uint16_t i = 0; i < cnt && i < 256; i++) {
                        uint8_t r = MEM8(lin + 4 + i * 4 + 0);
                        uint8_t g = MEM8(lin + 4 + i * 4 + 1);
                        uint8_t b = MEM8(lin + 4 + i * 4 + 2);
                        display_set_palette_entry(i, r, g, b);
                    }
                    display_refresh_palette();
                }
                RET16(0x3F01u); /* synthetic palette handle */
                break;
            }
            case 373: /* SetSystemPaletteUse(hdc, uUsage) */
                arg_bytes = 4;
                RET16(SYSPAL_STATIC);
                break;
            case 374: /* GetSystemPaletteUse(hdc) */
                arg_bytes = 2;
                RET16(SYSPAL_STATIC);
                break;
            case 375: { /* GetSystemPaletteEntries(hdc, start, count, lppe) */
                arg_bytes = 10;
                uint16_t start = A16(10, 2);
                uint16_t cnt   = A16(10, 4);
                uint32_t lin   = far_to_lin(A32(10, 6));
                if (lin && cnt > 0) {
                    PALETTEENTRY pe[256];
                    memset(pe, 0, sizeof(pe));
                    HDC sdc = GetDC(NULL);
                    UINT n = GetSystemPaletteEntries(sdc, start, cnt > 256 ? 256 : cnt, pe);
                    ReleaseDC(NULL, sdc);
                    for (UINT i = 0; i < cnt && i < 256; i++) {
                        W_MEM8(lin + i * 4 + 0, pe[i].peRed);
                        W_MEM8(lin + i * 4 + 1, pe[i].peGreen);
                        W_MEM8(lin + i * 4 + 2, pe[i].peBlue);
                        W_MEM8(lin + i * 4 + 3, 0);
                    }
                    RET16(n ? n : cnt);
                } else {
                    RET16(0);
                }
                break;
            }
            case 439: { /* StretchDIBits(hdc, xd, yd, wd, hd, xs, ys, ws, hs, lpBits, lpBmi, wUsage, dwRop) = 32 bytes */
                arg_bytes = 32;
                uint16_t hdc = A16(32, 0);
                int16_t xd = (int16_t)A16(32, 2);
                int16_t yd = (int16_t)A16(32, 4);
                int16_t wd = (int16_t)A16(32, 6);
                int16_t hd = (int16_t)A16(32, 8);
                int16_t xs = (int16_t)A16(32, 10);
                int16_t ys = (int16_t)A16(32, 12);
                int16_t ws = (int16_t)A16(32, 14);
                int16_t hs = (int16_t)A16(32, 16);
                uint32_t bits = far_to_lin(A32(32, 18));
                uint32_t pbmi = far_to_lin(A32(32, 22));
                bool ok = display_stretch_dibits(hdc, xd, yd, wd, hd, xs, ys, ws, hs, bits, pbmi);
                RET16(ok ? hs : 0);
                break;
            }
            default:
                fprintf(stderr, "[WIN16] Unhandled GDI!%u\n", ord);
                break;
        }
    } else if (strcmp(mod, "MMSYSTEM") == 0) {
        switch (ord) {
            case 202: { /* midiOutGetDevCaps(uDevId, lpCaps, wSize) */
                arg_bytes = 8;
                uint16_t dev = A16(8, 0);
                uint32_t lin = far_to_lin(A32(8, 2));
                uint16_t sz  = A16(8, 6);
                MIDIOUTCAPSA caps;
                MMRESULT mr = midiOutGetDevCapsA(dev == 0xFFFFu ? MIDI_MAPPER : dev, &caps, sizeof(caps));
                if (mr == MMSYSERR_NOERROR && lin && sz >= 44) {
                    W_MEM16(lin + 0, caps.wMid);
                    W_MEM16(lin + 2, caps.wPid);
                    W_MEM16(lin + 4, (uint16_t)caps.vDriverVersion);
                    memcpy(g_mem + lin + 6, caps.szPname, 32);
                    W_MEM16(lin + 38, caps.wTechnology);
                    W_MEM16(lin + 40, caps.wVoices);
                    W_MEM16(lin + 42, caps.wNotes);
                    if (sz >= 50) {
                        W_MEM16(lin + 44, caps.wChannelMask);
                        W_MEM32(lin + 46, caps.dwSupport);
                    }
                }
                RET16(mr);
                break;
            }
            case 401: /* waveOutGetNumDevs() */
                arg_bytes = 0;
                RET16(waveOutGetNumDevs());
                break;
            case 404: { /* waveOutOpen(lphwo, uDevId, lpFormat, dwCb, dwInst, dwFlags) = 22 bytes */
                arg_bytes = 22;
                uint32_t lphwo = A32(22, 0);
                uint16_t dev   = A16(22, 4);
                uint32_t lpfmt = A32(22, 6);
                uint32_t dwcb  = A32(22, 10);
                uint32_t dwins = A32(22, 14);
                uint32_t dwflg = A32(22, 18);
                RET16(wo16_open(lphwo, dev, lpfmt, dwcb, dwins, dwflg));
                break;
            }
            case 405: { /* waveOutClose(hwo) */
                arg_bytes = 2;
                uint16_t h16 = A16(2, 0);
                HWAVEOUT hwo = wo16_lookup(h16);
                MMRESULT mr = hwo ? waveOutClose(hwo) : MMSYSERR_INVALHANDLE;
                if (mr == MMSYSERR_NOERROR && h16 >= 0x7001u && h16 < 0x7000u + MAX_WO16) {
                    g_wo16_used[h16 - 0x7000u] = false;
                    g_wo16[h16 - 0x7000u] = NULL;
                }
                RET16(mr);
                break;
            }
            case 406: { /* waveOutPrepareHeader(hwo, lpwh, uSize) = 8 bytes */
                arg_bytes = 8;
                HWAVEOUT hwo = wo16_lookup(A16(8, 0));
                uint32_t wh_fp  = A32(8, 2);
                uint32_t wh_lin = far_to_lin(wh_fp);
                if (!hwo || !wh_lin) { RET16(MMSYSERR_INVALHANDLE); break; }
                int slot = -1;
                for (int i = 0; i < MAX_WH16; i++) if (g_wh16[i].used && g_wh16[i].guest_lin == wh_lin) { slot = i; break; }
                if (slot < 0) for (int i = 0; i < MAX_WH16; i++) if (!g_wh16[i].used) { slot = i; break; }
                if (slot < 0) { RET16(MMSYSERR_NOMEM); break; }
                WaveHdr16* m = &g_wh16[slot];
                memset(m, 0, sizeof(*m));
                m->used = true;
                m->guest_far = wh_fp;
                m->guest_lin = wh_lin;
                m->hwo = hwo;
                uint32_t data_lin = far_to_lin(MEM32(wh_lin + 0));
                m->native.lpData         = data_lin ? (LPSTR)(g_mem + data_lin) : NULL;
                m->native.dwBufferLength = MEM32(wh_lin + 4);
                m->native.dwFlags        = MEM32(wh_lin + 16);
                m->native.dwLoops        = MEM32(wh_lin + 20);
                MMRESULT mr = waveOutPrepareHeader(hwo, &m->native, sizeof(WAVEHDR));
                if (mr == MMSYSERR_NOERROR) {
                    W_MEM32(wh_lin + 16, m->native.dwFlags);
                } else {
                    m->used = false;
                }
                RET16(mr);
                break;
            }
            case 407: { /* waveOutUnprepareHeader(hwo, lpwh, uSize) = 8 bytes */
                arg_bytes = 8;
                HWAVEOUT hwo = wo16_lookup(A16(8, 0));
                uint32_t wh_lin = far_to_lin(A32(8, 2));
                if (!hwo || !wh_lin) { RET16(MMSYSERR_NOERROR); break; }
                for (int i = 0; i < MAX_WH16; i++) {
                    if (g_wh16[i].used && g_wh16[i].guest_lin == wh_lin) {
                        MMRESULT mr = waveOutUnprepareHeader(hwo, &g_wh16[i].native, sizeof(WAVEHDR));
                        W_MEM32(wh_lin + 16, g_wh16[i].native.dwFlags);
                        g_wh16[i].used = false;
                        RET16(mr);
                        goto thunk_done;
                    }
                }
                RET16(MMSYSERR_NOERROR);
                break;
            }
            case 408: { /* waveOutWrite(hwo, lpwh, uSize) = 8 bytes */
                arg_bytes = 8;
                HWAVEOUT hwo = wo16_lookup(A16(8, 0));
                uint32_t wh_lin = far_to_lin(A32(8, 2));
                if (!hwo || !wh_lin) { RET16(MMSYSERR_INVALHANDLE); break; }
                WaveHdr16* m = NULL;
                for (int i = 0; i < MAX_WH16; i++) {
                    if (g_wh16[i].used && g_wh16[i].guest_lin == wh_lin) { m = &g_wh16[i]; break; }
                }
                if (!m) { RET16(WAVERR_UNPREPARED); break; }
                /* Re-read flags & loops (SG1 sets WHDR_BEGINLOOP|WHDR_ENDLOOP and dwLoops AFTER PrepareHeader!) */
                uint32_t gflags = MEM32(wh_lin + 16);
                m->native.dwFlags = (m->native.dwFlags & WHDR_PREPARED) | (gflags & (WHDR_BEGINLOOP | WHDR_ENDLOOP));
                m->native.dwLoops = MEM32(wh_lin + 20);
                if (g_audio_debug && m->native.lpData) {
                    const uint8_t* p = (const uint8_t*)m->native.lpData;
                    bool audible = false;
                    for (DWORD k = 0; k < m->native.dwBufferLength; k++) {
                        if (p[k] < 0x78 || p[k] > 0x88) { audible = true; break; }
                    }
                    if (audible) g_stat_nonsilent++;
                    fprintf(stderr, "[AUDIO16] waveOutWrite(len=%u, flags=0x%X, loops=%u, audible=%d)\n",
                            (unsigned)m->native.dwBufferLength, (unsigned)m->native.dwFlags,
                            (unsigned)m->native.dwLoops, audible ? 1 : 0);
                    fflush(stderr);
                }
                MMRESULT mr = waveOutWrite(hwo, &m->native, sizeof(WAVEHDR));
                if (mr == MMSYSERR_NOERROR) g_stat_submitted++;
                RET16(mr);
                break;
            }
            case 409: { /* waveOutPause(hwo) */
                arg_bytes = 2;
                HWAVEOUT hwo = wo16_lookup(A16(2, 0));
                RET16(hwo ? waveOutPause(hwo) : MMSYSERR_INVALHANDLE);
                break;
            }
            case 410: { /* waveOutRestart(hwo) */
                arg_bytes = 2;
                HWAVEOUT hwo = wo16_lookup(A16(2, 0));
                RET16(hwo ? waveOutRestart(hwo) : MMSYSERR_INVALHANDLE);
                break;
            }
            case 411: { /* waveOutReset(hwo) */
                arg_bytes = 2;
                HWAVEOUT hwo = wo16_lookup(A16(2, 0));
                RET16(hwo ? waveOutReset(hwo) : MMSYSERR_INVALHANDLE);
                break;
            }
            case 419: { /* waveOutBreakLoop(hwo) */
                arg_bytes = 2;
                HWAVEOUT hwo = wo16_lookup(A16(2, 0));
                RET16(hwo ? waveOutBreakLoop(hwo) : MMSYSERR_INVALHANDLE);
                break;
            }
            case 605: /* timeBeginPeriod(uPeriod) */
                arg_bytes = 2;
                RET16(timeBeginPeriod(A16(2, 0)));
                break;
            case 606: /* timeEndPeriod(uPeriod) */
                arg_bytes = 2;
                RET16(timeEndPeriod(A16(2, 0)));
                break;
            case 607: /* timeGetTime() -> DWORD */
                arg_bytes = 0;
                RET32(timeGetTime());
                break;
            case 701: { /* mciSendCommand(wDeviceID, wMessage, dwParam1, dwParam2) = 12 bytes */
                arg_bytes = 12;
                /* SG1 has 0 MIDI files; return MCIERR_DEVICE_NOT_READY for MCI_OPEN so it doesn't stall */
                uint16_t msg = A16(12, 2);
                RET32(msg == MCI_OPEN ? MCIERR_CANNOT_LOAD_DRIVER : 0u);
                break;
            }
            case 1210: { /* mmioOpen(szFileName, lpmmioinfo, dwOpenFlags) = 12 bytes */
                arg_bytes = 12;
                uint32_t fn_fp   = A32(12, 0);
                uint32_t info_fp = A32(12, 4);
                uint32_t info_lin = far_to_lin(info_fp);
                int slot = -1;
                for (int i = 1; i < MAX_MMIO16; i++) if (!g_mmio16[i].used) { slot = i; break; }
                if (slot < 0) { RET16(0); break; }
                Mmio16* mm = &g_mmio16[slot];
                memset(mm, 0, sizeof(*mm));
                if (info_lin && MEM32(info_lin + 4) == 0x204D454Du) { /* FOURCC_MEM ('MEM ') */
                    /* Win16 MMIOINFO offsets: +0 dwFlags(4), +4 fccIOProc(4), +8 pIOProc(4),
                     * +12 wErrorRet(2), +14 htask(2), +16 cchBuffer(4), +20 pchBuffer(4) */
                    uint32_t cch = MEM32(info_lin + 16);
                    uint32_t pch = far_to_lin(MEM32(info_lin + 20));
                    if (pch && cch > 0) {
                        mm->used = true;
                        mm->mem_ptr = g_mem + pch;
                        mm->mem_len = cch;
                        mm->pos = 0;
                        RET16((uint16_t)(0x7800u + slot));
                    } else {
                        RET16(0);
                    }
                } else if (fn_fp) {
                    char raw[MAX_PATH], path[MAX_PATH];
                    read_guest_str(fn_fp, raw, sizeof(raw));
                    resolve_path16(raw, path, sizeof(path), false);
                    mm->fp = fopen(path, "rb");
                    if (mm->fp) {
                        mm->used = true;
                        RET16((uint16_t)(0x7800u + slot));
                    } else {
                        RET16(0);
                    }
                } else {
                    RET16(0);
                }
                break;
            }
            case 1211: { /* mmioClose(hmmio, uFlags) = 4 bytes */
                arg_bytes = 4;
                uint16_t h = A16(4, 0);
                if (h >= 0x7801u && h < 0x7800u + MAX_MMIO16) {
                    Mmio16* mm = &g_mmio16[h - 0x7800u];
                    if (mm->fp) fclose(mm->fp);
                    memset(mm, 0, sizeof(*mm));
                }
                RET16(0);
                break;
            }
            case 1212: { /* mmioRead(hmmio, pch, cch) = 10 bytes -> LONG */
                arg_bytes = 10;
                uint16_t h = A16(10, 0);
                uint32_t dst_lin = far_to_lin(A32(10, 2));
                uint32_t cch = A32(10, 6);
                if (h >= 0x7801u && h < 0x7800u + MAX_MMIO16 && g_mmio16[h - 0x7800u].used && dst_lin) {
                    Mmio16* mm = &g_mmio16[h - 0x7800u];
                    if (mm->mem_ptr) {
                        uint32_t avail = (mm->pos < mm->mem_len) ? (mm->mem_len - mm->pos) : 0;
                        uint32_t n = cch < avail ? cch : avail;
                        if (n) memcpy(g_mem + dst_lin, mm->mem_ptr + mm->pos, n);
                        mm->pos += n;
                        RET32(n);
                    } else if (mm->fp) {
                        size_t n = fread(g_mem + dst_lin, 1, cch, mm->fp);
                        RET32((uint32_t)n);
                    } else {
                        RET32(0);
                    }
                } else {
                    RET32(0xFFFFFFFFu);
                }
                break;
            }
            case 1220: { /* mmioStringToFOURCC(sz, uFlags) = 6 bytes -> FOURCC */
                arg_bytes = 6;
                char s[16] = "    ";
                char tmp[32];
                read_guest_str(A32(6, 0), tmp, sizeof(tmp));
                uint16_t flg = A16(6, 4);
                for (int i = 0; i < 4 && tmp[i]; i++) {
                    s[i] = (flg & MMIO_TOUPPER) ? (char)toupper((unsigned char)tmp[i]) : tmp[i];
                }
                uint32_t fcc = (uint32_t)(uint8_t)s[0] | ((uint32_t)(uint8_t)s[1] << 8) |
                               ((uint32_t)(uint8_t)s[2] << 16) | ((uint32_t)(uint8_t)s[3] << 24);
                RET32(fcc);
                break;
            }
            case 1223: { /* mmioDescend(hmmio, lpck, lpckParent, uFlags) = 12 bytes */
                arg_bytes = 12;
                uint16_t h = A16(12, 0);
                uint32_t ck_lin = far_to_lin(A32(12, 2));
                uint32_t par_lin = far_to_lin(A32(12, 6));
                uint16_t flg = A16(12, 10);
                if (h < 0x7801u || h >= 0x7800u + MAX_MMIO16 || !g_mmio16[h - 0x7800u].used || !ck_lin) {
                    RET16(MMIOERR_CANNOTREAD);
                    break;
                }
                Mmio16* mm = &g_mmio16[h - 0x7800u];
                uint32_t want_ckid = MEM32(ck_lin + 0);
                uint32_t want_fcc  = MEM32(ck_lin + 8);
                uint32_t limit = mm->mem_len;
                if (par_lin) {
                    uint32_t pe = MEM32(par_lin + 12) + MEM32(par_lin + 4);
                    if (pe < limit) limit = pe;
                }
                uint16_t err = MMIOERR_CHUNKNOTFOUND;
                while (mm->mem_ptr && mm->pos + 8 <= limit) {
                    uint32_t ckid, cksz;
                    memcpy(&ckid, mm->mem_ptr + mm->pos, 4);
                    memcpy(&cksz, mm->mem_ptr + mm->pos + 4, 4);
                    uint32_t data_off = mm->pos + 8;
                    uint32_t fcc_type = 0;
                    if (ckid == 0x46464952u || ckid == 0x5453494Cu) { /* 'RIFF' or 'LIST' */
                        if (data_off + 4 <= limit) memcpy(&fcc_type, mm->mem_ptr + data_off, 4);
                    }
                    bool match = false;
                    if (flg & MMIO_FINDRIFF) {
                        match = (ckid == 0x46464952u && (want_fcc == 0 || fcc_type == want_fcc));
                    } else if (flg & MMIO_FINDLIST) {
                        match = (ckid == 0x5453494Cu && (want_fcc == 0 || fcc_type == want_fcc));
                    } else if (flg & MMIO_FINDCHUNK) {
                        match = (ckid == want_ckid);
                    } else {
                        match = true;
                    }
                    if (match) {
                        W_MEM32(ck_lin + 0, ckid);
                        W_MEM32(ck_lin + 4, cksz);
                        W_MEM32(ck_lin + 8, fcc_type);
                        W_MEM32(ck_lin + 12, data_off);
                        W_MEM32(ck_lin + 16, 0);
                        mm->pos = data_off + ((ckid == 0x46464952u || ckid == 0x5453494Cu) ? 4u : 0u);
                        err = 0;
                        break;
                    }
                    mm->pos = data_off + ((cksz + 1u) & ~1u);
                }
                RET16(err);
                break;
            }
            case 1224: { /* mmioAscend(hmmio, lpck, uFlags) = 8 bytes */
                arg_bytes = 8;
                uint16_t h = A16(8, 0);
                uint32_t ck_lin = far_to_lin(A32(8, 2));
                if (h >= 0x7801u && h < 0x7800u + MAX_MMIO16 && g_mmio16[h - 0x7800u].used && ck_lin) {
                    Mmio16* mm = &g_mmio16[h - 0x7800u];
                    uint32_t cksz = MEM32(ck_lin + 4);
                    uint32_t doff = MEM32(ck_lin + 12);
                    mm->pos = doff + ((cksz + 1u) & ~1u);
                }
                RET16(0);
                break;
            }
            default:
                fprintf(stderr, "[WIN16] Unhandled MMSYSTEM!%u\n", ord);
                break;
        }
    } else if (strcmp(mod, "COMMDLG") == 0) {
        switch (ord) {
            case 1: /* GetOpenFileName(lpofn) */
            case 2: /* GetSaveFileName(lpofn) */
                arg_bytes = 4;
                RET16(0);
                break;
            case 26: /* CommDlgExtendedError() */
                arg_bytes = 0;
                RET32(0);
                break;
            default:
                break;
        }
    } else if (strcmp(mod, "USER") == 0) {
        switch (ord) {
            case 1: { /* MessageBox(hwnd, lpText, lpCaption, uType) = 12 bytes */
                arg_bytes = 12;
                display_flush_if_dirty();
                HWND hw = map_16_to_hwnd(A16(12, 0));
                char* text = read_guest_str_dup(A32(12, 2), 65535u);
                char cap[512];
                read_guest_str(A32(12, 6), cap, sizeof(cap));
                uint16_t utype = A16(12, 10);
                fprintf(stderr, "[SG1 MessageBox] '%s': %s\n", cap, text ? text : "");
                fflush(stderr);
                int mb_res = MessageBoxA(hw ? hw : display_get_main_hwnd(), text ? text : "", cap, utype);
                free(text);
                HWND mhw = display_get_main_hwnd();
                if (mhw) {
                    InvalidateRect(mhw, NULL, FALSE);
                    display_present(NULL);
                }
                RET16(mb_res);
                break;
            }
            case 5: /* InitApp(hInstance) */
                arg_bytes = 2;
                RET16(1);
                break;
            case 6: /* PostQuitMessage(nExitCode) */
                arg_bytes = 2;
                PostQuitMessage((int16_t)A16(2, 0));
                break;
            case 17: { /* GetCursorPos(lppt) = 4 bytes */
                arg_bytes = 4;
                uint32_t lin = far_to_lin(A32(4, 0));
                if (lin) {
                    POINT pt = { 0, 0 };
                    GetCursorPos(&pt);
                    W_MEM16(lin + 0, (uint16_t)pt.x);
                    W_MEM16(lin + 2, (uint16_t)pt.y);
                }
                break;
            }
            case 22: { /* SetFocus(hwnd) */
                arg_bytes = 2;
                HWND prev = SetFocus(map_16_to_hwnd(A16(2, 0)));
                RET16(map_hwnd_to_16(prev));
                break;
            }
            case 28: { /* ClientToScreen(hwnd, lppt) = 6 bytes */
                arg_bytes = 6;
                HWND hw = map_16_to_hwnd(A16(6, 0));
                uint32_t lin = far_to_lin(A32(6, 2));
                if (lin) {
                    int gx = (int16_t)MEM16(lin), gy = (int16_t)MEM16(lin + 2);
                    POINT pt;
                    if (hw == display_get_main_hwnd()) {
                        int wx, wy;
                        display_game_to_win(gx, gy, &wx, &wy);
                        pt.x = wx; pt.y = wy;
                    } else { pt.x = gx; pt.y = gy; }
                    ClientToScreen(hw ? hw : display_get_main_hwnd(), &pt);
                    W_MEM16(lin, (uint16_t)pt.x);
                    W_MEM16(lin + 2, (uint16_t)pt.y);
                }
                break;
            }
            case 29: { /* ScreenToClient(hwnd, lppt) = 6 bytes */
                arg_bytes = 6;
                HWND hw = map_16_to_hwnd(A16(6, 0));
                uint32_t lin = far_to_lin(A32(6, 2));
                if (lin) {
                    POINT pt = { (int16_t)MEM16(lin), (int16_t)MEM16(lin + 2) };
                    ScreenToClient(hw ? hw : display_get_main_hwnd(), &pt);
                    if (hw == display_get_main_hwnd()) {
                        int gx, gy;
                        display_win_to_game(pt.x, pt.y, &gx, &gy);
                        pt.x = gx; pt.y = gy;
                    }
                    W_MEM16(lin, (uint16_t)pt.x);
                    W_MEM16(lin + 2, (uint16_t)pt.y);
                }
                break;
            }
            case 31: /* IsIconic(hwnd) */
                arg_bytes = 2;
                RET16(IsIconic(map_16_to_hwnd(A16(2, 0))) ? 1 : 0);
                break;
            case 32: { /* GetWindowRect(hwnd, lprc) = 6 bytes */
                arg_bytes = 6;
                HWND hw = map_16_to_hwnd(A16(6, 0));
                uint32_t lin = far_to_lin(A32(6, 2));
                RECT rc = {0, 0, GAME_W, GAME_H};
                if (hw) GetWindowRect(hw, &rc);
                if (lin) {
                    W_MEM16(lin + 0, (uint16_t)rc.left);
                    W_MEM16(lin + 2, (uint16_t)rc.top);
                    W_MEM16(lin + 4, (uint16_t)rc.right);
                    W_MEM16(lin + 6, (uint16_t)rc.bottom);
                }
                break;
            }
            case 33: { /* GetClientRect(hwnd, lprc) = 6 bytes */
                arg_bytes = 6;
                HWND hw = map_16_to_hwnd(A16(6, 0));
                uint32_t lin = far_to_lin(A32(6, 2));
                RECT rc = {0, 0, GAME_W, GAME_H};
                if (hw == display_get_main_hwnd()) {
                    if (!GetMenu(hw)) rc.bottom = GAME_H + GetSystemMetrics(SM_CYMENU);
                } else if (hw) {
                    GetClientRect(hw, &rc);
                }
                if (lin) {
                    W_MEM16(lin + 0, (uint16_t)rc.left);
                    W_MEM16(lin + 2, (uint16_t)rc.top);
                    W_MEM16(lin + 4, (uint16_t)rc.right);
                    W_MEM16(lin + 6, (uint16_t)rc.bottom);
                }
                break;
            }
            case 37: { /* SetWindowText(hwnd, lpStr) = 6 bytes */
                arg_bytes = 6;
                HWND hw = map_16_to_hwnd(A16(6, 0));
                char* txt = read_guest_str_dup(A32(6, 2), 65535u);
                if (hw && txt) SetWindowTextA(hw, txt);
                free(txt);
                break;
            }
            case 39: { /* BeginPaint(hwnd, lpps) = 6 bytes */
                arg_bytes = 6;
                HWND hw = map_16_to_hwnd(A16(6, 0));
                uint32_t lin = far_to_lin(A32(6, 2));
                HDC hdc = hw ? GetDC(hw) : NULL;
                uint16_t hdc16 = map_hdc_to_16(hdc);
                if (lin) {
                    memset(g_mem + lin, 0, 32);
                    W_MEM16(lin + 0, hdc16);
                    W_MEM16(lin + 2, 0);
                    W_MEM16(lin + 4, 0);
                    W_MEM16(lin + 6, 0);
                    W_MEM16(lin + 8, GAME_W);
                    W_MEM16(lin + 10, GAME_H);
                }
                RET16(hdc16);
                break;
            }
            case 40: { /* EndPaint(hwnd, lpps) = 6 bytes */
                arg_bytes = 6;
                HWND hw = map_16_to_hwnd(A16(6, 0));
                uint32_t lin = far_to_lin(A32(6, 2));
                if (lin) {
                    uint16_t hdc16 = MEM16(lin);
                    HDC hdc = map_16_to_hdc(hdc16);
                    if (hw && hdc) ReleaseDC(hw, hdc);
                    unmap_hdc_16(hdc16);
                }
                break;
            }
            case 41: { /* CreateWindow(cls, title, style, x, y, w, h, parent, menu, inst, param) = 30 bytes */
                arg_bytes = 30;
                char cls[128], title[256];
                read_guest_str(A32(30, 0), cls, sizeof(cls));
                read_guest_str(A32(30, 4), title, sizeof(title));
                DWORD style = A32(30, 8);
                int16_t x = (int16_t)A16(30, 12);
                int16_t y = (int16_t)A16(30, 14);
                int16_t w = (int16_t)A16(30, 16);
                int16_t h = (int16_t)A16(30, 18);
                HWND hparent = map_16_to_hwnd(A16(30, 20));
                uint16_t hmenu16 = A16(30, 22);
                HWND hw = NULL;
                if (!hparent) {
                    hw = display_create_main_window(cls, title, style, GAME_W, GAME_H, map_16_to_hmenu(hmenu16));
                } else {
                    /* Child control (e.g., SCROLLBAR, BUTTON) -> scale coordinates to window space if child of main window */
                    int wx = x, wy = y, ww = w, wh = h;
                    if ((style & WS_CHILD) && hparent == display_get_main_hwnd()) {
                        int x2, y2;
                        display_game_to_win(x, y, &wx, &wy);
                        display_game_to_win(x + w, y + h, &x2, &y2);
                        ww = x2 - wx; wh = y2 - wy;
                    }
                    HMENU hm = (style & WS_CHILD) ? (HMENU)(uintptr_t)hmenu16 : map_16_to_hmenu(hmenu16);
                    hw = CreateWindowA(cls, title, style, wx, wy, ww, wh, hparent, hm, GetModuleHandleA(NULL), NULL);
                    if (hw && (style & WS_CHILD) && hparent == display_get_main_hwnd()) {
                        track_child16(hw, x, y, w, h);
                    }
                }
                RET16(map_hwnd_to_16(hw));
                break;
            }
            case 42: { /* ShowWindow(hwnd, nCmdShow) = 4 bytes */
                arg_bytes = 4;
                HWND hw = map_16_to_hwnd(A16(4, 0));
                int16_t cmd = (int16_t)A16(4, 2);
                RET16(hw ? (ShowWindow(hw, cmd) ? 1 : 0) : 0);
                break;
            }
            case 46: /* GetParent(hwnd) */
                arg_bytes = 2;
                RET16(map_hwnd_to_16(GetParent(map_16_to_hwnd(A16(2, 0)))));
                break;
            case 53: { /* DestroyWindow(hwnd) */
                arg_bytes = 2;
                HWND hw = map_16_to_hwnd(A16(2, 0));
                untrack_child16(hw);
                unmap_hwnd_native(hw);
                RET16(hw ? (DestroyWindow(hw) ? 1 : 0) : 0);
                break;
            }
            case 54: { /* EnumWindows(lpEnumFunc, lParam) = 8 bytes */
                arg_bytes = 8;
                uint32_t fn_fp = A32(8, 0);
                uint32_t lp    = A32(8, 4);
                Enum16Ctx ec = { (uint16_t)(fn_fp >> 16), (uint16_t)(fn_fp & 0xFFFFu), lp };
                /* Skip enumerating arbitrary host desktop windows; no previous instance exists */
                (void)ec; (void)enum_windows16_cb;
                RET16(1);
                break;
            }
            case 56: { /* MoveWindow(hwnd, x, y, w, h, bRepaint) = 12 bytes */
                arg_bytes = 12;
                HWND hw = map_16_to_hwnd(A16(12, 0));
                int16_t x = (int16_t)A16(12, 2);
                int16_t y = (int16_t)A16(12, 4);
                int16_t w = (int16_t)A16(12, 6);
                int16_t h = (int16_t)A16(12, 8);
                BOOL rep  = A16(12, 10) != 0;
                if (hw && hw != display_get_main_hwnd()) {
                    DWORD st = (DWORD)GetWindowLongPtrA(hw, GWL_STYLE);
                    if ((st & WS_CHILD) && GetParent(hw) == display_get_main_hwnd()) {
                        track_child16(hw, x, y, w, h);
                        int x1, y1, x2, y2;
                        display_game_to_win(x, y, &x1, &y1);
                        display_game_to_win(x + w, y + h, &x2, &y2);
                        MoveWindow(hw, x1, y1, x2 - x1, y2 - y1, rep);
                    } else {
                        /* Top-level / owned popup dialog: coordinates are already in screen space;
                           clamp inside the main window's monitor work area so it never goes off-screen. */
                        int sx = x, sy = y, sw = w, sh = h;
                        HWND main_hw = display_get_main_hwnd();
                        MONITORINFO mi = { sizeof(MONITORINFO) };
                        if (GetMonitorInfoA(MonitorFromWindow(main_hw ? main_hw : hw, MONITOR_DEFAULTTONEAREST), &mi)) {
                            if (sx + sw > mi.rcWork.right)  sx = mi.rcWork.right - sw;
                            if (sy + sh > mi.rcWork.bottom) sy = mi.rcWork.bottom - sh;
                            if (sx < mi.rcWork.left)        sx = mi.rcWork.left;
                            if (sy < mi.rcWork.top)         sy = mi.rcWork.top;
                        }
                        MoveWindow(hw, sx, sy, sw, sh, rep);
                    }
                }
                RET16(1);
                break;
            }
            case 57: { /* RegisterClass(lpwc) = 4 bytes */
                arg_bytes = 4;
                /* Win16 WNDCLASS: +0 style(2), +2 lpfnWndProc(4), +6 cbCls(2), +8 cbWnd(2),
                 * +10 hInst(2), +12 hIcon(2), +14 hCur(2), +16 hbr(2), +18 lpszMenu(4), +22 lpszClass(4) */
                uint32_t lin = far_to_lin(A32(4, 0));
                ATOM atom = 1;
                if (lin) {
                    uint32_t wndproc = MEM32(lin + 2);
                    char cls[128];
                    read_guest_str(MEM32(lin + 22), cls, sizeof(cls));
                    display_register_guest_wndproc(cls, wndproc);
                    WNDCLASSA wc;
                    memset(&wc, 0, sizeof(wc));
                    wc.style         = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
                    wc.lpfnWndProc   = HostWndProc;
                    wc.hInstance     = GetModuleHandleA(NULL);
                    wc.hIcon         = LoadIconA(GetModuleHandleA(NULL), MAKEINTRESOURCEA(1));
                    if (!wc.hIcon) wc.hIcon = LoadIconA(NULL, IDI_APPLICATION);
                    wc.hCursor       = LoadCursorA(NULL, IDC_ARROW);
                    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
                    wc.lpszClassName = cls;
                    atom = RegisterClassA(&wc);
                    if (!atom) atom = 1;
                }
                RET16((uint16_t)atom);
                break;
            }
            case 59: /* SetActiveWindow(hwnd) */
                arg_bytes = 2;
                RET16(map_hwnd_to_16(SetActiveWindow(map_16_to_hwnd(A16(2, 0)))));
                break;
            case 62: { /* SetScrollPos(hwnd, nBar, nPos, bRedraw) = 8 bytes */
                arg_bytes = 8;
                HWND hw = map_16_to_hwnd(A16(8, 0));
                RET16(hw ? SetScrollPos(hw, (int16_t)A16(8, 2), (int16_t)A16(8, 4), A16(8, 6) != 0) : 0);
                break;
            }
            case 63: { /* GetScrollPos(hwnd, nBar) = 4 bytes */
                arg_bytes = 4;
                HWND hw = map_16_to_hwnd(A16(4, 0));
                RET16(hw ? GetScrollPos(hw, (int16_t)A16(4, 2)) : 0);
                break;
            }
            case 64: { /* SetScrollRange(hwnd, nBar, nMin, nMax, bRedraw) = 10 bytes */
                arg_bytes = 10;
                HWND hw = map_16_to_hwnd(A16(10, 0));
                if (hw) SetScrollRange(hw, (int16_t)A16(10, 2), (int16_t)A16(10, 4), (int16_t)A16(10, 6), A16(10, 8) != 0);
                break;
            }
            case 65: { /* GetScrollRange(hwnd, nBar, lpMin, lpMax) = 12 bytes */
                arg_bytes = 12;
                HWND hw = map_16_to_hwnd(A16(12, 0));
                int mn = 0, mx = 0;
                if (hw) GetScrollRange(hw, (int16_t)A16(12, 2), &mn, &mx);
                uint32_t lmin = far_to_lin(A32(12, 4));
                uint32_t lmax = far_to_lin(A32(12, 8));
                if (lmin) W_MEM16(lmin, (uint16_t)mn);
                if (lmax) W_MEM16(lmax, (uint16_t)mx);
                break;
            }
            case 66: { /* GetDC(hwnd) */
                arg_bytes = 2;
                HWND hw = map_16_to_hwnd(A16(2, 0));
                HDC hdc = GetDC(hw);
                RET16(map_hdc_to_16(hdc));
                break;
            }
            case 68: { /* ReleaseDC(hwnd, hdc) = 4 bytes */
                arg_bytes = 4;
                HWND hw = map_16_to_hwnd(A16(4, 0));
                uint16_t hdc16 = A16(4, 2);
                HDC hdc = map_16_to_hdc(hdc16);
                int r = hdc ? ReleaseDC(hw, hdc) : 1;
                unmap_hdc_16(hdc16);
                RET16(r);
                break;
            }
            case 69: { /* SetCursor(hCursor) */
                arg_bytes = 2;
                HCURSOR hc = (HCURSOR)map_16_to_hcur(A16(2, 0));
                HCURSOR prev = SetCursor(hc ? hc : LoadCursorA(NULL, IDC_ARROW));
                RET16(map_hcur_to_16(prev));
                break;
            }
            case 70: /* SetCursorPos(x, y) */
                arg_bytes = 4;
                SetCursorPos((int16_t)A16(4, 0), (int16_t)A16(4, 2));
                break;
            case 71: /* ShowCursor(bShow) */
                arg_bytes = 2;
                RET16(ShowCursor(A16(2, 0) != 0));
                break;
            case 72: { /* SetRect(lprc, x1, y1, x2, y2) = 12 bytes */
                arg_bytes = 12;
                uint32_t lin = far_to_lin(A32(12, 0));
                if (lin) {
                    W_MEM16(lin + 0, A16(12, 4));
                    W_MEM16(lin + 2, A16(12, 6));
                    W_MEM16(lin + 4, A16(12, 8));
                    W_MEM16(lin + 6, A16(12, 10));
                }
                break;
            }
            case 81: /* FillRect(hdc, lprc, hbr) = 8 bytes */
                arg_bytes = 8;
                RET16(1);
                break;
            case 88: { /* EndDialog(hDlg, nResult) = 4 bytes */
                arg_bytes = 4;
                HWND hw = map_16_to_hwnd(A16(4, 0));
                if (!hw && g_active_dlg_hwnd && IsWindow(g_active_dlg_hwnd)) hw = g_active_dlg_hwnd;
                if (hw) EndDialog(hw, (int16_t)A16(4, 2));
                break;
            }
            case 90: { /* IsDialogMessage(hDlg, lpMsg) = 6 bytes */
                arg_bytes = 6;
                RET16(0);
                break;
            }
            case 91: { /* GetDlgItem(hDlg, nID) = 4 bytes */
                arg_bytes = 4;
                HWND hw = map_16_to_hwnd(A16(4, 0));
                HWND item = hw ? GetDlgItem(hw, (int16_t)A16(4, 2)) : NULL;
                RET16(map_hwnd_to_16(item));
                break;
            }
            case 92: { /* SetDlgItemText(hDlg, nID, lpStr) = 8 bytes */
                arg_bytes = 8;
                HWND hw = map_16_to_hwnd(A16(8, 0));
                if (!hw && g_active_dlg_hwnd && IsWindow(g_active_dlg_hwnd)) hw = g_active_dlg_hwnd;
                char* txt = read_guest_str_dup(A32(8, 4), 65535u);
                if (hw && txt) SetDlgItemTextA(hw, (int16_t)A16(8, 2), txt);
                free(txt);
                break;
            }
            case 93: { /* GetDlgItemText(hDlg, nID, lpStr, nMax) = 10 bytes */
                arg_bytes = 10;
                HWND hw = map_16_to_hwnd(A16(10, 0));
                if (!hw && g_active_dlg_hwnd && IsWindow(g_active_dlg_hwnd)) hw = g_active_dlg_hwnd;
                uint16_t id = A16(10, 2);
                uint32_t dst_fp = A32(10, 4);
                uint16_t nmax = A16(10, 8);
                size_t cap = nmax ? (size_t)nmax : 1u;
                char* buf = (char*)calloc(1, cap);
                UINT n = (hw && buf && nmax > 0) ? GetDlgItemTextA(hw, id, buf, (int)nmax) : 0;
                if (buf) {
                    write_guest_str(dst_fp, buf, nmax);
                    free(buf);
                }
                RET16((uint16_t)n);
                break;
            }
            case 104: /* MessageBeep(uType) */
                arg_bytes = 2;
                if (!g_audio_muted) MessageBeep(A16(2, 0));
                break;
            case 107: { /* DefWindowProc(hwnd, msg, wParam, lParam) = 10 bytes */
                arg_bytes = 10;
                HWND hw = map_16_to_hwnd(A16(10, 0));
                uint16_t msg = A16(10, 2);
                uint16_t wp  = A16(10, 4);
                uint32_t lp  = A32(10, 6);
                LRESULT r = hw ? DefWindowProcA(hw, msg, wp, (LPARAM)lp) : 0;
                RET32((uint32_t)r);
                break;
            }
            case 109: { /* PeekMessage(lpMsg, hwnd, min, max, wRemove) = 12 bytes */
                arg_bytes = 12;
                display_flush_if_dirty();
                uint32_t msg_lin = far_to_lin(A32(12, 0));
                HWND hw = map_16_to_hwnd(A16(12, 4));
                uint16_t fmin = A16(12, 6);
                uint16_t fmax = A16(12, 8);
                uint16_t rem  = A16(12, 10);
                MSG m;
                BOOL has = PeekMessageA(&m, hw, fmin, fmax, rem);
                if (!has && fmin == 0 && fmax == 0) {
                    /* Yield cleanly until next OS input/audio message or 2ms (zero CPU spin, zero click lag) */
                    MsgWaitForMultipleObjects(0, NULL, FALSE, 2, QS_ALLINPUT);
                    has = PeekMessageA(&m, hw, fmin, fmax, rem);
                }
                if (has && msg_lin) {
                    LPARAM lp = m.lParam;
                    WPARAM wp = m.wParam;
                    if (m.hwnd == display_get_main_hwnd() &&
                        (m.message == WM_MOUSEMOVE || m.message == WM_LBUTTONDOWN || m.message == WM_LBUTTONUP ||
                         m.message == WM_LBUTTONDBLCLK || m.message == WM_RBUTTONDOWN || m.message == WM_RBUTTONUP ||
                         m.message == WM_RBUTTONDBLCLK)) {
                        int gx, gy;
                        display_win_to_game((int)(short)LOWORD(lp), (int)(short)HIWORD(lp), &gx, &gy);
                        lp = MAKELPARAM(gx, gy);
                    }
                    W_MEM16(msg_lin + 0, map_hwnd_to_16(m.hwnd));
                    W_MEM16(msg_lin + 2, (uint16_t)m.message);
                    W_MEM16(msg_lin + 4, (uint16_t)wp);
                    W_MEM32(msg_lin + 6, (uint32_t)lp);
                    W_MEM32(msg_lin + 10, (uint32_t)m.time);
                    W_MEM16(msg_lin + 14, (uint16_t)m.pt.x);
                    W_MEM16(msg_lin + 16, (uint16_t)m.pt.y);
                }
                RET16(has ? 1 : 0);
                break;
            }
            case 111: { /* SendMessage(hwnd, msg, wParam, lParam) = 10 bytes */
                arg_bytes = 10;
                HWND hw = map_16_to_hwnd(A16(10, 0));
                uint16_t msg = A16(10, 2);
                uint16_t wp  = A16(10, 4);
                uint32_t lp  = A32(10, 6);
                LRESULT r = 0;
                if (hw) {
                    if (msg == WM_SETTEXT) {
                        char* txt = read_guest_str_dup(lp, 65535u);
                        if (txt) {
                            r = SendMessageA(hw, msg, wp, (LPARAM)txt);
                            free(txt);
                        }
                    } else if (msg == WM_GETTEXT) {
                        size_t cap = wp ? (size_t)wp : 1u;
                        char* txt = (char*)calloc(1, cap);
                        if (txt) {
                            r = SendMessageA(hw, msg, wp, (LPARAM)txt);
                            write_guest_str(lp, txt, wp);
                            free(txt);
                        }
                    } else {
                        r = SendMessageA(hw, msg, wp, (LPARAM)lp);
                    }
                }
                RET32((uint32_t)r);
                break;
            }
            case 113: { /* TranslateMessage(lpMsg) = 4 bytes */
                arg_bytes = 4;
                uint32_t lin = far_to_lin(A32(4, 0));
                MSG m;
                memset(&m, 0, sizeof(m));
                if (lin) {
                    m.hwnd    = map_16_to_hwnd(MEM16(lin + 0));
                    m.message = MEM16(lin + 2);
                    m.wParam  = MEM16(lin + 4);
                    m.lParam  = (LPARAM)(int32_t)MEM32(lin + 6);
                    m.time    = MEM32(lin + 10);
                }
                RET16(TranslateMessage(&m) ? 1 : 0);
                break;
            }
            case 114: { /* DispatchMessage(lpMsg) = 4 bytes */
                arg_bytes = 4;
                uint32_t lin = far_to_lin(A32(4, 0));
                LRESULT r = 0;
                if (lin) {
                    MSG m;
                    memset(&m, 0, sizeof(m));
                    m.hwnd    = map_16_to_hwnd(MEM16(lin + 0));
                    m.message = MEM16(lin + 2);
                    m.wParam  = MEM16(lin + 4);
                    m.lParam  = (LPARAM)(int32_t)MEM32(lin + 6);
                    m.time    = MEM32(lin + 10);
                    /* Note: mouse msgs from PeekMessage were ALREADY remapped to game coords;
                     * convert back to window coords only if dispatching through HostWndProc so
                     * HostWndProc doesn't double-remap! */
                    if (m.hwnd == display_get_main_hwnd() &&
                        (m.message == WM_MOUSEMOVE || m.message == WM_LBUTTONDOWN || m.message == WM_LBUTTONUP ||
                         m.message == WM_LBUTTONDBLCLK || m.message == WM_RBUTTONDOWN || m.message == WM_RBUTTONUP ||
                         m.message == WM_RBUTTONDBLCLK)) {
                        int wx, wy;
                        display_game_to_win((int)(short)LOWORD(m.lParam), (int)(short)HIWORD(m.lParam), &wx, &wy);
                        m.lParam = MAKELPARAM(wx, wy);
                    }
                    r = DispatchMessageA(&m);
                }
                RET32((uint32_t)r);
                break;
            }
            case 124: { /* UpdateWindow(hwnd) */
                arg_bytes = 2;
                HWND hw = map_16_to_hwnd(A16(2, 0));
                if (hw) UpdateWindow(hw);
                break;
            }
            case 133: { /* GetWindowWord(hwnd, nIndex) = 4 bytes */
                arg_bytes = 4;
                int16_t idx = (int16_t)A16(4, 2);
                if (idx == -6) RET16(HINST_SELF); /* GWW_HINSTANCE */
                else RET16(0);
                break;
            }
            case 137: /* OpenClipboard(hwnd) */
                arg_bytes = 2;
                RET16(OpenClipboard(map_16_to_hwnd(A16(2, 0))) ? 1 : 0);
                break;
            case 138: /* CloseClipboard() */
                arg_bytes = 0;
                RET16(CloseClipboard() ? 1 : 0);
                break;
            case 139: /* EmptyClipboard() */
                arg_bytes = 0;
                RET16(EmptyClipboard() ? 1 : 0);
                break;
            case 141: { /* SetClipboardData(uFmt, hMem) = 4 bytes */
                arg_bytes = 4;
                uint16_t fmt = A16(4, 0);
                uint16_t hmem = A16(4, 2);
                if (fmt == CF_TEXT && hmem) {
                    uint32_t sz = ldt_size(hmem);
                    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, sz + 1);
                    if (hg) {
                        void* p = GlobalLock(hg);
                        memcpy(p, g_mem + ldt_seg_base(hmem), sz);
                        ((char*)p)[sz] = '\0';
                        GlobalUnlock(hg);
                        SetClipboardData(CF_TEXT, hg);
                    }
                }
                RET16(hmem);
                break;
            }
            case 142: { /* GetClipboardData(uFmt) = 2 bytes */
                arg_bytes = 2;
                uint16_t fmt = A16(2, 0);
                if (fmt == CF_TEXT) {
                    HANDLE h = GetClipboardData(CF_TEXT);
                    if (h) {
                        const char* s = (const char*)GlobalLock(h);
                        if (s) {
                            uint32_t len = (uint32_t)strlen(s) + 1u;
                            uint16_t sel = ldt_alloc_mem(len, true);
                            if (sel) memcpy(g_mem + ldt_seg_base(sel), s, len);
                            GlobalUnlock(h);
                            RET16(sel);
                            break;
                        }
                    }
                }
                RET16(0);
                break;
            }
            case 151: /* CreateMenu() */
                arg_bytes = 0;
                RET16(map_hmenu_to_16(CreateMenu()));
                break;
            case 152: { /* DestroyMenu(hMenu) */
                arg_bytes = 2;
                uint16_t hm16 = A16(2, 0);
                HMENU hm = map_16_to_hmenu(hm16);
                unmap_hmenu_16(hm16);
                RET16(hm ? (DestroyMenu(hm) ? 1 : 0) : 0);
                break;
            }
            case 154: /* CheckMenuItem(hMenu, uID, uCheck) = 6 bytes */
                arg_bytes = 6;
                RET16((uint16_t)CheckMenuItem(map_16_to_hmenu(A16(6, 0)), A16(6, 2), A16(6, 4)));
                break;
            case 155: /* EnableMenuItem(hMenu, uID, uEnable) = 6 bytes */
                arg_bytes = 6;
                RET16((uint16_t)EnableMenuItem(map_16_to_hmenu(A16(6, 0)), A16(6, 2), A16(6, 4)));
                break;
            case 156: /* GetSystemMenu(hwnd, bRevert) = 4 bytes */
                arg_bytes = 4;
                RET16(map_hmenu_to_16(GetSystemMenu(map_16_to_hwnd(A16(4, 0)), A16(4, 2) != 0)));
                break;
            case 157: /* GetMenu(hwnd) */
                arg_bytes = 2;
                RET16(map_hmenu_to_16(GetMenu(map_16_to_hwnd(A16(2, 0)))));
                break;
            case 158: { /* SetMenu(hwnd, hMenu) = 4 bytes */
                arg_bytes = 4;
                HWND hw = map_16_to_hwnd(A16(4, 0));
                HMENU hm = map_16_to_hmenu(A16(4, 2));
                if (hw == display_get_main_hwnd()) {
                    display_attach_menu(hw, hm);
                    RET16(1);
                } else {
                    RET16(hw ? (SetMenu(hw, hm) ? 1 : 0) : 0);
                }
                break;
            }
            case 160: /* DrawMenuBar(hwnd) */
                arg_bytes = 2;
                DrawMenuBar(map_16_to_hwnd(A16(2, 0)));
                break;
            case 171: /* WinHelp(hwnd, lpszHelp, uCmd, dwData) = 12 bytes */
                arg_bytes = 12;
                RET16(1);
                break;
            case 173: { /* LoadCursor(hInst, lpCursorName) = 6 bytes */
                arg_bytes = 6;
                uint32_t lp = A32(6, 2);
                HCURSOR hc = NULL;
                if ((lp >> 16) == 0) hc = LoadCursorA(NULL, MAKEINTRESOURCEA(lp & 0xFFFFu));
                if (!hc) hc = LoadCursorA(NULL, IDC_ARROW);
                RET16(map_hcur_to_16(hc));
                break;
            }
            case 174: { /* LoadIcon(hInst, lpIconName) = 6 bytes */
                arg_bytes = 6;
                HICON hi = LoadIconA(GetModuleHandleA(NULL), MAKEINTRESOURCEA(1));
                if (!hi) hi = LoadIconA(NULL, IDI_APPLICATION);
                RET16(map_hcur_to_16(hi));
                break;
            }
            case 179: /* GetSystemMetrics(nIndex) */
                arg_bytes = 2;
                RET16((uint16_t)GetSystemMetrics((int16_t)A16(2, 0)));
                break;
            case 180: /* GetSysColor(nIndex) -> COLORREF (32-bit) */
                arg_bytes = 2;
                RET32(GetSysColor((int16_t)A16(2, 0)));
                break;
            case 181: /* SetSysColors(cElements, lpaElements, lpaRgb) = 10 bytes (no-op on modern Windows) */
                arg_bytes = 10;
                break;
            case 218: { /* DialogBoxIndirect(hInst, hDlgTemplate, hwndParent, lpDialogFunc) = 10 bytes */
                arg_bytes = 10;
                uint16_t htpl   = A16(10, 2);
                HWND     hpar   = map_16_to_hwnd(A16(10, 4));
                uint32_t dlgfn  = A32(10, 6);
                uint32_t sz     = ldt_size(htpl);
                uint8_t* tpl32  = (htpl && sz) ? convert_win16_dlgtemplate(g_mem + ldt_seg_base(htpl), sz) : NULL;
                INT_PTR res = -1;
                if (tpl32) {
                    /* Ensure the latest puzzle frame is presented before blocking in the modal dialog loop */
                    display_flush_if_dirty();
                    uint32_t prev = g_active_dlgproc_far;
                    HWND     prev_dlg = g_active_dlg_hwnd;
                    g_active_dlgproc_far = dlgfn;
                    g_active_dlg_hwnd    = NULL;
                    res = DialogBoxIndirectParamA(GetModuleHandleA(NULL), (LPCDLGTEMPLATEA)tpl32,
                                                  hpar ? hpar : display_get_main_hwnd(), Host16DlgProc, 0);
                    g_active_dlgproc_far = prev;
                    g_active_dlg_hwnd    = prev_dlg;
                    free(tpl32);
                    prune_dead_hwnds();
                    HWND mhw = display_get_main_hwnd();
                    if (mhw) {
                        InvalidateRect(mhw, NULL, FALSE);
                        display_present(NULL);
                    }
                }
                RET16((uint16_t)res);
                break;
            }
            case 225: { /* GetClassName(hwnd, lpClass, nMax) = 8 bytes */
                arg_bytes = 8;
                HWND hw = map_16_to_hwnd(A16(8, 0));
                char buf[128] = {0};
                int n = hw ? GetClassNameA(hw, buf, sizeof(buf)) : 0;
                write_guest_str(A32(8, 2), buf, A16(8, 6));
                RET16(n);
                break;
            }
            case 249: /* GetAsyncKeyState(vKey) */
                arg_bytes = 2;
                RET16((uint16_t)GetAsyncKeyState((int16_t)A16(2, 0)));
                break;
            case 267: { /* ShowScrollBar(hwnd, wBar, bShow) = 6 bytes */
                arg_bytes = 6;
                HWND hw = map_16_to_hwnd(A16(6, 0));
                if (hw) ShowScrollBar(hw, (int16_t)A16(6, 2), A16(6, 4) != 0);
                break;
            }
            case 282: /* SelectPalette(hdc, hpal, bForceBg) = 6 bytes */
                arg_bytes = 6;
                RET16(0x3F01u);
                break;
            case 283: /* RealizePalette(hdc) = 2 bytes */
                arg_bytes = 2;
                display_refresh_palette();
                RET16(256);
                break;
            case 287: { /* GetLastActivePopup(hwnd) = 2 bytes */
                arg_bytes = 2;
                HWND hw = map_16_to_hwnd(A16(2, 0));
                RET16(map_hwnd_to_16(hw ? GetLastActivePopup(hw) : NULL));
                break;
            }
            case 411: { /* AppendMenu(hMenu, uFlags, uIDNewItem, lpNewItem) = 10 bytes */
                arg_bytes = 10;
                HMENU hm = map_16_to_hmenu(A16(10, 0));
                uint16_t flg = A16(10, 2);
                uint16_t id  = A16(10, 4);
                uint32_t lpi = A32(10, 6);
                UINT_PTR real_id = (flg & MF_POPUP) ? (UINT_PTR)map_16_to_hmenu(id) : (UINT_PTR)id;
                char txt[256] = {0};
                const char* item_str = ((flg & (MF_SEPARATOR | MF_BITMAP | MF_OWNERDRAW)) == 0 && lpi)
                                     ? read_guest_str(lpi, txt, sizeof(txt)) : NULL;
                RET16(hm ? (AppendMenuA(hm, flg, real_id, item_str) ? 1 : 0) : 0);
                break;
            }
            case 414: { /* ModifyMenu(hMenu, uPos, uFlags, uIDNew, lpNewItem) = 12 bytes */
                arg_bytes = 12;
                /* Allow resizing/maximizing on our modern window: ignore disabling SC_SIZE/SC_MAXIMIZE */
                uint16_t pos = A16(12, 2);
                if (pos == SC_SIZE || pos == SC_MAXIMIZE) {
                    RET16(1);
                } else {
                    HMENU hm = map_16_to_hmenu(A16(12, 0));
                    uint16_t flg = A16(12, 4);
                    uint16_t id  = A16(12, 6);
                    uint32_t lpi = A32(12, 8);
                    char txt[256] = {0};
                    const char* s = lpi ? read_guest_str(lpi, txt, sizeof(txt)) : NULL;
                    RET16(hm ? (ModifyMenuA(hm, pos, flg, id, s) ? 1 : 0) : 0);
                }
                break;
            }
            case 415: /* CreatePopupMenu() */
                arg_bytes = 0;
                RET16(map_hmenu_to_16(CreatePopupMenu()));
                break;
            case 458: { /* DestroyCursor(hCursor) */
                arg_bytes = 2;
                unmap_hcur_16(A16(2, 0));
                RET16(1);
                break;
            }
            case 482: { /* EnableScrollBar(hwnd, wSBflags, wArrows) = 6 bytes */
                arg_bytes = 6;
                HWND hw = map_16_to_hwnd(A16(6, 0));
                RET16(hw ? (EnableScrollBar(hw, A16(6, 2), A16(6, 4)) ? 1 : 0) : 0);
                break;
            }
            default:
                fprintf(stderr, "[WIN16] Unhandled USER!%u\n", ord);
                break;
        }
    } else {
        fprintf(stderr, "[WIN16] Unhandled module %s!%u\n", mod, ord);
    }

thunk_done:
    W16(ctx->esp, (uint16_t)(sp + arg_bytes));
    ctx->ip = ret_ip;
    ctx->cs = ret_cs;
}
