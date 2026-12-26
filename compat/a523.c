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
 *
 * Build: aarch64-linux-gnu-gcc-12 -O2 -Wall -Wextra -shared -fPIC -o liba523.so a523.c -ldl
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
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
