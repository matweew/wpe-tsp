/*
 * What the browser expects of the A133's system, on the A523 of the Smart Pro S. Preloaded by
 * launch.sh where /dev/ion is missing; the binaries stay the same for every model.
 *
 * - The Mali driver has no default EGL display: it only takes a GBM device. WebKit's processes have
 *   no window, so they ask for the default one and get a GBM display from here instead.
 * - Kernel 5.15 has no ION. DMA-buf heaps give the same kind of memory, so an ION allocation (the
 *   current uAPI, which patch 0008 falls back to) becomes one from the system heap.
 * - The firmware has no list of trusted certificates, so every https page failed. Where the system
 *   has none, GnuTLS gets the browser's own list (WPE_TSP_CA_CERTIFICATES). Checks stay on.
 * - The firmware's SDL shows a page's DMA-buf with red and blue swapped (the buffer and the driver
 *   are right, measured on both sides). The browser's import names the opposite order to undo it.
 * - libcedarc: the browser bundles the A133's, and the A523 needs its own from the firmware, which is
 *   newer. FFmpeg's h264_cedar calls it through here, where the records that differ are translated.
 *
 * Build: aarch64-linux-gnu-gcc-12 -O2 -Wall -Wextra -shared -fPIC -o liba523.so a523.c -ldl
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define EGL_PLATFORM_GBM_KHR 0x31D7
#define DRM_IOCTL_DROP_MASTER _IO('d', 0x1f)

typedef void *(*GetDisplay)(void *native);
typedef void *(*GetPlatformDisplay)(unsigned platform, void *native, const void *attributes);

struct ion_allocation {
    uint64_t len;
    uint32_t heap_id_mask, flags, fd, unused;
};
struct heap_allocation {
    uint64_t len;
    uint32_t fd, fd_flags;
    uint64_t heap_flags;
};
#define ION_IOC_ALLOC _IOWR('I', 0, struct ion_allocation)
#define DMA_HEAP_IOCTL_ALLOC _IOWR('H', 0, struct heap_allocation)

static GetDisplay next_get_display;
static void *gbm_display;
static pthread_once_t gbm_once = PTHREAD_ONCE_INIT;
static int heap = -1; /* what the caller believes to be /dev/ion */

static void open_gbm_display(void)
{
    void *egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    void *gbm = dlopen("libgbm.so.1", RTLD_NOW | RTLD_GLOBAL);
    void *(*get_proc)(const char *) = egl ? (void *(*)(const char *))dlsym(egl, "eglGetProcAddress") : NULL;
    void *(*create_device)(int) = gbm ? (void *(*)(int))dlsym(gbm, "gbm_create_device") : NULL;
    GetPlatformDisplay get = get_proc ? (GetPlatformDisplay)get_proc("eglGetPlatformDisplayEXT") : NULL;
    int card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (card >= 0)
        ioctl(card, DRM_IOCTL_DROP_MASTER, 0); /* the screen belongs to SDL */
    void *device = card >= 0 && create_device ? create_device(card) : NULL;
    if (get && device)
        gbm_display = get(EGL_PLATFORM_GBM_KHR, device, NULL);
    if (!gbm_display)
        fprintf(stderr, "[a523] no GBM display\n");
}

static void *get_display(void *native)
{
    if (native)
        return next_get_display(native);
    pthread_once(&gbm_once, open_gbm_display);
    return gbm_display;
}

/* WebKit calls EGL through libepoxy, whose functions are pointers that can be replaced */
__attribute__((constructor)) static void hook_epoxy(void)
{
    GetDisplay *pointer = (GetDisplay *)dlsym(RTLD_DEFAULT, "epoxy_eglGetDisplay");
    if (pointer) {
        next_get_display = *pointer;
        *pointer = get_display;
    }
}

static int open_file(const char *name, const char *path, int flags, mode_t mode)
{
    if (path && !strcmp(path, "/dev/ion")) {
        int fd = openat(AT_FDCWD, "/dev/dma_heap/system", O_RDWR | O_CLOEXEC);
        if (fd >= 0)
            heap = fd;
        return fd;
    }
    int (*next)(const char *, int, ...) = (int (*)(const char *, int, ...))dlsym(RTLD_NEXT, name);
    return next(path, flags, mode);
}

