/* Metadata view for iOS's private externFunctionNames. The Metal bridge must
 * accept the library first; this reads names, never AIR or executable functions. */
#ifndef NEZHA_METAL_LIBRARY_H
#define NEZHA_METAL_LIBRARY_H

typedef unsigned long long MetalSize;
typedef int (*MetalExternVisitor)(void *, const char *, MetalSize);
typedef int (*MetalEntryVisitor)(void *, const char *, MetalSize, unsigned,
                                 const unsigned char *, MetalSize);

static unsigned metal_u32(const unsigned char *p)
{
    return (unsigned)p[0] | (unsigned)p[1] << 8 |
           (unsigned)p[2] << 16 | (unsigned)p[3] << 24;
}

static MetalSize metal_u64(const unsigned char *p)
{
    return metal_u32(p) | (MetalSize)metal_u32(p + 4) << 32;
}

static unsigned metal_be32(const unsigned char *p)
{
    return (unsigned)p[0] << 24 | (unsigned)p[1] << 16 |
           (unsigned)p[2] << 8 | p[3];
}

/* Returns 1 for a complete table, 0 for another input form, -1 for malformed
 * metadata. On -1 the caller discards every name collected so far. All reads
 * and iteration counts are bounded by the current slice's actual bytes. */
static int metal_library_entries(const unsigned char *bytes, MetalSize length,
                                 MetalEntryVisitor visit, void *context)
{
    if (!bytes || length < 4) return -1;
    if (metal_be32(bytes) == 0xcbfebabeU) {
        if (length < 8) return -1;
        unsigned count = metal_be32(bytes + 4);
        if (count > (length - 8) / 20) return -1;
        const unsigned char *air = 0;
        MetalSize air_length = 0;
        for (unsigned i = 0; i < count; i++) {
            const unsigned char *slice = bytes + 8 + (MetalSize)i * 20;
            if (metal_be32(slice) != 0x01000017U) continue;
            MetalSize offset = metal_be32(slice + 8), size = metal_be32(slice + 12);
            if (air || offset < 8 + (MetalSize)count * 20 ||
                offset > length || size > length - offset) return -1;
            air = bytes + offset;
            air_length = size;
        }
        if (!air) return -1;
        bytes = air;
        length = air_length;
    }
    if (length < 4 || metal_u32(bytes) != 0x424c544dU) return 0;
    if (length < 0x58) return -1;
    MetalSize size = metal_u64(bytes + 16);
    if (size < 0x58 || size > length) return -1;
    MetalSize start = metal_u64(bytes + 24), table_size = metal_u64(bytes + 32);
    MetalSize bitcode = metal_u64(bytes + 72), bitcode_size = metal_u64(bytes + 80);
    if (bitcode < 0x58 || bitcode > size || bitcode_size > size - bitcode) return -1;
    if (start < 0x58 || start > size || size - start < 4 ||
        table_size > size - start - 4) return -1;
    unsigned count = metal_u32(bytes + start);
    if (count > table_size / 8) return -1;
    MetalSize at = start + 4, table_end = at + table_size;
    for (unsigned i = 0; i < count; i++) {
        if (table_end - at < 8) return -1;
        unsigned entry_size = metal_u32(bytes + at);
        if (entry_size < 8 || entry_size > table_end - at) return -1;
        MetalSize end = at + entry_size, name_length = 0;
        const char *name = 0;
        int type = -1, terminated = 0;
        int has_size = 0, has_offset = 0;
        MetalSize module_size = 0, module_offset = 0;
        at += 4;
        while (end - at >= 4) {
            unsigned tag = metal_u32(bytes + at);
            at += 4;
            if (tag == 0x54444e45U) { /* ENDT has no length word. */
                terminated = 1;
                break;
            }
            if (end - at < 2) return -1;
            unsigned tag_size = bytes[at] | (unsigned)bytes[at + 1] << 8;
            at += 2;
            if (tag_size > end - at) return -1;
            if (tag == 0x454d414eU) { /* NAME, including one terminal NUL. */
                if (name || tag_size < 2 || bytes[at + tag_size - 1]) return -1;
                for (unsigned j = 0; j + 1 < tag_size; j++)
                    if (!bytes[at + j]) return -1;
                name = (const char *)(bytes + at);
                name_length = tag_size - 1;
            } else if (tag == 0x45505954U) { /* TYPE */
                if (type >= 0 || tag_size != 1) return -1;
                type = bytes[at];
            } else if (tag == 0x5a53444dU) { /* MDSZ */
                if (has_size || tag_size != 8) return -1;
                module_size = metal_u64(bytes + at);
                has_size = 1;
            } else if (tag == 0x5446464fU) { /* OFFT: public, private, bitcode. */
                if (has_offset || tag_size != 24) return -1;
                module_offset = metal_u64(bytes + at + 16);
                has_offset = 1;
            }
            at += tag_size;
        }
        if (!terminated || at != end || !name || type < 0 || !has_size || !has_offset ||
            module_offset > bitcode_size || module_size > bitcode_size - module_offset) return -1;
        if (!visit(context, name, name_length, (unsigned)type,
                   bytes + bitcode + module_offset, module_size)) return -1;
    }
    return at == table_end ? 1 : -1;
}

struct MetalExternContext { MetalExternVisitor visit; void *context; };

static int metal_extern_entry(void *raw, const char *name, MetalSize length,
                              unsigned type, const unsigned char *module, MetalSize size)
{
    (void)module; (void)size;
    struct MetalExternContext *context = raw;
    return type != 5 || context->visit(context->context, name, length);
}

static inline int metal_library_externs(const unsigned char *bytes, MetalSize length,
                                        MetalExternVisitor visit, void *context)
{
    struct MetalExternContext state = { visit, context };
    return metal_library_entries(bytes, length, metal_extern_entry, &state);
}
#endif
