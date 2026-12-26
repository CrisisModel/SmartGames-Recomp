#include "audio.h"
#include "cpu.h"
#include <mmsystem.h>
#include <stdio.h>
#include <string.h>

extern HWND     host_guest_to_hwnd(uint32_t g);
extern uint32_t host_hwnd_to_guest(HWND h);
extern void     host_resolve_path(const char* guest_path, char* out_path, size_t out_sz, bool for_write);

static bool g_audio_muted = false;
static bool g_audio_debug = false;

void audio_set_muted(bool muted) {
    g_audio_muted = muted;
}

void audio_set_debug(bool dbg) {
    g_audio_debug = dbg;
}

/*
 * Paced waveOut submission bridge for DMAWIN.DLL's BenSound 4-channel mixer.
 *
 * BenSound pre-queues 45 WAVEHDRs (1470 bytes = 66ms each, ~3.0s total) of
 * silence (0x80) at startup and then mixes sound effects & music IN-PLACE into
 * already-submitted ring buffer memory ~5512 bytes (~250ms / 3.75 buffers) ahead
 * of the current playback position.
 *
 * On Windows 10/11 WASAPI, waveOutWrite copies buffer data immediately on submit,
 * so submitting all 45 buffers up front would hide in-place mixing!
 * By holding pending buffers in a user-space FIFO and keeping only 2 buffers
 * (~133ms < 250ms lookahead) in-flight on Windows waveOut, BenSound's in-place
 * mixing lands cleanly in queued buffers BEFORE they are handed to waveOutWrite.
 */

#define MAX_WAVEOUT  8
#define MAX_WHDRS    128
#define MAX_INFLIGHT 2

typedef enum WhState {
    WH_FREE = 0,
    WH_PREPARED,
    WH_QUEUED,
    WH_INFLIGHT,
    WH_DONE
} WhState;

typedef struct MappedWHDR {
    WhState  state;
    uint32_t guest_va;
    HWAVEOUT hwo;
    WAVEHDR  native;
} MappedWHDR;

static HWAVEOUT         g_hwo[MAX_WAVEOUT];
static bool             g_hwo_used[MAX_WAVEOUT];
static MappedWHDR       g_whdrs[MAX_WHDRS];

/* FIFO of indices into g_whdrs waiting to be submitted to real waveOutWrite */
static int              g_fifo[MAX_WHDRS];
static int              g_fifo_head = 0;
static int              g_fifo_tail = 0;
static int              g_fifo_count = 0;
static int              g_inflight_count = 0;

static CRITICAL_SECTION g_audio_cs;
static bool             g_audio_cs_init = false;
static HANDLE           g_audio_evt = NULL;
static HANDLE           g_audio_thread = NULL;
static volatile LONG    g_audio_stop = 0;
static bool             g_audio_paused = false;

static uint32_t         g_stat_submitted = 0;
static uint32_t         g_stat_completed = 0;
static uint32_t         g_stat_nonsilent = 0;

static void ensure_cs(void) {
    if (!g_audio_cs_init) {
        InitializeCriticalSection(&g_audio_cs);
        g_audio_cs_init = true;
    }
}

static void fifo_push(int idx) {
    if (g_fifo_count >= MAX_WHDRS) return;
    g_fifo[g_fifo_tail] = idx;
    g_fifo_tail = (g_fifo_tail + 1) % MAX_WHDRS;
    g_fifo_count++;
}

static int fifo_pop(void) {
    if (g_fifo_count <= 0) return -1;
    int idx = g_fifo[g_fifo_head];
    g_fifo_head = (g_fifo_head + 1) % MAX_WHDRS;
    g_fifo_count--;
    return idx;
}