#define OPEN(name)                                                  \
    int name(const char *path, int flags, ...)                      \
    {                                                               \
        mode_t mode = 0;                                            \
        if (flags & (O_CREAT | __O_TMPFILE)) {                      \
            va_list args;                                           \
            va_start(args, flags);                                  \
            mode = va_arg(args, mode_t);                            \
            va_end(args);                                           \
        }                                                           \
        return open_file(#name, path, flags, mode);                 \
    }
OPEN(open)
OPEN(open64)

int ioctl(int fd, unsigned long request, ...)
{
    static int (*next)(int, unsigned long, ...);
    va_list args;
    va_start(args, request);
    void *argument = va_arg(args, void *);
    va_end(args);
    if (!next)
        next = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT, "ioctl");
    if (fd < 0 || fd != heap || _IOC_TYPE(request) != 'I')
        return next(fd, request, argument);
    if (request != ION_IOC_ALLOC) {
        errno = ENOTTY; /* the uAPI of old kernels */
        return -1;
    }
    struct ion_allocation *ion = argument;
    struct heap_allocation wanted = { .len = ion->len, .fd_flags = O_RDWR | O_CLOEXEC };
    int result = next(fd, DMA_HEAP_IOCTL_ALLOC, &wanted);
    if (!result)
        ion->fd = wanted.fd;
    return result;
}

/* glib-networking's request for the system's certificates: returns how many were added */
int gnutls_x509_trust_list_add_system_trust(void *list, unsigned flags, unsigned verify_flags)
{
    /* GnuTLS comes with a GIO module, so it isn't in the global scope that RTLD_NEXT searches */
    void *gnutls = dlopen("libgnutls.so.30", RTLD_NOW);
    if (!gnutls)
        return -1;
    int (*system_trust)(void *, unsigned, unsigned) =
        (int (*)(void *, unsigned, unsigned))dlsym(gnutls, "gnutls_x509_trust_list_add_system_trust");
    int (*trust_file)(void *, const char *, const char *, int, unsigned, unsigned) =
        (int (*)(void *, const char *, const char *, int, unsigned, unsigned))dlsym(gnutls, "gnutls_x509_trust_list_add_trust_file");
    int count = system_trust ? system_trust(list, flags, verify_flags) : -1;
    const char *own = getenv("WPE_TSP_CA_CERTIFICATES");
    if (count <= 0 && own && trust_file)
        count = trust_file(list, own, NULL, 1 /* GNUTLS_X509_FMT_PEM */, flags, verify_flags);
    if (count <= 0)
        fprintf(stderr, "[a523] no trusted certificates (%d)\n", count);
    return count;
}

#define EGL_LINUX_DMA_BUF_EXT 0x3270
#define EGL_LINUX_DRM_FOURCC_EXT 0x3271
#define EGL_NONE 0x3038
#define FOURCC_AR24 0x34325241
#define FOURCC_AB24 0x34324241

typedef void *(*CreateImage)(void *display, void *context, unsigned target, void *buffer, const int *attributes);
static CreateImage next_create_image;

static void *create_image(void *display, void *context, unsigned target, void *buffer, const int *attributes)
{
    int swapped[64];
    size_t i = 0;
    if (target != EGL_LINUX_DMA_BUF_EXT || !attributes)
        return next_create_image(display, context, target, buffer, attributes);
    for (; attributes[i] != EGL_NONE; i += 2) {
        if (i + 2 >= sizeof(swapped) / sizeof(*swapped))
            return next_create_image(display, context, target, buffer, attributes);
        swapped[i] = attributes[i];
        swapped[i + 1] = attributes[i] == EGL_LINUX_DRM_FOURCC_EXT && attributes[i + 1] == FOURCC_AR24
            ? FOURCC_AB24 : attributes[i + 1];
    }
    swapped[i] = EGL_NONE;
    return next_create_image(display, context, target, buffer, swapped);
}

/* Only the browser's own process uses SDL: WebKit's processes import and render as before */
void *SDL_GL_GetProcAddress(const char *name)
{
    void *(*next)(const char *) = (void *(*)(const char *))dlsym(RTLD_NEXT, "SDL_GL_GetProcAddress");
    void *function = next ? next(name) : NULL;
    if (!function || strcmp(name, "eglCreateImageKHR"))
        return function;
    next_create_image = (CreateImage)function;
    return (void *)create_image;
}

/*
 * libcedarc: h264_cedar (ffmpeg-cedar/cedardec.c) is built with the headers of an older version than
 * the firmware's. VideoPicture and VideoStreamDataInfo are the same up to the last field it uses.
 * VConfig and the memory functions are not.
 */
