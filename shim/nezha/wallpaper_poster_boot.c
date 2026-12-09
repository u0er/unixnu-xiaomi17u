/* Per-boot poster path selection for wallpaper_render_hook.c.
 *
 * Freestanding: the NezhaStatusBar build compiles this file with -std=c11 and
 * no sysroot, so libc entry points are declared here (arm64 is LP64).
 *
 * Store layout (all under /var/mobile/Library/NezhaWallpaper):
 *   boots/<kern.bootsessionuuid>/poster.jpg   poster captured during this boot
 *   poster-latest                             path of the newest earlier poster
 *   poster.jpg                                pinned fallback
 *
 * Order: current boot, manifest, pinned. Returns 1 and fills `out` when a
 * JPEG/PNG signature is present; returns 0 so the caller keeps its own
 * fallback chain. The manifest is accepted only when it is an absolute path
 * inside the Nezha store without "..".
 */
typedef unsigned long size_t;

extern int sysctlbyname(const char *, void *, size_t *, void *, size_t);
extern int snprintf(char *, size_t, const char *, ...);
extern int open(const char *, int);
extern long read(int, void *, unsigned long);
extern int close(int);
extern int strncmp(const char *, const char *, size_t);
extern size_t strlen(const char *);

#define PF_BOOT_MAX 64
#define PF_PATH_MAX 256
#ifndef PF_STORE_PREFIX
#define PF_STORE_PREFIX "/var/mobile/Library/NezhaWallpaper/"
#endif

static int pf_read_head(const char *path, unsigned char *head, unsigned long want)
{
    int fd = open(path, 0 /* O_RDONLY */);
    long got;
    if (fd < 0) return 0;
    got = read(fd, head, want);
    close(fd);
    return got == (long)want;
}

static int pf_is_image(const char *path)
{
    unsigned char head[8];
    if (!pf_read_head(path, head, sizeof head)) return 0;
    if (head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF) return 1;
    return head[0] == 0x89 && head[1] == 'P' && head[2] == 'N' && head[3] == 'G' &&
           head[4] == 0x0D && head[5] == 0x0A && head[6] == 0x1A && head[7] == 0x0A;
}

/* Read a one-line path manifest. Rejects relative paths, paths outside the
 * Nezha store and any ".." component. */
static int pf_read_manifest(const char *path, char *out, size_t capacity)
{
    int fd;
    long got;
    char buffer[PF_PATH_MAX];
    size_t length = 0;

    if (capacity < 2) return 0;
    fd = open(path, 0);
    if (fd < 0) return 0;
    got = read(fd, buffer, sizeof buffer - 1);
    close(fd);
    if (got <= 0) return 0;
    buffer[got] = 0;
    while (length < (size_t)got && buffer[length] != '\n' && buffer[length] != '\r') length++;
    buffer[length] = 0;
    if (length < 2 || buffer[0] != '/') return 0;
    if (strncmp(buffer, PF_STORE_PREFIX, sizeof PF_STORE_PREFIX - 1) != 0) return 0;
    for (size_t i = 1; i + 1 < length; i++)
        if (buffer[i] == '.' && buffer[i + 1] == '.' && buffer[i - 1] == '/') return 0;
    if (length + 1 > capacity) return 0;
    for (size_t i = 0; i <= length; i++) out[i] = buffer[i];
    return 1;
}

int nezha_poster_boot_path(char *out, size_t capacity)
{
    char boot[PF_BOOT_MAX];
    size_t boot_length = sizeof boot;
    char manifest[PF_PATH_MAX];

    if (!out || capacity < 64) return 0;
    out[0] = 0;

    if (sysctlbyname("kern.bootsessionuuid", boot, &boot_length, (void *)0, 0) == 0 && boot[0]) {
        boot[sizeof boot - 1] = 0;
        if (snprintf(out, capacity, PF_STORE_PREFIX "boots/%s/poster.jpg", boot) > 0 &&
            pf_is_image(out))
            return 1;
    }

    if (pf_read_manifest(PF_STORE_PREFIX "poster-latest", manifest, sizeof manifest) &&
        pf_is_image(manifest)) {
        size_t n = strlen(manifest);
        if (n + 1 <= capacity) {
            for (size_t i = 0; i <= n; i++) out[i] = manifest[i];
            return 1;
        }
    }

    if (snprintf(out, capacity, PF_STORE_PREFIX "poster.jpg") > 0 && pf_is_image(out)) return 1;
    out[0] = 0;
    return 0;
}