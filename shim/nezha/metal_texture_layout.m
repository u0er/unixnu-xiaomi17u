/* ImageIO's iOS 16 texture-layout ABI. This is our own serialized ASTC layout;
 * its watermark and header deliberately differ from Apple's GPU layouts. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct { uint64_t words[2]; } NZLayoutWatermark;
typedef struct {
    char magic[16];
    uint64_t width, height, levels, payload, blockWidth, blockHeight;
} NZLayoutHeader;
_Static_assert(sizeof(NZLayoutHeader) == 64, "serialized layout header");
static const char layout_magic[16] = "UniXNU ASTC v1";

static BOOL astc_blocks(MTLPixelFormat format, NSUInteger *width, NSUInteger *height)
{
    switch (format) {
#define ASTC(W,H) case MTLPixelFormatASTC_##W##x##H##_sRGB: \
                 case MTLPixelFormatASTC_##W##x##H##_LDR: \
                 case MTLPixelFormatASTC_##W##x##H##_HDR: *width=W; *height=H; return YES;
        ASTC(4,4) ASTC(5,4) ASTC(5,5) ASTC(6,5) ASTC(6,6) ASTC(8,5) ASTC(8,6)
        ASTC(8,8) ASTC(10,5) ASTC(10,6) ASTC(10,8) ASTC(10,10) ASTC(12,10) ASTC(12,12)
#undef ASTC
        default: return NO;
    }
}

@interface NZLinearTextureLayout : NSObject
+ (instancetype)layoutWithDescriptor:(MTLTextureDescriptor *)descriptor;
- (NSUInteger)size;
- (BOOL)recognizes:(const void *)memory length:(NSUInteger)length;
- (void)upload:(const void *)memory into:(id<MTLTexture>)texture;
@end

@implementation NZLinearTextureLayout {
    NZLayoutHeader _header;
    NSUInteger _bw, _bh;
    NSUInteger _widths[15], _heights[15], _rows[15], _offsets[15];
}
+ (instancetype)layoutWithDescriptor:(MTLTextureDescriptor *)d
{
    NSUInteger bw, bh;
    if (!d || !astc_blocks(d.pixelFormat, &bw, &bh) || d.textureType != MTLTextureType2D ||
        d.arrayLength != 1 || d.depth != 1 || d.sampleCount != 1 ||
        !d.width || !d.height || d.width > 16384 || d.height > 16384 ||
        !d.mipmapLevelCount || d.mipmapLevelCount > 15 ||
        (d.usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget))) return nil;
    NSUInteger dimension = MAX(d.width, d.height), maxLevels = 1;
    while (dimension > 1) { dimension >>= 1; maxLevels++; }
    if (d.mipmapLevelCount > maxLevels) return nil;
    NZLinearTextureLayout *layout = [self new];
    layout->_bw = bw; layout->_bh = bh;
    memcpy(layout->_header.magic, layout_magic, sizeof(layout_magic));
    /* Color-space variants share a byte layout; the texture descriptor still
     * selects the actual sampling format. The header records block geometry. */
    layout->_header.blockWidth = bw; layout->_header.blockHeight = bh;
    layout->_header.width = d.width; layout->_header.height = d.height;
    layout->_header.levels = d.mipmapLevelCount;
    NSUInteger at = sizeof(NZLayoutHeader);
    for (NSUInteger level = 0; level < d.mipmapLevelCount; level++) {
        NSUInteger width = MAX(d.width >> level, 1), height = MAX(d.height >> level, 1);
        layout->_widths[level] = width; layout->_heights[level] = height;
        layout->_rows[level] = ((width + bw - 1) / bw) * 16;
        layout->_offsets[level] = at;
        at += layout->_rows[level] * ((height + bh - 1) / bh);
    }
    layout->_header.payload = at - sizeof(NZLayoutHeader);
    return layout;
}
- (NSUInteger)size { return sizeof(NZLayoutHeader) + _header.payload; }
- (NSUInteger)alignment { return 16; }
- (MTLSize)copyGranularity { return MTLSizeMake(_bw, _bh, 1); }
- (NZLayoutWatermark)watermark
{
    NZLayoutWatermark mark;
    memcpy(&mark, layout_magic, sizeof(mark));
    return mark;
}
- (BOOL)recognizes:(const void *)memory length:(NSUInteger)length
{
    return memory && (!length || length >= self.size) &&
           !memcmp(memory, &_header, sizeof(_header));
}
- (void)initializeTextureMemory:(void *)memory
{
    if (!memory) return;
    memset(memory, 0, self.size);
    memcpy(memory, &_header, sizeof(_header));
}
- (void)finalizeTextureMemory:(void *)memory { (void)memory; }
- (void)moveRegion:(MTLRegion)region slice:(NSUInteger)slice level:(NSUInteger)level
            memory:(void *)memory linear:(void *)linear offset:(NSUInteger)offset
               row:(NSUInteger)rowBytes toMemory:(BOOL)toMemory
{
    if (!linear || slice || level >= _header.levels ||
        ![self recognizes:memory length:0] || region.origin.z || region.size.depth != 1 ||
        region.origin.x % _bw || region.origin.y % _bh ||
        region.origin.x > _widths[level] || region.origin.y > _heights[level] ||
        region.size.width > _widths[level] - region.origin.x ||
        region.size.height > _heights[level] - region.origin.y ||
        !region.size.width || !region.size.height ||
        (region.size.width % _bw && region.origin.x + region.size.width != _widths[level]) ||
        (region.size.height % _bh && region.origin.y + region.size.height != _heights[level])) return;
    NSUInteger columns = (region.size.width + _bw - 1) / _bw;
    NSUInteger rows = (region.size.height + _bh - 1) / _bh, copied = columns * 16;
    if (rowBytes < copied || offset > NSUIntegerMax - copied ||
        (rows > 1 && rowBytes > (NSUIntegerMax - offset - copied) / (rows - 1))) return;
    NSUInteger span = offset + (rows - 1) * rowBytes + copied;
    if ((uintptr_t)linear > UINTPTR_MAX - span) return;
    uint8_t *base = (uint8_t *)memory + _offsets[level] +
                    (region.origin.y / _bh) * _rows[level] + (region.origin.x / _bw) * 16;
    uint8_t *bytes = (uint8_t *)linear + offset;
    for (NSUInteger y = 0; y < rows; y++) {
        if (toMemory) memcpy(base + y * _rows[level], bytes + y * rowBytes, copied);
        else memcpy(bytes + y * rowBytes, base + y * _rows[level], copied);
    }
}
- (void)copyFromLinearBytes:(const void *)bytes linearOffset:(NSUInteger)offset
         linearBytesPerRow:(NSUInteger)rowBytes linearBytesPerImage:(NSUInteger)imageBytes
           toTextureMemory:(void *)memory textureSlice:(NSUInteger)slice
              textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region
{
    (void)imageBytes; /* Only single-image 2D layouts are accepted. */
    [self moveRegion:region slice:slice level:level memory:memory linear:(void *)bytes
              offset:offset row:rowBytes toMemory:YES];
}
- (void)copyFromTextureMemory:(const void *)memory textureSlice:(NSUInteger)slice
                textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region
               toLinearBytes:(void *)bytes linearOffset:(NSUInteger)offset
           linearBytesPerRow:(NSUInteger)rowBytes linearBytesPerImage:(NSUInteger)imageBytes
{
    (void)imageBytes;
    [self moveRegion:region slice:slice level:level memory:(void *)memory linear:bytes
              offset:offset row:rowBytes toMemory:NO];
}
- (void)upload:(const void *)memory into:(id<MTLTexture>)texture
{
    for (NSUInteger level = 0; level < _header.levels; level++) {
        [texture replaceRegion:MTLRegionMake2D(0, 0, _widths[level], _heights[level]) mipmapLevel:level
                     withBytes:(const uint8_t *)memory + _offsets[level] bytesPerRow:_rows[level]];
    }
}
@end