static void submit_one_locked(int idx) {
    MappedWHDR* m = &g_whdrs[idx];
    uint32_t lpData = MEM32(m->guest_va + 0);
    m->native.lpData         = lpData ? (LPSTR)(g_mem + lpData) : NULL;
    m->native.dwBufferLength = MEM32(m->guest_va + 4);
    m->native.dwFlags       &= ~WHDR_DONE;

    if (g_audio_debug && m->native.lpData) {
        bool audible = false;
        const uint8_t* p = (const uint8_t*)m->native.lpData;
        for (DWORD k = 0; k < m->native.dwBufferLength; k++) {
            if (p[k] < 0x7C || p[k] > 0x84) { audible = true; break; }
        }
        if (audible) g_stat_nonsilent++;
    }

    MMRESULT mr = waveOutWrite(m->hwo, &m->native, sizeof(WAVEHDR));
    if (mr == MMSYSERR_NOERROR) {
        m->state = WH_INFLIGHT;
        g_inflight_count++;
        g_stat_submitted++;
    } else {
        m->state = WH_DONE;
        W_MEM32(m->guest_va + 16, WHDR_PREPARED | WHDR_DONE);
    }
}

static void pump_queue_locked(void) {
    /* 1. Harvest completed inflight buffers and sync WHDR_DONE to guest memory */
    for (int i = 0; i < MAX_WHDRS; i++) {
        MappedWHDR* m = &g_whdrs[i];
        if (m->state == WH_INFLIGHT && (m->native.dwFlags & WHDR_DONE)) {
            m->state = WH_DONE;
            if (g_inflight_count > 0) g_inflight_count--;
            g_stat_completed++;
            /* Keep WHDR_PREPARED and set WHDR_DONE in guest WAVEHDR.dwFlags (+16) */
            W_MEM32(m->guest_va + 16, (m->native.dwFlags & (WHDR_PREPARED | WHDR_DONE)));
        }
    }

    /* 2. Submit queued buffers up to MAX_INFLIGHT */
    while (!g_audio_paused && g_inflight_count < MAX_INFLIGHT && g_fifo_count > 0) {
        int idx = fifo_pop();
        if (idx >= 0 && g_whdrs[idx].state == WH_QUEUED) {
            submit_one_locked(idx);
        }
    }
}

static DWORD WINAPI audio_worker_thread(LPVOID param) {
    (void)param;
    while (!InterlockedCompareExchange(&g_audio_stop, 0, 0)) {
        WaitForSingleObject(g_audio_evt, 15);
        EnterCriticalSection(&g_audio_cs);
        pump_queue_locked();
        LeaveCriticalSection(&g_audio_cs);
    }
    return 0;
}

static void start_worker(void) {
    if (!g_audio_evt) {
        g_audio_evt = CreateEventA(NULL, FALSE, FALSE, NULL);
    }
    if (!g_audio_thread) {
        InterlockedExchange(&g_audio_stop, 0);
        g_audio_thread = CreateThread(NULL, 0, audio_worker_thread, NULL, 0, NULL);
        if (g_audio_thread) {
            SetThreadPriority(g_audio_thread, THREAD_PRIORITY_ABOVE_NORMAL);
        }
    }
}

static HWAVEOUT guest_to_hwo(uint32_t g) {
    if ((g & 0xFFFF0000u) != 0x41000000u) return NULL;
    uint32_t idx = g & 0xFFFFu;
    if (idx < MAX_WAVEOUT && g_hwo_used[idx]) return g_hwo[idx];
    return NULL;
}

static uint32_t hwo_to_guest(HWAVEOUT h) {
    for (int i = 0; i < MAX_WAVEOUT; i++) {
        if (g_hwo_used[i] && g_hwo[i] == h) return 0x41000000u | (uint32_t)i;
    }
    return 0;
}

static int find_whdr_locked(uint32_t guest_va, bool create) {
    for (int i = 0; i < MAX_WHDRS; i++) {
        if (g_whdrs[i].state != WH_FREE && g_whdrs[i].guest_va == guest_va) return i;
    }
    if (!create) return -1;
    for (int i = 0; i < MAX_WHDRS; i++) {
        if (g_whdrs[i].state == WH_FREE) {
            memset(&g_whdrs[i], 0, sizeof(MappedWHDR));
            g_whdrs[i].guest_va = guest_va;
            return i;
        }
    }
    return -1;
}

