/*
 * fastthumb - Ultra-low-RAM, cross-platform thumbnail daemon for mpv
 *             (drop-in uosc / thumbfast protocol compatible)
 *
 * Supported platforms:
 *   - Linux   : inotify (0% idle CPU), prctl parent-death cleanup, pread, dlopen(libdav1d.so.7)
 *   - macOS   : kqueue/EVFILT_VNODE (0% idle CPU), pread, dlopen(libdav1d.7.dylib + Homebrew paths)
 *   - Windows : FindFirstChangeNotificationW (0% idle CPU), OVERLAPPED ReadFile, CreateProcessW,
 *               LoadLibraryA(libdav1d-7.dll / dav1d-7.dll / dav1d.dll)
 *
 * Supported containers & codecs:
 *   - MP4 / MOV / M4V (sparse on-disk moov/stsc/stsz/stco/co64 index, < 1-2 MiB RAM even on 12hr 60fps):
 *       av01             -> direct libdav1d (1 thread, ~5.5 MiB PSS, ~8-17 ms)
 *       avc1/avc3        -> sparse keyframe Annex-B -> ffmpeg -threads 1
 *       hvc1/hev1        -> sparse keyframe Annex-B -> ffmpeg -threads 1
 *       vp09 / vp08      -> sparse keyframe IVF     -> ffmpeg -threads 1
 *   - MKV / WebM (sparse Info/Tracks/SeekHead/Cues index, < 1-2 MiB RAM):
 *       V_AV1            -> direct libdav1d (1 thread, ~5.4 MiB PSS, ~10-15 ms)
 *       V_VP9 / V_VP8    -> sparse keyframe IVF     -> ffmpeg -threads 1
 *       AVC / HEVC / etc -> passes parsed dims/PAR  -> ffmpeg -threads 1
 *   - AVI / TS / FLV / WMV / OGV / GIF / any other ffmpeg-readable format:
 *       one-shot `ffmpeg -threads 1 -skip_loop_filter all -hwaccel none` (0 MiB idle)
 *
 * Build (Linux/macOS):
 *   gcc -O2 -Wall -Wextra -o fastthumb src/fastthumb.c -ldl -lm
 * Build (Windows/CMake):
 *   cmake -B build && cmake --build build --config Release
 *
 * License: MIT
 */

#if defined(_WIN32)
#  define WIN32_LEAN_AND_MEAN
#  ifndef _CRT_SECURE_NO_WARNINGS
#    define _CRT_SECURE_NO_WARNINGS
#  endif
#  include <windows.h>
#  include <process.h>
#  include <io.h>
#else
#  if defined(__linux__)
#    ifndef _GNU_SOURCE
#      define _GNU_SOURCE
#    endif
#    include <sys/inotify.h>
#    include <sys/prctl.h>
#  elif defined(__APPLE__)
#    include <sys/event.h>
#    include <sys/time.h>
#  endif
#  include <dlfcn.h>
#  include <fcntl.h>
#  include <poll.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---------------- Platform abstraction layer ---------------- */

#if defined(_WIN32)

typedef HANDLE ft_fd;
#  define FT_INVALID_FD INVALID_HANDLE_VALUE
typedef DWORD ft_pid;

static wchar_t *utf8_to_wide(const char *s) {
    if (!s) return NULL;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!w) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static ft_fd ft_open_ro(const char *path) {
    wchar_t *wp = utf8_to_wide(path);
    if (!wp) return FT_INVALID_FD;
    HANDLE h = CreateFileW(wp, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wp);
    return h;
}

static void ft_close(ft_fd fd) {
    if (fd != FT_INVALID_FD) CloseHandle(fd);
}

static bool ft_fsize(ft_fd fd, uint64_t *out) {
    LARGE_INTEGER li;
    if (!GetFileSizeEx(fd, &li) || li.QuadPart < 0) return false;
    *out = (uint64_t)li.QuadPart;
    return true;
}

static int64_t pread_full(ft_fd fd, void *buf, size_t n, uint64_t off) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        DWORD chunk = (n - got) > 0x10000000u ? 0x10000000u : (DWORD)(n - got);
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        uint64_t cur = off + got;
        ov.Offset = (DWORD)(cur & 0xffffffffu);
        ov.OffsetHigh = (DWORD)(cur >> 32);
        DWORD rd = 0;
        if (!ReadFile(fd, p + got, chunk, &rd, &ov)) {
            DWORD err = GetLastError();
            if (err == ERROR_HANDLE_EOF) break;
            return -1;
        }
        if (rd == 0) break;
        got += rd;
    }
    return (int64_t)got;
}

static bool ft_rename_atomic(const char *from, const char *to) {
    wchar_t *wf = utf8_to_wide(from);
    wchar_t *wt = utf8_to_wide(to);
    bool ok = false;
    if (wf && wt)
        ok = MoveFileExW(wf, wt, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    free(wf);
    free(wt);
    return ok;
}

static void ft_unlink(const char *path) {
    wchar_t *wp = utf8_to_wide(path);
    if (wp) { DeleteFileW(wp); free(wp); }
}

static bool ft_write_file_atomic(const char *path, const void *data, size_t len) {
    char tmp[4200];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    wchar_t *wt = utf8_to_wide(tmp);
    if (!wt) return false;
    HANDLE h = CreateFileW(wt, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wt);
    if (h == INVALID_HANDLE_VALUE) return false;
    const uint8_t *p = (const uint8_t *)data;
    size_t wrote = 0;
    while (wrote < len) {
        DWORD chunk = (len - wrote) > 0x10000000u ? 0x10000000u : (DWORD)(len - wrote);
        DWORD wr = 0;
        if (!WriteFile(h, p + wrote, chunk, &wr, NULL) || wr == 0) {
            CloseHandle(h);
            ft_unlink(tmp);
            return false;
        }
        wrote += wr;
    }
    CloseHandle(h);
    if (!ft_rename_atomic(tmp, path)) {
        ft_unlink(tmp);
        return false;
    }
    return true;
}

static bool ft_read_small_file(const char *path, char *out, size_t cap) {
    ft_fd fd = ft_open_ro(path);
    if (fd == FT_INVALID_FD) return false;
    DWORD rd = 0;
    BOOL ok = ReadFile(fd, out, (DWORD)(cap - 1), &rd, NULL);
    ft_close(fd);
    if (!ok || rd == 0) return false;
    out[rd] = '\0';
    return true;
}

static double ft_now_sec(void) {
    static LARGE_INTEGER freq = {0};
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER cnt;
    QueryPerformanceCounter(&cnt);
    return (double)cnt.QuadPart / (double)freq.QuadPart;
}

static void *ft_dlopen_dav1d(void) {
    static const char *const names[] = {
        "libdav1d-7.dll", "dav1d-7.dll", "dav1d.dll", "libdav1d.dll"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        HMODULE h = LoadLibraryA(names[i]);
        if (h) return (void *)h;
    }
    return NULL;
}
static void *ft_dlsym(void *h, const char *sym) {
    return (void *)GetProcAddress((HMODULE)h, sym);
}
static void ft_dlclose(void *h) {
    if (h) FreeLibrary((HMODULE)h);
}

#else /* POSIX: Linux / macOS / BSD */

typedef int ft_fd;
#  define FT_INVALID_FD (-1)
typedef pid_t ft_pid;

static ft_fd ft_open_ro(const char *path) {
    return open(path, O_RDONLY);
}
static void ft_close(ft_fd fd) {
    if (fd >= 0) close(fd);
}
static bool ft_fsize(ft_fd fd, uint64_t *out) {
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size < 0) return false;
    *out = (uint64_t)st.st_size;
    return true;
}
static int64_t pread_full(ft_fd fd, void *buf, size_t n, uint64_t off) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, p + got, n - got, (off_t)(off + got));
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    return (int64_t)got;
}
static bool ft_rename_atomic(const char *from, const char *to) {
    return rename(from, to) == 0;
}
static void ft_unlink(const char *path) {
    (void)unlink(path);
}
static bool ft_write_file_atomic(const char *path, const void *data, size_t len) {
    char tmp[4200];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    const uint8_t *p = (const uint8_t *)data;
    size_t wrote = 0;
    while (wrote < len) {
        ssize_t r = write(fd, p + wrote, len - wrote);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            return false;
        }
        wrote += (size_t)r;
    }
    close(fd);
    if (!ft_rename_atomic(tmp, path)) {
        unlink(tmp);
        return false;
    }
    return true;
}
static bool ft_read_small_file(const char *path, char *out, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    if (n <= 0) return false;
    out[n] = '\0';
    return true;
}
static double ft_now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
static void *ft_dlopen_dav1d(void) {
#  if defined(__APPLE__)
    static const char *const names[] = {
        "libdav1d.7.dylib",
        "/opt/homebrew/lib/libdav1d.7.dylib",
        "/usr/local/lib/libdav1d.7.dylib",
        "libdav1d.dylib",
    };
#  else
    static const char *const names[] = {
        "libdav1d.so.7",
        "/usr/lib64/libdav1d.so.7",
        "/usr/lib/x86_64-linux-gnu/libdav1d.so.7",
        "/usr/lib/aarch64-linux-gnu/libdav1d.so.7",
        "/usr/lib/libdav1d.so.7",
    };
#  endif
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        void *h = dlopen(names[i], RTLD_LAZY | RTLD_LOCAL);
        if (h) return h;
    }
    return NULL;
}
static void *ft_dlsym(void *h, const char *sym) { return dlsym(h, sym); }
static void ft_dlclose(void *h) { if (h) dlclose(h); }

#endif

/* ---------------- Endian helpers ---------------- */

