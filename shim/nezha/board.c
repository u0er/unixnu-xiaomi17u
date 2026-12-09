/* SPDX-License-Identifier: MIT */
#include "board.h"

static uint32_t be32(const unsigned char *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static uint64_t be64(const unsigned char *p)
{
    return (uint64_t)be32(p) << 32 | be32(p + 4);
}
static unsigned slen(const unsigned char *s, unsigned limit)
{
    unsigned n = 0;
    while (n < limit && s[n]) n++;
    return n;
}
static int equal(const unsigned char *s, unsigned n, const char *text)
{
    unsigned i = 0;
    while (text[i] && i < n && s[i] == (unsigned char)text[i]) i++;
    return !text[i] && (i == n || !s[i]);
}
static int prefix(const unsigned char *s, unsigned n, const char *text)
{
    unsigned i = 0;
    while (text[i] && i < n && s[i] == (unsigned char)text[i]) i++;
    return !text[i];
}
static int contains(const unsigned char *s, unsigned n, const char *text)
{
    for (unsigned i = 0; i < n; i++)
        if (prefix(s + i, n - i, text)) return 1;
    return 0;
}
static int list_has(const unsigned char *s, unsigned n, const char *text)
{
    unsigned pos = 0;
    while (pos < n) {
        unsigned len = slen(s + pos, n - pos);
        if (len == n - pos) return 0;
        if (equal(s + pos, len, text)) return 1;
        pos += len + 1;
    }
    return 0;
}

int nezha_board_from_fdt(uint64_t address, struct nezha_board *b)
{
    const unsigned char *d = (const unsigned char *)(uintptr_t)address;
    unsigned total, pos, end, strings, string_size, depth = 0;
    unsigned model = 0, compat = 0, root_cells = 0, reserve_cells = 0;
    const unsigned char *names[32];
    unsigned name_len[32], has_reg[32], dynamic[32];
    for (unsigned i = 0; i < sizeof(*b); i++) ((volatile unsigned char *)b)[i] = 0;
    if (!address || (address & 3) || be32(d) != 0xd00dfeedu) return 0;
    total = be32(d + 4);
    if (total < 40 || total > 0x400000 || be32(d + 20) < 17 || be32(d + 24) > 17) return 0;
    pos = be32(d + 8); strings = be32(d + 12);
    string_size = be32(d + 32);
    unsigned struct_size = be32(d + 36);
    if (pos < 40 || (pos & 3) || pos > total || struct_size > total - pos ||
        strings > total || string_size > total - strings) return 0;
    unsigned reserve = be32(d + 16);
    if (reserve < 40 || (reserve & 7)) return 0;
    for (;;) {
        if (reserve > total || total - reserve < 16) return 0;
        uint64_t base = be64(d + reserve), size = be64(d + reserve + 8);
        reserve += 16;
        if (!base && !size) break;
        if (b->reserved_count == 128 || size > UINT64_MAX - base) return 0;
        b->reserved[b->reserved_count++] = (struct nezha_range){base, size};
    }
    end = pos + struct_size;
    while (pos <= end && end - pos >= 4) {
        unsigned token = be32(d + pos); pos += 4;
        if (token == 1) {
            if (depth == 32) return 0;
            unsigned n = slen(d + pos, end - pos);
            if (n == end - pos) return 0;
            names[depth] = d + pos; name_len[depth] = n;
            has_reg[depth] = 0; dynamic[depth] = 0;
            depth++; pos = (pos + n + 4) & ~3u;
        } else if (token == 2) {
            if (!depth) return 0;
            if (depth == 3 && equal(names[1], name_len[1], "reserved-memory") &&
                dynamic[2] && !has_reg[2]) b->dynamic_reserved++;
            depth--;
        } else if (token == 3) {
            if (!depth || end - pos < 8) return 0;
            unsigned len = be32(d + pos), off = be32(d + pos + 4); pos += 8;
            if (len > end - pos || off >= string_size) return 0;
            const unsigned char *key = d + strings + off, *value = d + pos;
            unsigned kn = slen(key, string_size - off);
            if (kn == string_size - off) return 0;
            if (depth == 1) {
                if (equal(key, kn, "model")) model = contains(value, len, "Nezha") || contains(value, len, "nezha");
                if (equal(key, kn, "compatible")) compat = list_has(value, len, "qcom,canoe") || list_has(value, len, "qcom,canoep");
                if (equal(key, kn, "#address-cells") && len == 4 && be32(value) == 2) root_cells |= 1;
                if (equal(key, kn, "#size-cells") && len == 4 && be32(value) == 2) root_cells |= 2;
            }
            if (depth == 2 && equal(names[1], name_len[1], "reserved-memory")) {
                if (equal(key, kn, "#address-cells") && len == 4 && be32(value) == 2) reserve_cells |= 1;
                if (equal(key, kn, "#size-cells") && len == 4 && be32(value) == 2) reserve_cells |= 2;
            }
            if (depth == 3 && equal(names[1], name_len[1], "reserved-memory")) {
                if (equal(key, kn, "size")) dynamic[2] = 1;
                if (equal(key, kn, "reg")) {
                    if (reserve_cells != 3 || len % 16) return 0;
                    has_reg[2] = 1;
                    for (unsigned i = 0; i < len; i += 16) {
                        if (b->reserved_count == 128) return 0;
                        uint64_t base = be64(value + i), size = be64(value + i + 8);
                        if (size > UINT64_MAX - base) return 0;
                        b->reserved[b->reserved_count++] = (struct nezha_range){base, size};
                        if (prefix(names[2], name_len[2], "splash") && base == NEZHA_SPLASH && size == NEZHA_SPLASH_SIZE) b->splash = 1;
                    }
                }
            }
            if (depth == 2 && prefix(names[1], name_len[1], "memory") && equal(key, kn, "reg")) {
                if (root_cells != 3 || len % 16) return 0;
                for (unsigned i = 0; i < len; i += 16) {
                    if (b->memory_count == 32) return 0;
                    uint64_t base = be64(value + i), size = be64(value + i + 8);
                    if (size > UINT64_MAX - base) return 0;
                    b->memory[b->memory_count++] = (struct nezha_range){base, size};
                }
            }
            if ((depth == 2 || depth == 3) && prefix(names[depth - 1], name_len[depth - 1], "psci") &&
                equal(key, kn, "method") && equal(value, len, "smc")) b->smc = 1;
            pos = (pos + len + 3) & ~3u;
        } else if (token == 9) {
            b->target = model && compat;
            return !depth && b->target && b->splash && b->smc && root_cells == 3 && reserve_cells == 3;
        } else if (token != 4) return 0;
    }
    return 0;
}

int nezha_ram_available(const struct nezha_board *b, uint64_t base, uint64_t size)
{
    /* Nodes with size but no reg are Linux allocation requests, not assigned
     * physical reservations at ABL handoff. XNU does not allocate those pools.
     * Both fixed reg carveouts and the FDT memreserve table are excluded below. */
    if (!size || base < NEZHA_RAM_BASE || base >= NEZHA_RAM_LIMIT || size > NEZHA_RAM_LIMIT - base) return 0;
    int found = 0;
    for (unsigned i = 0; i < b->memory_count; i++) {
        struct nezha_range r = b->memory[i];
        if (base >= r.base && base - r.base <= r.size && size <= r.size - (base - r.base)) found = 1;
    }
    if (!found) return 0;
    for (unsigned i = 0; i < b->reserved_count; i++) {
        struct nezha_range r = b->reserved[i];
        if (r.size && base < r.base + r.size && r.base < base + size) return 0;
    }
    return 1;
}