void audio_on_wom_done(WPARAM wParam, LPARAM lParam, uint32_t* out_wp, uint32_t* out_lp) {
    *out_wp = hwo_to_guest((HWAVEOUT)wParam);
    WAVEHDR* wh = (WAVEHDR*)lParam;
    if (wh) {
        uint32_t gva = (uint32_t)wh->dwUser;
        W_MEM32(gva + 16, wh->dwFlags & (WHDR_PREPARED | WHDR_DONE));
        *out_lp = gva;
    } else {
        *out_lp = 0;
    }
}

void audio_get_stats(uint32_t* submitted, uint32_t* completed, uint32_t* nonsilent) {
    if (submitted) *submitted = g_stat_submitted;
    if (completed) *completed = g_stat_completed;
    if (nonsilent) *nonsilent = g_stat_nonsilent;
}

uint32_t audio_waveOutGetNumDevs(void) {
    if (g_audio_muted) return 0;
    return waveOutGetNumDevs();
}

uint32_t audio_waveOutOpen(uint32_t phwo_va, uint32_t dev_id, uint32_t pwfx_va, uint32_t cb, uint32_t inst, uint32_t flags) {
    (void)cb; (void)inst;
    if (g_audio_muted) return MMSYSERR_NODRIVER;
    ensure_cs();
    start_worker();

    WAVEFORMATEX wfx;
    memset(&wfx, 0, sizeof(wfx));
    wfx.wFormatTag      = MEM16(pwfx_va + 0);
    wfx.nChannels       = MEM16(pwfx_va + 2);
    wfx.nSamplesPerSec  = MEM32(pwfx_va + 4);
    wfx.nAvgBytesPerSec = MEM32(pwfx_va + 8);
    wfx.nBlockAlign     = MEM16(pwfx_va + 12);
    wfx.wBitsPerSample  = MEM16(pwfx_va + 14);
    wfx.cbSize          = 0;

    DWORD native_flags = (flags & ~CALLBACK_TYPEMASK) | CALLBACK_EVENT;
    HWAVEOUT hwo = NULL;
    MMRESULT mr = waveOutOpen(phwo_va ? &hwo : NULL, dev_id, &wfx, (DWORD_PTR)g_audio_evt, 0, native_flags);
    if (g_audio_debug) {
        fprintf(stdout, "[AUDIO] waveOutOpen(rate=%lu, ch=%u, bits=%u) -> mr=%u\n",
                (unsigned long)wfx.nSamplesPerSec, wfx.nChannels, wfx.wBitsPerSample, (unsigned)mr);
        fflush(stdout);
    }
    if (mr == MMSYSERR_NOERROR && phwo_va) {
        EnterCriticalSection(&g_audio_cs);
        for (int i = 0; i < MAX_WAVEOUT; i++) {
            if (!g_hwo_used[i]) {
                g_hwo_used[i] = true;
                g_hwo[i] = hwo;
                W_MEM32(phwo_va, 0x41000000u | (uint32_t)i);
                LeaveCriticalSection(&g_audio_cs);
                return MMSYSERR_NOERROR;
            }
        }
        LeaveCriticalSection(&g_audio_cs);
        waveOutClose(hwo);
        return MMSYSERR_NOMEM;
    }
    return (uint32_t)mr;
}

