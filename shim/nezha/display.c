/* SPDX-License-Identifier: MIT */
#include "board.h"
extern uint32_t safe_rd32(uint64_t address, uint32_t *faulted);

int nezha_pipe_framebuffer(const struct nezha_pipe *p, struct nezha_fb *fb)
{
    unsigned width = p->source & 0xffff, height = p->source >> 16, stride = p->stride & 0xffff;
    unsigned x = p->xy & 0xffff, y = p->xy >> 16;
    /* DPU13's linear fetch uses SRC_SIZE/SRC_XY and pitch; SRC_IMG_SIZE
     * need not describe the buffer (Linux's v13 setup does not program it).
     * Accept only a complete Nezha canvas or its two exact horizontal halves. */
    unsigned coverage = !x && width == 1200 ? 3 :
        !x && width == 600 ? 1 : x == 600 && width == 600 ? 2 : 0;
    /* Only linear, tightly packed, 4-byte RGB pixels with 8-bit components.
     * Refuse tiled, UBWC, YUV and 10-bit layouts instead of writing an assumed format. */
    if (p->faulted || (p->format & 0xff) != 0xff || ((p->format >> 9) & 3) != 3 ||
        (p->format & ((3u << 30) | (1u << 15))) || (p->op & 1) ||
        !coverage || y || height != 2608 ||
        (stride & 3) || stride < 1200 * 4 || (p->addr & 3) || p->addr < NEZHA_SPLASH ||
        p->addr >= NEZHA_SPLASH + NEZHA_SPLASH_SIZE ||
        (uint64_t)stride * height > NEZHA_SPLASH + NEZHA_SPLASH_SIZE - p->addr) return 0;
    *fb = (struct nezha_fb){p->addr, 1200, height, stride, p->format, p->unpack};
    return coverage;
}

int nezha_find_framebuffer(struct nezha_fb *fb, struct nezha_pipe pipes[20])
{
    /* Offsets are relative to MDSS, directly from qcom,sde-sspp-off. */
    static const uint32_t offset[10] = {0x2c000, 0x35000, 0x3e000, 0x47000,
        0x98000, 0xa1000, 0xaa000, 0xb3000, 0xbc000, 0xc5000};
    for (unsigned i = 0; i < 20; i++) {
        uint64_t base = NEZHA_MDSS + offset[i / 2] + ((i & 1) ? 0x3000 : 0x1000);
        struct nezha_pipe *p = &pipes[i];
        unsigned any = 0, fault = 0;
#define READ(field, off) do { p->field = safe_rd32(base + (off), &fault); any |= fault; } while (0)
        READ(format, 0x00); READ(unpack, 0x04); READ(op, 0x08);
        READ(image, 0x10); READ(source, 0x14); READ(xy, 0x18); READ(addr, 0x4c);
        READ(stride, 0x5c); READ(current, 0x64);
#undef READ
        p->faulted = any;
        struct nezha_fb candidate;
        int coverage = nezha_pipe_framebuffer(p, &candidate);
        if (!coverage) continue;
        if (coverage == 3) { *fb = candidate; return 1; }
        for (unsigned j = 0; j < i; j++) {
            struct nezha_fb other;
            int previous = nezha_pipe_framebuffer(&pipes[j], &other);
            if (previous && (previous | coverage) == 3 &&
                other.base == candidate.base && other.stride == candidate.stride &&
                other.format == candidate.format && other.unpack == candidate.unpack) {
                *fb = candidate;
                return 1;
            }
        }
    }
    return 0;
}