static inline uint16_t be16(const uint8_t *p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}
static inline uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static inline uint64_t be64(const uint8_t *p) {
    return ((uint64_t)be32(p) << 32) | be32(p + 4);
}
static inline void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}
static inline void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}
static inline void put_le64(uint8_t *p, uint64_t v) {
    put_le32(p, (uint32_t)(v & 0xffffffffu));
    put_le32(p + 4, (uint32_t)(v >> 32));
}
static inline int clamp_u8(int v) {
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

/* ---------------- libdav1d ABI (system header OR runtime dlopen API 7.x) ---------------- */

#if defined(FASTTHUMB_USE_SYSTEM_DAV1D)
#  include <dav1d/dav1d.h>

typedef struct Dav1dAPI {
    Dav1dContext *ctx;
    bool ready;
} Dav1dAPI;

static void dav1d_free_cb(const uint8_t *buf, void *cookie) {
    (void)cookie;
    free((void *)buf);
}

static bool dav1d_init(Dav1dAPI *d) {
    memset(d, 0, sizeof(*d));
    Dav1dSettings s;
    dav1d_default_settings(&s);
    s.n_threads = 1;
    s.max_frame_delay = 1;
    s.apply_grain = 0;
    s.all_layers = 0;
    s.output_invisible_frames = 0;
    s.inloop_filters = DAV1D_INLOOPFILTER_NONE;
    s.decode_frame_type = DAV1D_DECODEFRAMETYPE_ALL;
    s.logger.callback = NULL;
    int rc = dav1d_open(&d->ctx, &s);
    if (rc < 0 || !d->ctx) {
        fprintf(stderr, "fastthumb: dav1d_open failed (%d); falling back to ffmpeg -threads 1\n", rc);
        d->ctx = NULL;
        return false;
    }
    d->ready = true;
    return true;
}

static void dav1d_destroy(Dav1dAPI *d) {
    if (d->ctx) dav1d_close(&d->ctx);
    memset(d, 0, sizeof(*d));
}

#  define FT_DAV1D_SEND(d, in)       dav1d_send_data((d)->ctx, (in))
#  define FT_DAV1D_GET(d, out)       dav1d_get_picture((d)->ctx, (out))
#  define FT_DAV1D_PIC_UNREF(d, p)   dav1d_picture_unref((p))
#  define FT_DAV1D_DATA_UNREF(d, p)  dav1d_data_unref((p))
#  define FT_DAV1D_DATA_WRAP(d, b, ptr, sz, cb, ck) dav1d_data_wrap((b), (ptr), (sz), (cb), (ck))
#  define FT_DAV1D_FLUSH(d)          dav1d_flush((d)->ctx)
#  define FT_DAV1D_MODE              "system-headers"
#  define FT_DAV1D_VER_API()         dav1d_version_api()

#else /* Runtime dlopen/LoadLibrary (zero -devel headers required; targets API major 7) */

typedef struct Dav1dRef Dav1dRef;
typedef struct Dav1dContext Dav1dContext;
typedef struct Dav1dSequenceHeader Dav1dSequenceHeader;
typedef struct Dav1dFrameHeader Dav1dFrameHeader;
typedef struct Dav1dContentLightLevel Dav1dContentLightLevel;
typedef struct Dav1dMasteringDisplay Dav1dMasteringDisplay;
typedef struct Dav1dITUTT35 Dav1dITUTT35;

typedef struct Dav1dUserData {
    const uint8_t *data;
    Dav1dRef *ref;
} Dav1dUserData;

typedef struct Dav1dDataProps {
    int64_t timestamp;
    int64_t duration;
    int64_t offset;
    size_t size;
    Dav1dUserData user_data;
} Dav1dDataProps;

typedef struct Dav1dData {
    const uint8_t *data;
    size_t sz;
    Dav1dRef *ref;
    Dav1dDataProps m;
} Dav1dData;

enum Dav1dPixelLayout {
    DAV1D_PIXEL_LAYOUT_I400 = 0,
    DAV1D_PIXEL_LAYOUT_I420 = 1,
    DAV1D_PIXEL_LAYOUT_I422 = 2,
    DAV1D_PIXEL_LAYOUT_I444 = 3,
};

typedef struct Dav1dPictureParameters {
    int w;
    int h;
    enum Dav1dPixelLayout layout;
    int bpc;
} Dav1dPictureParameters;

typedef struct Dav1dPicture {
    Dav1dSequenceHeader *seq_hdr;
    Dav1dFrameHeader *frame_hdr;
    void *data[3];
    ptrdiff_t stride[2];
    Dav1dPictureParameters p;
    Dav1dDataProps m;
    Dav1dContentLightLevel *content_light;
    Dav1dMasteringDisplay *mastering_display;
    Dav1dITUTT35 *itut_t35;
    size_t n_itut_t35;
    uintptr_t reserved[4];
    Dav1dRef *frame_hdr_ref;
    Dav1dRef *seq_hdr_ref;
    Dav1dRef *content_light_ref;
    Dav1dRef *mastering_display_ref;
    Dav1dRef *itut_t35_ref;
    uintptr_t reserved_ref[4];
    Dav1dRef *ref;
    void *allocator_data;
} Dav1dPicture;

typedef struct Dav1dPicAllocator {
    void *cookie;
    int (*alloc_picture_callback)(Dav1dPicture *pic, void *cookie);
    void (*release_picture_callback)(Dav1dPicture *pic, void *cookie);
} Dav1dPicAllocator;

typedef struct Dav1dLogger {
    void *cookie;
    void (*callback)(void *cookie, const char *format, va_list ap);
} Dav1dLogger;

typedef struct Dav1dSettings {
    int n_threads;
    int max_frame_delay;
    int apply_grain;
    int operating_point;
    int all_layers;
    unsigned frame_size_limit;
    Dav1dPicAllocator allocator;
    Dav1dLogger logger;
    int strict_std_compliance;
    int output_invisible_frames;
    int inloop_filters;
    int decode_frame_type;
    uintptr_t reserved[6];
} Dav1dSettings;

typedef struct Dav1dAPI {
    void *handle;
    Dav1dContext *ctx;
    void (*default_settings)(Dav1dSettings *s);
    int (*open)(Dav1dContext **c_out, const Dav1dSettings *s);
    void (*close)(Dav1dContext **c_out);
    int (*send_data)(Dav1dContext *c, Dav1dData *in);
    int (*get_picture)(Dav1dContext *c, Dav1dPicture *out);
    void (*picture_unref)(Dav1dPicture *p);
    void (*data_unref)(Dav1dData *in);
    int (*data_wrap)(Dav1dData *buf, const uint8_t *ptr, size_t sz,
                     void (*free_callback)(const uint8_t *buf, void *cookie), void *cookie);
    void (*flush)(Dav1dContext *c);
    unsigned (*version_api)(void);
} Dav1dAPI;

static void dav1d_free_cb(const uint8_t *buf, void *cookie) {
    (void)cookie;
    free((void *)buf);
}

static bool dav1d_init(Dav1dAPI *d) {
    memset(d, 0, sizeof(*d));
    d->handle = ft_dlopen_dav1d();
    if (!d->handle) {
        fprintf(stderr, "fastthumb: libdav1d runtime library not found; falling back to ffmpeg -threads 1\n");
        return false;
    }

#define LOAD_DAV1D_SYM(dst, h, name) do { \
    void *_sym_p = ft_dlsym((h), (name)); \
    memcpy(&(dst), &_sym_p, sizeof(dst)); \
} while (0)

    LOAD_DAV1D_SYM(d->default_settings, d->handle, "dav1d_default_settings");
    LOAD_DAV1D_SYM(d->open, d->handle, "dav1d_open");
    LOAD_DAV1D_SYM(d->close, d->handle, "dav1d_close");
    LOAD_DAV1D_SYM(d->send_data, d->handle, "dav1d_send_data");
    LOAD_DAV1D_SYM(d->get_picture, d->handle, "dav1d_get_picture");
    LOAD_DAV1D_SYM(d->picture_unref, d->handle, "dav1d_picture_unref");
    LOAD_DAV1D_SYM(d->data_unref, d->handle, "dav1d_data_unref");
    LOAD_DAV1D_SYM(d->data_wrap, d->handle, "dav1d_data_wrap");
    LOAD_DAV1D_SYM(d->flush, d->handle, "dav1d_flush");
    LOAD_DAV1D_SYM(d->version_api, d->handle, "dav1d_version_api");
#undef LOAD_DAV1D_SYM

    if (!d->default_settings || !d->open || !d->close || !d->send_data ||
        !d->get_picture || !d->picture_unref || !d->data_unref ||
        !d->data_wrap || !d->flush || !d->version_api) {
        fprintf(stderr, "fastthumb: libdav1d missing expected symbols; falling back to ffmpeg -threads 1\n");
        ft_dlclose(d->handle);
        d->handle = NULL;
        return false;
    }

    unsigned api = d->version_api();
    unsigned api_major = api >> 16;
    if (api_major != 7) {
        fprintf(stderr,
                "fastthumb: libdav1d API v%u.%u found (dlopen path expects v7.x); "
                "falling back to ffmpeg -threads 1. Rebuild with -DFASTTHUMB_SYSTEM_DAV1D=ON "
                "(requires dav1d headers) for direct decode.\n",
                api_major, (api >> 8) & 0xffu);
        ft_dlclose(d->handle);
        d->handle = NULL;
        return false;
    }

    Dav1dSettings s;
    memset(&s, 0, sizeof(s));
    d->default_settings(&s);
    s.n_threads = 1;
    s.max_frame_delay = 1;
    s.apply_grain = 0;
    s.all_layers = 0;
    s.output_invisible_frames = 0;
    s.inloop_filters = 0;    /* skip deblock/CDEF/LR for fast tiny thumbnails */
    s.decode_frame_type = 0; /* ALL: handles hidden keyframes + show_existing_frame */
    s.logger.callback = NULL;

    int rc = d->open(&d->ctx, &s);
    if (rc < 0 || !d->ctx) {
        fprintf(stderr, "fastthumb: dav1d_open failed (%d); falling back to ffmpeg -threads 1\n", rc);
        ft_dlclose(d->handle);
        d->handle = NULL;
        return false;
    }
    return true;
}

static void dav1d_destroy(Dav1dAPI *d) {
    if (d->ctx && d->close) d->close(&d->ctx);
    if (d->handle) ft_dlclose(d->handle);
    memset(d, 0, sizeof(*d));
}

#  define FT_DAV1D_SEND(d, in)       (d)->send_data((d)->ctx, (in))
#  define FT_DAV1D_GET(d, out)       (d)->get_picture((d)->ctx, (out))
#  define FT_DAV1D_PIC_UNREF(d, p)   (d)->picture_unref((p))
#  define FT_DAV1D_DATA_UNREF(d, p)  (d)->data_unref((p))
#  define FT_DAV1D_DATA_WRAP(d, b, ptr, sz, cb, ck) (d)->data_wrap((b), (ptr), (sz), (cb), (ck))
#  define FT_DAV1D_FLUSH(d)          (d)->flush((d)->ctx)
#  define FT_DAV1D_MODE              "dlopen-v7"
#  define FT_DAV1D_VER_API(d)        (d)->version_api()

#endif /* FASTTHUMB_USE_SYSTEM_DAV1D */

/* ---------------- YUV -> BGRA box-average scaler ---------------- */

typedef struct FrameTransform {
    int out_w;
    int out_h;
    int rotate;
    bool hflip;
    bool vflip;
    bool tonemap;
    double par;
} FrameTransform;

static inline void sample_yuv(const Dav1dPicture *pic, int sx, int sy,
                              int *y_out, int *u_out, int *v_out) {
    int w = pic->p.w, h = pic->p.h;
    if (sx < 0) sx = 0; else if (sx >= w) sx = w - 1;
    if (sy < 0) sy = 0; else if (sy >= h) sy = h - 1;

    int cx = sx, cy = sy;
    if (pic->p.layout == DAV1D_PIXEL_LAYOUT_I420) {
        cx = sx >> 1; cy = sy >> 1;
    } else if (pic->p.layout == DAV1D_PIXEL_LAYOUT_I422) {
        cx = sx >> 1; cy = sy;
    }

    int bpc = pic->p.bpc;
    if (bpc <= 8) {
        const uint8_t *yp = (const uint8_t *)pic->data[0];
        *y_out = yp[(ptrdiff_t)sy * pic->stride[0] + sx];
        if (pic->p.layout == DAV1D_PIXEL_LAYOUT_I400) {
            *u_out = 128; *v_out = 128;
        } else {
            const uint8_t *up = (const uint8_t *)pic->data[1];
            const uint8_t *vp = (const uint8_t *)pic->data[2];
            ptrdiff_t cs = pic->stride[1];
            *u_out = up[(ptrdiff_t)cy * cs + cx];
            *v_out = vp[(ptrdiff_t)cy * cs + cx];
        }
    } else {
        int shift = bpc - 8;
        const uint16_t *yp = (const uint16_t *)((const uint8_t *)pic->data[0] + (ptrdiff_t)sy * pic->stride[0]);
        *y_out = yp[sx] >> shift;
        if (pic->p.layout == DAV1D_PIXEL_LAYOUT_I400) {
            *u_out = 128; *v_out = 128;
        } else {
            const uint16_t *up = (const uint16_t *)((const uint8_t *)pic->data[1] + (ptrdiff_t)cy * pic->stride[1]);
            const uint16_t *vp = (const uint16_t *)((const uint8_t *)pic->data[2] + (ptrdiff_t)cy * pic->stride[1]);
            *u_out = up[cx] >> shift;
            *v_out = vp[cx] >> shift;
        }
    }
}

static void fit_dims(int sw, int sh, const FrameTransform *tf, int *tw_out, int *th_out) {
    double par = (tf->par > 0.01 && tf->par < 100.0) ? tf->par : 1.0;
    double dw = (double)sw * par, dh = (double)sh;
    int rot = ((tf->rotate % 360) + 360) % 360;
    if (rot == 90 || rot == 270) { double tmp = dw; dw = dh; dh = tmp; }
    int tw, th;
    if (dw / dh > (double)tf->out_w / (double)tf->out_h) {
        tw = tf->out_w;
        th = (int)floor(dh * (double)tw / dw + 0.5);
    } else {
        th = tf->out_h;
        tw = (int)floor(dw * (double)th / dh + 0.5);
    }
    *tw_out = tw < 1 ? 1 : tw;
    *th_out = th < 1 ? 1 : th;
}

static uint8_t *scale_dav1d_to_bgra(const Dav1dPicture *pic, const FrameTransform *tf,
                                    int *res_w, int *res_h) {
    int sw = pic->p.w, sh = pic->p.h;
    if (sw <= 0 || sh <= 0 || tf->out_w <= 0 || tf->out_h <= 0) return NULL;

    int tw = 0, th = 0;
    fit_dims(sw, sh, tf, &tw, &th);
    int rot = ((tf->rotate % 360) + 360) % 360;

    uint8_t *out = (uint8_t *)malloc((size_t)tw * (size_t)th * 4);
    if (!out) return NULL;

    bool hd = (sw >= 1280 || sh >= 720);
    int pre_w = (rot == 90 || rot == 270) ? th : tw;
    int pre_h = (rot == 90 || rot == 270) ? tw : th;
    double step_x = (double)sw / (double)pre_w;
    double step_y = (double)sh / (double)pre_h;

    /* Adaptive 1..4 tap box average per axis (keeps 4K->200px thumbs crisp) */
    int tx_n = step_x >= 8.0 ? 4 : (step_x >= 3.0 ? 3 : (step_x >= 1.5 ? 2 : 1));
    int ty_n = step_y >= 8.0 ? 4 : (step_y >= 3.0 ? 3 : (step_y >= 1.5 ? 2 : 1));
    int total_taps = tx_n * ty_n;

    for (int dy = 0; dy < th; dy++) {
        for (int dx = 0; dx < tw; dx++) {
            int px, py;
            if (rot == 90) { px = dy; py = pre_h - 1 - dx; }
            else if (rot == 180) { px = pre_w - 1 - dx; py = pre_h - 1 - dy; }
            else if (rot == 270) { px = pre_w - 1 - dy; py = dx; }
            else { px = dx; py = dy; }
            if (tf->hflip) px = pre_w - 1 - px;
            if (tf->vflip) py = pre_h - 1 - py;

            int sy_sum = 0, su_sum = 0, sv_sum = 0;
            double x0 = (double)px * step_x;
            double y0 = (double)py * step_y;
            for (int ty = 0; ty < ty_n; ty++) {
                int sy = (int)(y0 + ((double)ty + 0.5) * step_y / (double)ty_n);
                for (int tx = 0; tx < tx_n; tx++) {
                    int sx = (int)(x0 + ((double)tx + 0.5) * step_x / (double)tx_n);
                    int yy, uu, vv;
                    sample_yuv(pic, sx, sy, &yy, &uu, &vv);
                    sy_sum += yy;
                    su_sum += uu;
                    sv_sum += vv;
                }
            }
            int y = sy_sum / total_taps;
            int u = su_sum / total_taps - 128;
            int v = sv_sum / total_taps - 128;

            int c = (y - 16) * 298;
            int r, g, b;
            if (hd) {
                r = (c + 459 * v + 128) >> 8;
                g = (c - 55 * u - 136 * v + 128) >> 8;
                b = (c + 541 * u + 128) >> 8;
            } else {
                r = (c + 409 * v + 128) >> 8;
                g = (c - 100 * u - 208 * v + 128) >> 8;
                b = (c + 516 * u + 128) >> 8;
            }

            size_t idx = ((size_t)dy * (size_t)tw + (size_t)dx) * 4;
            out[idx + 0] = (uint8_t)clamp_u8(b);
            out[idx + 1] = (uint8_t)clamp_u8(g);
            out[idx + 2] = (uint8_t)clamp_u8(r);
            out[idx + 3] = 255;
        }
    }

    *res_w = tw;
    *res_h = th;
    return out;
}

/* ---------------- Sparse MP4 / MOV / M4V reader ---------------- */