uint32_t audio_waveOutClose(uint32_t hwo_g) {
    HWAVEOUT h = guest_to_hwo(hwo_g);
    if (!h) return MMSYSERR_INVALHANDLE;
    audio_waveOutReset(hwo_g);
    MMRESULT mr = waveOutClose(h);
    uint32_t idx = hwo_g & 0xFFFFu;
    if (mr == MMSYSERR_NOERROR && idx < MAX_WAVEOUT) {
        EnterCriticalSection(&g_audio_cs);
        g_hwo_used[idx] = false;
        g_hwo[idx] = NULL;
        LeaveCriticalSection(&g_audio_cs);
    }
    return (uint32_t)mr;
}

uint32_t audio_waveOutPrepareHeader(uint32_t hwo_g, uint32_t pwh_va, uint32_t cbwh) {
    (void)cbwh;
    HWAVEOUT h = guest_to_hwo(hwo_g);
    if (!h) return MMSYSERR_INVALHANDLE;
    ensure_cs();
    EnterCriticalSection(&g_audio_cs);
    int idx = find_whdr_locked(pwh_va, true);
    if (idx < 0) {
        LeaveCriticalSection(&g_audio_cs);
        return MMSYSERR_NOMEM;
    }
    MappedWHDR* m = &g_whdrs[idx];
    m->hwo = h;
    uint32_t lpData = MEM32(pwh_va + 0);
    m->native.lpData          = lpData ? (LPSTR)(g_mem + lpData) : NULL;
    m->native.dwBufferLength  = MEM32(pwh_va + 4);
    m->native.dwBytesRecorded = MEM32(pwh_va + 8);
    m->native.dwUser          = (DWORD_PTR)pwh_va;
    m->native.dwFlags         = 0;
    m->native.dwLoops         = MEM32(pwh_va + 20);

    MMRESULT mr = waveOutPrepareHeader(h, &m->native, sizeof(WAVEHDR));
    if (mr == MMSYSERR_NOERROR) {
        m->state = WH_PREPARED;
        W_MEM32(pwh_va + 16, WHDR_PREPARED);
    }
    LeaveCriticalSection(&g_audio_cs);
    return (uint32_t)mr;
}

uint32_t audio_waveOutUnprepareHeader(uint32_t hwo_g, uint32_t pwh_va, uint32_t cbwh) {
    (void)cbwh;
    HWAVEOUT h = guest_to_hwo(hwo_g);
    if (!h) return MMSYSERR_INVALHANDLE;
    ensure_cs();
    EnterCriticalSection(&g_audio_cs);
    pump_queue_locked();
    int idx = find_whdr_locked(pwh_va, false);
    if (idx < 0) {
        LeaveCriticalSection(&g_audio_cs);
        return MMSYSERR_NOERROR;
    }
    MappedWHDR* m = &g_whdrs[idx];
    MMRESULT mr = waveOutUnprepareHeader(h, &m->native, sizeof(WAVEHDR));
    W_MEM32(pwh_va + 16, 0);
    m->state = WH_FREE;
    LeaveCriticalSection(&g_audio_cs);
    return (uint32_t)mr;
}

uint32_t audio_waveOutWrite(uint32_t hwo_g, uint32_t pwh_va, uint32_t cbwh) {
    (void)cbwh;
    HWAVEOUT h = guest_to_hwo(hwo_g);
    if (!h) return MMSYSERR_INVALHANDLE;
    ensure_cs();
    EnterCriticalSection(&g_audio_cs);
    int idx = find_whdr_locked(pwh_va, false);
    if (idx < 0) {
        LeaveCriticalSection(&g_audio_cs);
        return MMSYSERR_INVALPARAM;
    }
    MappedWHDR* m = &g_whdrs[idx];
    m->hwo = h;
    /* Guest sees buffer as active/in-queue (WHDR_DONE cleared) */
    W_MEM32(pwh_va + 16, WHDR_PREPARED | WHDR_INQUEUE);

    if (!g_audio_paused && g_inflight_count < MAX_INFLIGHT && g_fifo_count == 0) {
        submit_one_locked(idx);
    } else {
        m->state = WH_QUEUED;
        fifo_push(idx);
    }
    pump_queue_locked();
    LeaveCriticalSection(&g_audio_cs);
    return MMSYSERR_NOERROR;
}