@interface NZTextureMemoryOwner : NSObject
@property(nonatomic) void *bytes;
@property(nonatomic) NSUInteger length;
@property(nonatomic, copy) void (^releaseMemory)(void *, NSUInteger);
@end
@implementation NZTextureMemoryOwner
- (void)dealloc { if (_releaseMemory) _releaseMemory(_bytes, _length); }
@end

typedef id (*NewLayout)(id, SEL, MTLTextureDescriptor *, BOOL) __attribute__((ns_returns_retained));
typedef id<MTLTexture> (*NewMemoryTexture)(id, SEL, void *, NSUInteger, MTLTextureDescriptor *,
                                          void (^)(void *, NSUInteger)) __attribute__((ns_returns_retained));
static NewLayout original_layout;
static NewMemoryTexture original_memory_texture;
static char memory_owner_key;

static id new_layout(id self, SEL selector, MTLTextureDescriptor *descriptor, BOOL backed)
    __attribute__((ns_returns_retained));
static id new_layout(id self, SEL selector, MTLTextureDescriptor *descriptor, BOOL backed)
{
    NZLinearTextureLayout *layout = backed ? nil : [NZLinearTextureLayout layoutWithDescriptor:descriptor];
    if (!layout) return original_layout(self, selector, descriptor, backed);
    static unsigned reports;
    if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 12)
        dprintf(2, "NEZHA texture layout: ASTC %lux%lu levels=%lu bytes=%lu\n",
                (unsigned long)descriptor.width, (unsigned long)descriptor.height,
                (unsigned long)descriptor.mipmapLevelCount, (unsigned long)layout.size);
    return layout;
}