typedef enum CodecKind {
    CODEC_NONE = 0,
    CODEC_AV1,
    CODEC_H264,
    CODEC_HEVC,
    CODEC_VP9,
    CODEC_VP8,
} CodecKind;

typedef struct SttsEntry {
    uint32_t count;
    uint32_t delta;
} SttsEntry;

typedef struct SttsCheckpoint {
    uint32_t entry_idx;
    uint64_t start_ts;
    uint64_t start_sample;
} SttsCheckpoint;

typedef struct StscCheckpoint {
    uint32_t entry_idx;
    uint32_t first_chunk;
    uint64_t first_sample;
} StscCheckpoint;

typedef struct Mp4Index {
    ft_fd fd;
    uint64_t file_size;
    uint64_t moov_size;
    CodecKind codec;
    char fourcc[5];
    uint32_t width, height;
    int rotate;
    double par;
    uint32_t timescale;
    uint64_t duration_ts;
    double duration_sec;

    uint8_t *codec_cfg;
    size_t codec_cfg_len;
    uint8_t nal_len_size;

    SttsEntry *stts;
    uint32_t stts_count;
    SttsCheckpoint *stts_cp;
    uint32_t stts_cp_count;
    uint64_t stts_off;
    uint32_t stts_total_entries;

    uint32_t *stss;
    uint32_t stss_count;
    bool has_stss;

    uint64_t stsc_data_off;
    uint32_t stsc_count;
    StscCheckpoint *stsc_cp;
    uint32_t stsc_cp_count;

    uint32_t stsz_const_size;
    uint64_t stsz_data_off;
    uint32_t stsz_count;

    uint64_t chunk_off_data_off;
    uint32_t chunk_off_count;
    bool chunk_off_64;
} Mp4Index;

#define STSC_CP_STRIDE 2048
#define STTS_CP_STRIDE 1024

static void mp4_free(Mp4Index *m) {
    ft_close(m->fd);
    free(m->codec_cfg);
    free(m->stts);
    free(m->stts_cp);
    free(m->stss);
    free(m->stsc_cp);
    memset(m, 0, sizeof(*m));
    m->fd = FT_INVALID_FD;
}

static bool mp4_read_box_hdr(ft_fd fd, uint64_t pos, uint64_t limit,
                             uint64_t *box_size, uint64_t *hdr_len, char type[5]) {
    if (pos + 8 > limit) return false;
    uint8_t h[16];
    if (pread_full(fd, h, 8, pos) != 8) return false;
    uint64_t sz = be32(h);
    uint64_t hl = 8;
    memcpy(type, h + 4, 4);
    type[4] = '\0';
    if (sz == 1) {
        if (pos + 16 > limit) return false;
        if (pread_full(fd, h + 8, 8, pos + 8) != 8) return false;
        sz = be64(h + 8);
        hl = 16;
    } else if (sz == 0) {
        sz = limit - pos;
    }
    if (sz < hl || pos + sz > limit) return false;
    *box_size = sz;
    *hdr_len = hl;
    return true;
}

static int parse_tkhd_rotation(const uint8_t *buf, size_t len) {
    if (len < 4) return 0;
    uint8_t ver = buf[0];
    size_t mat_off = (ver == 1 ? 36 : 24) + 16;
    if (len < mat_off + 36) return 0;
    int32_t a = (int32_t)be32(buf + mat_off);
    int32_t b = (int32_t)be32(buf + mat_off + 4);
    if (a == 0 && b > 0) return 90;
    if (a < 0 && b == 0) return 180;
    if (a == 0 && b < 0) return 270;
    return 0;
}

static bool mp4_parse_sample_entry(Mp4Index *m, uint64_t start, uint64_t end) {
    if (end - start < 16) return false;
    uint8_t b[8];
    if (pread_full(m->fd, b, 8, start) != 8) return false;
    uint32_t cnt = be32(b + 4);
    uint64_t pos = start + 8;
    for (uint32_t i = 0; i < cnt && pos + 8 <= end; i++) {
        uint64_t sz, hl;
        char t[5];
        if (!mp4_read_box_hdr(m->fd, pos, end, &sz, &hl, t)) break;
        if (sz >= hl + 78) {
            uint8_t ve[78];
            if (pread_full(m->fd, ve, 78, pos + hl) == 78) {
                m->width = be16(ve + 24);
                m->height = be16(ve + 26);
                memcpy(m->fourcc, t, 5);
                if (strcmp(t, "av01") == 0) m->codec = CODEC_AV1;
                else if (strcmp(t, "avc1") == 0 || strcmp(t, "avc3") == 0) m->codec = CODEC_H264;
                else if (strcmp(t, "hvc1") == 0 || strcmp(t, "hev1") == 0) m->codec = CODEC_HEVC;
                else if (strcmp(t, "vp09") == 0) m->codec = CODEC_VP9;
                else if (strcmp(t, "vp08") == 0) m->codec = CODEC_VP8;
                else m->codec = CODEC_NONE;

                uint64_t sp = pos + hl + 78, se = pos + sz;
                while (sp + 8 <= se) {
                    uint64_t csz, chl;
                    char ct[5];
                    if (!mp4_read_box_hdr(m->fd, sp, se, &csz, &chl, ct)) break;
                    uint64_t dlen = csz - chl;
                    if (strcmp(ct, "av1C") == 0 && dlen > 4 && dlen <= 65536) {
                        free(m->codec_cfg);
                        m->codec_cfg_len = (size_t)(dlen - 4);
                        m->codec_cfg = (uint8_t *)malloc(m->codec_cfg_len);
                        if (m->codec_cfg)
                            (void)pread_full(m->fd, m->codec_cfg, m->codec_cfg_len, sp + chl + 4);
                    } else if (strcmp(ct, "avcC") == 0 && dlen >= 7 && dlen <= 65536) {
                        free(m->codec_cfg);
                        m->codec_cfg_len = (size_t)dlen;
                        m->codec_cfg = (uint8_t *)malloc(m->codec_cfg_len);
                        if (m->codec_cfg && pread_full(m->fd, m->codec_cfg, m->codec_cfg_len, sp + chl) == (int64_t)dlen)
                            m->nal_len_size = (m->codec_cfg[4] & 0x03) + 1;
                    } else if (strcmp(ct, "hvcC") == 0 && dlen >= 23 && dlen <= 65536) {
                        free(m->codec_cfg);
                        m->codec_cfg_len = (size_t)dlen;
                        m->codec_cfg = (uint8_t *)malloc(m->codec_cfg_len);
                        if (m->codec_cfg && pread_full(m->fd, m->codec_cfg, m->codec_cfg_len, sp + chl) == (int64_t)dlen)
                            m->nal_len_size = (m->codec_cfg[21] & 0x03) + 1;
                    } else if (strcmp(ct, "vpcC") == 0 && dlen >= 12 && dlen <= 4096) {
                        free(m->codec_cfg);
                        m->codec_cfg_len = (size_t)dlen;
                        m->codec_cfg = (uint8_t *)malloc(m->codec_cfg_len);
                        if (m->codec_cfg)
                            (void)pread_full(m->fd, m->codec_cfg, m->codec_cfg_len, sp + chl);
                    } else if (strcmp(ct, "pasp") == 0 && dlen >= 8) {
                        uint8_t pb[8];
                        if (pread_full(m->fd, pb, 8, sp + chl) == 8) {
                            uint32_t hsp = be32(pb), vsp = be32(pb + 4);
                            if (hsp > 0 && vsp > 0) m->par = (double)hsp / (double)vsp;
                        }
                    }
                    sp += csz;
                }
                return true;
            }
        }
        pos += sz;
    }
    return false;
}

static bool mp4_build_stsc_checkpoints(Mp4Index *m) {
    if (m->stsc_count == 0) return false;
    uint32_t cap = (m->stsc_count / STSC_CP_STRIDE) + 2;
    m->stsc_cp = (StscCheckpoint *)malloc((size_t)cap * sizeof(StscCheckpoint));
    if (!m->stsc_cp) return false;
    m->stsc_cp_count = 0;

    /* 64 KiB read buffer cuts pread() syscalls ~10x on huge 60fps MP4s */
    const uint32_t BATCH_MAX = 5460; /* 5460 * 12 = 65520 bytes */
    uint8_t *buf = (uint8_t *)malloc((size_t)BATCH_MAX * 12);
    if (!buf) return false;

    uint32_t idx = 0;
    uint64_t cum_sample = 1;
    uint32_t prev_first = 0, prev_spc = 0;
    bool ok = true;

    while (idx < m->stsc_count) {
        uint32_t batch = m->stsc_count - idx;
        if (batch > BATCH_MAX) batch = BATCH_MAX;
        size_t bytes = (size_t)batch * 12;
        if (pread_full(m->fd, buf, bytes, m->stsc_data_off + (uint64_t)idx * 12) != (int64_t)bytes) {
            ok = false;
            break;
        }
        for (uint32_t j = 0; j < batch; j++) {
            uint32_t cur_idx = idx + j;
            uint32_t first_chunk = be32(buf + j * 12);
            uint32_t spc = be32(buf + j * 12 + 4);
            if (cur_idx > 0) {
                if (first_chunk < prev_first) { ok = false; break; }
                cum_sample += (uint64_t)(first_chunk - prev_first) * (uint64_t)prev_spc;
            }
            if (cur_idx % STSC_CP_STRIDE == 0 && m->stsc_cp_count < cap) {
                m->stsc_cp[m->stsc_cp_count].entry_idx = cur_idx;
                m->stsc_cp[m->stsc_cp_count].first_chunk = first_chunk;
                m->stsc_cp[m->stsc_cp_count].first_sample = cum_sample;
                m->stsc_cp_count++;
            }
            prev_first = first_chunk;
            prev_spc = spc;
        }
        if (!ok) break;
        idx += batch;
    }
    free(buf);
    return ok && m->stsc_cp_count > 0;
}

static bool mp4_build_stts_checkpoints(Mp4Index *m) {
    if (m->stts_total_entries <= STTS_CP_STRIDE || m->stts_total_entries > 50000000u)
        return true;
    uint32_t cap = (m->stts_total_entries / STTS_CP_STRIDE) + 2;
    m->stts_cp = (SttsCheckpoint *)malloc((size_t)cap * sizeof(SttsCheckpoint));
    if (!m->stts_cp) return false;
    m->stts_cp_count = 0;

    const uint32_t BATCH_MAX = 8192; /* 8192 * 8 = 64 KiB read buffer */
    uint8_t *buf = (uint8_t *)malloc((size_t)BATCH_MAX * 8);
    if (!buf) { free(m->stts_cp); m->stts_cp = NULL; return false; }

    uint64_t cur_ts = 0, cur_sample = 1;
    uint32_t idx = 0;
    bool ok = true;
    while (idx < m->stts_total_entries) {
        uint32_t batch = m->stts_total_entries - idx;
        if (batch > BATCH_MAX) batch = BATCH_MAX;
        size_t bytes = (size_t)batch * 8;
        if (pread_full(m->fd, buf, bytes, m->stts_off + (uint64_t)idx * 8) != (int64_t)bytes) {
            ok = false;
            break;
        }
        for (uint32_t j = 0; j < batch; j++) {
            uint32_t cur_idx = idx + j;
            if (cur_idx % STTS_CP_STRIDE == 0 && m->stts_cp_count < cap) {
                m->stts_cp[m->stts_cp_count].entry_idx = cur_idx;
                m->stts_cp[m->stts_cp_count].start_ts = cur_ts;
                m->stts_cp[m->stts_cp_count].start_sample = cur_sample;
                m->stts_cp_count++;
            }
            uint32_t cnt = be32(buf + j * 8);
            uint32_t delta = be32(buf + j * 8 + 4);
            cur_ts += (uint64_t)cnt * (uint64_t)delta;
            cur_sample += cnt;
        }
        idx += batch;
    }
    free(buf);
    if (!ok || m->stts_cp_count == 0) {
        free(m->stts_cp);
        m->stts_cp = NULL;
        m->stts_cp_count = 0;
        return false;
    }
    return true;
}