uint32_t audio_waveOutReset(uint32_t hwo_g) {
    HWAVEOUT h = guest_to_hwo(hwo_g);
    if (!h) return MMSYSERR_INVALHANDLE;
    ensure_cs();
    EnterCriticalSection(&g_audio_cs);
    /* Drain queued (not yet submitted to Windows) buffers */
    while (g_fifo_count > 0) {
        int idx = fifo_pop();
        if (idx >= 0 && g_whdrs[idx].state == WH_QUEUED) {
            g_whdrs[idx].state = WH_DONE;
            W_MEM32(g_whdrs[idx].guest_va + 16, WHDR_PREPARED | WHDR_DONE);
        }
    }
    LeaveCriticalSection(&g_audio_cs);

    MMRESULT mr = waveOutReset(h);

    EnterCriticalSection(&g_audio_cs);
    for (int i = 0; i < MAX_WHDRS; i++) {
        if (g_whdrs[i].state == WH_INFLIGHT) {
            g_whdrs[i].state = WH_DONE;
            W_MEM32(g_whdrs[i].guest_va + 16, WHDR_PREPARED | WHDR_DONE);
        }
    }
    g_inflight_count = 0;
    LeaveCriticalSection(&g_audio_cs);
    return (uint32_t)mr;
}

uint32_t audio_waveOutPause(uint32_t hwo_g) {
    HWAVEOUT h = guest_to_hwo(hwo_g);
    if (!h) return MMSYSERR_INVALHANDLE;
    ensure_cs();
    EnterCriticalSection(&g_audio_cs);
    g_audio_paused = true;
    LeaveCriticalSection(&g_audio_cs);
    return (uint32_t)waveOutPause(h);
}

uint32_t audio_waveOutRestart(uint32_t hwo_g) {
    HWAVEOUT h = guest_to_hwo(hwo_g);
    if (!h) return MMSYSERR_INVALHANDLE;
    ensure_cs();
    EnterCriticalSection(&g_audio_cs);
    g_audio_paused = false;
    pump_queue_locked();
    LeaveCriticalSection(&g_audio_cs);
    return (uint32_t)waveOutRestart(h);
}

uint32_t audio_midiOutGetDevCapsA(uint32_t dev_id, uint32_t caps_va, uint32_t cbcaps) {
    if (g_audio_muted) return MMSYSERR_NODRIVER;
    MIDIOUTCAPSA caps;
    memset(&caps, 0, sizeof(caps));
    MMRESULT mr = midiOutGetDevCapsA(dev_id, &caps, sizeof(caps));
    if (mr == MMSYSERR_NOERROR && caps_va && cbcaps > 0) {
        uint32_t n = cbcaps < sizeof(caps) ? cbcaps : (uint32_t)sizeof(caps);
        memcpy(g_mem + caps_va, &caps, n);
    }
    return (uint32_t)mr;
}

