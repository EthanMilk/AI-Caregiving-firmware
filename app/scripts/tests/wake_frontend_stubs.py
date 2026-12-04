"""Deterministic host API for frontend framing and failure-path checks only."""
from pathlib import Path


def write_frontend_stubs(folder):
    folder = Path(folder)
    (folder / "esp_ns.h").write_text(r'''
#pragma once
#include <cstdint>
using ns_handle_t = void*;
inline bool fail_ns = false;
inline int ns_creates = 0, ns_closes = 0, ns_processes = 0;
inline ns_handle_t ns_pro_create(int frame, int mode, int rate) {
    assert(frame == 10 && mode == 0 && rate == 16000);
    ++ns_creates; return fail_ns ? nullptr : &ns_creates;
}
inline void ns_process(ns_handle_t h, int16_t* input, int16_t* output) {
    assert(h); ++ns_processes;
    for (int i = 0; i < 160; ++i) output[i] = input[i];
}
inline void ns_destroy(ns_handle_t h) { assert(h); ++ns_closes; }
''', encoding="utf-8")
    (folder / "esp_agc.h").write_text(r'''
#pragma once
#include <cassert>
#include <cstdint>
enum agc_mode_t { AGC_MODE_2 = 2, AGC_MODE_3 = 3 };
inline bool fail_agc = false, fail_process = false;
inline int agc_creates = 0, agc_closes = 0, agc_processes = 0;
inline int configured_gain = -1, configured_mode = -1;
inline void* esp_agc_open(agc_mode_t mode, int rate) {
    assert((mode == AGC_MODE_2 || mode == AGC_MODE_3) && rate == 16000);
    configured_mode = mode;
    ++agc_creates; return fail_agc ? nullptr : &agc_creates;
}
inline void set_agc_config(void* h, int gain, int limiter, int target) {
    assert(h && gain >= 0 && gain <= 30 && limiter == 1 && target == 9);
    configured_gain = gain;
}
inline int esp_agc_process(void* h, short* input, short* output, int size, int rate) {
    assert(h && size == 160 && rate == 16000); ++agc_processes;
    if (fail_process) return -1;
    for (int i = 0; i < size; ++i) output[i] = input[i];
    return 0;
}
inline void esp_agc_close(void* h) { assert(h); ++agc_closes; }
''', encoding="utf-8")
