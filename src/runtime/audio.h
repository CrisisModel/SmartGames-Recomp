#pragma once

#include <windows.h>
#include <stdint.h>
#include <stdbool.h>

/* 32-bit guest WINMM audio & MIDI thunks bridged to native 64-bit winmm.dll */
uint32_t audio_waveOutGetNumDevs(void);
uint32_t audio_waveOutOpen(uint32_t phwo_va, uint32_t dev_id, uint32_t pwfx_va, uint32_t cb, uint32_t inst, uint32_t flags);
uint32_t audio_waveOutClose(uint32_t hwo_g);
uint32_t audio_waveOutPrepareHeader(uint32_t hwo_g, uint32_t pwh_va, uint32_t cbwh);
uint32_t audio_waveOutUnprepareHeader(uint32_t hwo_g, uint32_t pwh_va, uint32_t cbwh);
uint32_t audio_waveOutWrite(uint32_t hwo_g, uint32_t pwh_va, uint32_t cbwh);
uint32_t audio_waveOutReset(uint32_t hwo_g);
uint32_t audio_waveOutPause(uint32_t hwo_g);
uint32_t audio_waveOutRestart(uint32_t hwo_g);

uint32_t audio_midiOutGetDevCapsA(uint32_t dev_id, uint32_t caps_va, uint32_t cbcaps);
uint32_t audio_mciSendCommandA(uint32_t dev_id, uint32_t msg, uint32_t flags, uint32_t param_va);

void     audio_on_wom_done(WPARAM wParam, LPARAM lParam, uint32_t* out_wp, uint32_t* out_lp);
void     audio_set_muted(bool muted);
void     audio_set_debug(bool dbg);
void     audio_get_stats(uint32_t* submitted, uint32_t* completed, uint32_t* nonsilent);
