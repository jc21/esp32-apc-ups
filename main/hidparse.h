// Minimal HID report-descriptor walker: finds the Battery-System (0x85) usages we care about
// and where they live (report id, type, bit offset). Header-only so it can be tested on the host.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define HFLD_MAX 32
typedef struct { uint16_t usage; uint8_t id, type; uint16_t off, size; } hfld_t; // type: 1=input 3=feature

static inline bool hwant(uint16_t u) {
    switch (u) { case 0x66: case 0x68: case 0xD0: case 0x44: case 0x45: case 0x42: return true; }
    return false; // 66 charge%, 68 runtime, D0 AC present, 44 charging, 45 discharging, 42 below cap limit
}

static inline int hid_parse(const uint8_t *d, size_t n, hfld_t *out, int max) {
    uint32_t page = 0, rsz = 0, rcnt = 0, id = 0, uq[32], umin = 0, umax = 0;
    int nu = 0, nf = 0; bool rng = false;
    uint16_t off[2][256] = {{0}};
    for (size_t i = 0; i < n;) {
        uint8_t b = d[i++];
        if (b == 0xFE) { if (i >= n) break; i += 2 + d[i]; continue; } // long item: skip
        int sz = b & 3; if (sz == 3) sz = 4;
        if (i + sz > n) break;
        uint32_t v = 0; for (int k = 0; k < sz; k++) v |= (uint32_t)d[i + k] << (8 * k);
        i += sz;
        int type = (b >> 2) & 3, tag = b >> 4;
        if (type == 1) {
            if (tag == 0) page = v; else if (tag == 7) rsz = v; else if (tag == 9) rcnt = v; else if (tag == 8 && v < 256) id = v;
        } else if (type == 2) {
            if (tag == 0 && nu < 32) uq[nu++] = v; else if (tag == 1) { umin = v; rng = true; } else if (tag == 2) umax = v;
        } else if (type == 0) {
            if (tag == 8 || tag == 0xB) { // Input / Feature
                int t = tag == 0xB; bool cst = v & 1, var = v & 2;
                for (uint32_t k = 0; k < rcnt; k++) {
                    if (!cst && var && nf < max) {
                        uint32_t u = 0; bool has = false;
                        if (nu) { u = uq[k < (uint32_t)nu ? k : nu - 1]; has = true; }
                        else if (rng) { u = umin + k; if (u > umax) u = umax; has = true; }
                        if (has) {
                            if (!(u >> 16)) u |= page << 16;
                            if ((u >> 16) == 0x85 && hwant(u & 0xFFFF))
                                out[nf++] = (hfld_t){u & 0xFFFF, id, t ? 3 : 1, off[t][id], rsz};
                        }
                    }
                    off[t][id] += rsz;
                }
            }
            nu = 0; rng = false; umin = umax = 0;
        }
    }
    return nf;
}

// bits [off, off+sz) of a report payload (little-endian bit order); false if out of range
static inline bool hbits(const uint8_t *p, size_t pl, uint16_t off, uint16_t sz, uint32_t *v) {
    if (sz > 32 || (size_t)(off + sz + 7) / 8 > pl) return false;
    *v = 0;
    for (int i = 0; i < sz; i++) *v |= (uint32_t)((p[(off + i) / 8] >> ((off + i) % 8)) & 1) << i;
    return true;
}