struct old_config {
    int scale_down, rotation, second_output, scale_x, scale_y, second_scale_x, second_scale_y, rotate;
    int thumbnail, format, second_format, no_b_frames, no_3d, maf, show_errors, input_size, frame_buffers;
    int secure, gpu_buffer, align, software, virtual_input, early_buffers;
    int holding_deinterlace, holding_display, holding_rotate, smooth, tv;
    void *memory;
};
struct new_config {
    int scale_down, rotation, second_output, scale_x, scale_y, sd_width, sd_height, any_sd;
    int second_scale_x, second_scale_y, rotate, thumbnail, format, second_format, no_b_frames, no_3d;
    int maf, show_errors, input_size, frame_buffers, secure, gpu_buffer, align, software, virtual_input;
    int early_buffers, holding_deinterlace, holding_display, holding_rotate, smooth, tv, adaptive_drop;
    void *memory;
    char rest[256];
};
struct stream_info {
    int format, width, height, frame_rate, frame_duration, aspect, is_3d, data_size;
    void *data;
    int secure, secure1, frame_package, h265_references, reopen, cts;
    char rest[64];
};
#define OLD_STREAM_INFO offsetof(struct stream_info, rest)
struct old_memory {
    int (*open)(void);
    void (*close)(void);
    int (*total_size)(void);
    void *(*palloc)(int, void *, void *);
    void (*pfree)(void *, void *, void *);
    void (*flush_cache)(void *, int);
    void *unused[13];
};
struct new_memory {
    int (*open)(void);
    int (*open2)(void *, void *);
    void (*close)(void);
    int (*total_size)(void);
    void *(*palloc)(int, void *, void *);
    void *(*palloc_no_cache)(int, void *, void *);
    void (*pfree)(void *, void *, void *);
    void (*flush_cache)(void *, int);
};

#define DECODERS 8
#define FRAME_DECODED 1
#define KEYFRAME_DECODED 3
#define NO_BITSTREAM 5
#define RESOLUTION_CHANGE 6
static struct decoder {
    void *handle;
    struct stream_info info;
    struct new_config config;
    int waiting; /* packets it has not decoded yet */
} decoders[DECODERS];
static pthread_mutex_t decoders_lock = PTHREAD_MUTEX_INITIALIZER;

/* Loaded first and by path, each after the ones it needs: then FFmpeg finds these under the names of
 * the bundled ones. Only the page's process plays video. */
__attribute__((constructor)) static void load_cedar(void)
{
    static const char *const libraries[] = { "cdc_base", "VE", "MemAdapter", "videoengine", "sbm", "fbm", "vdecoder" };
    char path[64];
    if (strcmp(program_invocation_short_name, "WPEWebProcess"))
        return;
    for (size_t i = 0; i < sizeof(libraries) / sizeof(*libraries); i++) {
        snprintf(path, sizeof(path), "/usr/lib/lib%s.so", libraries[i]);
        if (!dlopen(path, RTLD_NOW | RTLD_GLOBAL))
            fprintf(stderr, "[a523] %s\n", dlerror());
    }
}

static struct decoder *find_decoder(void *handle)
{
    for (int i = 0; i < DECODERS; i++)
        if (decoders[i].handle == handle)
            return &decoders[i];
    return NULL;
}

/* By library, as this file has functions of the same names */
static void *cedar(const char *library, const char *name)
{
    void *handle = dlopen(library, RTLD_NOW | RTLD_NOLOAD);
    void *function = handle ? dlsym(handle, name) : NULL;
    if (!function)
        fprintf(stderr, "[a523] %s: no %s\n", library, name);
    return function;
}

/* The firmware's libraries call MemAdapterGetOpsS too, and need the real answer */
static int called_by_ffmpeg(void *address)
{
    Dl_info info;
    return dladdr(address, &info) && info.dli_fname && strstr(info.dli_fname, "libavcodec");
}

static struct new_memory *firmware_memory(void)
{
    struct new_memory *(*get)(void) = (struct new_memory *(*)(void))cedar("libMemAdapter.so", "MemAdapterGetOpsS");
    return get ? get() : NULL;
}

void *MemAdapterGetOpsS(void)
{
    static struct old_memory old;
    struct new_memory *memory = firmware_memory();
    if (!memory || !called_by_ffmpeg(__builtin_return_address(0)))
        return memory;
    old.open = memory->open;
    old.close = memory->close;
    old.total_size = memory->total_size;
    old.palloc = memory->palloc;
    old.pfree = memory->pfree;
    old.flush_cache = memory->flush_cache;
    return &old;
}