static bool mp4_parse_stbl(Mp4Index *m, uint64_t start, uint64_t end) {
    uint64_t pos = start;
    while (pos + 8 <= end) {
        uint64_t sz, hl;
        char t[5];
        if (!mp4_read_box_hdr(m->fd, pos, end, &sz, &hl, t)) break;
        uint64_t ds = pos + hl, dl = sz - hl;

        if (strcmp(t, "stsd") == 0) {
            mp4_parse_sample_entry(m, ds, pos + sz);
        } else if (strcmp(t, "stts") == 0 && dl >= 8) {
            uint8_t h[8];
            if (pread_full(m->fd, h, 8, ds) == 8) {
                uint32_t cnt = be32(h + 4);
                if (dl >= 8 + (uint64_t)cnt * 8) {
                    m->stts_off = ds + 8;
                    m->stts_total_entries = cnt;
                    if (cnt > 0 && cnt <= STTS_CP_STRIDE) {
                        free(m->stts);
                        m->stts = (SttsEntry *)malloc((size_t)cnt * sizeof(SttsEntry));
                        uint8_t *raw = (uint8_t *)malloc((size_t)cnt * 8);
                        if (m->stts && raw && pread_full(m->fd, raw, (size_t)cnt * 8, ds + 8) == (int64_t)((size_t)cnt * 8)) {
                            for (uint32_t i = 0; i < cnt; i++) {
                                m->stts[i].count = be32(raw + i * 8);
                                m->stts[i].delta = be32(raw + i * 8 + 4);
                            }
                            m->stts_count = cnt;
                        }
                        free(raw);
                    }
                }
            }
        } else if (strcmp(t, "stss") == 0 && dl >= 8) {
            uint8_t h[8];
            if (pread_full(m->fd, h, 8, ds) == 8) {
                uint32_t cnt = be32(h + 4);
                if (cnt > 0 && cnt <= 4000000 && dl >= 8 + (uint64_t)cnt * 4) {
                    free(m->stss);
                    m->stss = (uint32_t *)malloc((size_t)cnt * sizeof(uint32_t));
                    uint8_t *raw = (uint8_t *)malloc((size_t)cnt * 4);
                    if (m->stss && raw && pread_full(m->fd, raw, (size_t)cnt * 4, ds + 8) == (int64_t)((size_t)cnt * 4)) {
                        for (uint32_t i = 0; i < cnt; i++)
                            m->stss[i] = be32(raw + i * 4);
                        m->stss_count = cnt;
                        m->has_stss = true;
                    }
                    free(raw);
                }
            }
        } else if (strcmp(t, "stsc") == 0 && dl >= 8) {
            uint8_t h[8];
            if (pread_full(m->fd, h, 8, ds) == 8) {
                uint32_t cnt = be32(h + 4);
                if (dl >= 8 + (uint64_t)cnt * 12) {
                    m->stsc_data_off = ds + 8;
                    m->stsc_count = cnt;
                }
            }
        } else if (strcmp(t, "stsz") == 0 && dl >= 12) {
            uint8_t h[12];
            if (pread_full(m->fd, h, 12, ds) == 12) {
                m->stsz_const_size = be32(h + 4);
                m->stsz_count = be32(h + 8);
                m->stsz_data_off = ds + 12;
                if (m->stsz_const_size == 0 && dl < 12 + (uint64_t)m->stsz_count * 4)
                    m->stsz_count = (uint32_t)((dl - 12) / 4);
            }
        } else if (strcmp(t, "stco") == 0 && dl >= 8) {
            uint8_t h[8];
            if (pread_full(m->fd, h, 8, ds) == 8) {
                uint32_t cnt = be32(h + 4);
                if (dl >= 8 + (uint64_t)cnt * 4) {
                    m->chunk_off_data_off = ds + 8;
                    m->chunk_off_count = cnt;
                    m->chunk_off_64 = false;
                }
            }
        } else if (strcmp(t, "co64") == 0 && dl >= 8) {
            uint8_t h[8];
            if (pread_full(m->fd, h, 8, ds) == 8) {
                uint32_t cnt = be32(h + 4);
                if (dl >= 8 + (uint64_t)cnt * 8) {
                    m->chunk_off_data_off = ds + 8;
                    m->chunk_off_count = cnt;
                    m->chunk_off_64 = true;
                }
            }
        }
        pos += sz;
    }
    return true;
}

static bool mp4_parse_trak(Mp4Index *m, uint64_t start, uint64_t end) {
    bool is_video = false;
    int rot = 0;
    uint32_t ts = 0;
    uint64_t dur = 0;
    uint64_t stbl_s = 0, stbl_e = 0;

    uint64_t pos = start;
    while (pos + 8 <= end) {
        uint64_t sz, hl;
        char t[5];
        if (!mp4_read_box_hdr(m->fd, pos, end, &sz, &hl, t)) break;
        if (strcmp(t, "tkhd") == 0) {
            uint8_t tb[128];
            size_t rlen = sz - hl < sizeof(tb) ? (size_t)(sz - hl) : sizeof(tb);
            if (pread_full(m->fd, tb, rlen, pos + hl) == (int64_t)rlen)
                rot = parse_tkhd_rotation(tb, rlen);
        } else if (strcmp(t, "mdia") == 0) {
            uint64_t mp = pos + hl, me = pos + sz;
            while (mp + 8 <= me) {
                uint64_t msz, mhl;
                char mt[5];
                if (!mp4_read_box_hdr(m->fd, mp, me, &msz, &mhl, mt)) break;
                if (strcmp(mt, "mdhd") == 0 && msz - mhl >= 24) {
                    uint8_t mb[36];
                    size_t rl = msz - mhl < 36 ? (size_t)(msz - mhl) : 36;
                    if (pread_full(m->fd, mb, rl, mp + mhl) == (int64_t)rl) {
                        if (mb[0] == 0 && rl >= 20) {
                            ts = be32(mb + 12); dur = be32(mb + 16);
                        } else if (mb[0] == 1 && rl >= 32) {
                            ts = be32(mb + 20); dur = be64(mb + 24);
                        }
                    }
                } else if (strcmp(mt, "hdlr") == 0 && msz - mhl >= 12) {
                    uint8_t hb[12];
                    if (pread_full(m->fd, hb, 12, mp + mhl) == 12 && memcmp(hb + 8, "vide", 4) == 0)
                        is_video = true;
                } else if (strcmp(mt, "minf") == 0) {
                    uint64_t np = mp + mhl, ne = mp + msz;
                    while (np + 8 <= ne) {
                        uint64_t nsz, nhl;
                        char nt[5];
                        if (!mp4_read_box_hdr(m->fd, np, ne, &nsz, &nhl, nt)) break;
                        if (strcmp(nt, "stbl") == 0) { stbl_s = np + nhl; stbl_e = np + nsz; }
                        np += nsz;
                    }
                }
                mp += msz;
            }
        }
        pos += sz;
    }

    if (!is_video || stbl_s == 0) return false;
    /* Reset per-track fields before parsing */
    free(m->codec_cfg); m->codec_cfg = NULL; m->codec_cfg_len = 0;
    free(m->stts); m->stts = NULL; m->stts_count = 0; m->stts_total_entries = 0; m->stts_off = 0;
    free(m->stts_cp); m->stts_cp = NULL; m->stts_cp_count = 0;
    free(m->stss); m->stss = NULL; m->stss_count = 0; m->has_stss = false;
    free(m->stsc_cp); m->stsc_cp = NULL; m->stsc_cp_count = 0;
    m->codec = CODEC_NONE;
    m->stsc_count = 0; m->stsz_count = 0; m->chunk_off_count = 0;
    m->rotate = rot; m->timescale = ts; m->duration_ts = dur;
    m->duration_sec = (ts > 0) ? ((double)dur / (double)ts) : 0.0;
    m->par = 1.0;

    mp4_parse_stbl(m, stbl_s, stbl_e);
    /* Skip 1-frame cover-art/poster tracks and unknown codecs when looking for the video track */
    if (m->stsc_count == 0 || m->stsz_count <= 1 || m->chunk_off_count == 0)
        return false;
    if (!mp4_build_stts_checkpoints(m))
        return false;
    return mp4_build_stsc_checkpoints(m);
}

static bool mp4_open(Mp4Index *m, const char *path) {
    memset(m, 0, sizeof(*m));
    m->fd = FT_INVALID_FD;
    m->par = 1.0;
    m->fd = ft_open_ro(path);
    if (m->fd == FT_INVALID_FD) return false;
    if (!ft_fsize(m->fd, &m->file_size) || m->file_size < 16) {
        mp4_free(m);
        return false;
    }

    uint64_t pos = 0, moov_s = 0, moov_e = 0;
    bool has_ftyp = false;
    while (pos + 8 <= m->file_size) {
        uint64_t sz, hl;
        char t[5];
        if (!mp4_read_box_hdr(m->fd, pos, m->file_size, &sz, &hl, t)) break;
        if (strcmp(t, "ftyp") == 0) has_ftyp = true;
        else if (strcmp(t, "moov") == 0) {
            m->moov_size = sz; moov_s = pos + hl; moov_e = pos + sz;
            break;
        }
        pos += sz;
    }
    if (!has_ftyp || moov_s == 0) { mp4_free(m); return false; }

    uint64_t p = moov_s;
    bool found = false;
    while (p + 8 <= moov_e) {
        uint64_t sz, hl;
        char t[5];
        if (!mp4_read_box_hdr(m->fd, p, moov_e, &sz, &hl, t)) break;
        if (strcmp(t, "trak") == 0 && mp4_parse_trak(m, p + hl, p + sz)) {
            found = true;
            break;
        }
        p += sz;
    }
    if (!found) { mp4_free(m); return false; }
    return true;
}

static uint32_t mp4_time_to_sample(const Mp4Index *m, double sec) {
    if (sec <= 0.0 || m->timescale == 0) return 1;
    uint64_t target = (uint64_t)(sec * (double)m->timescale);
    if (m->stts_count > 0) {
        uint64_t cur_ts = 0, cur_sample = 1;
        for (uint32_t i = 0; i < m->stts_count; i++) {
            uint64_t span = (uint64_t)m->stts[i].count * (uint64_t)m->stts[i].delta;
            if (cur_ts + span > target && m->stts[i].delta > 0) {
                uint64_t s = cur_sample + (target - cur_ts) / m->stts[i].delta;
                return s > m->stsz_count ? m->stsz_count : (uint32_t)s;
            }
            cur_ts += span;
            cur_sample += m->stts[i].count;
        }
        return m->stsz_count;
    }
    /* O(log K) binary search over sparse stts checkpoints + <= 8 KiB bounded disk read */
    uint32_t start_idx = 0;
    uint64_t cur_ts = 0, cur_sample = 1;
    uint32_t limit = m->stts_total_entries;
    if (m->stts_cp_count > 0) {
        uint32_t lo = 0, hi = m->stts_cp_count;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (m->stts_cp[mid].start_ts <= target) lo = mid + 1;
            else hi = mid;
        }
        uint32_t ci = lo > 0 ? lo - 1 : 0;
        start_idx = m->stts_cp[ci].entry_idx;
        cur_ts = m->stts_cp[ci].start_ts;
        cur_sample = m->stts_cp[ci].start_sample;
        limit = start_idx + STTS_CP_STRIDE;
        if (limit > m->stts_total_entries) limit = m->stts_total_entries;
    }
    uint8_t buf[8 * 256];
    for (uint32_t idx = start_idx; idx < limit; ) {
        uint32_t batch = limit - idx;
        if (batch > 256) batch = 256;
        if (pread_full(m->fd, buf, (size_t)batch * 8, m->stts_off + (uint64_t)idx * 8) != (int64_t)((size_t)batch * 8))
            break;
        for (uint32_t j = 0; j < batch; j++) {
            uint32_t cnt = be32(buf + j * 8), delta = be32(buf + j * 8 + 4);
            uint64_t span = (uint64_t)cnt * (uint64_t)delta;
            if (cur_ts + span > target && delta > 0) {
                uint64_t s = cur_sample + (target - cur_ts) / delta;
                return s > m->stsz_count ? m->stsz_count : (uint32_t)s;
            }
            cur_ts += span;
            cur_sample += cnt;
        }
        idx += batch;
    }
    return m->stsz_count;
}

static uint32_t mp4_nearest_keyframe(const Mp4Index *m, uint32_t target_sample) {
    if (!m->has_stss || m->stss_count == 0) return target_sample;
    uint32_t lo = 0, hi = m->stss_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (m->stss[mid] <= target_sample) lo = mid + 1;
        else hi = mid;
    }
    return m->stss[lo > 0 ? lo - 1 : 0];
}

static bool mp4_get_sample_size(const Mp4Index *m, uint32_t sample1, uint32_t *sz_out) {
    if (sample1 == 0 || sample1 > m->stsz_count) return false;
    if (m->stsz_const_size > 0) { *sz_out = m->stsz_const_size; return true; }
    uint8_t b[4];
    if (pread_full(m->fd, b, 4, m->stsz_data_off + (uint64_t)(sample1 - 1) * 4) != 4) return false;
    *sz_out = be32(b);
    return true;
}

static bool mp4_get_chunk_offset(const Mp4Index *m, uint32_t chunk1, uint64_t *off_out) {
    if (chunk1 == 0 || chunk1 > m->chunk_off_count) return false;
    if (m->chunk_off_64) {
        uint8_t b[8];
        if (pread_full(m->fd, b, 8, m->chunk_off_data_off + (uint64_t)(chunk1 - 1) * 8) != 8) return false;
        *off_out = be64(b);
    } else {
        uint8_t b[4];
        if (pread_full(m->fd, b, 4, m->chunk_off_data_off + (uint64_t)(chunk1 - 1) * 4) != 4) return false;
        *off_out = be32(b);
    }
    return true;
}

static bool mp4_locate_sample(const Mp4Index *m, uint32_t sample1,
                              uint64_t *offset_out, uint32_t *size_out) {
    if (sample1 == 0 || sample1 > m->stsz_count || m->stsc_cp_count == 0) return false;
    uint32_t lo = 0, hi = m->stsc_cp_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (m->stsc_cp[mid].first_sample <= sample1) lo = mid + 1;
        else hi = mid;
    }
    uint32_t ci = lo > 0 ? lo - 1 : 0;
    uint32_t entry_idx = m->stsc_cp[ci].entry_idx;
    uint32_t cur_chunk = m->stsc_cp[ci].first_chunk;
    uint64_t cur_sample = m->stsc_cp[ci].first_sample;

    uint32_t limit = entry_idx + STSC_CP_STRIDE + 1;
    if (limit > m->stsc_count) limit = m->stsc_count;
    uint32_t to_read = limit - entry_idx;
    uint8_t buf[12 * 256];
    uint32_t prev_first = cur_chunk, prev_spc = 1;
    bool have_prev = false;
    uint32_t found_chunk = 0, first_in_chunk = 0;

    for (uint32_t done = 0; done < to_read; ) {
        uint32_t batch = to_read - done;
        if (batch > 256) batch = 256;
        if (pread_full(m->fd, buf, (size_t)batch * 12,
                       m->stsc_data_off + (uint64_t)(entry_idx + done) * 12) != (int64_t)((size_t)batch * 12))
            return false;
        for (uint32_t j = 0; j < batch; j++) {
            uint32_t fc = be32(buf + j * 12), spc = be32(buf + j * 12 + 4);
            if (have_prev) {
                uint64_t span = (uint64_t)(fc - prev_first) * (uint64_t)prev_spc;
                if (sample1 < cur_sample + span) {
                    uint64_t delta = sample1 - cur_sample;
                    found_chunk = prev_first + (uint32_t)(delta / prev_spc);
                    first_in_chunk = (uint32_t)(cur_sample + (delta / prev_spc) * prev_spc);
                    goto located;
                }
                cur_sample += span;
            }
            prev_first = fc; prev_spc = spc; have_prev = true;
        }
        done += batch;
    }
    if (!have_prev || prev_spc == 0) return false;
    {
        uint64_t delta = sample1 - cur_sample;
        found_chunk = prev_first + (uint32_t)(delta / prev_spc);
        first_in_chunk = (uint32_t)(cur_sample + (delta / prev_spc) * prev_spc);
    }

