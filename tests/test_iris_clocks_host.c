/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "Sm7675VideoCc.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { Ahb = 0x32004, Xo = 0x32030, LocalAhb = 0x80f4, LocalXo = 0x8124, Sleep = 0x8140 };
static uint32_t gcc[0x1000 / 4], cc[SM7675_VIDEO_CC_SIZE / 4], stuck;
static unsigned accesses;

static uint32_t *reg(enum sm7675_video_cc_window window, uint32_t offset)
{
    if (window == Sm7675VideoGcc) return &gcc[(offset - 0x32000) / 4];
    assert((gcc[1] & 1) && (gcc[12] & 1));
    ++accesses;
    return &cc[offset / 4];
}

static uint32_t read_clock(void *context, enum sm7675_video_cc_window w, uint32_t off)
{
    (void)context;
    return *reg(w, off);
}

static void write_clock(void *context, enum sm7675_video_cc_window w, uint32_t off, uint32_t value)
{
    (void)context;
    if (off == stuck) return;
    if (off == 0x804c || off == 0x80a4) cc[off / 4 + 1] = 1u << ((value & 1) ? 15 : 16);
    if (off == 0x8000) value &= ~1u;
    if (off == 0x8064) value = (value & 1) ? value & ~(1u << 31) : value | (1u << 31);
    if (off == 4 && value == 1) cc[0] |= 1u << 31;
    *reg(w, off) = value;
}

static void delay(void *context, unsigned us) { (void)context; (void)us; }

int main(void)
{
    const struct sm7675_video_cc_io io = {NULL, read_clock, write_clock, delay};
    struct sm7675_video_cc_state state = {0};
    /* Local VIDEO_CC AHB/XO/SLEEP enables are hardware-gated and do not
     * report ENABLE back on real hardware; only the GCC parent branches are
     * verified as hard requirements. */
    const unsigned faults[] = {Ahb, Xo, 0};
    for (unsigned i = 0; i < sizeof faults / sizeof faults[0]; ++i) {
        memset(gcc, 0, sizeof gcc);
        memset(cc, 0, sizeof cc);
        accesses = 0;
        stuck = faults[i];
        if (stuck) {
            assert(!sm7675_video_cc_configure(&io, &state, 576000000));
            assert(!state.configured && state.failed_step == Sm7675VideoStepCriticalClock);
            assert(state.failed_value == stuck);
            if (stuck == Ahb || stuck == Xo) assert(!accesses);
            continue;
        }
        assert(sm7675_video_cc_configure(&io, &state, 576000000));
        assert(sm7675_video_cc_controller_on(&io, &state));
        assert(sm7675_video_cc_hardware_on(&io, &state));
        assert(sm7675_video_cc_hardware_off(&io, &state));
        assert(sm7675_video_cc_controller_off(&io, &state));
        assert((gcc[1] & gcc[12] & cc[LocalAhb / 4] & cc[LocalXo / 4] & cc[Sleep / 4] & 1) == 1);
        assert((cc[0x804c / 4] & cc[0x80a4 / 4] & 1) && !(cc[0] & 1) && !cc[1]);
    }
    puts("IRIS_CLOCK_HOST_TEST=PASS");
    return 0;
}