/* The firmware's AddVDPlugin looks for a list of plugins; H.264 is all that is used */
void AddVDPlugin(void)
{
    void (*add)(char *) = (void (*)(char *))cedar("libvideoengine.so", "AddVDPluginSingle");
    if (add)
        add("/usr/lib/libawh264.so");
}

int InitializeVideoDecoder(void *handle, const void *old_info, const struct old_config *old)
{
    int (*next)(void *, void *, void *) = (int (*)(void *, void *, void *))cedar("libvdecoder.so", "InitializeVideoDecoder");
    struct decoder *decoder = NULL;
    if (!next)
        return -1;
    pthread_mutex_lock(&decoders_lock);
    for (int i = 0; i < DECODERS && !decoder; i++)
        if (!decoders[i].handle || decoders[i].handle == handle)
            decoder = &decoders[i];
    if (decoder)
        decoder->handle = handle;
    pthread_mutex_unlock(&decoders_lock);
    if (!decoder)
        return -1;
    decoder->waiting = 0;
    memset(&decoder->info, 0, sizeof(decoder->info));
    memcpy(&decoder->info, old_info, OLD_STREAM_INFO);
    decoder->config = (struct new_config) {
        .format = old->format,
        .no_3d = 1,
        .input_size = old->input_size ? old->input_size : 4 * 1024 * 1024,
        .align = old->align,
        .holding_deinterlace = old->holding_deinterlace,
        .holding_display = old->holding_display,
        .holding_rotate = old->holding_rotate,
        .smooth = old->smooth,
        .memory = firmware_memory(),
    };
    return next(handle, &decoder->info, &decoder->config);
}

void DestroyVideoDecoder(void *handle)
{
    void (*next)(void *) = (void (*)(void *))cedar("libvdecoder.so", "DestroyVideoDecoder");
    if (next)
        next(handle);
    pthread_mutex_lock(&decoders_lock);
    for (int i = 0; i < DECODERS; i++)
        if (decoders[i].handle == handle)
            decoders[i].handle = NULL;
    pthread_mutex_unlock(&decoders_lock);
}

struct stream_data {
    char *data;
    int length;
    int64_t pts, pcr;
    int first, last, id, stream, valid;
    unsigned has_video_info;
    void *video_info;
};

/* The firmware's version skips data that isn't marked as valid */
int SubmitVideoStreamData(void *handle, struct stream_data *data, int stream)
{
    static int (*next)(void *, struct stream_data *, int);
    if (!next)
        next = (int (*)(void *, struct stream_data *, int))cedar("libvdecoder.so", "SubmitVideoStreamData");
    data->valid = 1;
    int result = next ? next(handle, data, stream) : -1;
    struct decoder *decoder = find_decoder(handle);
    if (!result && decoder)
        decoder->waiting++;
    return result;
}

void ResetVideoDecoder(void *handle)
{
    void (*next)(void *) = (void (*)(void *))cedar("libvdecoder.so", "ResetVideoDecoder");
    struct decoder *decoder = find_decoder(handle);
    if (next)
        next(handle);
    if (decoder)
        decoder->waiting = 0;
}

/*
 * The firmware's version looks through new data in a thread of its own and has nothing to decode until
 * that is done. h264_cedar would go on with the next packet, and lose count of them: wait here.
 * It also waits to be reopened when the size changes. h264_cedar keeps no pictures, so that can be now.
 */
int DecodeVideoStream(void *handle, int end, int key_only, int drop_b, int64_t time)
{
    static int (*next)(void *, int, int, int, int64_t);
    struct decoder *decoder = find_decoder(handle);
    if (!next)
        next = (int (*)(void *, int, int, int, int64_t))cedar("libvdecoder.so", "DecodeVideoStream");
    if (!next || !decoder)
        return -1;
    int result = next(handle, end, key_only, drop_b, time);
    for (int tries = 0; result == NO_BITSTREAM && decoder->waiting && tries < 60; tries++) {
        usleep(500);
        result = next(handle, end, key_only, drop_b, time);
    }
    if (result == NO_BITSTREAM)
        decoder->waiting = 0; /* skipped */
    else if ((result == FRAME_DECODED || result == KEYFRAME_DECODED) && decoder->waiting)
        decoder->waiting--;
    else if (result == RESOLUTION_CHANGE) {
        int (*reopen)(void *, void *, void *) = (int (*)(void *, void *, void *))cedar("libvdecoder.so", "ReopenVideoEngine");
        if (!reopen || reopen(handle, &decoder->config, &decoder->info))
            return -1;
    }
    return result;
}