located:;
    uint64_t coff = 0;
    if (!mp4_get_chunk_offset(m, found_chunk, &coff)) return false;

    uint64_t in_chunk_off = 0;
    if (sample1 > first_in_chunk) {
        if (m->stsz_const_size > 0) {
            in_chunk_off = (uint64_t)(sample1 - first_in_chunk) * m->stsz_const_size;
        } else {
            uint32_t n = sample1 - first_in_chunk, s = first_in_chunk;
            uint8_t sbuf[4 * 64];
            while (n > 0) {
                uint32_t b = n > 64 ? 64 : n;
                if (pread_full(m->fd, sbuf, (size_t)b * 4, m->stsz_data_off + (uint64_t)(s - 1) * 4) != (int64_t)((size_t)b * 4))
                    return false;
                for (uint32_t k = 0; k < b; k++) in_chunk_off += be32(sbuf + k * 4);
                s += b; n -= b;
            }
        }
    }

    uint32_t ssz = 0;
    if (!mp4_get_sample_size(m, sample1, &ssz) || ssz == 0 || ssz > 64u * 1024u * 1024u)
        return false;
    *offset_out = coff + in_chunk_off;
    *size_out = ssz;
    return (*offset_out + *size_out <= m->file_size);
}

static uint8_t *mp4_read_packet(const Mp4Index *m, uint64_t off, uint32_t sz) {
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) return NULL;
    if (pread_full(m->fd, buf, sz, off) != (int64_t)sz) { free(buf); return NULL; }
    return buf;
}

/* ---------------- Sparse Matroska / WebM reader ---------------- */

typedef struct MkvCue {
    uint64_t time_ns;
    uint64_t cluster_pos;
} MkvCue;

typedef struct MkvIndex {
    ft_fd fd;
    uint64_t file_size;
    uint64_t seg_data_off;
    uint64_t seg_end;
    uint64_t ts_scale;
    double duration_sec;
    uint64_t video_track_num;
    CodecKind codec;
    uint32_t width, height, disp_w, disp_h;
    uint8_t *codec_cfg;
    size_t codec_cfg_len;
    MkvCue *cues;
    uint32_t cues_count;
    uint64_t cues_off, tracks_off, info_off;
} MkvIndex;

static void mkv_free(MkvIndex *k) {
    ft_close(k->fd);
    free(k->codec_cfg);
    free(k->cues);
    memset(k, 0, sizeof(*k));
    k->fd = FT_INVALID_FD;
}

static bool ebml_read_vint(ft_fd fd, uint64_t pos, uint64_t limit,
                           uint64_t *val, uint64_t *raw_val, int *len_out) {
    if (pos >= limit) return false;
    uint8_t b0 = 0;
    if (pread_full(fd, &b0, 1, pos) != 1 || b0 == 0) return false;
    int len = 1;
    uint8_t mask = 0x80;
    while ((b0 & mask) == 0 && len <= 8) { mask >>= 1; len++; }
    if (len > 8 || pos + (uint64_t)len > limit) return false;
    uint8_t buf[8];
    buf[0] = b0;
    if (len > 1 && pread_full(fd, buf + 1, (size_t)(len - 1), pos + 1) != len - 1) return false;
    uint64_t raw = 0;
    for (int i = 0; i < len; i++) raw = (raw << 8) | buf[i];
    if (val) *val = raw & (((uint64_t)1 << (7 * len)) - 1);
    if (raw_val) *raw_val = raw;
    if (len_out) *len_out = len;
    return true;
}

static bool ebml_read_elem(ft_fd fd, uint64_t pos, uint64_t limit,
                           uint64_t *id, uint64_t *data_off, uint64_t *data_len,
                           uint64_t *next_pos) {
    int idl = 0, szl = 0;
    uint64_t rid = 0, sz = 0;
    if (!ebml_read_vint(fd, pos, limit, NULL, &rid, &idl)) return false;
    if (!ebml_read_vint(fd, pos + (uint64_t)idl, limit, &sz, NULL, &szl)) return false;
    uint64_t unknown = (((uint64_t)1 << (7 * szl)) - 1);
    *id = rid;
    *data_off = pos + (uint64_t)idl + (uint64_t)szl;
    if (sz == unknown) {
        *data_len = limit - *data_off;
        *next_pos = limit;
    } else {
        if (*data_off + sz > limit) return false;
        *data_len = sz;
        *next_pos = *data_off + sz;
    }
    return true;
}

static uint64_t ebml_read_uint(ft_fd fd, uint64_t off, uint64_t len) {
    if (len == 0 || len > 8) return 0;
    uint8_t b[8] = {0};
    if (pread_full(fd, b, (size_t)len, off) != (int64_t)len) return 0;
    uint64_t v = 0;
    for (uint64_t i = 0; i < len; i++) v = (v << 8) | b[i];
    return v;
}

static double ebml_read_float(ft_fd fd, uint64_t off, uint64_t len) {
    if (len == 4) {
        uint8_t b[4];
        if (pread_full(fd, b, 4, off) != 4) return 0.0;
        uint32_t u = be32(b); float f; memcpy(&f, &u, 4); return (double)f;
    } else if (len == 8) {
        uint8_t b[8];
        if (pread_full(fd, b, 8, off) != 8) return 0.0;
        uint64_t u = be64(b); double d; memcpy(&d, &u, 8); return d;
    }
    return 0.0;
}

static void mkv_parse_info(MkvIndex *k, uint64_t off, uint64_t end) {
    uint64_t p = off; double dur = 0.0;
    while (p < end) {
        uint64_t id, doff, dlen, np;
        if (!ebml_read_elem(k->fd, p, end, &id, &doff, &dlen, &np)) break;
        if (id == 0x2AD7B1) k->ts_scale = ebml_read_uint(k->fd, doff, dlen);
        else if (id == 0x4489) dur = ebml_read_float(k->fd, doff, dlen);
        p = np;
    }
    if (k->ts_scale == 0) k->ts_scale = 1000000;
    k->duration_sec = dur * ((double)k->ts_scale / 1e9);
}

static void mkv_parse_tracks(MkvIndex *k, uint64_t off, uint64_t end) {
    uint64_t p = off;
    while (p < end) {
        uint64_t id, doff, dlen, np;
        if (!ebml_read_elem(k->fd, p, end, &id, &doff, &dlen, &np)) break;
        if (id == 0xAE && k->video_track_num == 0) {
            uint64_t ep = doff, ee = doff + dlen;
            uint64_t tnum = 0, ttype = 0, pw = 0, ph = 0, dw = 0, dh = 0;
            char cid[64] = {0};
            uint8_t *cp = NULL; size_t cpl = 0;
            while (ep < ee) {
                uint64_t eid, ed, el, enp;
                if (!ebml_read_elem(k->fd, ep, ee, &eid, &ed, &el, &enp)) break;
                if (eid == 0xD7) tnum = ebml_read_uint(k->fd, ed, el);
                else if (eid == 0x83) ttype = ebml_read_uint(k->fd, ed, el);
                else if (eid == 0x86 && el < sizeof(cid)) {
                    (void)pread_full(k->fd, cid, (size_t)el, ed);
                    cid[el] = '\0';
                } else if (eid == 0x63A2 && el > 0 && el <= 65536) {
                    free(cp); cpl = (size_t)el; cp = (uint8_t *)malloc(cpl);
                    if (cp) (void)pread_full(k->fd, cp, cpl, ed);
                } else if (eid == 0xE0) {
                    uint64_t vp = ed, ve = ed + el;
                    while (vp < ve) {
                        uint64_t vid, vd, vl, vnp;
                        if (!ebml_read_elem(k->fd, vp, ve, &vid, &vd, &vl, &vnp)) break;
                        if (vid == 0xB0) pw = ebml_read_uint(k->fd, vd, vl);
                        else if (vid == 0xBA) ph = ebml_read_uint(k->fd, vd, vl);
                        else if (vid == 0x54B0) dw = ebml_read_uint(k->fd, vd, vl);
                        else if (vid == 0x54BA) dh = ebml_read_uint(k->fd, vd, vl);
                        vp = vnp;
                    }
                }
                ep = enp;
            }
            if (ttype == 1 && tnum > 0) {
                k->video_track_num = tnum;
                k->width = (uint32_t)pw; k->height = (uint32_t)ph;
                k->disp_w = (uint32_t)(dw ? dw : pw);
                k->disp_h = (uint32_t)(dh ? dh : ph);
                if (strcmp(cid, "V_AV1") == 0) k->codec = CODEC_AV1;
                else if (strcmp(cid, "V_VP9") == 0) k->codec = CODEC_VP9;
                else if (strcmp(cid, "V_VP8") == 0) k->codec = CODEC_VP8;
                else if (strcmp(cid, "V_MPEG4/ISO/AVC") == 0) k->codec = CODEC_H264;
                else if (strcmp(cid, "V_MPEGH/ISO/HEVC") == 0) k->codec = CODEC_HEVC;
                if (k->codec == CODEC_AV1 && cp && cpl > 4) {
                    k->codec_cfg_len = cpl - 4;
                    k->codec_cfg = (uint8_t *)malloc(k->codec_cfg_len);
                    if (k->codec_cfg) memcpy(k->codec_cfg, cp + 4, k->codec_cfg_len);
                }
                free(cp);
                return;
            }
            free(cp);
        }
        p = np;
    }
}

static void mkv_parse_seekhead(MkvIndex *k, uint64_t off, uint64_t end) {
    uint64_t p = off;
    while (p < end) {
        uint64_t id, doff, dlen, np;
        if (!ebml_read_elem(k->fd, p, end, &id, &doff, &dlen, &np)) break;
        if (id == 0x4DBB) {
            uint64_t sp = doff, se = doff + dlen, sid = 0, spos = 0;
            bool has_pos = false;
            while (sp < se) {
                uint64_t eid, ed, el, enp;
                if (!ebml_read_elem(k->fd, sp, se, &eid, &ed, &el, &enp)) break;
                if (eid == 0x53AB) sid = ebml_read_uint(k->fd, ed, el);
                else if (eid == 0x53AC) { spos = ebml_read_uint(k->fd, ed, el); has_pos = true; }
                sp = enp;
            }
            if (has_pos) {
                uint64_t abs = k->seg_data_off + spos;
                if (sid == 0x1C53BB6B && k->cues_off == 0) k->cues_off = abs;
                else if (sid == 0x1654AE6B && k->tracks_off == 0) k->tracks_off = abs;
                else if (sid == 0x1549A966 && k->info_off == 0) k->info_off = abs;
            }
        }
        p = np;
    }
}

static void mkv_parse_cues(MkvIndex *k, uint64_t off, uint64_t end) {
    uint32_t cap = 1024;
    k->cues = (MkvCue *)malloc((size_t)cap * sizeof(MkvCue));
    if (!k->cues) return;
    uint64_t p = off;
    while (p < end && k->cues_count < 2000000) {
        uint64_t id, doff, dlen, np;
        if (!ebml_read_elem(k->fd, p, end, &id, &doff, &dlen, &np)) break;
        if (id == 0xBB) {
            uint64_t cp = doff, ce = doff + dlen, ctime = 0, cpos = 0;
            bool has_time = false, has_track = false;
            while (cp < ce) {
                uint64_t eid, ed, el, enp;
                if (!ebml_read_elem(k->fd, cp, ce, &eid, &ed, &el, &enp)) break;
                if (eid == 0xB3) { ctime = ebml_read_uint(k->fd, ed, el); has_time = true; }
                else if (eid == 0xB7) {
                    uint64_t tp = ed, te = ed + el, tr = 0, clp = 0;
                    bool got_p = false;
                    while (tp < te) {
                        uint64_t tid, td, tl, tnp;
                        if (!ebml_read_elem(k->fd, tp, te, &tid, &td, &tl, &tnp)) break;
                        if (tid == 0xF7) tr = ebml_read_uint(k->fd, td, tl);
                        else if (tid == 0xF1) { clp = ebml_read_uint(k->fd, td, tl); got_p = true; }
                        tp = tnp;
                    }
                    if (tr == k->video_track_num && got_p) {
                        cpos = k->seg_data_off + clp; has_track = true;
                    }
                }
                cp = enp;
            }
            if (has_time && has_track) {
                if (k->cues_count >= cap) {
                    cap *= 2;
                    MkvCue *nc = (MkvCue *)realloc(k->cues, (size_t)cap * sizeof(MkvCue));
                    if (!nc) break;
                    k->cues = nc;
                }
                k->cues[k->cues_count].time_ns = ctime * k->ts_scale;
                k->cues[k->cues_count].cluster_pos = cpos;
                k->cues_count++;
            }
        }
        p = np;
    }
}

