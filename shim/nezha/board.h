/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_BOARD_H
#define NEZHA_BOARD_H
#include <stdint.h>

#define NEZHA_SPLASH 0xfc800000ull
#define NEZHA_SPLASH_SIZE 0x2b00000ull
#define NEZHA_MDSS 0x09800000ull
#define NEZHA_RAM_BASE 0x8c0000000ull
#define NEZHA_RAM_LIMIT 0xa00000000ull

struct nezha_range { uint64_t base, size; };
struct nezha_board {
    unsigned target, splash, smc, memory_count, reserved_count, dynamic_reserved;
    struct nezha_range memory[32], reserved[128];
};

/* Parse the FDT actually handed over by ABL, before touching board MMIO. */
int nezha_board_from_fdt(uint64_t address, struct nezha_board *board);
int nezha_ram_available(const struct nezha_board *board, uint64_t base, uint64_t size);

struct nezha_pipe {
    uint32_t image, source, xy, addr, stride, format, unpack, op, current, faulted;
};
struct nezha_fb { uint64_t base; uint32_t width, height, stride, format, unpack; };
/* Read only DPU13 REC0/REC1. No register writes or guessed framebuffer fallback. */
int nezha_find_framebuffer(struct nezha_fb *fb, struct nezha_pipe pipes[20]);
int nezha_pipe_framebuffer(const struct nezha_pipe *pipe, struct nezha_fb *fb);
#endif