static id<MTLTexture> new_memory_texture(id self, SEL selector, void *bytes, NSUInteger length,
                                        MTLTextureDescriptor *descriptor, void (^deallocator)(void *, NSUInteger))
    __attribute__((ns_returns_retained));
static id<MTLTexture> new_memory_texture(id self, SEL selector, void *bytes, NSUInteger length,
                                        MTLTextureDescriptor *descriptor, void (^deallocator)(void *, NSUInteger))
{
    BOOL marked = bytes && (!length || length >= sizeof(layout_magic)) &&
                  !memcmp(bytes, layout_magic, sizeof(layout_magic));
    if (!marked)
        return original_memory_texture(self, selector, bytes, length, descriptor, deallocator);
    NZLinearTextureLayout *layout = [NZLinearTextureLayout layoutWithDescriptor:descriptor];
    if (!layout || ![layout recognizes:bytes length:length]) {
        static unsigned refusals;
        if (__atomic_fetch_add(&refusals, 1, __ATOMIC_RELAXED) < 8)
            dprintf(2, "NEZHA texture layout: marked memory does not match descriptor or length\n");
        return nil;
    }
    MTLTextureDescriptor *shared = [descriptor copy];
    shared.storageMode = MTLStorageModeShared;
    id<MTLTexture> texture = [(id<MTLDevice>)self newTextureWithDescriptor:shared];
    if (!texture) return nil;
    [layout upload:bytes into:texture];
    if (deallocator) {
        NZTextureMemoryOwner *owner = [NZTextureMemoryOwner new];
        owner.bytes = bytes; owner.length = length; owner.releaseMemory = deallocator;
        objc_setAssociatedObject(texture, &memory_owner_key, owner, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    static unsigned reports;
    if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 12)
        dprintf(2, "NEZHA texture layout: uploaded marked ASTC %lux%lu levels=%lu\n",
                (unsigned long)descriptor.width, (unsigned long)descriptor.height,
                (unsigned long)descriptor.mipmapLevelCount);
    return texture;
}

void nezha_metal_texture_layout_install(void)
{
    Class cls = objc_getClass("NBDeviceMethods");
    Method layout = cls ? class_getInstanceMethod(cls, sel_registerName("newTextureLayoutWithDescriptor:isHeapOrBufferBacked:")) : NULL;
    Method texture = cls ? class_getInstanceMethod(cls, sel_registerName("newTextureWithBytesNoCopy:length:descriptor:deallocator:")) : NULL;
    if (!layout || !texture) return;
    original_layout = (NewLayout)method_setImplementation(layout, (IMP)new_layout);
    original_memory_texture = (NewMemoryTexture)method_setImplementation(texture, (IMP)new_memory_texture);
}