static bool mkv_open(MkvIndex *k, const char *path) {
    memset(k, 0, sizeof(*k));
    k->fd = FT_INVALID_FD;
    k->ts_scale = 1000000;
    k->fd = ft_open_ro(path);
    if (k->fd == FT_INVALID_FD) return false;
    if (!ft_fsize(k->fd, &k->file_size) || k->file_size < 16) { mkv_free(k); return false; }

    uint64_t id, doff, dlen, np;
    if (!ebml_read_elem(k->fd, 0, k->file_size, &id, &doff, &dlen, &np) || id != 0x1A45DFA3) {
        mkv_free(k); return false;
    }
    if (!ebml_read_elem(k->fd, np, k->file_size, &id, &doff, &dlen, &np) || id != 0x18538067) {
        mkv_free(k); return false;
    }
    k->seg_data_off = doff;
    k->seg_end = doff + dlen;

    uint64_t p = k->seg_data_off;
    while (p < k->seg_end) {
        uint64_t eid, ed, el, enp;
        if (!ebml_read_elem(k->fd, p, k->seg_end, &eid, &ed, &el, &enp)) break;
        if (eid == 0x114D9B74) mkv_parse_seekhead(k, ed, enp);
        else if (eid == 0x1549A966) mkv_parse_info(k, ed, enp);
        else if (eid == 0x1654AE6B) mkv_parse_tracks(k, ed, enp);
        else if (eid == 0x1C53BB6B && k->cues_off == 0) k->cues_off = p;
        else if (eid == 0x1F43B675) break;
        p = enp;
    }

    if (k->video_track_num == 0 && k->tracks_off > 0) {
        uint64_t eid, ed, el, enp;
        if (ebml_read_elem(k->fd, k->tracks_off, k->seg_end, &eid, &ed, &el, &enp) && eid == 0x1654AE6B)
            mkv_parse_tracks(k, ed, enp);
    }
    if (k->duration_sec == 0.0 && k->info_off > 0) {
        uint64_t eid, ed, el, enp;
        if (ebml_read_elem(k->fd, k->info_off, k->seg_end, &eid, &ed, &el, &enp) && eid == 0x1549A966)
            mkv_parse_info(k, ed, enp);
    }
    if (k->video_track_num == 0) { mkv_free(k); return false; }

    if ((k->codec == CODEC_AV1 || k->codec == CODEC_VP9 || k->codec == CODEC_VP8) && k->cues_off > 0) {
        uint64_t eid, ed, el, enp;
        if (ebml_read_elem(k->fd, k->cues_off, k->seg_end, &eid, &ed, &el, &enp) && eid == 0x1C53BB6B)
            mkv_parse_cues(k, ed, enp);
    }
    return true;
}

static uint32_t mkv_nearest_cue(const MkvIndex *k, double sec) {
    uint64_t target_ns = sec > 0.0 ? (uint64_t)(sec * 1e9) : 0;
    uint32_t lo = 0, hi = k->cues_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (k->cues[mid].time_ns <= target_ns) lo = mid + 1;
        else hi = mid;
    }
    return lo > 0 ? lo - 1 : 0;
}

static uint8_t *mkv_read_keyframe_at_cluster(const MkvIndex *k, uint64_t cpos, uint32_t *sz_out) {
    uint64_t cid, cd, cl, cnp;
    if (!ebml_read_elem(k->fd, cpos, k->seg_end, &cid, &cd, &cl, &cnp) || cid != 0x1F43B675)
        return NULL;

    uint64_t p = cd;
    int scanned = 0;
    while (p < cnp && scanned < 64) {
        uint64_t eid, ed, el, enp;
        if (!ebml_read_elem(k->fd, p, cnp, &eid, &ed, &el, &enp)) break;
        uint64_t blk_off = 0, blk_len = 0;
        bool is_simple = false;
        if (eid == 0xA3) { blk_off = ed; blk_len = el; is_simple = true; }
        else if (eid == 0xA0) {
            uint64_t bp = ed;
            while (bp < enp) {
                uint64_t bid, bd, bl, bnp;
                if (!ebml_read_elem(k->fd, bp, enp, &bid, &bd, &bl, &bnp)) break;
                if (bid == 0xA1) { blk_off = bd; blk_len = bl; break; }
                bp = bnp;
            }
        }
        if (blk_len > 4 && blk_len <= 32u * 1024u * 1024u) {
            uint64_t tr = 0; int trl = 0;
            if (ebml_read_vint(k->fd, blk_off, blk_off + blk_len, &tr, NULL, &trl) &&
                tr == k->video_track_num && (uint64_t)(trl + 3) < blk_len) {
                uint8_t hdr[3];
                if (pread_full(k->fd, hdr, 3, blk_off + (uint64_t)trl) == 3) {
                    uint8_t flags = hdr[2];
                    int lacing = (flags >> 1) & 0x03;
                    bool keyframe = is_simple ? ((flags & 0x80) != 0) : true;
                    if (keyframe && lacing == 0) {
                        uint64_t pay_off = blk_off + (uint64_t)trl + 3;
                        uint32_t pay_len = (uint32_t)(blk_len - (uint64_t)trl - 3);
                        uint8_t *buf = (uint8_t *)malloc(pay_len);
                        if (!buf) return NULL;
                        if (pread_full(k->fd, buf, pay_len, pay_off) != (int64_t)pay_len) {
                            free(buf); return NULL;
                        }
                        *sz_out = pay_len;
                        return buf;
                    }
                }
            }
            scanned++;
        }
        p = enp;
    }
    return NULL;
}

/* ---------------- Direct libdav1d single-keyframe decode ---------------- */

static uint8_t *decode_av1_packet(Dav1dAPI *d, const uint8_t *cfg, size_t cfg_len,
                                  const uint8_t *pkt, uint32_t pkt_len,
                                  const FrameTransform *tf, int *res_w, int *res_h) {
    if (!d->ctx || !pkt || pkt_len == 0) return NULL;
    FT_DAV1D_FLUSH(d);

    size_t total = cfg_len + pkt_len;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return NULL;
    if (cfg && cfg_len > 0) memcpy(buf, cfg, cfg_len);
    memcpy(buf + cfg_len, pkt, pkt_len);

    Dav1dData data;
    memset(&data, 0, sizeof(data));
    if (FT_DAV1D_DATA_WRAP(d, &data, buf, total, dav1d_free_cb, NULL) < 0) {
        free(buf); return NULL;
    }

    Dav1dPicture pic;
    memset(&pic, 0, sizeof(pic));
    bool got = false;
    int rc = FT_DAV1D_SEND(d, &data);
    if (rc == 0 || rc == -EAGAIN) {
        if (FT_DAV1D_GET(d, &pic) == 0) {
            got = true;
        } else {
            for (int tries = 0; tries < 8; tries++) {
                Dav1dData empty;
                memset(&empty, 0, sizeof(empty));
                if (FT_DAV1D_GET(d, &pic) == 0) { got = true; break; }
                FT_DAV1D_SEND(d, &empty);
            }
        }
    }
    if (data.ref) FT_DAV1D_DATA_UNREF(d, &data);

    uint8_t *bgra = NULL;
    if (got) {
        bgra = scale_dav1d_to_bgra(&pic, tf, res_w, res_h);
        FT_DAV1D_PIC_UNREF(d, &pic);
    }
    FT_DAV1D_FLUSH(d);
    return bgra;
}

/* ---------------- Bitstream converters for single-packet ffmpeg pipe ---------------- */

static uint8_t *build_avcc_annexb(const uint8_t *cfg, size_t cfg_len, uint8_t nal_len_sz,
                                  const uint8_t *pkt, uint32_t pkt_len, size_t *out_len) {
    if (!cfg || cfg_len < 7 || nal_len_sz < 1 || nal_len_sz > 4) return NULL;
    size_t cap = cfg_len * 2 + pkt_len + 256;
    uint8_t *out = (uint8_t *)malloc(cap);
    if (!out) return NULL;
    size_t n = 0;
    const uint8_t sc[4] = {0, 0, 0, 1};
    size_t p = 5;
    int num_sps = cfg[p++] & 0x1f;
    for (int i = 0; i < num_sps && p + 2 <= cfg_len; i++) {
        uint16_t l = be16(cfg + p); p += 2;
        if (p + l > cfg_len || n + 4 + l > cap) break;
        memcpy(out + n, sc, 4); n += 4; memcpy(out + n, cfg + p, l); n += l; p += l;
    }
    if (p < cfg_len) {
        int num_pps = cfg[p++];
        for (int i = 0; i < num_pps && p + 2 <= cfg_len; i++) {
            uint16_t l = be16(cfg + p); p += 2;
            if (p + l > cfg_len || n + 4 + l > cap) break;
            memcpy(out + n, sc, 4); n += 4; memcpy(out + n, cfg + p, l); n += l; p += l;
        }
    }
    size_t q = 0;
    while (q + nal_len_sz <= pkt_len) {
        uint32_t nl = 0;
        for (uint8_t k = 0; k < nal_len_sz; k++) nl = (nl << 8) | pkt[q + k];
        q += nal_len_sz;
        if (nl == 0 || q + nl > pkt_len) break;
        if (n + 4 + nl > cap) {
            cap = n + 4 + nl + 1024;
            uint8_t *no = (uint8_t *)realloc(out, cap);
            if (!no) { free(out); return NULL; }
            out = no;
        }
        memcpy(out + n, sc, 4); n += 4; memcpy(out + n, pkt + q, nl); n += nl; q += nl;
    }
    *out_len = n;
    return out;
}

static uint8_t *build_hvcc_annexb(const uint8_t *cfg, size_t cfg_len, uint8_t nal_len_sz,
                                  const uint8_t *pkt, uint32_t pkt_len, size_t *out_len) {
    if (!cfg || cfg_len < 23 || nal_len_sz < 1 || nal_len_sz > 4) return NULL;
    size_t cap = cfg_len * 2 + pkt_len + 256;
    uint8_t *out = (uint8_t *)malloc(cap);
    if (!out) return NULL;
    size_t n = 0;
    const uint8_t sc[4] = {0, 0, 0, 1};
    size_t p = 22;
    int num_arrays = cfg[p++];
    for (int a = 0; a < num_arrays && p + 3 <= cfg_len; a++) {
        p++;
        uint16_t cnt = be16(cfg + p); p += 2;
        for (uint16_t i = 0; i < cnt && p + 2 <= cfg_len; i++) {
            uint16_t l = be16(cfg + p); p += 2;
            if (p + l > cfg_len || n + 4 + l > cap) break;
            memcpy(out + n, sc, 4); n += 4; memcpy(out + n, cfg + p, l); n += l; p += l;
        }
    }
    size_t q = 0;
    while (q + nal_len_sz <= pkt_len) {
        uint32_t nl = 0;
        for (uint8_t k = 0; k < nal_len_sz; k++) nl = (nl << 8) | pkt[q + k];
        q += nal_len_sz;
        if (nl == 0 || q + nl > pkt_len) break;
        if (n + 4 + nl > cap) {
            cap = n + 4 + nl + 1024;
            uint8_t *no = (uint8_t *)realloc(out, cap);
            if (!no) { free(out); return NULL; }
            out = no;
        }
        memcpy(out + n, sc, 4); n += 4; memcpy(out + n, pkt + q, nl); n += nl; q += nl;
    }
    *out_len = n;
    return out;
}

static uint8_t *build_ivf(const char *fourcc, uint32_t w, uint32_t h,
                          const uint8_t *pkt, uint32_t pkt_len, size_t *out_len) {
    size_t total = 32 + 12 + pkt_len;
    uint8_t *out = (uint8_t *)malloc(total);
    if (!out) return NULL;
    memcpy(out, "DKIF", 4);
    put_le16(out + 4, 0); put_le16(out + 6, 32);
    memcpy(out + 8, fourcc, 4);
    put_le16(out + 12, (uint16_t)w); put_le16(out + 14, (uint16_t)h);
    put_le32(out + 16, 30); put_le32(out + 20, 1); put_le32(out + 24, 1); put_le32(out + 28, 0);
    put_le32(out + 32, pkt_len); put_le64(out + 36, 0);
    memcpy(out + 44, pkt, pkt_len);
    *out_len = total;
    return out;
}

static void build_ffmpeg_vf(char *vf, size_t vf_cap, int src_w, int src_h,
                            int tw, int th, const FrameTransform *tf) {
    size_t pos = 0;
    vf[0] = '\0';
    int rot = ((tf->rotate % 360) + 360) % 360;
    if (rot == 90) pos += (size_t)snprintf(vf + pos, vf_cap - pos, "transpose=1,");
    else if (rot == 180) pos += (size_t)snprintf(vf + pos, vf_cap - pos, "hflip,vflip,");
    else if (rot == 270) pos += (size_t)snprintf(vf + pos, vf_cap - pos, "transpose=2,");
    if (tf->hflip && pos < vf_cap) pos += (size_t)snprintf(vf + pos, vf_cap - pos, "hflip,");
    if (tf->vflip && pos < vf_cap) pos += (size_t)snprintf(vf + pos, vf_cap - pos, "vflip,");
    if (tf->tonemap && pos < vf_cap)
        pos += (size_t)snprintf(vf + pos, vf_cap - pos,
            "zscale=transfer=linear,format=gbrpf32le,tonemap=hable,zscale=transfer=bt709,");
    if (src_w > 0 && src_h > 0 && pos < vf_cap)
        snprintf(vf + pos, vf_cap - pos, "scale=%d:%d:flags=fast_bilinear", tw, th);
    else if (pos < vf_cap)
        snprintf(vf + pos, vf_cap - pos,
            "scale=%d:%d:force_original_aspect_ratio=decrease:flags=fast_bilinear", tw, th);
}

static uint8_t *finalize_ffmpeg_bgra(uint8_t *bgra, size_t got, int src_w, int src_h,
                                     int tw, int th, const FrameTransform *tf,
                                     int *res_w, int *res_h) {
    if (src_w > 0 && src_h > 0) {
        if (!bgra || got != (size_t)tw * (size_t)th * 4) { free(bgra); return NULL; }
        *res_w = tw; *res_h = th; return bgra;
    }
    if (!bgra || got == 0 || (got % 4) != 0) { free(bgra); return NULL; }
    size_t px = got / 4;
    if (px % (size_t)tf->out_w == 0 && (px / (size_t)tf->out_w) <= (size_t)tf->out_h) {
        *res_w = tf->out_w; *res_h = (int)(px / (size_t)tf->out_w);
    } else if (px % (size_t)tf->out_h == 0 && (px / (size_t)tf->out_h) <= (size_t)tf->out_w) {
        *res_h = tf->out_h; *res_w = (int)(px / (size_t)tf->out_h);
    } else {
        free(bgra); return NULL;
    }
    return (*res_w > 0 && *res_h > 0) ? bgra : (free(bgra), NULL);
}

