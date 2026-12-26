#include "cpu.h"
#include "display.h"
#include "audio.h"
#include <windows.h>
#include <commdlg.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* ---------------------------------------------------------------------------
 * Asset & Portable UserData Path Resolution
 * --------------------------------------------------------------------------- */
static char g_app_dir[MAX_PATH] = {0};
static char g_cmn_dir[MAX_PATH] = {0};
static char g_opt_dir[MAX_PATH] = {0};
static char g_ppk_dir[MAX_PATH] = {0};
static char g_user_dir[MAX_PATH] = {0};
static char g_ini_path[MAX_PATH] = {0};
static bool g_is_sg3 = false;

/* Smoke-test / automation hook */
typedef void (*SmokePollFn)(void);
static SmokePollFn g_smoke_poll = NULL;
void host_set_smoke_poll(SmokePollFn fn) { g_smoke_poll = fn; }

static bool dir_exists(const char* p) {
    DWORD a = GetFileAttributesA(p);
    return (a != INVALID_FILE_ATTRIBUTES) && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static bool file_exists(const char* p) {
    DWORD a = GetFileAttributesA(p);
    return (a != INVALID_FILE_ATTRIBUTES) && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static void join_path(char* out, size_t sz, const char* a, const char* b) {
    size_t la = strlen(a);
    if (la > 0 && (a[la-1] == '\\' || a[la-1] == '/')) {
        snprintf(out, sz, "%s%s", a, b);
    } else {
        snprintf(out, sz, "%s\\%s", a, b);
    }
}

void host_init_paths(void) {
    g_is_sg3 = (g_guest_module_count > 0 && _stricmp(g_guest_modules[0].name, "sgpc3.exe") == 0);
    const char* game_folder = g_is_sg3 ? "SmartGames - Puzzle Challenge 3" : "SmartGames - Puzzle Challenge 2";
    const char* ppk_file    = g_is_sg3 ? "Sgpc3.PPK" : "sgpc2.ppk";
    const char* ico_file    = g_is_sg3 ? "pc3.ico"   : "PC2.ICO";
    const char* ini_file    = g_is_sg3 ? "SGPC3.INI" : "SGPC2.INI";
    const char* user_sub    = g_is_sg3 ? "userdata_sg3" : "userdata";

    GetModuleFileNameA(NULL, g_app_dir, MAX_PATH);
    char* sl = strrchr(g_app_dir, '\\');
    if (sl) *sl = '\0';

    /* Search candidate roots for Support\Cmn and Support\Opt (or data\) */
    char cwd[MAX_PATH] = {0};
    GetCurrentDirectoryA(MAX_PATH, cwd);

    const char* bases[4] = { g_app_dir, cwd, NULL, NULL };
    char parent1[MAX_PATH] = {0}, parent2[MAX_PATH] = {0};
    snprintf(parent1, sizeof(parent1), "%s\\..", g_app_dir);
    snprintf(parent2, sizeof(parent2), "%s\\..\\..", g_app_dir);
    bases[2] = parent1;
    bases[3] = parent2;

    for (int i = 0; i < 4; i++) {
        char cand_cmn[MAX_PATH], cand_opt[MAX_PATH], cand_ppk[MAX_PATH];
        /* Portable data\ folder next to exe takes priority */
        snprintf(cand_cmn, sizeof(cand_cmn), "%s\\data", bases[i]);
        if (dir_exists(cand_cmn)) {
            char test_ppk[MAX_PATH];
            join_path(test_ppk, sizeof(test_ppk), cand_cmn, ppk_file);
            if (file_exists(test_ppk)) {
                GetFullPathNameA(cand_cmn, MAX_PATH, g_cmn_dir, NULL);
                GetFullPathNameA(cand_cmn, MAX_PATH, g_opt_dir, NULL);
                GetFullPathNameA(cand_cmn, MAX_PATH, g_ppk_dir, NULL);
                break;
            }
        }
        snprintf(cand_cmn, sizeof(cand_cmn), "%s\\%s\\Support\\Cmn", bases[i], game_folder);
        snprintf(cand_opt, sizeof(cand_opt), "%s\\%s\\Support\\Opt", bases[i], game_folder);
        snprintf(cand_ppk, sizeof(cand_ppk), "%s\\%s\\Support\\PPK", bases[i], game_folder);
        if (dir_exists(cand_cmn) && dir_exists(cand_opt)) {
            GetFullPathNameA(cand_cmn, MAX_PATH, g_cmn_dir, NULL);
            GetFullPathNameA(cand_opt, MAX_PATH, g_opt_dir, NULL);
            if (dir_exists(cand_ppk)) GetFullPathNameA(cand_ppk, MAX_PATH, g_ppk_dir, NULL);
            else GetFullPathNameA(cand_cmn, MAX_PATH, g_ppk_dir, NULL);
            break;
        }
    }

    if (!g_cmn_dir[0]) {
        snprintf(g_cmn_dir, sizeof(g_cmn_dir), "%s", cwd);
        snprintf(g_opt_dir, sizeof(g_opt_dir), "%s", cwd);
        snprintf(g_ppk_dir, sizeof(g_ppk_dir), "%s", cwd);
    }

    /* Portable userdata folder next to exe */
    join_path(g_user_dir, sizeof(g_user_dir), g_app_dir, user_sub);
    CreateDirectoryA(g_user_dir, NULL);
    join_path(g_ini_path, sizeof(g_ini_path), g_user_dir, ini_file);

    /* Load original game icon */
    char ico[MAX_PATH];
    join_path(ico, sizeof(ico), g_cmn_dir, ico_file);
    if (file_exists(ico)) {
        display_set_icon_path(ico);
    }
}

static bool has_ext_ci(const char* p, const char* ext) {
    size_t lp = strlen(p), le = strlen(ext);
    if (lp < le) return false;
    return _stricmp(p + lp - le, ext) == 0;
}

static const char* basename_of(const char* p) {
    const char* s1 = strrchr(p, '\\');
    const char* s2 = strrchr(p, '/');
    const char* s = s1 > s2 ? s1 : s2;
    return s ? s + 1 : p;
}

/* Smart path mapper: routes read-only assets (.df, .ppk, .hlp) to Cmn/Opt and writable files to userdata */
void host_resolve_path(const char* guest_path, char* out_path, size_t out_sz, bool for_write) {
    if (!guest_path || !guest_path[0]) {
        out_path[0] = '\0';
        return;
    }

    /* Strip leading .\ */
    while (guest_path[0] == '.' && (guest_path[1] == '\\' || guest_path[1] == '/')) {
        guest_path += 2;
    }

    /* If it already points inside g_user_dir, g_cmn_dir, g_opt_dir, or g_ppk_dir, keep it! */
    if (_strnicmp(guest_path, g_user_dir, strlen(g_user_dir)) == 0 ||
        _strnicmp(guest_path, g_cmn_dir, strlen(g_cmn_dir)) == 0 ||
        _strnicmp(guest_path, g_opt_dir, strlen(g_opt_dir)) == 0 ||
        _strnicmp(guest_path, g_ppk_dir, strlen(g_ppk_dir)) == 0) {
        snprintf(out_path, out_sz, "%s", guest_path);
        return;
    }

    const char* base = basename_of(guest_path);
    bool is_asset = has_ext_ci(base, ".df") || has_ext_ci(base, ".ppk") ||
                    has_ext_ci(base, ".hlp") || has_ext_ci(base, ".cnt") ||
                    has_ext_ci(base, ".pdl");

    /* If guest passed an absolute path like C:\smrtgams\sgpc2\Roster\... or C:\sgc2\df\... */
    if (strlen(guest_path) >= 2 && guest_path[1] == ':') {
        if (!for_write && file_exists(guest_path)) {
            snprintf(out_path, out_sz, "%s", guest_path);
            return;
        }
        /* Check if it mentions Roster or Contest */
        const char* rpos = strstr(guest_path, "Roster");
        if (!rpos) rpos = strstr(guest_path, "ROSTER");
        if (rpos) {
            join_path(out_path, out_sz, g_user_dir, rpos);
            return;
        }
        const char* cpos = strstr(guest_path, "Contest");
        if (!cpos) cpos = strstr(guest_path, "CONTEST");
        if (cpos) {
            join_path(out_path, out_sz, g_user_dir, cpos);
            return;
        }
    }

    if (for_write) {
        /* Relative writable paths (Roster\..., Contest\..., TEST.MID, SGPC2.INI, *.SAV, *.WIP) -> userdata */
        if (strlen(guest_path) >= 2 && guest_path[1] == ':') {
            join_path(out_path, out_sz, g_user_dir, base);
        } else {
            join_path(out_path, out_sz, g_user_dir, guest_path);
        }
        return;
    }

    /* Read lookup order:
       1) userdata/<guest_path>
       2) Opt/<base> (for .df)
       3) Cmn/<base> (for .ppk, splash.df, .hlp, etc.)
       4) guest_path as-is */
    char cand[MAX_PATH];
    if (!(strlen(guest_path) >= 2 && guest_path[1] == ':')) {
        join_path(cand, sizeof(cand), g_user_dir, guest_path);
        if (file_exists(cand) || dir_exists(cand)) {
            snprintf(out_path, out_sz, "%s", cand);
            return;
        }
    }
    if (is_asset || !for_write) {
        join_path(cand, sizeof(cand), g_opt_dir, base);
        if (file_exists(cand)) {
            snprintf(out_path, out_sz, "%s", cand);
            return;
        }
        join_path(cand, sizeof(cand), g_ppk_dir, base);
        if (file_exists(cand)) {
            snprintf(out_path, out_sz, "%s", cand);
            return;
        }
        join_path(cand, sizeof(cand), g_cmn_dir, base);
        if (file_exists(cand)) {
            snprintf(out_path, out_sz, "%s", cand);
            return;
        }
    }
    if (strlen(guest_path) >= 2 && guest_path[1] == ':') {
        snprintf(out_path, out_sz, "%s", guest_path);
    } else {
        join_path(out_path, out_sz, g_user_dir, guest_path);
    }
}

/* ---------------------------------------------------------------------------
 * 32-bit Guest Handle Tables <-> 64-bit Native Win32 Handles
 * --------------------------------------------------------------------------- */
#define MAX_HANDLES 256

static HWND   g_hwnds[MAX_HANDLES];
static HMENU  g_hmenus[MAX_HANDLES];
static HANDLE g_hfiles[MAX_HANDLES];
static HANDLE g_hfinds[MAX_HANDLES];
static HCURSOR g_hcursors[MAX_HANDLES];
static HICON  g_hicons[MAX_HANDLES];
static HDC    g_hdcs[MAX_HANDLES];
static HPALETTE g_hpals[MAX_HANDLES];

uint32_t host_hwnd_to_guest(HWND h) {
    if (!h) return 0;
    for (int i = 1; i < MAX_HANDLES; i++) if (g_hwnds[i] == h) return 0x10000000u | (uint32_t)i;
    for (int i = 1; i < MAX_HANDLES; i++) if (!g_hwnds[i]) { g_hwnds[i] = h; return 0x10000000u | (uint32_t)i; }
    return 0;
}
HWND host_guest_to_hwnd(uint32_t g) {
    if ((g & 0xFFFF0000u) == 0x10000000u) {
        uint32_t i = g & 0xFFFFu;
        if (i < MAX_HANDLES) return g_hwnds[i];
    }
    return NULL;
}

static uint32_t hmenu_to_guest(HMENU h) {
    if (!h) return 0;
    for (int i = 1; i < MAX_HANDLES; i++) if (g_hmenus[i] == h) return 0x20000000u | (uint32_t)i;
    for (int i = 1; i < MAX_HANDLES; i++) if (!g_hmenus[i]) { g_hmenus[i] = h; return 0x20000000u | (uint32_t)i; }
    return 0;
}
static HMENU guest_to_hmenu(uint32_t g) {
    if ((g & 0xFFFF0000u) == 0x20000000u) {
        uint32_t i = g & 0xFFFFu;
        if (i < MAX_HANDLES) return g_hmenus[i];
    }
    return NULL;
}

static uint32_t hfile_to_guest(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return 0xFFFFFFFFu;
    for (int i = 1; i < MAX_HANDLES; i++) if (g_hfiles[i] == h) return 0x30000000u | (uint32_t)i;
    for (int i = 1; i < MAX_HANDLES; i++) if (!g_hfiles[i]) { g_hfiles[i] = h; return 0x30000000u | (uint32_t)i; }
    return 0xFFFFFFFFu;
}
static HANDLE guest_to_hfile(uint32_t g) {
    if (g == 0xFFFFFFFFu || g == 0) return INVALID_HANDLE_VALUE;
    if ((g & 0xFFFF0000u) == 0x30000000u) {
        uint32_t i = g & 0xFFFFu;
        if (i < MAX_HANDLES && g_hfiles[i]) return g_hfiles[i];
    }
    return INVALID_HANDLE_VALUE;
}
static void free_guest_hfile(uint32_t g) {
    if ((g & 0xFFFF0000u) == 0x30000000u) {
        uint32_t i = g & 0xFFFFu;
        if (i < MAX_HANDLES) g_hfiles[i] = NULL;
    }
}

static uint32_t hfind_to_guest(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return 0xFFFFFFFFu;
    for (int i = 1; i < MAX_HANDLES; i++) if (!g_hfinds[i]) { g_hfinds[i] = h; return 0x31000000u | (uint32_t)i; }
    return 0xFFFFFFFFu;
}
static HANDLE guest_to_hfind(uint32_t g) {
    if ((g & 0xFFFF0000u) == 0x31000000u) {
        uint32_t i = g & 0xFFFFu;
        if (i < MAX_HANDLES && g_hfinds[i]) return g_hfinds[i];
    }
    return INVALID_HANDLE_VALUE;
}
static void free_guest_hfind(uint32_t g) {
    if ((g & 0xFFFF0000u) == 0x31000000u) {
        uint32_t i = g & 0xFFFFu;
        if (i < MAX_HANDLES) g_hfinds[i] = NULL;
    }
}

static uint32_t hdc_to_guest(HDC h) {
    if (!h) return 0;
    for (int i = 1; i < MAX_HANDLES; i++) if (g_hdcs[i] == h) return 0x51000000u | (uint32_t)i;
    for (int i = 1; i < MAX_HANDLES; i++) if (!g_hdcs[i]) { g_hdcs[i] = h; return 0x51000000u | (uint32_t)i; }
    return 0;
}
static HDC guest_to_hdc(uint32_t g) {
    if ((g & 0xFFFF0000u) == 0x51000000u) {
        uint32_t i = g & 0xFFFFu;
        if (i < MAX_HANDLES) return g_hdcs[i];
    }
    return NULL;
}
static void free_guest_hdc(uint32_t g) {
    if ((g & 0xFFFF0000u) == 0x51000000u) {
        uint32_t i = g & 0xFFFFu;
        if (i < MAX_HANDLES) g_hdcs[i] = NULL;
    }
}

static uint32_t hcursor_to_guest(HCURSOR h) {
    if (!h) return 0;
    for (int i = 1; i < MAX_HANDLES; i++) if (g_hcursors[i] == h) return 0x52000000u | (uint32_t)i;
    for (int i = 1; i < MAX_HANDLES; i++) if (!g_hcursors[i]) { g_hcursors[i] = h; return 0x52000000u | (uint32_t)i; }
    return 0;
}
static HCURSOR guest_to_hcursor(uint32_t g) {
    if ((g & 0xFFFF0000u) == 0x52000000u) {
        uint32_t i = g & 0xFFFFu;
        if (i < MAX_HANDLES) return g_hcursors[i];
    }
    return NULL;
}

static uint32_t hicon_to_guest(HICON h) {
    if (!h) return 0;
    for (int i = 1; i < MAX_HANDLES; i++) if (g_hicons[i] == h) return 0x53000000u | (uint32_t)i;
    for (int i = 1; i < MAX_HANDLES; i++) if (!g_hicons[i]) { g_hicons[i] = h; return 0x53000000u | (uint32_t)i; }
    return 0;
}

static uint32_t hpal_to_guest(HPALETTE h) {
    if (!h) return 0;
    for (int i = 1; i < MAX_HANDLES; i++) if (g_hpals[i] == h) return 0x54000000u | (uint32_t)i;
    for (int i = 1; i < MAX_HANDLES; i++) if (!g_hpals[i]) { g_hpals[i] = h; return 0x54000000u | (uint32_t)i; }
    return 0;
}
static HPALETTE guest_to_hpal(uint32_t g) {
    if ((g & 0xFFFF0000u) == 0x54000000u) {
        uint32_t i = g & 0xFFFFu;
        if (i < MAX_HANDLES) return g_hpals[i];
    }
    return NULL;
}

/* ---------------------------------------------------------------------------
 * Guest Module Tracking (for LoadLibraryA / GetProcAddress / FindResourceA)
 * --------------------------------------------------------------------------- */
static bool g_mod_attached[64] = {false};

static const GuestModuleInfo* find_guest_module_by_name(const char* name) {
    if (!name) return &g_guest_modules[0];
    const char* bn = basename_of(name);
    for (uint32_t i = 0; i < g_guest_module_count; i++) {
        if (_stricmp(g_guest_modules[i].name, bn) == 0) {
            return &g_guest_modules[i];
        }
    }
    return NULL;
}

static const GuestModuleInfo* find_guest_module_by_base(uint32_t base) {
    if (base == 0) return &g_guest_modules[0];
    for (uint32_t i = 0; i < g_guest_module_count; i++) {
        if (g_guest_modules[i].base == base) return &g_guest_modules[i];
    }
    return NULL;
}

/* Synthetic dynamic thunks (GetProcAddress("GDI32", "CreateDIBSection"), etc.) */
#define DYN_THUNK_CREATE_DIB_SECTION  (DYN_THUNK_BASE + 0)
#define DYN_THUNK_SET_DIB_COLOR_TABLE (DYN_THUNK_BASE + 4)

/* Synthetic pseudo-module handle for GDI32 / KERNEL32 */
#define PSEUDO_HMOD_GDI32    0x70000001u
#define PSEUDO_HMOD_KERNEL32 0x70000002u

/* ---------------------------------------------------------------------------
 * PE Resource (.rsrc) Lookup in Guest Memory (for ABOUT_DLG, OK_DLG, YES_NO_DLG)
 * --------------------------------------------------------------------------- */
typedef struct FoundRes {
    uint32_t data_va;
    uint32_t size;
} FoundRes;

static FoundRes g_found_res[32];
static int g_found_res_count = 0;

static uint32_t rsrc_find_entry(uint32_t rsrc_base, uint32_t dir_off, uint32_t name_or_id, bool is_str) {
    uint16_t n_named = MEM16(rsrc_base + dir_off + 12);
    uint16_t n_id    = MEM16(rsrc_base + dir_off + 14);
    uint32_t total = (uint32_t)n_named + (uint32_t)n_id;
    for (uint32_t i = 0; i < total; i++) {
        uint32_t e_off = dir_off + 16 + i * 8;
        uint32_t id = MEM32(rsrc_base + e_off + 0);
        uint32_t sub = MEM32(rsrc_base + e_off + 4);
        if (is_str && (id & 0x80000000u)) {
            uint32_t str_off = id & 0x7FFFFFFFu;
            uint16_t wlen = MEM16(rsrc_base + str_off);
            char tmp[128] = {0};
            for (uint16_t k = 0; k < wlen && k < 127; k++) {
                tmp[k] = (char)MEM16(rsrc_base + str_off + 2 + k * 2);
            }
            if (_stricmp(tmp, (const char*)(g_mem + name_or_id)) == 0) {
                return sub;
            }
        } else if (!is_str && !(id & 0x80000000u)) {
            if (id == name_or_id) return sub;
        }
    }
    return 0;
}

static uint32_t host_find_resource(uint32_t hmod, uint32_t lpName, uint32_t lpType) {
    const GuestModuleInfo* mod = find_guest_module_by_base(hmod);
    if (!mod || !mod->rsrc_rva) mod = &g_guest_modules[0];
    if (!mod->rsrc_rva) return 0;

    uint32_t rbase = mod->base + mod->rsrc_rva;
    bool type_str = (lpType >= 0x10000u);
    bool name_str = (lpName >= 0x10000u);

    uint32_t sub1 = rsrc_find_entry(rbase, 0, lpType, type_str);
    if (!(sub1 & 0x80000000u)) return 0;
    uint32_t sub2 = rsrc_find_entry(rbase, sub1 & 0x7FFFFFFFu, lpName, name_str);
    if (!(sub2 & 0x80000000u)) return 0;
    /* Take first language entry */
    uint32_t lang_dir = sub2 & 0x7FFFFFFFu;
    uint16_t n_named = MEM16(rbase + lang_dir + 12);
    uint16_t n_id    = MEM16(rbase + lang_dir + 14);
    if (n_named + n_id == 0) return 0;
    uint32_t data_ent_off = MEM32(rbase + lang_dir + 16 + 4);
    uint32_t data_rva = MEM32(rbase + data_ent_off + 0);
    uint32_t data_sz  = MEM32(rbase + data_ent_off + 4);
    if (g_found_res_count < 32) {
        int idx = g_found_res_count++;
        g_found_res[idx].data_va = mod->base + data_rva;
        g_found_res[idx].size = data_sz;
        return 0x65000000u | (uint32_t)idx;
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Guest Dialog Callback Trampoline (for DialogBoxIndirectParamA / CreateDialogParamA)
 * --------------------------------------------------------------------------- */
static uint32_t g_active_dlgproc_va = 0;

static INT_PTR CALLBACK HostDlgProc(HWND hDlg, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (!g_active_dlgproc_va) return FALSE;
    uint32_t args[4] = {
        host_hwnd_to_guest(hDlg),
        (uint32_t)msg,
        (uint32_t)wParam,
        (uint32_t)lParam
    };
    return (INT_PTR)(int32_t)call_guest_stdcall(&g_ctx, g_active_dlgproc_va, 4, args);
}

/* ---------------------------------------------------------------------------
 * Environment & Command Line Buffers in Guest RAM
 * --------------------------------------------------------------------------- */
static uint32_t g_cmdline_va = 0;
static uint32_t g_env_va = 0;
static uint32_t g_envw_va = 0;

static uint32_t g_tls_slots[64];
static bool     g_tls_used[64];

static void ensure_env_buffers(void) {
    if (!g_cmdline_va) {
        char cmd[MAX_PATH + 32];
        snprintf(cmd, sizeof(cmd), "\"%s\\%s\"", g_user_dir, g_is_sg3 ? "sgpc3.exe" : "Sgpc2.exe");
        g_cmdline_va = guest_strdup(cmd);
    }
    if (!g_env_va) {
        const char env[] = "PATH=C:\\WINDOWS\0TEMP=C:\\TEMP\0";
        g_env_va = guest_alloc(sizeof(env) + 2, true);
        memcpy(g_mem + g_env_va, env, sizeof(env));
    }
    if (!g_envw_va) {
        const wchar_t envw[] = L"PATH=C:\\WINDOWS\0TEMP=C:\\TEMP\0";
        g_envw_va = guest_alloc(sizeof(envw) + 4, true);
        memcpy(g_mem + g_envw_va, envw, sizeof(envw));
    }
}

/* Guest-memory printf formatter for USER32!wsprintfA (cdecl varargs) */
static int guest_wsprintfA(char* out, const char* fmt, CpuCtx* ctx) {
    uint32_t arg_ptr = ctx->esp + 12u; /* [esp+4]=out, [esp+8]=fmt, [esp+12]=varargs */
    char* dst = out;
    const char* p = fmt;
    while (*p) {
        if (*p != '%') { *dst++ = *p++; continue; }
        p++;
        if (*p == '%') { *dst++ = '%'; p++; continue; }
        char spec[64];
        int si = 0;
        spec[si++] = '%';
        while (*p && strchr("-+ #0", *p) && si < 50) spec[si++] = *p++;
        while (*p && isdigit((unsigned char)*p) && si < 50) spec[si++] = *p++;
        if (*p == '.' && si < 50) {
            spec[si++] = *p++;
            while (*p && isdigit((unsigned char)*p) && si < 50) spec[si++] = *p++;
        }
        if ((*p == 'l' || *p == 'h') && si < 50) spec[si++] = *p++;
        char conv = *p ? *p++ : 0;
        if (!conv) break;
        spec[si++] = conv;
        spec[si] = '\0';
        uint32_t v = MEM32(arg_ptr);
        arg_ptr += 4;
        if (conv == 's' || conv == 'S') {
            const char* s = v ? (const char*)(g_mem + v) : "(null)";
            dst += sprintf(dst, spec, s);
        } else {
            dst += sprintf(dst, spec, v);
        }
    }
    *dst = '\0';
    return (int)(dst - out);
}

/* ---------------------------------------------------------------------------
 * Helper Macros for Stdcall Thunk Arguments
 * --------------------------------------------------------------------------- */
#define ARG(i) MEM32(ctx->esp + 4u + (uint32_t)(i) * 4u)
#define STR(va) ((va) ? (const char*)(g_mem + (va)) : NULL)
#define RET_STDCALL(nargs, retval) do { \
    ctx->eax = (uint32_t)(retval); \
    ctx->eip = POP32(ctx); \
    ctx->esp += (uint32_t)(nargs) * 4u; \
    return; \
} while (0)

/* ---------------------------------------------------------------------------
 * Main Win32 Thunk Dispatcher (All 175 Static + 2 Dynamic Win32 APIs)
 * --------------------------------------------------------------------------- */
void win32_thunk(CpuCtx* ctx, uint32_t thunk_va) {
    /* Dynamic thunks (returned by GetProcAddress) */
    if (thunk_va == DYN_THUNK_CREATE_DIB_SECTION) {
        uint32_t h = display_create_dib_section(ARG(0), ARG(1), ARG(3));
        RET_STDCALL(6, h);
    }
    if (thunk_va == DYN_THUNK_SET_DIB_COLOR_TABLE) {
        uint32_t n = display_set_dib_color_table(ARG(0), ARG(1), ARG(2), ARG(3));
        RET_STDCALL(4, n);
    }

    uint32_t idx = (thunk_va - THUNK_BASE) / 4u;
    if (idx >= g_win32_thunk_count) {
        fprintf(stderr, "FATAL: Invalid Win32 thunk 0x%08X\n", thunk_va);
        ExitProcess(4);
    }
    const char* dll = g_win32_thunks[idx].dll;
    const char* fn  = g_win32_thunks[idx].name;

    /* ==================== KERNEL32.DLL ==================== */
    if (strcmp(dll, "kernel32.dll") == 0) {
        if (strcmp(fn, "GetVersion") == 0) {
            /* Report Windows 95 (4.00 build 950, platform bit 0x80000000) */
            RET_STDCALL(0, 0xC0000004u);
        }
        if (strcmp(fn, "GetCommandLineA") == 0) {
            ensure_env_buffers();
            RET_STDCALL(0, g_cmdline_va);
        }
        if (strcmp(fn, "GetEnvironmentStrings") == 0) {
            ensure_env_buffers();
            RET_STDCALL(0, g_env_va);
        }
        if (strcmp(fn, "GetStartupInfoA") == 0) {
            uint32_t p = ARG(0);
            if (p) {
                memset(g_mem + p, 0, 68);
                W_MEM32(p, 68);
                W_MEM32(p + 44, STARTF_USESHOWWINDOW);
                W_MEM16(p + 48, SW_SHOWNORMAL);
            }
            RET_STDCALL(1, 0);
        }
        if (strcmp(fn, "GetCurrentThreadId") == 0) { RET_STDCALL(0, 0x1004u); }
        if (strcmp(fn, "GetLastError") == 0)       { RET_STDCALL(0, GetLastError()); }
        if (strcmp(fn, "SetErrorMode") == 0)       { RET_STDCALL(1, SetErrorMode(ARG(0))); }
        if (strcmp(fn, "SetHandleCount") == 0)     { RET_STDCALL(1, ARG(0)); }
        if (strcmp(fn, "SetConsoleCtrlHandler") == 0) { RET_STDCALL(2, 1); }
        if (strcmp(fn, "UnhandledExceptionFilter") == 0) { RET_STDCALL(1, 0); }
        if (strcmp(fn, "InitializeCriticalSection") == 0) { RET_STDCALL(1, 0); }
        if (strcmp(fn, "EnterCriticalSection") == 0)      { RET_STDCALL(1, 0); }
        if (strcmp(fn, "LeaveCriticalSection") == 0)      { RET_STDCALL(1, 0); }
        if (strcmp(fn, "CreateSemaphoreA") == 0) {
            /* Single-instance check: always succeed with a dummy handle */
            SetLastError(0);
            RET_STDCALL(4, 0x32000001u);
        }
        if (strcmp(fn, "ReleaseSemaphore") == 0) { RET_STDCALL(3, 1); }
        if (strcmp(fn, "ExitProcess") == 0) {
            ExitProcess(ARG(0));
        }
        if (strcmp(fn, "GetStdHandle") == 0) { RET_STDCALL(1, 0); }
        if (strcmp(fn, "GetFileType") == 0)  { RET_STDCALL(1, FILE_TYPE_DISK); }

        /* Memory allocation inside flat guest heap (64 KB aligned for VirtualAlloc!) */
        if (strcmp(fn, "VirtualAlloc") == 0) {
            uint32_t lpAddr = ARG(0), sz = ARG(1), flType = ARG(2);
            if (lpAddr && (flType & MEM_COMMIT) && !(flType & MEM_RESERVE)) {
                RET_STDCALL(4, lpAddr);
            }
            uint32_t p = guest_alloc_aligned(sz ? sz : 65536u, 65536u, true);
            RET_STDCALL(4, p);
        }
        if (strcmp(fn, "VirtualFree") == 0) {
            uint32_t lpAddr = ARG(0), dwFreeType = ARG(2);
            if (dwFreeType & MEM_RELEASE) guest_free(lpAddr);
            RET_STDCALL(3, 1);
        }
        if (strcmp(fn, "GlobalAlloc") == 0) {
            uint32_t flags = ARG(0), sz = ARG(1);
            uint32_t p = guest_alloc(sz, (flags & GMEM_ZEROINIT) != 0);
            RET_STDCALL(2, p);
        }
        if (strcmp(fn, "GlobalLock") == 0)    { RET_STDCALL(1, ARG(0)); }
        if (strcmp(fn, "GlobalUnlock") == 0)  { RET_STDCALL(1, 0); }
        if (strcmp(fn, "GlobalHandle") == 0)  { RET_STDCALL(1, ARG(0)); }
        if (strcmp(fn, "GlobalFree") == 0)    { guest_free(ARG(0)); RET_STDCALL(1, 0); }
        if (strcmp(fn, "GlobalSize") == 0)    { RET_STDCALL(1, guest_size(ARG(0))); }
        if (strcmp(fn, "GlobalCompact") == 0) { RET_STDCALL(1, 32 * 1024 * 1024); }
        if (strcmp(fn, "GlobalMemoryStatus") == 0) {
            uint32_t p = ARG(0);
            if (p) {
                W_MEM32(p + 0,  32);
                W_MEM32(p + 4,  10);
                W_MEM32(p + 8,  64 * 1024 * 1024);
                W_MEM32(p + 12, 48 * 1024 * 1024);
                W_MEM32(p + 16, 64 * 1024 * 1024);
                W_MEM32(p + 20, 48 * 1024 * 1024);
                W_MEM32(p + 24, 64 * 1024 * 1024);
                W_MEM32(p + 28, 48 * 1024 * 1024);
            }
            RET_STDCALL(1, 0);
        }

        /* Modules, LoadLibraryA, GetProcAddress */
        if (strcmp(fn, "GetModuleHandleA") == 0) {
            uint32_t name_va = ARG(0);
            if (!name_va) RET_STDCALL(1, g_guest_modules[0].base);
            const char* nm = STR(name_va);
            if (_stricmp(nm, "GDI32") == 0 || _stricmp(nm, "GDI32.DLL") == 0)
                RET_STDCALL(1, PSEUDO_HMOD_GDI32);
            if (_stricmp(nm, "KERNEL32") == 0 || _stricmp(nm, "KERNEL32.DLL") == 0)
                RET_STDCALL(1, PSEUDO_HMOD_KERNEL32);
            const GuestModuleInfo* m = find_guest_module_by_name(nm);
            RET_STDCALL(1, m ? m->base : 0);
        }
        if (strcmp(fn, "GetModuleFileNameA") == 0) {
            uint32_t hmod = ARG(0), buf_va = ARG(1), sz = ARG(2);
            const GuestModuleInfo* m = find_guest_module_by_base(hmod);
            char full[MAX_PATH];
            join_path(full, sizeof(full), g_user_dir, m ? m->name : "Sgpc2.exe");
            uint32_t len = (uint32_t)strlen(full);
            if (len >= sz) len = sz ? sz - 1 : 0;
            if (buf_va && sz) {
                memcpy(g_mem + buf_va, full, len);
                g_mem[buf_va + len] = '\0';
            }
            RET_STDCALL(3, len);
        }
        if (strcmp(fn, "LoadLibraryA") == 0) {
            const char* nm = STR(ARG(0));
            const GuestModuleInfo* m = find_guest_module_by_name(nm);
            if (m) {
                /* Call DllEntryPoint(base, DLL_PROCESS_ATTACH, 0) once on first load */
                uint32_t mod_idx = (uint32_t)(m - g_guest_modules);
                if (mod_idx > 0 && mod_idx < 64 && !g_mod_attached[mod_idx]) {
                    g_mod_attached[mod_idx] = true;
                    uint32_t dargs[3] = { m->base, DLL_PROCESS_ATTACH, 0 };
                    call_guest_stdcall(ctx, m->entry_va, 3, dargs);
                }
                RET_STDCALL(1, m->base);
            }
            /* WING32.DLL etc. intentionally fail so DMAWIN uses CreateDIBSection */
            RET_STDCALL(1, 0);
        }
        if (strcmp(fn, "FreeLibrary") == 0) { RET_STDCALL(1, 1); }
        if (strcmp(fn, "GetProcAddress") == 0) {
            uint32_t hmod = ARG(0), proc_va = ARG(1);
            if (proc_va < 0x10000u) {
                /* Lookup by ordinal (used by Sgpc2.exe for *.PDL exports #2, #3, #4!) */
                const GuestModuleInfo* m = find_guest_module_by_base(hmod);
                if (m) {
                    for (uint32_t i = 0; i < g_guest_export_count; i++) {
                        if (strcmp(g_guest_exports[i].module_name, m->name) == 0 &&
                            g_guest_exports[i].ordinal == (uint16_t)proc_va) {
                            RET_STDCALL(2, g_guest_exports[i].va);
                        }
                    }
                }
                RET_STDCALL(2, 0);
            }
            const char* pname = STR(proc_va);
            if (hmod == PSEUDO_HMOD_GDI32) {
                if (strcmp(pname, "CreateDIBSection") == 0) RET_STDCALL(2, DYN_THUNK_CREATE_DIB_SECTION);
                if (strcmp(pname, "SetDIBColorTable") == 0) RET_STDCALL(2, DYN_THUNK_SET_DIB_COLOR_TABLE);
                RET_STDCALL(2, 0);
            }
            if (hmod == PSEUDO_HMOD_KERNEL32) {
                for (uint32_t i = 0; i < g_win32_thunk_count; i++) {
                    if (strcmp(g_win32_thunks[i].dll, "kernel32.dll") == 0 && strcmp(g_win32_thunks[i].name, pname) == 0) {
                        RET_STDCALL(2, g_win32_thunks[i].va);
                    }
                }
                RET_STDCALL(2, 0);
            }
            const GuestModuleInfo* m = find_guest_module_by_base(hmod);
            if (m) {
                for (uint32_t i = 0; i < g_guest_export_count; i++) {
                    if (strcmp(g_guest_exports[i].module_name, m->name) == 0) {
                        const char* en = g_guest_exports[i].func_name;
                        /* Match exact or leading-underscore Borland C export name */
                        if (strcmp(en, pname) == 0 || (en[0] == '_' && strcmp(en + 1, pname) == 0)) {
                            RET_STDCALL(2, g_guest_exports[i].va);
                        }
                    }
                }
            }
            RET_STDCALL(2, 0);
        }

        /* Resources */
        if (strcmp(fn, "FindResourceA") == 0) {
            RET_STDCALL(3, host_find_resource(ARG(0), ARG(1), ARG(2)));
        }
        if (strcmp(fn, "LoadResource") == 0) { RET_STDCALL(2, ARG(1)); }
        if (strcmp(fn, "LockResource") == 0) {
            uint32_t hres = ARG(0);
            if ((hres & 0xFFFF0000u) == 0x65000000u) {
                uint32_t ridx = hres & 0xFFFFu;
                if (ridx < (uint32_t)g_found_res_count) RET_STDCALL(1, g_found_res[ridx].data_va);
            }
            RET_STDCALL(1, 0);
        }
        if (strcmp(fn, "FreeResource") == 0) { RET_STDCALL(1, 0); }

        /* File I/O */
        if (strcmp(fn, "CreateFileA") == 0) {
            const char* gp = STR(ARG(0));
            DWORD access = ARG(1), share = ARG(2), disp = ARG(4), flags = ARG(5);
            bool for_write = (access & GENERIC_WRITE) || (disp == CREATE_ALWAYS) || (disp == CREATE_NEW);
            char rp[MAX_PATH];
            host_resolve_path(gp, rp, sizeof(rp), for_write);
            HANDLE h = CreateFileA(rp, access, share ? share : FILE_SHARE_READ, NULL, disp, flags, NULL);
            RET_STDCALL(7, hfile_to_guest(h));
        }
        if (strcmp(fn, "CloseHandle") == 0) {
            uint32_t gh = ARG(0);
            if (gh == 0x32000001u) RET_STDCALL(1, 1);
            HANDLE h = guest_to_hfile(gh);
            if (h != INVALID_HANDLE_VALUE) {
                BOOL ok = CloseHandle(h);
                free_guest_hfile(gh);
                RET_STDCALL(1, ok);
            }
            RET_STDCALL(1, 1);
        }
        if (strcmp(fn, "WriteFile") == 0) {
            HANDLE h = guest_to_hfile(ARG(0));
            uint32_t buf_va = ARG(1), n = ARG(2), written_va = ARG(3);
            DWORD wr = 0;
            BOOL ok = (h != INVALID_HANDLE_VALUE) ? WriteFile(h, g_mem + buf_va, n, &wr, NULL) : FALSE;
            if (written_va) W_MEM32(written_va, wr);
            RET_STDCALL(5, ok);
        }
        if (strcmp(fn, "SetFilePointer") == 0) {
            HANDLE h = guest_to_hfile(ARG(0));
            LONG dist = (LONG)ARG(1);
            uint32_t hi_va = ARG(2);
            LONG hi = hi_va ? (LONG)MEM32(hi_va) : 0;
            DWORD res = (h != INVALID_HANDLE_VALUE) ? SetFilePointer(h, dist, hi_va ? &hi : NULL, ARG(3)) : INVALID_SET_FILE_POINTER;
            if (hi_va) W_MEM32(hi_va, (uint32_t)hi);
            RET_STDCALL(4, res);
        }
        if (strcmp(fn, "_lopen") == 0) {
            const char* gp = STR(ARG(0));
            int mode = (int)ARG(1);
            bool for_write = ((mode & 3) != OF_READ);
            char rp[MAX_PATH];
            host_resolve_path(gp, rp, sizeof(rp), for_write);
            DWORD acc = ((mode & 3) == OF_READ) ? GENERIC_READ : ((mode & 3) == OF_WRITE ? GENERIC_WRITE : (GENERIC_READ | GENERIC_WRITE));
            HANDLE h = CreateFileA(rp, acc, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            RET_STDCALL(2, hfile_to_guest(h));
        }
        if (strcmp(fn, "_lcreat") == 0) {
            const char* gp = STR(ARG(0));
            char rp[MAX_PATH];
            host_resolve_path(gp, rp, sizeof(rp), true);
            HANDLE h = CreateFileA(rp, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            RET_STDCALL(2, hfile_to_guest(h));
        }
        if (strcmp(fn, "_lclose") == 0) {
            uint32_t gh = ARG(0);
            HANDLE h = guest_to_hfile(gh);
            if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); free_guest_hfile(gh); }
            RET_STDCALL(1, 0);
        }
        if (strcmp(fn, "_llseek") == 0) {
            HANDLE h = guest_to_hfile(ARG(0));
            DWORD res = (h != INVALID_HANDLE_VALUE) ? SetFilePointer(h, (LONG)ARG(1), NULL, ARG(2)) : 0xFFFFFFFFu;
            RET_STDCALL(3, res);
        }
        if (strcmp(fn, "_hread") == 0) {
            HANDLE h = guest_to_hfile(ARG(0));
            uint32_t buf_va = ARG(1), n = ARG(2);
            DWORD rd = 0;
            BOOL ok = (h != INVALID_HANDLE_VALUE) ? ReadFile(h, g_mem + buf_va, n, &rd, NULL) : FALSE;
            RET_STDCALL(3, ok ? rd : 0xFFFFFFFFu);
        }
        if (strcmp(fn, "_hwrite") == 0) {
            HANDLE h = guest_to_hfile(ARG(0));
            uint32_t buf_va = ARG(1), n = ARG(2);
            DWORD wr = 0;
            BOOL ok = (h != INVALID_HANDLE_VALUE) ? WriteFile(h, g_mem + buf_va, n, &wr, NULL) : FALSE;
            RET_STDCALL(3, ok ? wr : 0xFFFFFFFFu);
        }
        if (strcmp(fn, "OpenFile") == 0) {
            const char* gp = STR(ARG(0));
            uint32_t ofs_va = ARG(1);
            UINT style = ARG(2);
            bool for_write = (style & (OF_CREATE | OF_WRITE | OF_READWRITE | OF_DELETE)) != 0;
            char rp[MAX_PATH];
            host_resolve_path(gp, rp, sizeof(rp), for_write);
            if (ofs_va) {
                memset(g_mem + ofs_va, 0, 136);
                W_MEM8(ofs_va + 0, 136);
                strncpy((char*)(g_mem + ofs_va + 8), rp, 127);
            }
            if (style & OF_DELETE) {
                BOOL ok = DeleteFileA(rp);
                RET_STDCALL(3, ok ? 1 : 0xFFFFFFFFu);
            }
            if (style & OF_EXIST) {
                BOOL ex = file_exists(rp);
                RET_STDCALL(3, ex ? 1 : 0xFFFFFFFFu);
            }
            DWORD acc = GENERIC_READ;
            if (style & OF_WRITE) acc = GENERIC_WRITE;
            if (style & OF_READWRITE) acc = GENERIC_READ | GENERIC_WRITE;
            DWORD disp = (style & OF_CREATE) ? CREATE_ALWAYS : OPEN_EXISTING;
            if (style & OF_CREATE) acc = GENERIC_READ | GENERIC_WRITE;
            HANDLE h = CreateFileA(rp, acc, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, disp, FILE_ATTRIBUTE_NORMAL, NULL);
            RET_STDCALL(3, hfile_to_guest(h));
        }
        if (strcmp(fn, "CreateDirectoryA") == 0) {
            char rp[MAX_PATH];
            host_resolve_path(STR(ARG(0)), rp, sizeof(rp), true);
            BOOL ok = CreateDirectoryA(rp, NULL);
            if (!ok && GetLastError() == ERROR_ALREADY_EXISTS) ok = TRUE;
            RET_STDCALL(2, ok);
        }
        if (strcmp(fn, "RemoveDirectoryA") == 0) {
            char rp[MAX_PATH];
            host_resolve_path(STR(ARG(0)), rp, sizeof(rp), true);
            RET_STDCALL(1, RemoveDirectoryA(rp));
        }
        if (strcmp(fn, "GetFileAttributesA") == 0) {
            char rp[MAX_PATH];
            host_resolve_path(STR(ARG(0)), rp, sizeof(rp), false);
            RET_STDCALL(1, GetFileAttributesA(rp));
        }
        if (strcmp(fn, "FindFirstFileA") == 0) {
            const char* pat = STR(ARG(0));
            uint32_t fd_va = ARG(1);
            char rp[MAX_PATH];
            if (strstr(pat, ".PPK") || strstr(pat, ".ppk")) {
                join_path(rp, sizeof(rp), g_ppk_dir, basename_of(pat));
            } else {
                host_resolve_path(pat, rp, sizeof(rp), false);
            }
            WIN32_FIND_DATAA fd;
            HANDLE h = FindFirstFileA(rp, &fd);
            if (h != INVALID_HANDLE_VALUE && fd_va) {
                memcpy(g_mem + fd_va, &fd, sizeof(WIN32_FIND_DATAA));
            }
            RET_STDCALL(2, hfind_to_guest(h));
        }
        if (strcmp(fn, "FindNextFileA") == 0) {
            HANDLE h = guest_to_hfind(ARG(0));
            uint32_t fd_va = ARG(1);
            WIN32_FIND_DATAA fd;
            BOOL ok = (h != INVALID_HANDLE_VALUE) ? FindNextFileA(h, &fd) : FALSE;
            if (ok && fd_va) memcpy(g_mem + fd_va, &fd, sizeof(WIN32_FIND_DATAA));
            RET_STDCALL(2, ok);
        }
        if (strcmp(fn, "FindClose") == 0) {
            uint32_t gh = ARG(0);
            HANDLE h = guest_to_hfind(gh);
            BOOL ok = (h != INVALID_HANDLE_VALUE) ? FindClose(h) : FALSE;
            free_guest_hfind(gh);
            RET_STDCALL(1, ok);
        }

        /* INI Profile APIs (auto-configured for Modern Recomp!) */
        if (strcmp(fn, "GetPrivateProfileIntA") == 0) {
            const char* sec = STR(ARG(0));
            const char* key = STR(ARG(1));
            int defval = (int)ARG(2);
            if (sec && key) {
                if (_stricmp(sec, "Hardware") == 0) {
                    if (_stricmp(key, "GraphicStrategy") == 0) RET_STDCALL(4, 3); /* CreateDIBSection */
                    if (_stricmp(key, "SoundStrategy") == 0)   RET_STDCALL(4, 4); /* BenSound 4-ch waveOut mixer */
                    if (_stricmp(key, "MusicStrategy") == 0)   RET_STDCALL(4, 2); /* MCI */
                }
            }
            UINT res = GetPrivateProfileIntA(sec, key, defval, g_ini_path);
            RET_STDCALL(4, res);
        }
        if (strcmp(fn, "GetPrivateProfileStringA") == 0) {
            const char* sec = STR(ARG(0));
            const char* key = STR(ARG(1));
            const char* def = STR(ARG(2));
            uint32_t buf_va = ARG(3), sz = ARG(4);
            const char* override_val = NULL;
            if (sec && key && _stricmp(sec, "Software") == 0) {
                if (_stricmp(key, "ResourceDirectory") == 0)   override_val = g_opt_dir;
                if (_stricmp(key, "PuzzlePackDirectory") == 0) override_val = g_ppk_dir;
            }
            if (override_val) {
                uint32_t len = (uint32_t)strlen(override_val);
                if (len >= sz) len = sz ? sz - 1 : 0;
                if (buf_va && sz) { memcpy(g_mem + buf_va, override_val, len); g_mem[buf_va + len] = '\0'; }
                RET_STDCALL(6, len);
            }
            DWORD r = GetPrivateProfileStringA(sec, key, def ? def : "", (LPSTR)(g_mem + buf_va), sz, g_ini_path);
            RET_STDCALL(6, r);
        }
        if (strcmp(fn, "WritePrivateProfileStringA") == 0) {
            const char* sec = STR(ARG(0));
            const char* key = STR(ARG(1));
            const char* val = STR(ARG(2));
            BOOL ok = WritePrivateProfileStringA(sec, key, val, g_ini_path);
            RET_STDCALL(4, ok);
        }
        if (strcmp(fn, "GetProfileStringA") == 0) {
            DWORD r = GetProfileStringA(STR(ARG(0)), STR(ARG(1)), STR(ARG(2)), (LPSTR)(g_mem + ARG(3)), ARG(4));
            RET_STDCALL(5, r);
        }

        /* Time */
        if (strcmp(fn, "GetLocalTime") == 0) {
            SYSTEMTIME st; GetLocalTime(&st);
            if (ARG(0)) memcpy(g_mem + ARG(0), &st, sizeof(SYSTEMTIME));
            RET_STDCALL(1, 0);
        }
        if (strcmp(fn, "GetTimeZoneInformation") == 0) {
            TIME_ZONE_INFORMATION tzi;
            DWORD r = GetTimeZoneInformation(&tzi);
            if (ARG(0)) memcpy(g_mem + ARG(0), &tzi, sizeof(TIME_ZONE_INFORMATION));
            RET_STDCALL(1, r);
        }
        if (strcmp(fn, "RtlUnwind") == 0)      { RET_STDCALL(4, 0); }
        if (strcmp(fn, "RaiseException") == 0) {
            fprintf(stderr, "WARNING: Guest RaiseException(0x%08X)\n", ARG(0));
            RET_STDCALL(4, 0);
        }

        /* Additional MSVC CRT KERNEL32 APIs (Smart Games 3) */
        if (strcmp(fn, "GetEnvironmentStringsW") == 0) { ensure_env_buffers(); RET_STDCALL(0, g_envw_va); }
        if (strcmp(fn, "FreeEnvironmentStringsA") == 0) { RET_STDCALL(1, 1); }
        if (strcmp(fn, "FreeEnvironmentStringsW") == 0) { RET_STDCALL(1, 1); }
        if (strcmp(fn, "SetEnvironmentVariableA") == 0) { RET_STDCALL(2, 1); }
        if (strcmp(fn, "SetLastError") == 0)   { SetLastError(ARG(0)); RET_STDCALL(1, 0); }
        if (strcmp(fn, "SetStdHandle") == 0)   { RET_STDCALL(2, 1); }
        if (strcmp(fn, "FlushFileBuffers") == 0) { RET_STDCALL(1, 1); }
        if (strcmp(fn, "DeleteCriticalSection") == 0) { RET_STDCALL(1, 0); }
        if (strcmp(fn, "GetCurrentProcess") == 0) { RET_STDCALL(0, 0xFFFFFFFFu); }
        if (strcmp(fn, "GetCurrentThread") == 0)  { RET_STDCALL(0, 0xFFFFFFFEu); }
        if (strcmp(fn, "TerminateProcess") == 0)  { ExitProcess(ARG(1)); }
        if (strcmp(fn, "FatalAppExitA") == 0)     { ExitProcess(1); }
        if (strcmp(fn, "DebugBreak") == 0)        { RET_STDCALL(0, 0); }
        if (strcmp(fn, "OutputDebugStringA") == 0){ RET_STDCALL(1, 0); }
        if (strcmp(fn, "SetUnhandledExceptionFilter") == 0) { RET_STDCALL(1, 0); }
        if (strcmp(fn, "GetTickCount") == 0)      { RET_STDCALL(0, GetTickCount()); }
        if (strcmp(fn, "Sleep") == 0)             { Sleep(ARG(0)); RET_STDCALL(1, 0); }
        if (strcmp(fn, "GetSystemTime") == 0) {
            SYSTEMTIME st; GetSystemTime(&st);
            if (ARG(0)) memcpy(g_mem + ARG(0), &st, sizeof(SYSTEMTIME));
            RET_STDCALL(1, 0);
        }
        if (strcmp(fn, "HeapCreate") == 0)   { RET_STDCALL(3, 0x33000001u); }
        if (strcmp(fn, "HeapDestroy") == 0)  { RET_STDCALL(1, 1); }
        if (strcmp(fn, "HeapValidate") == 0) { RET_STDCALL(3, 1); }
        if (strcmp(fn, "HeapAlloc") == 0) {
            uint32_t flags = ARG(1), sz = ARG(2);
            RET_STDCALL(3, guest_alloc(sz, (flags & HEAP_ZERO_MEMORY) != 0));
        }
        if (strcmp(fn, "HeapReAlloc") == 0) {
            uint32_t flags = ARG(1), ptr = ARG(2), sz = ARG(3);
            RET_STDCALL(4, guest_realloc(ptr, sz, (flags & HEAP_ZERO_MEMORY) != 0));
        }
        if (strcmp(fn, "HeapFree") == 0) {
            guest_free(ARG(2));
            RET_STDCALL(3, 1);
        }
        if (strcmp(fn, "HeapSize") == 0) {
            RET_STDCALL(3, guest_size(ARG(2)));
        }
        if (strcmp(fn, "GlobalReAlloc") == 0) {
            RET_STDCALL(3, guest_realloc(ARG(0), ARG(1), (ARG(2) & GMEM_ZEROINIT) != 0));
        }
        if (strcmp(fn, "TlsAlloc") == 0) {
            for (uint32_t i = 0; i < 64; i++) {
                if (!g_tls_used[i]) { g_tls_used[i] = true; g_tls_slots[i] = 0; RET_STDCALL(0, i); }
            }
            RET_STDCALL(0, 0xFFFFFFFFu);
        }
        if (strcmp(fn, "TlsFree") == 0) {
            uint32_t i = ARG(0); if (i < 64) g_tls_used[i] = false;
            RET_STDCALL(1, 1);
        }
        if (strcmp(fn, "TlsGetValue") == 0) {
            uint32_t i = ARG(0);
            RET_STDCALL(1, (i < 64) ? g_tls_slots[i] : 0);
        }
        if (strcmp(fn, "TlsSetValue") == 0) {
            uint32_t i = ARG(0), v = ARG(1);
            if (i < 64) { g_tls_slots[i] = v; RET_STDCALL(2, 1); }
            RET_STDCALL(2, 0);
        }
        if (strcmp(fn, "InterlockedIncrement") == 0) {
            uint32_t p = ARG(0); uint32_t v = MEM32(p) + 1; W_MEM32(p, v); RET_STDCALL(1, v);
        }
        if (strcmp(fn, "InterlockedDecrement") == 0) {
            uint32_t p = ARG(0); uint32_t v = MEM32(p) - 1; W_MEM32(p, v); RET_STDCALL(1, v);
        }
        if (strcmp(fn, "InterlockedExchange") == 0) {
            uint32_t p = ARG(0), nv = ARG(1); uint32_t ov = MEM32(p); W_MEM32(p, nv); RET_STDCALL(2, ov);
        }
        if (strcmp(fn, "IsBadReadPtr") == 0 || strcmp(fn, "IsBadWritePtr") == 0) {
            uint32_t p = ARG(0), sz = ARG(1);
            RET_STDCALL(2, (p == 0 || p + sz >= GUEST_MEM_SIZE) ? 1 : 0);
        }
        if (strcmp(fn, "IsBadCodePtr") == 0) {
            uint32_t p = ARG(0);
            RET_STDCALL(1, (p == 0 || p >= GUEST_MEM_SIZE) ? 1 : 0);
        }
        if (strcmp(fn, "lstrlenA") == 0) {
            const char* s = STR(ARG(0));
            RET_STDCALL(1, s ? (uint32_t)strlen(s) : 0);
        }
        if (strcmp(fn, "GetACP") == 0)   { RET_STDCALL(0, GetACP()); }
        if (strcmp(fn, "GetOEMCP") == 0) { RET_STDCALL(0, GetOEMCP()); }
        if (strcmp(fn, "GetCPInfo") == 0) {
            CPINFO cpi;
            BOOL ok = GetCPInfo(ARG(0), &cpi);
            if (ok && ARG(1)) memcpy(g_mem + ARG(1), &cpi, sizeof(CPINFO));
            RET_STDCALL(2, ok);
        }
        if (strcmp(fn, "IsValidCodePage") == 0) { RET_STDCALL(1, IsValidCodePage(ARG(0))); }
        if (strcmp(fn, "IsValidLocale") == 0)   { RET_STDCALL(2, IsValidLocale(ARG(0), ARG(1))); }
        if (strcmp(fn, "GetUserDefaultLCID") == 0) { RET_STDCALL(0, GetUserDefaultLCID()); }
        if (strcmp(fn, "MultiByteToWideChar") == 0) {
            int r = MultiByteToWideChar(ARG(0), ARG(1), STR(ARG(2)), (int)ARG(3),
                                        ARG(4) ? (LPWSTR)(g_mem + ARG(4)) : NULL, (int)ARG(5));
            RET_STDCALL(6, (uint32_t)r);
        }
        if (strcmp(fn, "WideCharToMultiByte") == 0) {
            BOOL used_def = FALSE;
            int r = WideCharToMultiByte(ARG(0), ARG(1), ARG(2) ? (LPCWSTR)(g_mem + ARG(2)) : NULL, (int)ARG(3),
                                        ARG(4) ? (LPSTR)(g_mem + ARG(4)) : NULL, (int)ARG(5),
                                        STR(ARG(6)), ARG(7) ? &used_def : NULL);
            if (ARG(7)) W_MEM32(ARG(7), (uint32_t)used_def);
            RET_STDCALL(8, (uint32_t)r);
        }
        if (strcmp(fn, "GetStringTypeA") == 0) {
            BOOL ok = GetStringTypeA(ARG(0), ARG(1), STR(ARG(2)), (int)ARG(3), (LPWORD)(g_mem + ARG(4)));
            RET_STDCALL(5, ok);
        }
        if (strcmp(fn, "GetStringTypeW") == 0) {
            BOOL ok = GetStringTypeW(ARG(0), (LPCWSTR)(g_mem + ARG(1)), (int)ARG(2), (LPWORD)(g_mem + ARG(3)));
            RET_STDCALL(4, ok);
        }
        if (strcmp(fn, "LCMapStringA") == 0) {
            int r = LCMapStringA(ARG(0), ARG(1), STR(ARG(2)), (int)ARG(3),
                                 ARG(4) ? (LPSTR)(g_mem + ARG(4)) : NULL, (int)ARG(5));
            RET_STDCALL(6, (uint32_t)r);
        }
        if (strcmp(fn, "LCMapStringW") == 0) {
            int r = LCMapStringW(ARG(0), ARG(1), (LPCWSTR)(g_mem + ARG(2)), (int)ARG(3),
                                 ARG(4) ? (LPWSTR)(g_mem + ARG(4)) : NULL, (int)ARG(5));
            RET_STDCALL(6, (uint32_t)r);
        }
        if (strcmp(fn, "CompareStringA") == 0) {
            int r = CompareStringA(ARG(0), ARG(1), STR(ARG(2)), (int)ARG(3), STR(ARG(4)), (int)ARG(5));
            RET_STDCALL(6, (uint32_t)r);
        }
        if (strcmp(fn, "CompareStringW") == 0) {
            int r = CompareStringW(ARG(0), ARG(1), (LPCWSTR)(g_mem + ARG(2)), (int)ARG(3),
                                   (LPCWSTR)(g_mem + ARG(4)), (int)ARG(5));
            RET_STDCALL(6, (uint32_t)r);
        }
        if (strcmp(fn, "GetLocaleInfoA") == 0) {
            int r = GetLocaleInfoA(ARG(0), ARG(1), ARG(2) ? (LPSTR)(g_mem + ARG(2)) : NULL, (int)ARG(3));
            RET_STDCALL(4, (uint32_t)r);
        }
        if (strcmp(fn, "GetLocaleInfoW") == 0) {
            int r = GetLocaleInfoW(ARG(0), ARG(1), ARG(2) ? (LPWSTR)(g_mem + ARG(2)) : NULL, (int)ARG(3));
            RET_STDCALL(4, (uint32_t)r);
        }
    }

    /* ==================== USER32.DLL ==================== */
    if (strcmp(dll, "user32.dll") == 0) {
        if (strcmp(fn, "RegisterClassA") == 0) {
            uint32_t wc_va = ARG(0);
            uint32_t wndproc_va = MEM32(wc_va + 4);
            const char* cname = STR(MEM32(wc_va + 36));
            display_register_guest_wndproc(cname, wndproc_va);
            WNDCLASSA wc;
            memset(&wc, 0, sizeof(wc));
            wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
            wc.lpfnWndProc = HostWndProc;
            wc.hInstance = GetModuleHandleA(NULL);
            wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
            wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
            wc.lpszClassName = cname;
            ATOM a = RegisterClassA(&wc);
            RET_STDCALL(1, a);
        }
        if (strcmp(fn, "RegisterClassExA") == 0) {
            uint32_t wc_va = ARG(0);
            uint32_t wndproc_va = MEM32(wc_va + 8);
            const char* cname = STR(MEM32(wc_va + 40));
            display_register_guest_wndproc(cname, wndproc_va);
            WNDCLASSEXA wc;
            memset(&wc, 0, sizeof(wc));
            wc.cbSize = sizeof(wc);
            wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
            wc.lpfnWndProc = HostWndProc;
            wc.hInstance = GetModuleHandleA(NULL);
            wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
            wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
            wc.lpszClassName = cname;
            ATOM a = RegisterClassExA(&wc);
            RET_STDCALL(1, a);
        }
        if (strcmp(fn, "CreateWindowExA") == 0) {
            const char* cname = STR(ARG(1));
            const char* title = STR(ARG(2));
            DWORD style = ARG(3);
            int w = (int)ARG(6), h = (int)ARG(7);
            HMENU hm = guest_to_hmenu(ARG(9));
            HWND hw = display_create_main_window(cname, title, style, w, h, hm);
            RET_STDCALL(12, host_hwnd_to_guest(hw));
        }
        if (strcmp(fn, "DefWindowProcA") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            LRESULT r = hw ? DefWindowProcA(hw, ARG(1), (WPARAM)ARG(2), (LPARAM)ARG(3)) : 0;
            RET_STDCALL(4, (uint32_t)r);
        }
        if (strcmp(fn, "DestroyWindow") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(1, hw ? DestroyWindow(hw) : 1);
        }
        if (strcmp(fn, "ShowWindow") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(2, hw ? ShowWindow(hw, (int)ARG(1)) : 1);
        }
        if (strcmp(fn, "UpdateWindow") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(1, hw ? UpdateWindow(hw) : 1);
        }
        if (strcmp(fn, "MoveWindow") == 0) {
            /* Keep our modern scaled window size instead of shrinking back to 640x480 */
            RET_STDCALL(6, 1);
        }
        if (strcmp(fn, "SetWindowTextA") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(2, hw ? SetWindowTextA(hw, STR(ARG(1))) : 1);
        }
        if (strcmp(fn, "SetFocus") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(1, host_hwnd_to_guest(hw ? SetFocus(hw) : NULL));
        }
        if (strcmp(fn, "SetActiveWindow") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(1, host_hwnd_to_guest(hw ? SetActiveWindow(hw) : NULL));
        }
        if (strcmp(fn, "EnableWindow") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(2, hw ? EnableWindow(hw, (BOOL)ARG(1)) : 0);
        }
        if (strcmp(fn, "IsIconic") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(1, hw ? IsIconic(hw) : 0);
        }
        if (strcmp(fn, "GetClientRect") == 0) {
            uint32_t rc_va = ARG(1);
            if (rc_va) {
                W_MEM32(rc_va + 0, 0); W_MEM32(rc_va + 4, 0);
                W_MEM32(rc_va + 8, GAME_W); W_MEM32(rc_va + 12, GAME_H);
            }
            RET_STDCALL(2, 1);
        }
        if (strcmp(fn, "GetWindowRect") == 0) {
            uint32_t rc_va = ARG(1);
            if (rc_va) {
                W_MEM32(rc_va + 0, 0); W_MEM32(rc_va + 4, 0);
                W_MEM32(rc_va + 8, GAME_W); W_MEM32(rc_va + 12, GAME_H);
            }
            RET_STDCALL(2, 1);
        }
        if (strcmp(fn, "AdjustWindowRect") == 0) {
            RET_STDCALL(3, 1);
        }
        if (strcmp(fn, "SetRect") == 0) {
            uint32_t rc_va = ARG(0);
            if (rc_va) {
                W_MEM32(rc_va + 0, ARG(1)); W_MEM32(rc_va + 4, ARG(2));
                W_MEM32(rc_va + 8, ARG(3)); W_MEM32(rc_va + 12, ARG(4));
            }
            RET_STDCALL(5, 1);
        }
        if (strcmp(fn, "GetSystemMetrics") == 0) {
            int sm = (int)ARG(0);
            if (sm == SM_CXSCREEN) RET_STDCALL(1, 1024);
            if (sm == SM_CYSCREEN) RET_STDCALL(1, 768);
            RET_STDCALL(1, GetSystemMetrics(sm));
        }

        /* Message pump with coalesced frame flush & zero-latency input wait */
        if (strcmp(fn, "PeekMessageA") == 0) {
            static int empty_polls = 0;
            uint32_t msg_va = ARG(0);
            HWND hw = host_guest_to_hwnd(ARG(1));
            UINT fmin = ARG(2), fmax = ARG(3), rflags = ARG(4);
            bool is_filtered = (fmin != 0 || fmax != 0);
            if (!is_filtered) {
                display_flush_if_dirty();
                if (g_smoke_poll) g_smoke_poll();
            }
            MSG m;
            BOOL has = PeekMessageA(&m, hw, fmin, fmax, rflags);
            if (has && msg_va) {
                empty_polls = 0;
                LPARAM lp = m.lParam;
                /* Filtered mouse peeks (e.g. DMAWIN MainWndProc draining WM_MOUSEMOVE directly
                   without DispatchMessageA) need window->game coordinate remapping here. */
                if (is_filtered && m.message >= WM_MOUSEFIRST && m.message <= WM_MOUSELAST) {
                    int gx, gy;
                    display_win_to_game((int)(short)LOWORD(lp), (int)(short)HIWORD(lp), &gx, &gy);
                    lp = MAKELPARAM(gx, gy);
                }
                W_MEM32(msg_va + 0,  host_hwnd_to_guest(m.hwnd));
                W_MEM32(msg_va + 4,  m.message);
                W_MEM32(msg_va + 8,  (uint32_t)m.wParam);
                W_MEM32(msg_va + 12, (uint32_t)lp);
                W_MEM32(msg_va + 16, m.time);
                W_MEM32(msg_va + 20, (uint32_t)m.pt.x);
                W_MEM32(msg_va + 24, (uint32_t)m.pt.y);
            } else if (!has && !is_filtered) {
                if (++empty_polls >= 4) {
                    /* Wakes in 0ms the instant mouse/key/paint input arrives, while keeping idle CPU near 0% */
                    MsgWaitForMultipleObjects(0, NULL, FALSE, 2, QS_ALLINPUT);
                }
            }
            RET_STDCALL(5, has);
        }
        if (strcmp(fn, "TranslateMessage") == 0) {
            uint32_t msg_va = ARG(0);
            MSG m = {0};
            m.hwnd = host_guest_to_hwnd(MEM32(msg_va + 0));
            m.message = MEM32(msg_va + 4);
            m.wParam = (WPARAM)MEM32(msg_va + 8);
            m.lParam = (LPARAM)MEM32(msg_va + 12);
            RET_STDCALL(1, TranslateMessage(&m));
        }
        if (strcmp(fn, "DispatchMessageA") == 0) {
            uint32_t msg_va = ARG(0);
            MSG m = {0};
            m.hwnd = host_guest_to_hwnd(MEM32(msg_va + 0));
            m.message = MEM32(msg_va + 4);
            m.wParam = (WPARAM)MEM32(msg_va + 8);
            m.lParam = (LPARAM)MEM32(msg_va + 12);
            RET_STDCALL(1, (uint32_t)DispatchMessageA(&m));
        }
        if (strcmp(fn, "PostQuitMessage") == 0) {
            PostQuitMessage((int)ARG(0));
            RET_STDCALL(1, 0);
        }

        /* Menus */
        if (strcmp(fn, "CreateMenu") == 0)      { RET_STDCALL(0, hmenu_to_guest(CreateMenu())); }
        if (strcmp(fn, "CreatePopupMenu") == 0) { RET_STDCALL(0, hmenu_to_guest(CreatePopupMenu())); }
        if (strcmp(fn, "DestroyMenu") == 0)     { HMENU hm = guest_to_hmenu(ARG(0)); RET_STDCALL(1, hm ? DestroyMenu(hm) : 1); }
        if (strcmp(fn, "AppendMenuA") == 0) {
            HMENU hm = guest_to_hmenu(ARG(0));
            UINT flags = ARG(1);
            UINT_PTR id = (flags & MF_POPUP) ? (UINT_PTR)guest_to_hmenu(ARG(2)) : (UINT_PTR)ARG(2);
            LPCSTR item = (flags & (MF_BITMAP | MF_OWNERDRAW)) ? NULL : STR(ARG(3));
            RET_STDCALL(4, hm ? AppendMenuA(hm, flags, id, item) : 0);
        }
        if (strcmp(fn, "SetMenu") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            HMENU hm = guest_to_hmenu(ARG(1));
            display_attach_menu(hw, hm);
            RET_STDCALL(2, 1);
        }
        if (strcmp(fn, "GetMenu") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(1, hmenu_to_guest(hw ? GetMenu(hw) : NULL));
        }
        if (strcmp(fn, "GetSystemMenu") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(2, hmenu_to_guest(hw ? GetSystemMenu(hw, (BOOL)ARG(1)) : NULL));
        }
        if (strcmp(fn, "DrawMenuBar") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(1, hw ? DrawMenuBar(hw) : 1);
        }
        if (strcmp(fn, "CheckMenuItem") == 0) {
            HMENU hm = guest_to_hmenu(ARG(0));
            RET_STDCALL(3, hm ? CheckMenuItem(hm, ARG(1), ARG(2)) : 0xFFFFFFFFu);
        }
        if (strcmp(fn, "EnableMenuItem") == 0) {
            HMENU hm = guest_to_hmenu(ARG(0));
            RET_STDCALL(3, hm ? EnableMenuItem(hm, ARG(1), ARG(2)) : 0xFFFFFFFFu);
        }

        /* Mouse & Keyboard */
        if (strcmp(fn, "GetCursorPos") == 0) {
            uint32_t pt_va = ARG(0);
            POINT pt = {0, 0};
            GetCursorPos(&pt);
            HWND hw = display_get_main_hwnd();
            if (hw) {
                ScreenToClient(hw, &pt);
                int gx, gy;
                display_win_to_game(pt.x, pt.y, &gx, &gy);
                pt.x = gx; pt.y = gy;
            }
            if (pt_va) { W_MEM32(pt_va + 0, (uint32_t)pt.x); W_MEM32(pt_va + 4, (uint32_t)pt.y); }
            RET_STDCALL(1, 1);
        }
        if (strcmp(fn, "SetCursorPos") == 0) {
            HWND hw = display_get_main_hwnd();
            if (hw) {
                int wx, wy;
                display_game_to_win((int)ARG(0), (int)ARG(1), &wx, &wy);
                POINT pt = { wx, wy };
                ClientToScreen(hw, &pt);
                SetCursorPos(pt.x, pt.y);
            }
            RET_STDCALL(2, 1);
        }
        if (strcmp(fn, "ScreenToClient") == 0) {
            /* Coordinates returned by GetCursorPos are already in 640x480 game client space! */
            RET_STDCALL(2, 1);
        }
        if (strcmp(fn, "ClientToScreen") == 0) {
            RET_STDCALL(2, 1);
        }
        if (strcmp(fn, "GetKeyState") == 0)      { RET_STDCALL(1, (uint32_t)(uint16_t)GetKeyState((int)ARG(0))); }
        if (strcmp(fn, "GetAsyncKeyState") == 0) { RET_STDCALL(1, (uint32_t)(uint16_t)GetAsyncKeyState((int)ARG(0))); }
        if (strcmp(fn, "GetDoubleClickTime") == 0) { RET_STDCALL(0, GetDoubleClickTime()); }
        if (strcmp(fn, "ShowCursor") == 0)       { RET_STDCALL(1, (uint32_t)ShowCursor((BOOL)ARG(0))); }
        if (strcmp(fn, "LoadCursorA") == 0) {
            uint32_t id = ARG(1);
            HCURSOR c = LoadCursorA(NULL, (id < 0x10000u) ? MAKEINTRESOURCEA(id) : IDC_ARROW);
            RET_STDCALL(2, hcursor_to_guest(c));
        }
        if (strcmp(fn, "SetCursor") == 0) {
            HCURSOR c = guest_to_hcursor(ARG(0));
            RET_STDCALL(1, hcursor_to_guest(SetCursor(c)));
        }
        if (strcmp(fn, "DestroyCursor") == 0) { RET_STDCALL(1, 1); }
        if (strcmp(fn, "LoadIconA") == 0) {
            HICON ic = LoadIconA(NULL, IDI_APPLICATION);
            RET_STDCALL(2, hicon_to_guest(ic));
        }

        /* Painting & DCs */
        if (strcmp(fn, "GetDC") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            HDC hdc = GetDC(hw);
            RET_STDCALL(1, hdc_to_guest(hdc));
        }
        if (strcmp(fn, "ReleaseDC") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            uint32_t ghdc = ARG(1);
            HDC hdc = guest_to_hdc(ghdc);
            int r = hdc ? ReleaseDC(hw, hdc) : 1;
            free_guest_hdc(ghdc);
            RET_STDCALL(2, r);
        }
        if (strcmp(fn, "BeginPaint") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            uint32_t ps_va = ARG(1);
            PAINTSTRUCT ps;
            HDC hdc = hw ? BeginPaint(hw, &ps) : NULL;
            uint32_t ghdc = hdc_to_guest(hdc);
            if (ps_va) {
                memset(g_mem + ps_va, 0, 64);
                W_MEM32(ps_va + 0, ghdc);
                W_MEM32(ps_va + 8, 0); W_MEM32(ps_va + 12, 0);
                W_MEM32(ps_va + 16, GAME_W); W_MEM32(ps_va + 20, GAME_H);
            }
            RET_STDCALL(2, ghdc);
        }
        if (strcmp(fn, "EndPaint") == 0) {
            uint32_t ps_va = ARG(1);
            if (ps_va) free_guest_hdc(MEM32(ps_va + 0));
            RET_STDCALL(2, 1);
        }
        if (strcmp(fn, "FillRect") == 0) { RET_STDCALL(3, 1); }

        /* Dialogs & MessageBox */
        if (strcmp(fn, "MessageBoxA") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            int r = MessageBoxA(hw, STR(ARG(1)), STR(ARG(2)), ARG(3));
            RET_STDCALL(4, r);
        }
        if (strcmp(fn, "MessageBeep") == 0) { RET_STDCALL(1, MessageBeep(ARG(0))); }
        if (strcmp(fn, "DialogBoxIndirectParamA") == 0) {
            uint32_t tmpl_va = ARG(1);
            HWND parent = host_guest_to_hwnd(ARG(2));
            uint32_t prev_dp = g_active_dlgproc_va;
            g_active_dlgproc_va = ARG(3);
            INT_PTR r = DialogBoxIndirectParamA(GetModuleHandleA(NULL), (LPCDLGTEMPLATEA)(g_mem + tmpl_va),
                                                parent, HostDlgProc, (LPARAM)ARG(4));
            g_active_dlgproc_va = prev_dp;
            RET_STDCALL(5, (uint32_t)r);
        }
        if (strcmp(fn, "CreateDialogParamA") == 0) { RET_STDCALL(5, 0); }
        if (strcmp(fn, "IsDialogMessageA") == 0)   { RET_STDCALL(2, 0); }
        if (strcmp(fn, "EndDialog") == 0) {
            HWND hd = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(2, hd ? EndDialog(hd, (INT_PTR)(int32_t)ARG(1)) : 1);
        }
        if (strcmp(fn, "SetDlgItemTextA") == 0) {
            HWND hd = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(3, hd ? SetDlgItemTextA(hd, (int)ARG(1), STR(ARG(2))) : 0);
        }
        if (strcmp(fn, "GetDlgItemTextA") == 0) {
            HWND hd = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(4, hd ? GetDlgItemTextA(hd, (int)ARG(1), (LPSTR)(g_mem + ARG(2)), (int)ARG(3)) : 0);
        }
        if (strcmp(fn, "GetDlgItemInt") == 0) {
            HWND hd = host_guest_to_hwnd(ARG(0));
            BOOL trans = FALSE;
            UINT v = hd ? GetDlgItemInt(hd, (int)ARG(1), &trans, (BOOL)ARG(3)) : 0;
            if (ARG(2)) W_MEM32(ARG(2), (uint32_t)trans);
            RET_STDCALL(4, v);
        }
        if (strcmp(fn, "CheckDlgButton") == 0) {
            HWND hd = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(3, hd ? CheckDlgButton(hd, (int)ARG(1), ARG(2)) : 0);
        }
        if (strcmp(fn, "IsDlgButtonChecked") == 0) {
            HWND hd = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(2, hd ? IsDlgButtonChecked(hd, (int)ARG(1)) : 0);
        }
        if (strcmp(fn, "SendDlgItemMessageA") == 0) {
            HWND hd = host_guest_to_hwnd(ARG(0));
            LRESULT r = hd ? SendDlgItemMessageA(hd, (int)ARG(1), ARG(2), (WPARAM)ARG(3), (LPARAM)ARG(4)) : 0;
            RET_STDCALL(5, (uint32_t)r);
        }

        /* Clipboard */
        if (strcmp(fn, "OpenClipboard") == 0)  { RET_STDCALL(1, OpenClipboard(host_guest_to_hwnd(ARG(0)))); }
        if (strcmp(fn, "CloseClipboard") == 0) { RET_STDCALL(0, CloseClipboard()); }
        if (strcmp(fn, "EmptyClipboard") == 0) { RET_STDCALL(0, EmptyClipboard()); }
        if (strcmp(fn, "SetClipboardData") == 0) {
            uint32_t fmt = ARG(0), gmem = ARG(1);
            if (fmt == CF_TEXT && gmem) {
                const char* s = STR(gmem);
                size_t len = strlen(s) + 1;
                HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, len);
                if (hg) {
                    memcpy(GlobalLock(hg), s, len);
                    GlobalUnlock(hg);
                    SetClipboardData(CF_TEXT, hg);
                }
            }
            RET_STDCALL(2, gmem);
        }
        if (strcmp(fn, "GetClipboardData") == 0) {
            HANDLE h = GetClipboardData(ARG(0));
            if (h && ARG(0) == CF_TEXT) {
                const char* s = (const char*)GlobalLock(h);
                uint32_t p = s ? guest_strdup(s) : 0;
                if (s) GlobalUnlock(h);
                RET_STDCALL(1, p);
            }
            RET_STDCALL(1, 0);
        }

        /* Misc USER32 */
        if (strcmp(fn, "GetSysColor") == 0)  { RET_STDCALL(1, GetSysColor((int)ARG(0))); }
        if (strcmp(fn, "SetSysColors") == 0) { RET_STDCALL(3, 1); }
        if (strcmp(fn, "EnumWindows") == 0)  { RET_STDCALL(2, 1); }
        if (strcmp(fn, "EnumThreadWindows") == 0) { RET_STDCALL(3, 1); }
        if (strcmp(fn, "GetClassNameA") == 0) {
            HWND hw = host_guest_to_hwnd(ARG(0));
            RET_STDCALL(3, hw ? GetClassNameA(hw, (LPSTR)(g_mem + ARG(1)), (int)ARG(2)) : 0);
        }
        if (strcmp(fn, "wsprintfA") == 0) {
            /* wsprintfA is cdecl (caller cleans stack!) */
            int r = guest_wsprintfA((char*)(g_mem + ARG(0)), STR(ARG(1)), ctx);
            RET_STDCALL(0, (uint32_t)r);
        }
        if (strcmp(fn, "WinHelpA") == 0) {
            MessageBoxA(display_get_main_hwnd(),
                        "Smart Games Puzzle Challenge 2 - Modern PC Recomp\n\n"
                        "Display Shortcuts:\n"
                        "  Alt+Enter / F11 : Toggle Fullscreen\n"
                        "  F12             : Save Screenshot\n"
                        "  Display Menu    : 1x / 2x / 3x Scale, Crisp vs Smooth",
                        "Smart Games Help", MB_OK | MB_ICONINFORMATION);
            RET_STDCALL(4, 1);
        }
    }

    /* ==================== GDI32.DLL ==================== */
    if (strcmp(dll, "gdi32.dll") == 0) {
        if (strcmp(fn, "CreateCompatibleDC") == 0) {
            RET_STDCALL(1, display_create_mem_dc());
        }
        if (strcmp(fn, "DeleteDC") == 0) {
            display_delete_dc(ARG(0));
            RET_STDCALL(1, 1);
        }
        if (strcmp(fn, "SelectObject") == 0) {
            if (display_is_mem_dc(ARG(0))) {
                RET_STDCALL(2, display_select_object(ARG(0), ARG(1)));
            }
            RET_STDCALL(2, 0);
        }
        if (strcmp(fn, "DeleteObject") == 0) {
            display_delete_object(ARG(0));
            RET_STDCALL(1, 1);
        }
        if (strcmp(fn, "BitBlt") == 0) {
            bool ok = display_bitblt(ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4),
                                     ARG(5), (int)ARG(6), (int)ARG(7));
            RET_STDCALL(9, ok ? 1 : 0);
        }
        if (strcmp(fn, "StretchBlt") == 0) {
            bool ok = display_bitblt(ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4),
                                     ARG(5), (int)ARG(6), (int)ARG(7));
            RET_STDCALL(11, ok ? 1 : 0);
        }
        if (strcmp(fn, "StretchDIBits") == 0) {
            bool ok = display_stretch_dibits(ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4),
                                             (int)ARG(5), (int)ARG(6), (int)ARG(7), (int)ARG(8),
                                             ARG(9), ARG(10));
            RET_STDCALL(13, ok ? (int)ARG(8) : 0);
        }
        if (strcmp(fn, "GetDeviceCaps") == 0) {
            int cap = (int)ARG(1);
            switch (cap) {
                case BITSPIXEL:   RET_STDCALL(2, 32);
                case PLANES:      RET_STDCALL(2, 1);
                case NUMCOLORS:   RET_STDCALL(2, -1);
                case RASTERCAPS:  RET_STDCALL(2, 0); /* Non-palettized modern truecolor desktop */
                case NUMRESERVED: RET_STDCALL(2, 0);
                case SIZEPALETTE: RET_STDCALL(2, 0);
                case HORZRES:     RET_STDCALL(2, 1024);
                case VERTRES:     RET_STDCALL(2, 768);
                default:          RET_STDCALL(2, 0);
            }
        }
        if (strcmp(fn, "CreatePalette") == 0) {
            uint32_t lp_va = ARG(0);
            if (lp_va) {
                uint16_t n = MEM16(lp_va + 2);
                for (uint16_t i = 0; i < n && i < 256; i++) {
                    uint8_t r = MEM8(lp_va + 4 + i * 4 + 0);
                    uint8_t g = MEM8(lp_va + 4 + i * 4 + 1);
                    uint8_t b = MEM8(lp_va + 4 + i * 4 + 2);
                    display_set_palette_entry(i, r, g, b);
                }
            }
            RET_STDCALL(1, hpal_to_guest((HPALETTE)(uintptr_t)0x1234));
        }
        if (strcmp(fn, "SelectPalette") == 0)  { RET_STDCALL(3, ARG(1)); }
        if (strcmp(fn, "RealizePalette") == 0) { display_refresh_palette(); RET_STDCALL(1, 256); }
        if (strcmp(fn, "UnrealizeObject") == 0){ RET_STDCALL(1, 1); }
        if (strcmp(fn, "GetSystemPaletteUse") == 0) { RET_STDCALL(1, SYSPAL_STATIC); }
        if (strcmp(fn, "SetSystemPaletteUse") == 0) { RET_STDCALL(2, SYSPAL_STATIC); }
        if (strcmp(fn, "GetSystemPaletteEntries") == 0) {
            uint32_t start = ARG(1), cnt = ARG(2), dst = ARG(3);
            if (dst) memset(g_mem + dst, 0, cnt * 4);
            (void)start;
            RET_STDCALL(4, cnt);
        }
        if (strcmp(fn, "GetStockObject") == 0) { RET_STDCALL(1, 0x55000000u | (ARG(0) & 0xFFu)); }
        if (strcmp(fn, "GdiFlush") == 0)       { RET_STDCALL(0, 1); }
        if (strcmp(fn, "CreateDIBitmap") == 0) { RET_STDCALL(6, 0); }
        if (strcmp(fn, "CreateDCA") == 0)      { RET_STDCALL(4, 0); }
        if (strcmp(fn, "StartDocA") == 0)      { RET_STDCALL(2, -1); }
        if (strcmp(fn, "EndDoc") == 0)         { RET_STDCALL(1, 0); }
        if (strcmp(fn, "StartPage") == 0)      { RET_STDCALL(1, 0); }
        if (strcmp(fn, "EndPage") == 0)        { RET_STDCALL(1, 0); }
        if (strcmp(fn, "SetAbortProc") == 0)   { RET_STDCALL(2, 0); }
    }

    /* ==================== WINMM.DLL ==================== */
    if (strcmp(dll, "winmm.dll") == 0) {
        if (strcmp(fn, "timeGetTime") == 0)            { RET_STDCALL(0, timeGetTime()); }
        if (strcmp(fn, "timeBeginPeriod") == 0)        { RET_STDCALL(1, timeBeginPeriod(ARG(0))); }
        if (strcmp(fn, "timeEndPeriod") == 0)          { RET_STDCALL(1, timeEndPeriod(ARG(0))); }
        if (strcmp(fn, "waveOutGetNumDevs") == 0)      { RET_STDCALL(0, audio_waveOutGetNumDevs()); }
        if (strcmp(fn, "waveOutOpen") == 0)            { RET_STDCALL(6, audio_waveOutOpen(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5))); }
        if (strcmp(fn, "waveOutClose") == 0)           { RET_STDCALL(1, audio_waveOutClose(ARG(0))); }
        if (strcmp(fn, "waveOutPrepareHeader") == 0)   { RET_STDCALL(3, audio_waveOutPrepareHeader(ARG(0), ARG(1), ARG(2))); }
        if (strcmp(fn, "waveOutUnprepareHeader") == 0) { RET_STDCALL(3, audio_waveOutUnprepareHeader(ARG(0), ARG(1), ARG(2))); }
        if (strcmp(fn, "waveOutWrite") == 0)           { RET_STDCALL(3, audio_waveOutWrite(ARG(0), ARG(1), ARG(2))); }
        if (strcmp(fn, "waveOutReset") == 0)           { RET_STDCALL(1, audio_waveOutReset(ARG(0))); }
        if (strcmp(fn, "waveOutPause") == 0)           { RET_STDCALL(1, audio_waveOutPause(ARG(0))); }
        if (strcmp(fn, "waveOutRestart") == 0)         { RET_STDCALL(1, audio_waveOutRestart(ARG(0))); }
        if (strcmp(fn, "midiOutGetDevCapsA") == 0)     { RET_STDCALL(3, audio_midiOutGetDevCapsA(ARG(0), ARG(1), ARG(2))); }
        if (strcmp(fn, "mciSendCommandA") == 0)        { RET_STDCALL(4, audio_mciSendCommandA(ARG(0), ARG(1), ARG(2), ARG(3))); }
    }

    /* ==================== COMDLG32.DLL ==================== */
    if (strcmp(dll, "comdlg32.dll") == 0) {
        if (strcmp(fn, "CommDlgExtendedError") == 0) { RET_STDCALL(0, CommDlgExtendedError()); }
        if (strcmp(fn, "GetOpenFileNameA") == 0 || strcmp(fn, "GetSaveFileNameA") == 0) {
            uint32_t ofn_va = ARG(0);
            OPENFILENAMEA ofn;
            memset(&ofn, 0, sizeof(ofn));
            ofn.lStructSize = sizeof(ofn);
            ofn.hwndOwner = host_guest_to_hwnd(MEM32(ofn_va + 4));
            uint32_t filt_va = MEM32(ofn_va + 12);
            uint32_t file_va = MEM32(ofn_va + 28);
            uint32_t max_file = MEM32(ofn_va + 32);
            uint32_t title_va = MEM32(ofn_va + 48);
            uint32_t defext_va = MEM32(ofn_va + 60);
            char file_buf[MAX_PATH] = {0};
            if (file_va) strncpy(file_buf, STR(file_va), MAX_PATH - 1);
            ofn.lpstrFilter = filt_va ? (LPCSTR)(g_mem + filt_va) : NULL;
            ofn.lpstrFile = file_buf;
            ofn.nMaxFile = MAX_PATH;
            ofn.lpstrInitialDir = g_user_dir;
            ofn.lpstrTitle = title_va ? STR(title_va) : NULL;
            ofn.lpstrDefExt = defext_va ? STR(defext_va) : NULL;
            ofn.Flags = MEM32(ofn_va + 52) & ~(OFN_ENABLEHOOK | OFN_ENABLETEMPLATE | OFN_ENABLETEMPLATEHANDLE);
            BOOL ok = (strcmp(fn, "GetOpenFileNameA") == 0) ? GetOpenFileNameA(&ofn) : GetSaveFileNameA(&ofn);
            if (ok && file_va && max_file) {
                strncpy((char*)(g_mem + file_va), file_buf, max_file - 1);
                g_mem[file_va + max_file - 1] = '\0';
            }
            RET_STDCALL(1, ok);
        }
    }

    fprintf(stderr, "FATAL: Unhandled Win32 thunk %s!%s (0x%08X)\n", dll, fn, thunk_va);
    fflush(stderr);
    ExitProcess(5);
}