uint32_t audio_mciSendCommandA(uint32_t dev_id, uint32_t msg, uint32_t flags, uint32_t param_va) {
    if (g_audio_muted) return 0;

    switch (msg) {
        case MCI_OPEN: {
            MCI_OPEN_PARMSA p;
            memset(&p, 0, sizeof(p));
            char elem_buf[MAX_PATH] = {0};
            if (param_va) {
                uint32_t cb_hwnd = MEM32(param_va + 0);
                p.dwCallback = cb_hwnd ? (DWORD_PTR)host_guest_to_hwnd(cb_hwnd) : 0;
                uint32_t dev_type_va = MEM32(param_va + 8);
                uint32_t elem_va     = MEM32(param_va + 12);
                uint32_t alias_va    = MEM32(param_va + 16);
                if (flags & MCI_OPEN_TYPE) {
                    if (flags & MCI_OPEN_TYPE_ID) p.lpstrDeviceType = (LPCSTR)(uintptr_t)dev_type_va;
                    else p.lpstrDeviceType = dev_type_va ? (LPCSTR)(g_mem + dev_type_va) : NULL;
                }
                if ((flags & MCI_OPEN_ELEMENT) && elem_va) {
                    host_resolve_path((const char*)(g_mem + elem_va), elem_buf, sizeof(elem_buf), false);
                    p.lpstrElementName = elem_buf;
                }
                if ((flags & MCI_OPEN_ALIAS) && alias_va) {
                    p.lpstrAlias = (LPCSTR)(g_mem + alias_va);
                }
            }
            MCIERROR err = mciSendCommandA(dev_id, msg, flags, (DWORD_PTR)&p);
            if (err == 0 && param_va) {
                W_MEM32(param_va + 4, (uint32_t)p.wDeviceID);
            }
            return (uint32_t)err;
        }
        case MCI_PLAY: {
            MCI_PLAY_PARMS p;
            memset(&p, 0, sizeof(p));
            if (param_va) {
                uint32_t cb_hwnd = MEM32(param_va + 0);
                p.dwCallback = cb_hwnd ? (DWORD_PTR)host_guest_to_hwnd(cb_hwnd) : 0;
                p.dwFrom = MEM32(param_va + 4);
                p.dwTo   = MEM32(param_va + 8);
            }
            return (uint32_t)mciSendCommandA(dev_id, msg, flags, (DWORD_PTR)&p);
        }
        case MCI_STOP:
        case MCI_PAUSE:
        case MCI_RESUME:
        case MCI_CLOSE: {
            MCI_GENERIC_PARMS p;
            memset(&p, 0, sizeof(p));
            if (param_va) {
                uint32_t cb_hwnd = MEM32(param_va + 0);
                p.dwCallback = cb_hwnd ? (DWORD_PTR)host_guest_to_hwnd(cb_hwnd) : 0;
            }
            return (uint32_t)mciSendCommandA(dev_id, msg, flags, (DWORD_PTR)&p);
        }
        case MCI_SEEK: {
            MCI_SEEK_PARMS p;
            memset(&p, 0, sizeof(p));
            if (param_va) {
                uint32_t cb_hwnd = MEM32(param_va + 0);
                p.dwCallback = cb_hwnd ? (DWORD_PTR)host_guest_to_hwnd(cb_hwnd) : 0;
                p.dwTo = MEM32(param_va + 4);
            }
            return (uint32_t)mciSendCommandA(dev_id, msg, flags, (DWORD_PTR)&p);
        }
        case MCI_STATUS: {
            MCI_STATUS_PARMS p;
            memset(&p, 0, sizeof(p));
            if (param_va) {
                uint32_t cb_hwnd = MEM32(param_va + 0);
                p.dwCallback = cb_hwnd ? (DWORD_PTR)host_guest_to_hwnd(cb_hwnd) : 0;
                p.dwItem  = MEM32(param_va + 8);
                p.dwTrack = MEM32(param_va + 12);
            }
            MCIERROR err = mciSendCommandA(dev_id, msg, flags, (DWORD_PTR)&p);
            if (err == 0 && param_va) {
                W_MEM32(param_va + 4, (uint32_t)p.dwReturn);
            }
            return (uint32_t)err;
        }
        case MCI_SET: {
            MCI_SET_PARMS p;
            memset(&p, 0, sizeof(p));
            if (param_va) {
                uint32_t cb_hwnd = MEM32(param_va + 0);
                p.dwCallback = cb_hwnd ? (DWORD_PTR)host_guest_to_hwnd(cb_hwnd) : 0;
                p.dwTimeFormat = MEM32(param_va + 4);
                p.dwAudio = MEM32(param_va + 8);
            }
            return (uint32_t)mciSendCommandA(dev_id, msg, flags, (DWORD_PTR)&p);
        }
        default:
            return 0;
    }
}