static uint8_t *run_ffmpeg_thumb(const char *fmt, const uint8_t *in_buf, size_t in_len,
                                 const char *file_path, double seek_sec,
                                 int src_w, int src_h, const FrameTransform *tf,
                                 int *res_w, int *res_h) {
    int tw = tf->out_w, th = tf->out_h;
    if (src_w > 0 && src_h > 0) fit_dims(src_w, src_h, tf, &tw, &th);
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;

    char vf[512], ss_buf[64];
    snprintf(ss_buf, sizeof(ss_buf), "%.3f", seek_sec > 0.0 ? seek_sec : 0.0);
    build_ffmpeg_vf(vf, sizeof(vf), src_w, src_h, tw, th, tf);
    size_t max_bytes = (size_t)tf->out_w * (size_t)tf->out_h * 4;
    uint8_t *bgra = (uint8_t *)malloc(max_bytes);
    if (!bgra) return NULL;
    size_t got = 0;

#if defined(_WIN32)
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE in_r = NULL, in_w = NULL, out_r = NULL, out_w = NULL;
    HANDLE nul_r = INVALID_HANDLE_VALUE, nul_w = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&out_r, &out_w, &sa, 0)) { free(bgra); return NULL; }
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    if (in_buf) {
        if (!CreatePipe(&in_r, &in_w, &sa, 0)) {
            CloseHandle(out_r); CloseHandle(out_w); free(bgra); return NULL;
        }
        SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    } else {
        nul_r = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    nul_w = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);

    char cmdline[5200];
    if (in_buf) {
        snprintf(cmdline, sizeof(cmdline),
            "ffmpeg -v error -threads 1 -skip_loop_filter all -f %s -i pipe:0 "
            "-frames:v 1 -vf \"%s\" -pix_fmt bgra -f rawvideo pipe:1", fmt, vf);
    } else {
        snprintf(cmdline, sizeof(cmdline),
            "ffmpeg -v error -threads 1 -skip_loop_filter all -hwaccel none "
            "-ss %s -i \"%s\" -frames:v 1 -vf \"%s\" -pix_fmt bgra -f rawvideo pipe:1",
            ss_buf, file_path, vf);
    }

    wchar_t *wcmd = utf8_to_wide(cmdline);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_buf ? in_r : nul_r;
    si.hStdOutput = out_w;
    si.hStdError = nul_w;

    BOOL started = wcmd && CreateProcessW(NULL, wcmd, NULL, NULL, TRUE,
                                          CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    free(wcmd);
    if (in_r) CloseHandle(in_r);
    if (out_w) CloseHandle(out_w);
    if (nul_r != INVALID_HANDLE_VALUE) CloseHandle(nul_r);
    if (nul_w != INVALID_HANDLE_VALUE) CloseHandle(nul_w);

    if (started) {
        if (in_buf && in_w) {
            size_t sent = 0;
            while (sent < in_len) {
                DWORD ch = (in_len - sent) > 65536u ? 65536u : (DWORD)(in_len - sent);
                DWORD wr = 0;
                if (!WriteFile(in_w, in_buf + sent, ch, &wr, NULL) || wr == 0) break;
                sent += wr;
            }
            CloseHandle(in_w);
            in_w = NULL;
        }
        while (got < max_bytes) {
            DWORD rd = 0;
            if (!ReadFile(out_r, bgra + got, (DWORD)(max_bytes - got), &rd, NULL) || rd == 0) break;
            got += rd;
        }
        WaitForSingleObject(pi.hProcess, 10000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    if (in_w) CloseHandle(in_w);
    CloseHandle(out_r);
#else
    int in_pipe[2] = {-1, -1}, out_pipe[2] = {-1, -1};
    if (in_buf && pipe(in_pipe) < 0) { free(bgra); return NULL; }
    if (pipe(out_pipe) < 0) {
        if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
        free(bgra); return NULL;
    }

    pid_t pid = fork();
    if (pid < 0) {
        if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
        close(out_pipe[0]); close(out_pipe[1]); free(bgra); return NULL;
    }
    if (pid == 0) {
        if (in_buf) {
            dup2(in_pipe[0], STDIN_FILENO);
            close(in_pipe[0]); close(in_pipe[1]);
        } else {
            int dn = open("/dev/null", O_RDONLY);
            if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
        }
        dup2(out_pipe[1], STDOUT_FILENO);
        close(out_pipe[0]); close(out_pipe[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }

        if (in_buf) {
            execlp("ffmpeg", "ffmpeg", "-v", "error", "-threads", "1",
                   "-skip_loop_filter", "all", "-f", fmt, "-i", "pipe:0",
                   "-frames:v", "1", "-vf", vf, "-pix_fmt", "bgra",
                   "-f", "rawvideo", "pipe:1", (char *)NULL);
        } else {
            execlp("ffmpeg", "ffmpeg", "-v", "error", "-threads", "1",
                   "-skip_loop_filter", "all", "-hwaccel", "none",
                   "-ss", ss_buf, "-i", file_path,
                   "-frames:v", "1", "-vf", vf, "-pix_fmt", "bgra",
                   "-f", "rawvideo", "pipe:1", (char *)NULL);
        }
        _exit(127);
    }

    if (in_buf) {
        close(in_pipe[0]);
        size_t sent = 0;
        while (sent < in_len) {
            ssize_t w = write(in_pipe[1], in_buf + sent, in_len - sent);
            if (w <= 0) {
                if (w < 0 && errno == EINTR) continue;
                break;
            }
            sent += (size_t)w;
        }
        close(in_pipe[1]);
    }
    close(out_pipe[1]);
    while (got < max_bytes) {
        ssize_t r = read(out_pipe[0], bgra + got, max_bytes - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(out_pipe[0]);
    int status = 0;
    waitpid(pid, &status, 0);
#endif

    return finalize_ffmpeg_bgra(bgra, got, src_w, src_h, tw, th, tf, res_w, res_h);
}

/* ---------------- Configurable bounded LRU cache ---------------- */

typedef struct LruEntry {
    bool used;
    uint64_t key;
    int w, h;
    uint64_t last_use;
    uint8_t *data;
    size_t len;
} LruEntry;

typedef struct ThumbState {
    char path[4096];
    Mp4Index mp4;
    MkvIndex mkv;
    bool is_mp4;
    bool is_mkv;
    Dav1dAPI dav1d;
    bool dav1d_ready;
    bool dav1d_tried;
    LruEntry *lru;
    int lru_cap;
    uint64_t tick;
} ThumbState;

static void ts_close(ThumbState *ts) {
    mp4_free(&ts->mp4);
    mkv_free(&ts->mkv);
    ts->is_mp4 = false;
    ts->is_mkv = false;
    ts->path[0] = '\0';
    for (int i = 0; i < ts->lru_cap; i++) {
        free(ts->lru[i].data);
        memset(&ts->lru[i], 0, sizeof(ts->lru[i]));
    }
}

static bool ts_open(ThumbState *ts, const char *path) {
    if (strcmp(ts->path, path) == 0) return true;
    ts_close(ts);
    strncpy(ts->path, path, sizeof(ts->path) - 1);
    ts->path[sizeof(ts->path) - 1] = '\0';

    if (mp4_open(&ts->mp4, path)) {
        ts->is_mp4 = true;
        if (ts->mp4.codec == CODEC_AV1 && !ts->dav1d_tried) {
            ts->dav1d_tried = true;
            ts->dav1d_ready = dav1d_init(&ts->dav1d);
        }
        return true;
    }
    if (mkv_open(&ts->mkv, path)) {
        ts->is_mkv = true;
        if (ts->mkv.codec == CODEC_AV1 && !ts->dav1d_tried) {
            ts->dav1d_tried = true;
            ts->dav1d_ready = dav1d_init(&ts->dav1d);
        }
        return true;
    }
    return true;
}

static uint64_t make_cache_key(uint64_t kf_id, const FrameTransform *tf) {
    uint64_t k = kf_id * 1469598103934665603ULL;
    k ^= (uint64_t)tf->out_w << 32;
    k ^= (uint64_t)tf->out_h << 16;
    k ^= (uint64_t)(tf->rotate & 0x3ff) << 4;
    k ^= (uint64_t)(tf->hflip ? 2 : 0) | (uint64_t)(tf->vflip ? 1 : 0);
    return k;
}

static const LruEntry *lru_find(ThumbState *ts, uint64_t key) {
    for (int i = 0; i < ts->lru_cap; i++) {
        if (ts->lru[i].used && ts->lru[i].key == key) {
            ts->lru[i].last_use = ++ts->tick;
            return &ts->lru[i];
        }
    }
    return NULL;
}

static void lru_put(ThumbState *ts, uint64_t key, int w, int h, const uint8_t *data, size_t len) {
    if (ts->lru_cap <= 0 || !ts->lru) return;
    int victim = 0;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < ts->lru_cap; i++) {
        if (!ts->lru[i].used) { victim = i; break; }
        if (ts->lru[i].last_use < oldest) { oldest = ts->lru[i].last_use; victim = i; }
    }
    free(ts->lru[victim].data);
    ts->lru[victim].data = (uint8_t *)malloc(len);
    if (!ts->lru[victim].data) { ts->lru[victim].used = false; return; }
    memcpy(ts->lru[victim].data, data, len);
    ts->lru[victim].used = true;
    ts->lru[victim].key = key;
    ts->lru[victim].w = w;
    ts->lru[victim].h = h;
    ts->lru[victim].len = len;
    ts->lru[victim].last_use = ++ts->tick;
}

static bool write_atomic_thumb(const char *out_bgra, const char *out_meta,
                               const uint8_t *data, size_t len, int w, int h, uint64_t seq) {
    if (!ft_write_file_atomic(out_bgra, data, len)) return false;
    if (out_meta && out_meta[0]) {
        char line[128];
        int l = snprintf(line, sizeof(line), "%d %d %" PRIu64 "\n", w, h, seq);
        if (l > 0) (void)ft_write_file_atomic(out_meta, line, (size_t)l);
    }
    return true;
}

static bool generate_thumb(ThumbState *ts, double sec, const FrameTransform *tf_in,
                           const char *out_bgra, const char *out_meta, uint64_t seq) {
    FrameTransform tf = *tf_in;
    uint64_t kf_id = (uint64_t)(sec > 0.0 ? sec * 2.0 : 0.0);

    if (ts->is_mp4) {
        if (tf.rotate == 0) tf.rotate = ts->mp4.rotate;
        if (tf.par <= 0.01) tf.par = ts->mp4.par;
        uint32_t s = mp4_time_to_sample(&ts->mp4, sec);
        uint32_t kf = mp4_nearest_keyframe(&ts->mp4, s);
        kf_id = (uint64_t)kf + 1;

        uint64_t ckey = make_cache_key(kf_id, &tf);
        const LruEntry *hit = lru_find(ts, ckey);
        if (hit)
            return write_atomic_thumb(out_bgra, out_meta, hit->data, hit->len, hit->w, hit->h, seq);

        uint64_t off = 0; uint32_t sz = 0;
        if (mp4_locate_sample(&ts->mp4, kf, &off, &sz)) {
            uint8_t *pkt = mp4_read_packet(&ts->mp4, off, sz);
            if (pkt) {
                uint8_t *bgra = NULL;
                int rw = 0, rh = 0;
                if (ts->mp4.codec == CODEC_AV1 && ts->dav1d_ready) {
                    bgra = decode_av1_packet(&ts->dav1d, ts->mp4.codec_cfg, ts->mp4.codec_cfg_len,
                                             pkt, sz, &tf, &rw, &rh);
                } else if (ts->mp4.codec == CODEC_H264) {
                    size_t bl = 0;
                    uint8_t *ab = build_avcc_annexb(ts->mp4.codec_cfg, ts->mp4.codec_cfg_len,
                                                    ts->mp4.nal_len_size, pkt, sz, &bl);
                    if (ab) {
                        bgra = run_ffmpeg_thumb("h264", ab, bl, NULL, 0,
                                                (int)ts->mp4.width, (int)ts->mp4.height, &tf, &rw, &rh);
                        free(ab);
                    }
                } else if (ts->mp4.codec == CODEC_HEVC) {
                    size_t bl = 0;
                    uint8_t *ab = build_hvcc_annexb(ts->mp4.codec_cfg, ts->mp4.codec_cfg_len,
                                                    ts->mp4.nal_len_size, pkt, sz, &bl);
                    if (ab) {
                        bgra = run_ffmpeg_thumb("hevc", ab, bl, NULL, 0,
                                                (int)ts->mp4.width, (int)ts->mp4.height, &tf, &rw, &rh);
                        free(ab);
                    }
                } else if (ts->mp4.codec == CODEC_VP9 || ts->mp4.codec == CODEC_VP8) {
                    const char *fc = ts->mp4.codec == CODEC_VP9 ? "VP90" : "VP80";
                    size_t bl = 0;
                    uint8_t *ivf = build_ivf(fc, ts->mp4.width, ts->mp4.height, pkt, sz, &bl);
                    if (ivf) {
                        bgra = run_ffmpeg_thumb("ivf", ivf, bl, NULL, 0,
                                                (int)ts->mp4.width, (int)ts->mp4.height, &tf, &rw, &rh);
                        free(ivf);
                    }
                }
                free(pkt);
                if (bgra) {
                    size_t blen = (size_t)rw * (size_t)rh * 4;
                    lru_put(ts, ckey, rw, rh, bgra, blen);
                    bool ok = write_atomic_thumb(out_bgra, out_meta, bgra, blen, rw, rh, seq);
                    free(bgra);
                    return ok;
                }
            }
        }
    } else if (ts->is_mkv && ts->mkv.cues_count > 0 &&
               ((ts->mkv.codec == CODEC_AV1 && ts->dav1d_ready) ||
                ts->mkv.codec == CODEC_VP9 || ts->mkv.codec == CODEC_VP8)) {
        if (tf.par <= 0.01 && ts->mkv.disp_w > 0 && ts->mkv.disp_h > 0 && ts->mkv.width > 0 && ts->mkv.height > 0)
            tf.par = ((double)ts->mkv.disp_w / (double)ts->mkv.disp_h) /
                     ((double)ts->mkv.width / (double)ts->mkv.height);
        uint32_t ci = mkv_nearest_cue(&ts->mkv, sec);
        kf_id = (uint64_t)ci + 0x100000000ULL;

        uint64_t ckey = make_cache_key(kf_id, &tf);
        const LruEntry *hit = lru_find(ts, ckey);
        if (hit)
            return write_atomic_thumb(out_bgra, out_meta, hit->data, hit->len, hit->w, hit->h, seq);

        uint32_t sz = 0;
        uint8_t *pkt = mkv_read_keyframe_at_cluster(&ts->mkv, ts->mkv.cues[ci].cluster_pos, &sz);
        if (pkt) {
            uint8_t *bgra = NULL;
            int rw = 0, rh = 0;
            if (ts->mkv.codec == CODEC_AV1 && ts->dav1d_ready) {
                bgra = decode_av1_packet(&ts->dav1d, ts->mkv.codec_cfg, ts->mkv.codec_cfg_len,
                                         pkt, sz, &tf, &rw, &rh);
            } else {
                const char *fc = ts->mkv.codec == CODEC_VP9 ? "VP90" : "VP80";
                size_t bl = 0;
                uint8_t *ivf = build_ivf(fc, ts->mkv.width, ts->mkv.height, pkt, sz, &bl);
                if (ivf) {
                    bgra = run_ffmpeg_thumb("ivf", ivf, bl, NULL, 0,
                                            (int)ts->mkv.width, (int)ts->mkv.height, &tf, &rw, &rh);
                    free(ivf);
                }
            }
            free(pkt);
            if (bgra) {
                size_t blen = (size_t)rw * (size_t)rh * 4;
                lru_put(ts, ckey, rw, rh, bgra, blen);
                bool ok = write_atomic_thumb(out_bgra, out_meta, bgra, blen, rw, rh, seq);
                free(bgra);
                return ok;
            }
        }
    }

    uint64_t ckey = make_cache_key(kf_id, &tf);
    const LruEntry *hit = lru_find(ts, ckey);
    if (hit)
        return write_atomic_thumb(out_bgra, out_meta, hit->data, hit->len, hit->w, hit->h, seq);

    int fsrc_w = 0, fsrc_h = 0;
    if (ts->is_mkv && ts->mkv.width > 0 && ts->mkv.height > 0) {
        fsrc_w = (int)ts->mkv.width; fsrc_h = (int)ts->mkv.height;
        if (tf.par <= 0.01 && ts->mkv.disp_w > 0 && ts->mkv.disp_h > 0)
            tf.par = ((double)ts->mkv.disp_w / (double)ts->mkv.disp_h) /
                     ((double)ts->mkv.width / (double)ts->mkv.height);
    } else if (ts->is_mp4 && ts->mp4.width > 0 && ts->mp4.height > 0) {
        fsrc_w = (int)ts->mp4.width; fsrc_h = (int)ts->mp4.height;
    }

    int rw = 0, rh = 0;
    uint8_t *bgra = run_ffmpeg_thumb(NULL, NULL, 0, ts->path, sec, fsrc_w, fsrc_h, &tf, &rw, &rh);
    if (!bgra) return false;
    size_t blen = (size_t)rw * (size_t)rh * 4;
    lru_put(ts, ckey, rw, rh, bgra, blen);
    bool ok = write_atomic_thumb(out_bgra, out_meta, bgra, blen, rw, rh, seq);
    free(bgra);
    return ok;
}

/* ---------------- --probe-moov (for mpv_opt.lua) ---------------- */

static int cmd_probe_moov(const char *path) {
    ft_fd fd = ft_open_ro(path);
    if (fd == FT_INVALID_FD) return 1;
    uint64_t fsz = 0;
    if (!ft_fsize(fd, &fsz) || fsz < 16) { ft_close(fd); return 1; }
    uint64_t pos = 0, moov_sz = 0;
    bool has_ftyp = false;
    while (pos + 8 <= fsz) {
        uint64_t sz, hl;
        char t[5];
        if (!mp4_read_box_hdr(fd, pos, fsz, &sz, &hl, t)) break;
        if (strcmp(t, "ftyp") == 0) has_ftyp = true;
        else if (strcmp(t, "moov") == 0) { moov_sz = sz; break; }
        pos += sz;
    }
    ft_close(fd);
    if (!has_ftyp || moov_sz == 0) {
        printf("is_mp4=0 moov_bytes=0 file_bytes=%" PRIu64 "\n", fsz);
        return 0;
    }
    printf("is_mp4=1 moov_bytes=%" PRIu64 " file_bytes=%" PRIu64 "\n", moov_sz, fsz);
    return 0;
}

/* ---------------- Cross-platform 0%-CPU daemon loop ---------------- */

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

static void split_dir_base(const char *path, char *dir, size_t dcap, char *base, size_t bcap) {
    strncpy(dir, path, dcap - 1);
    dir[dcap - 1] = '\0';
    char *s1 = strrchr(dir, '/');
    char *s2 = strrchr(dir, '\\');
    char *sep = (s1 && s2) ? (s1 > s2 ? s1 : s2) : (s1 ? s1 : s2);
    if (sep) {
        strncpy(base, sep + 1, bcap - 1);
        base[bcap - 1] = '\0';
        *sep = '\0';
        if (dir[0] == '\0') strcpy(dir, "/");
    } else {
        strcpy(dir, ".");
        strncpy(base, path, bcap - 1);
        base[bcap - 1] = '\0';
    }
}

static int run_daemon(ft_pid parent_pid, const char *cmd_path,
                      const char *out_bgra, const char *out_meta,
                      int idle_sec, int cache_cap) {
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    char dir[4096], base[512];
    split_dir_base(cmd_path, dir, sizeof(dir), base, sizeof(base));

#if defined(__linux__)
    if (parent_pid > 0) prctl(PR_SET_PDEATHSIG, SIGTERM);
    int ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ino >= 0) inotify_add_watch(ino, dir, IN_MOVED_TO | IN_CLOSE_WRITE | IN_ATTRIB);
#elif defined(__APPLE__)
    int kq = kqueue();
    int dfd = open(dir, O_RDONLY);
    if (kq >= 0 && dfd >= 0) {
        struct kevent ev;
        EV_SET(&ev, dfd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
               NOTE_WRITE | NOTE_RENAME | NOTE_ATTRIB, 0, NULL);
        kevent(kq, &ev, 1, NULL, 0, NULL);
    }
#elif defined(_WIN32)
    HANDLE parent_h = parent_pid > 0 ? OpenProcess(SYNCHRONIZE, FALSE, parent_pid) : NULL;
    wchar_t *wdir = utf8_to_wide(dir);
    HANDLE chg = wdir ? FindFirstChangeNotificationW(wdir, FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE) : INVALID_HANDLE_VALUE;
    free(wdir);
#endif

    ThumbState ts;
    memset(&ts, 0, sizeof(ts));
    ts.mp4.fd = FT_INVALID_FD;
    ts.mkv.fd = FT_INVALID_FD;
    ts.lru_cap = cache_cap > 0 ? cache_cap : 0;
    if (ts.lru_cap > 0)
        ts.lru = (LruEntry *)calloc((size_t)ts.lru_cap, sizeof(LruEntry));

    uint64_t last_seq = 0;
    bool need_check = true;
    double last_act = ft_now_sec();

    while (!g_stop) {
#if defined(_WIN32)
        if (parent_h && WaitForSingleObject(parent_h, 0) == WAIT_OBJECT_0) break;
#else
        if (parent_pid > 0 && kill(parent_pid, 0) != 0 && errno == ESRCH) break;
#endif

        char buf[4608];
        bool processed = false;
        if (need_check && ft_read_small_file(cmd_path, buf, sizeof(buf))) {
            if (strncmp(buf, "QUIT", 4) == 0) break;

            uint64_t seq = 0;
            double sec = 0.0;
            int mw = 200, mh = 200, rot = 0, hf = 0, vf = 0, tm = 0, consumed = 0;
            if (sscanf(buf, "THUMB %" PRIu64 " %lf %d %d %d %d %d %d %n",
                       &seq, &sec, &mw, &mh, &rot, &hf, &vf, &tm, &consumed) >= 8 &&
                seq != last_seq && consumed > 0) {
                char *fpath = buf + consumed;
                size_t flen = strlen(fpath);
                while (flen > 0 && (fpath[flen - 1] == '\n' || fpath[flen - 1] == '\r'))
                    fpath[--flen] = '\0';
                last_seq = seq;
                last_act = ft_now_sec();
                if (flen > 0 && ts_open(&ts, fpath)) {
                    FrameTransform tf = { mw, mh, rot, hf != 0, vf != 0, tm != 0, 0.0 };
                    generate_thumb(&ts, sec, &tf, out_bgra, out_meta, seq);
                    processed = true;
                }
            }
        }
        need_check = false;

        if (processed) { need_check = true; continue; }

        if (idle_sec > 0 && (ft_now_sec() - last_act) >= (double)idle_sec) break;

#if defined(__linux__)
        if (ino >= 0) {
            struct pollfd pfd = { .fd = ino, .events = POLLIN };
            if (poll(&pfd, 1, 1000) > 0 && (pfd.revents & POLLIN)) {
                char ebuf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
                for (;;) {
                    ssize_t n = read(ino, ebuf, sizeof(ebuf));
                    if (n <= 0) break;
                    ssize_t off = 0;
                    while (off < n) {
                        const struct inotify_event *ev = (const struct inotify_event *)(ebuf + off);
                        if (ev->len > 0 && strcmp(ev->name, base) == 0) need_check = true;
                        off += (ssize_t)(sizeof(struct inotify_event) + ev->len);
                    }
                }
            }
        } else {
            usleep(16000); need_check = true;
        }
#elif defined(__APPLE__)
        if (kq >= 0 && dfd >= 0) {
            struct kevent out_ev;
            struct timespec to = { 1, 0 };
            if (kevent(kq, NULL, 0, &out_ev, 1, &to) > 0) need_check = true;
        } else {
            usleep(16000); need_check = true;
        }
#elif defined(_WIN32)
        if (chg != INVALID_HANDLE_VALUE) {
            if (WaitForSingleObject(chg, 1000) == WAIT_OBJECT_0) {
                FindNextChangeNotification(chg);
                need_check = true;
            }
        } else {
            Sleep(20); need_check = true;
        }
#else
        usleep(20000); need_check = true;
#endif
    }

#if defined(__linux__)
    if (ino >= 0) close(ino);
#elif defined(__APPLE__)
    if (kq >= 0) close(kq);
    if (dfd >= 0) close(dfd);
#elif defined(_WIN32)
    if (chg != INVALID_HANDLE_VALUE) FindCloseChangeNotification(chg);
    if (parent_h) CloseHandle(parent_h);
#endif

    ts_close(&ts);
    free(ts.lru);
    dav1d_destroy(&ts.dav1d);
    ft_unlink(cmd_path);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--info") == 0) {
        Dav1dAPI d;
        bool ok = dav1d_init(&d);
#if defined(FASTTHUMB_USE_SYSTEM_DAV1D)
        unsigned api = FT_DAV1D_VER_API();
        printf("dav1d_mode=%s dav1d_ready=%d dav1d_api=%u.%u\n",
               FT_DAV1D_MODE, ok ? 1 : 0, api >> 16, (api >> 8) & 0xffu);
#else
        unsigned api = ok ? FT_DAV1D_VER_API(&d) : 0;
        printf("dav1d_mode=%s dav1d_ready=%d dav1d_api=%u.%u\n",
               FT_DAV1D_MODE, ok ? 1 : 0, api >> 16, (api >> 8) & 0xffu);
#endif
        dav1d_destroy(&d);
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "--probe-moov") == 0) {
        return cmd_probe_moov(argv[2]);
    }
    if (argc == 7 && strcmp(argv[1], "--oneshot") == 0) {
        const char *path = argv[2];
        double sec = atof(argv[3]);
        int mw = atoi(argv[4]), mh = atoi(argv[5]);
        const char *out = argv[6];
        ThumbState ts;
        memset(&ts, 0, sizeof(ts));
        ts.mp4.fd = FT_INVALID_FD;
        ts.mkv.fd = FT_INVALID_FD;
        bool ok = false;
        if (ts_open(&ts, path)) {
            FrameTransform tf = { mw, mh, 0, false, false, false, 0.0 };
            ok = generate_thumb(&ts, sec, &tf, out, NULL, 1);
        }
        ts_close(&ts);
        dav1d_destroy(&ts.dav1d);
        return ok ? 0 : 1;
    }
    if ((argc == 7 || argc == 8) && strcmp(argv[1], "--daemon") == 0) {
        ft_pid ppid = (ft_pid)strtoul(argv[2], NULL, 10);
        int idle_sec = atoi(argv[6]);
        int cache_cap = argc == 8 ? atoi(argv[7]) : 32;
        return run_daemon(ppid, argv[3], argv[4], argv[5], idle_sec, cache_cap);
    }

    fprintf(stderr,
            "Usage:\n"
            "  fastthumb --info\n"
            "  fastthumb --probe-moov <file>\n"
            "  fastthumb --oneshot <file> <sec> <max_w> <max_h> <out.bgra>\n"
            "  fastthumb --daemon <parent_pid> <cmd_file> <out.bgra> <out.meta> <idle_sec> [cache_entries]\n");
    return 2;
}
