// SPDX-License-Identifier: MIT
// FlashFilter compositor hook: shared core. See ff_hook.hpp.

#include "ff_hook.hpp"
#include "ff_hook_proto.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <xf86drm.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

#ifndef EGL_DRM_RENDER_NODE_FILE_EXT
#define EGL_DRM_RENDER_NODE_FILE_EXT 0x3377
#endif

namespace ff {

namespace {

constexpr uint64_t kReconnectIntervalNs = 1'000'000'000;
// How long a frame waits for flashfilter before it counts as late. A healthy
// filter answers well inside one refresh. Only the first late frame waits this
// long: while it is still outstanding, later frames show the last filtered
// frame without waiting. Override with FF_HOOK_TIMEOUT_MS.
constexpr int kDefaultTimeoutMs = 50;
// A frame still unanswered after this long means flashfilter is stuck:
// disconnect, show the desktop unfiltered, tell the user, and keep trying to
// reconnect.
constexpr uint64_t kGiveUpNs = 2'000'000'000;
// The pixel format of both shared buffers. ARGB8888 is the one format every
// GL driver can render to and the server imports as Bgra8Unorm (the same as the
// nested compositor's scanout buffers).
constexpr uint32_t kFourcc = DRM_FORMAT_ARGB8888;

void logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void logf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "[flashfilter-hook] ");
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
}

int timeoutMs()
{
    static const int value = [] {
        const char *env = std::getenv("FF_HOOK_TIMEOUT_MS");
        const int v = env ? std::atoi(env) : 0;
        return v > 0 ? v : kDefaultTimeoutMs;
    }();
    return value;
}

std::string socketPath()
{
    const char *dir = std::getenv("XDG_RUNTIME_DIR");
    if (!dir || !*dir) {
        return {};
    }
    return std::string(dir) + "/" FF_HOOK_SOCKET_NAME;
}

template<typename T>
T load(const char *name)
{
    return reinterpret_cast<T>(eglGetProcAddress(name));
}

// GL/EGL entry points, resolved once through eglGetProcAddress so the core links
// against neither libGL nor libGLESv2 and works whichever API (desktop GL in
// KWin, GLES in Hyprland) the compositor's context uses.
struct Gl {
    bool loaded = false;

    PFNEGLQUERYDISPLAYATTRIBEXTPROC queryDisplayAttrib = nullptr;
    PFNEGLQUERYDEVICESTRINGEXTPROC queryDeviceString = nullptr;
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC queryDmaBufModifiers = nullptr;
    PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
    PFNEGLCREATESYNCKHRPROC createSync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroySync = nullptr;
    PFNEGLWAITSYNCKHRPROC waitSync = nullptr;
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dupNativeFence = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC imageTargetTexture = nullptr;

    void (*genTextures)(GLsizei, GLuint *) = nullptr;
    void (*deleteTextures)(GLsizei, const GLuint *) = nullptr;
    void (*bindTexture)(GLenum, GLuint) = nullptr;
    void (*texParameteri)(GLenum, GLenum, GLint) = nullptr;
    void (*genFramebuffers)(GLsizei, GLuint *) = nullptr;
    void (*deleteFramebuffers)(GLsizei, const GLuint *) = nullptr;
    void (*bindFramebuffer)(GLenum, GLuint) = nullptr;
    void (*framebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint) = nullptr;
    GLenum (*checkFramebufferStatus)(GLenum) = nullptr;
    void (*blitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum) = nullptr;
    void (*getIntegerv)(GLenum, GLint *) = nullptr;
    GLboolean (*isEnabled)(GLenum) = nullptr;
    void (*enable)(GLenum) = nullptr;
    void (*disable)(GLenum) = nullptr;
    void (*flush)() = nullptr;
    void (*finish)() = nullptr;
    GLenum (*getError)() = nullptr;
    void (*readPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *) = nullptr;

    bool load()
    {
        if (loaded) {
            return true;
        }
        queryDisplayAttrib = ff::load<PFNEGLQUERYDISPLAYATTRIBEXTPROC>("eglQueryDisplayAttribEXT");
        queryDeviceString = ff::load<PFNEGLQUERYDEVICESTRINGEXTPROC>("eglQueryDeviceStringEXT");
        queryDmaBufModifiers = ff::load<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>("eglQueryDmaBufModifiersEXT");
        createImage = ff::load<PFNEGLCREATEIMAGEKHRPROC>("eglCreateImageKHR");
        destroyImage = ff::load<PFNEGLDESTROYIMAGEKHRPROC>("eglDestroyImageKHR");
        createSync = ff::load<PFNEGLCREATESYNCKHRPROC>("eglCreateSyncKHR");
        destroySync = ff::load<PFNEGLDESTROYSYNCKHRPROC>("eglDestroySyncKHR");
        waitSync = ff::load<PFNEGLWAITSYNCKHRPROC>("eglWaitSyncKHR");
        dupNativeFence = ff::load<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>("eglDupNativeFenceFDANDROID");
        imageTargetTexture = ff::load<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>("glEGLImageTargetTexture2DOES");

        genTextures = ff::load<decltype(genTextures)>("glGenTextures");
        deleteTextures = ff::load<decltype(deleteTextures)>("glDeleteTextures");
        bindTexture = ff::load<decltype(bindTexture)>("glBindTexture");
        texParameteri = ff::load<decltype(texParameteri)>("glTexParameteri");
        genFramebuffers = ff::load<decltype(genFramebuffers)>("glGenFramebuffers");
        deleteFramebuffers = ff::load<decltype(deleteFramebuffers)>("glDeleteFramebuffers");
        bindFramebuffer = ff::load<decltype(bindFramebuffer)>("glBindFramebuffer");
        framebufferTexture2D = ff::load<decltype(framebufferTexture2D)>("glFramebufferTexture2D");
        checkFramebufferStatus = ff::load<decltype(checkFramebufferStatus)>("glCheckFramebufferStatus");
        blitFramebuffer = ff::load<decltype(blitFramebuffer)>("glBlitFramebuffer");
        getIntegerv = ff::load<decltype(getIntegerv)>("glGetIntegerv");
        isEnabled = ff::load<decltype(isEnabled)>("glIsEnabled");
        enable = ff::load<decltype(enable)>("glEnable");
        disable = ff::load<decltype(disable)>("glDisable");
        flush = ff::load<decltype(flush)>("glFlush");
        finish = ff::load<decltype(finish)>("glFinish");
        getError = ff::load<decltype(getError)>("glGetError");
        readPixels = ff::load<decltype(readPixels)>("glReadPixels");

        // The fence functions are optional (we fall back to glFinish / no wait);
        // everything else is required.
        loaded = queryDisplayAttrib && queryDeviceString && queryDmaBufModifiers && createImage
            && destroyImage && imageTargetTexture && genTextures && deleteTextures && bindTexture
            && texParameteri && genFramebuffers && deleteFramebuffers && bindFramebuffer
            && framebufferTexture2D && checkFramebufferStatus && blitFramebuffer && getIntegerv
            && isEnabled && enable && disable && flush && finish && getError;
        if (!loaded) {
            logf("missing required EGL/GL entry points; the hook stays inactive");
        }
        return loaded;
    }

    bool nativeFences() const { return createSync && destroySync && dupNativeFence; }
};

struct Buffer {
    gbm_bo *bo = nullptr;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint texture = 0;
    GLuint fbo = 0;
    uint32_t offset = 0;
    uint32_t stride = 0;
};

struct OwnedFd {
    int fd = -1;
    OwnedFd() = default;
    OwnedFd(const OwnedFd &) = delete;
    OwnedFd &operator=(const OwnedFd &) = delete;
    OwnedFd &operator=(OwnedFd &&other) noexcept
    {
        reset(other.fd);
        other.fd = -1;
        return *this;
    }
    ~OwnedFd() { reset(-1); }
    void reset(int newFd)
    {
        if (fd >= 0) {
            close(fd);
        }
        fd = newFd;
    }
    int release()
    {
        const int f = fd;
        fd = -1;
        return f;
    }
};

struct OutputState {
    uint64_t id = 0;
    int width = 0;
    int height = 0;
    uint64_t modifier = DRM_FORMAT_MOD_INVALID;
    EGLContext glContext = EGL_NO_CONTEXT; // the context `texture`/`fbo` belong to
    Buffer in;
    Buffer out;
    bool announced = false; // OUTPUT sent for the current buffers
    bool broken = false;    // a GL error on this output: pass it through until resized
    bool failureReported = false; // flashfilter has been told so
    bool hasFiltered = false; // `out` holds a filtered frame
    // A frame flashfilter didn't answer in time (0 for none), and since when.
    uint64_t lateSeq = 0;
    uint64_t lateSinceNs = 0;
    // Release fence that came with the late frame's DONE: the GPU must wait on
    // it before reading `out`.
    OwnedFd lateFence;
};

// Saved GL state around our blits, restored afterwards so the compositor's own
// state tracking (KWin's framebuffer stack, Hyprland's bound FB) stays valid.
struct GlStateGuard {
    const Gl &gl;
    GLint read = 0;
    GLint draw = 0;
    GLboolean scissor = GL_FALSE;
    explicit GlStateGuard(const Gl &g)
        : gl(g)
    {
        gl.getIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
        gl.getIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
        scissor = gl.isEnabled(GL_SCISSOR_TEST);
        if (scissor) {
            gl.disable(GL_SCISSOR_TEST);
        }
    }
    ~GlStateGuard()
    {
        gl.bindFramebuffer(GL_READ_FRAMEBUFFER, read);
        gl.bindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
        if (scissor) {
            gl.enable(GL_SCISSOR_TEST);
        }
    }
};

// FF_HOOK_DUMP_DIR debugging: every FF_HOOK_DUMP_EVERY-th frame (default 60),
// write the framebuffer as a PPM: before filtering ("in") and what will be
// presented ("out"). This is the only way to see the hook's result on a
// headless compositor.
const char *dumpDir()
{
    static const char *dir = std::getenv("FF_HOOK_DUMP_DIR");
    return dir && *dir ? dir : nullptr;
}

uint64_t dumpEvery()
{
    static const uint64_t every = [] {
        const char *env = std::getenv("FF_HOOK_DUMP_EVERY");
        const long v = env ? std::atol(env) : 0;
        return v > 0 ? uint64_t(v) : uint64_t(60);
    }();
    return every;
}

void dumpFramebuffer(const Gl &gl, GLuint fbo, int w, int h, const std::string &path)
{
    if (!gl.readPixels) {
        return;
    }
    std::vector<uint8_t> rgba(size_t(w) * h * 4);
    gl.bindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    gl.readPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) {
        return;
    }
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    std::vector<uint8_t> row(size_t(w) * 3);
    // Rows bottom-up, as GL reads them. Whether that comes out upright depends
    // on the compositor's framebuffer convention (KWin's dumps are upside down).
    for (int y = h - 1; y >= 0; --y) {
        const uint8_t *src = &rgba[size_t(y) * w * 4];
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = src[x * 4 + 0];
            row[x * 3 + 1] = src[x * 4 + 1];
            row[x * 3 + 2] = src[x * 4 + 2];
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
}

bool sendMessage(int fd, const void *msg, size_t len, const int *fds, int nfds)
{
    iovec iov{const_cast<void *>(msg), len};
    msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * 4)];
    if (nfds > 0) {
        std::memset(control, 0, sizeof(control));
        mh.msg_control = control;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
        cmsghdr *c = CMSG_FIRSTHDR(&mh);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
        std::memcpy(CMSG_DATA(c), fds, sizeof(int) * nfds);
    }
    for (;;) {
        const ssize_t n = sendmsg(fd, &mh, MSG_NOSIGNAL);
        if (n == static_cast<ssize_t>(len)) {
            return true;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN)) {
            // Seqpacket send buffer full: the server is not reading. Wait a
            // little rather than dropping a message mid-protocol.
            pollfd p{fd, POLLOUT, 0};
            if (poll(&p, 1, timeoutMs()) > 0) {
                continue;
            }
        }
        return false;
    }
}

// Receive one datagram. Returns its length, 0 when nothing is pending (only
// with MSG_DONTWAIT), -1 on a dead connection.
ssize_t recvMessage(int fd, uint8_t *buf, size_t cap, int *fds, int *nfds)
{
    iovec iov{buf, cap};
    msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * 4)];
    mh.msg_control = control;
    mh.msg_controllen = sizeof(control);
    *nfds = 0;
    for (;;) {
        const ssize_t n = recvmsg(fd, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN)) {
            return 0;
        }
        if (n <= 0) {
            return -1; // error, or 0 = orderly shutdown
        }
        for (cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                const int count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                for (int i = 0; i < count && *nfds < 4; ++i) {
                    std::memcpy(&fds[(*nfds)++], CMSG_DATA(c) + i * sizeof(int), sizeof(int));
                }
            }
        }
        return n;
    }
}

void closeFds(int *fds, int nfds)
{
    for (int i = 0; i < nfds; ++i) {
        if (fds[i] >= 0) {
            close(fds[i]);
        }
    }
}

} // namespace

uint64_t outputId(const std::string &name)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned char c : name) {
        h ^= c;
        h *= 0x100000001b3ull;
    }
    return h;
}

uint64_t monotonicNs()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1'000'000'000ull + uint64_t(ts.tv_nsec);
}

struct HookClient::Impl {
    Gl gl;
    EGLDisplay display = EGL_NO_DISPLAY;
    int drmFd = -1;
    gbm_device *gbm = nullptr;
    dev_t renderNode = 0;
    bool gpuReady = false;
    bool gpuFailed = false;
    std::vector<uint64_t> serverModifiers;
    std::vector<uint64_t> modifiers; // both EGL-renderable and server-importable
    std::map<std::string, OutputState> outputs;

    ~Impl()
    {
        if (gbm) {
            gbm_device_destroy(gbm);
        }
        if (drmFd >= 0) {
            close(drmFd);
        }
    }

    // Find the render node behind the compositor's EGLDisplay and open gbm on
    // it. Needs no current context, only the display.
    bool initGpu(EGLDisplay dpy)
    {
        if (gpuReady) {
            return true;
        }
        if (gpuFailed || dpy == EGL_NO_DISPLAY || !gl.load()) {
            return false;
        }
        gpuFailed = true; // until proven otherwise; we only try once
        display = dpy;

        EGLAttrib device = 0;
        if (!gl.queryDisplayAttrib(dpy, EGL_DEVICE_EXT, &device) || !device) {
            logf("EGL display has no EGLDevice (EGL_EXT_device_query); cannot find the GPU");
            return false;
        }
        const auto eglDevice = reinterpret_cast<EGLDeviceEXT>(device);
        std::string node;
        if (const char *render = gl.queryDeviceString(eglDevice, EGL_DRM_RENDER_NODE_FILE_EXT)) {
            node = render;
        } else if (const char *primary = gl.queryDeviceString(eglDevice, EGL_DRM_DEVICE_FILE_EXT)) {
            const int fd = open(primary, O_RDWR | O_CLOEXEC);
            if (fd >= 0) {
                if (char *name = drmGetRenderDeviceNameFromFd(fd)) {
                    node = name;
                    std::free(name);
                }
                close(fd);
            }
        }
        if (node.empty()) {
            logf("could not resolve the compositor's DRM render node");
            return false;
        }

        drmFd = open(node.c_str(), O_RDWR | O_CLOEXEC);
        struct stat st{};
        if (drmFd < 0 || fstat(drmFd, &st) != 0) {
            logf("open %s: %s", node.c_str(), std::strerror(errno));
            return false;
        }
        renderNode = st.st_rdev;
        gbm = gbm_create_device(drmFd);
        if (!gbm) {
            logf("gbm_create_device(%s) failed", node.c_str());
            return false;
        }

        // Modifiers the compositor's GL can render to (not external-only).
        EGLint count = 0;
        gl.queryDmaBufModifiers(dpy, kFourcc, 0, nullptr, nullptr, &count);
        std::vector<EGLuint64KHR> mods(count);
        std::vector<EGLBoolean> external(count);
        if (count > 0) {
            gl.queryDmaBufModifiers(dpy, kFourcc, count, mods.data(), external.data(), &count);
        }
        modifiers.clear();
        for (EGLint i = 0; i < count; ++i) {
            if (!external[i]) {
                modifiers.push_back(mods[i]);
            }
        }
        logf("GPU %s (%u:%u), %zu renderable modifiers", node.c_str(), major(renderNode), minor(renderNode),
             modifiers.size());
        gpuFailed = false;
        gpuReady = true;
        return true;
    }

    std::vector<uint64_t> commonModifiers() const
    {
        std::vector<uint64_t> out;
        for (uint64_t m : modifiers) {
            if (std::find(serverModifiers.begin(), serverModifiers.end(), m) != serverModifiers.end()) {
                out.push_back(m);
            }
        }
        return out;
    }

    void destroyGl(Buffer &b)
    {
        if (b.fbo) {
            gl.deleteFramebuffers(1, &b.fbo);
            b.fbo = 0;
        }
        if (b.texture) {
            gl.deleteTextures(1, &b.texture);
            b.texture = 0;
        }
    }

    void destroyBuffer(Buffer &b, bool glCurrent)
    {
        if (glCurrent) {
            destroyGl(b);
        }
        if (b.image != EGL_NO_IMAGE_KHR) {
            gl.destroyImage(display, b.image);
            b.image = EGL_NO_IMAGE_KHR;
        }
        if (b.bo) {
            gbm_bo_destroy(b.bo);
            b.bo = nullptr;
        }
    }

    // GL objects are per context; if the compositor switched contexts since we
    // made them (KWin can recreate its context), drop and remake them.
    bool ensureGl(OutputState &o)
    {
        const EGLContext ctx = eglGetCurrentContext();
        if (o.glContext == ctx && o.in.fbo && o.out.fbo) {
            return true;
        }
        if (o.glContext == ctx) {
            destroyGl(o.in);
            destroyGl(o.out);
        } else {
            // The old context's names are meaningless here; just forget them.
            o.in.texture = o.in.fbo = o.out.texture = o.out.fbo = 0;
        }
        o.glContext = ctx;
        GLint prevTex = 0, prevDraw = 0;
        gl.getIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
        gl.getIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
        bool ok = true;
        for (Buffer *b : {&o.in, &o.out}) {
            gl.genTextures(1, &b->texture);
            gl.bindTexture(GL_TEXTURE_2D, b->texture);
            gl.texParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.texParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            gl.imageTargetTexture(GL_TEXTURE_2D, b->image);
            gl.genFramebuffers(1, &b->fbo);
            gl.bindFramebuffer(GL_DRAW_FRAMEBUFFER, b->fbo);
            gl.framebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, b->texture, 0);
            if (gl.checkFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                logf("dmabuf framebuffer incomplete");
                ok = false;
            }
        }
        gl.bindTexture(GL_TEXTURE_2D, prevTex);
        gl.bindFramebuffer(GL_DRAW_FRAMEBUFFER, prevDraw);
        return ok;
    }

    bool allocate(Buffer &b, int w, int h, const std::vector<uint64_t> &mods)
    {
        b.bo = gbm_bo_create_with_modifiers2(gbm, w, h, kFourcc, mods.data(), mods.size(), GBM_BO_USE_RENDERING);
        if (!b.bo) {
            logf("gbm_bo_create_with_modifiers2 %dx%d failed: %s", w, h, std::strerror(errno));
            return false;
        }
        if (gbm_bo_get_plane_count(b.bo) != 1) {
            logf("allocated a %d-plane buffer; only single-plane is supported", gbm_bo_get_plane_count(b.bo));
            return false;
        }
        b.offset = gbm_bo_get_offset(b.bo, 0);
        b.stride = gbm_bo_get_stride_for_plane(b.bo, 0);
        const uint64_t modifier = gbm_bo_get_modifier(b.bo);
        const int fd = gbm_bo_get_fd_for_plane(b.bo, 0);
        if (fd < 0) {
            logf("gbm_bo_get_fd_for_plane failed");
            return false;
        }
        const EGLint attribs[] = {
            EGL_WIDTH, w,
            EGL_HEIGHT, h,
            EGL_LINUX_DRM_FOURCC_EXT, EGLint(kFourcc),
            EGL_DMA_BUF_PLANE0_FD_EXT, fd,
            EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGLint(b.offset),
            EGL_DMA_BUF_PLANE0_PITCH_EXT, EGLint(b.stride),
            EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGLint(modifier & 0xffffffff),
            EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGLint(modifier >> 32),
            EGL_NONE,
        };
        b.image = gl.createImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attribs);
        close(fd);
        if (b.image == EGL_NO_IMAGE_KHR) {
            logf("eglCreateImageKHR(dmabuf) failed: 0x%x", eglGetError());
            return false;
        }
        return true;
    }
};

HookClient::HookClient(std::string compositorName)
    : m_compositor(std::move(compositorName))
    , m_impl(std::make_unique<Impl>())
{
}

HookClient::~HookClient()
{
    if (m_fd >= 0) {
        close(m_fd);
    }
    // GPU objects: releaseGpuResources() should have run with a context
    // current; whatever is left (EGLImages, bos) is freed without GL here.
    for (auto &[name, o] : m_impl->outputs) {
        m_impl->destroyBuffer(o.in, false);
        m_impl->destroyBuffer(o.out, false);
    }
}

void HookClient::setEglDisplay(void *display)
{
    m_impl->initGpu(static_cast<EGLDisplay>(display));
}

bool HookClient::tryConnect()
{
    if (m_fd >= 0) {
        return true;
    }
    const uint64_t now = monotonicNs();
    if (m_lastConnectAttemptNs && now - m_lastConnectAttemptNs < kReconnectIntervalNs) {
        return false;
    }
    m_lastConnectAttemptNs = now;

    // HELLO names the GPU, so we need the compositor's display first.
    if (!m_impl->gpuReady) {
        return false;
    }

    const std::string path = socketPath();
    if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) {
        return false;
    }
    const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        return false;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    if (connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd); // flashfilter not running (yet): try again later, quietly
        return false;
    }

    ff_msg_hello hello{};
    hello.hdr = {FF_MSG_HELLO, sizeof(hello)};
    hello.version = FF_HOOK_PROTOCOL_VERSION;
    hello.render_major = major(m_impl->renderNode);
    hello.render_minor = minor(m_impl->renderNode);
    hello.fourcc = kFourcc;
    std::snprintf(hello.compositor, sizeof(hello.compositor), "%s", m_compositor.c_str());
    if (!sendMessage(fd, &hello, sizeof(hello), nullptr, 0)) {
        close(fd);
        return false;
    }
    m_fd = fd;
    m_configured = false;
    logf("connected to flashfilter");
    return true;
}

void HookClient::disconnect(const char *why)
{
    if (m_fd < 0) {
        return;
    }
    logf("disconnected from flashfilter: %s", why);
    // Filtering when the connection dropped: the app crashed or hung. A clean
    // quit turns the filter off (STATE) before closing, so it isn't reported.
    const bool wasFiltering = m_lastReportedActive;
    close(m_fd);
    m_fd = -1;
    m_configured = false;
    m_serverActive = false;
    // The server forgets our buffers with the connection; announce again later.
    for (auto &[name, o] : m_impl->outputs) {
        o.announced = false;
        o.failureReported = false;
        o.hasFiltered = false; // what `out` holds is from before
        o.lateSeq = 0;
        o.lateFence.reset(-1);
    }
    setActive(false);
    if (wasFiltering) {
        notice(Notice::Stopped);
    }
}

void HookClient::notice(Notice n)
{
    const bool stopped = n == Notice::Stopped;
    if (stopped == m_stoppedNoticed) {
        return; // already said so
    }
    m_stoppedNoticed = stopped;
    if (onNotice) {
        onNotice(n);
    }
}

bool HookClient::active() const
{
    return m_fd >= 0 && m_configured && m_serverActive;
}

void HookClient::setActive(bool)
{
    const bool now = active();
    if (now != m_lastReportedActive) {
        m_lastReportedActive = now;
        logf("filter %s", now ? "active: intercepting frames" : "inactive: frames pass through");
        if (onActiveChanged) {
            onActiveChanged(now);
        }
        if (now) {
            notice(Notice::Resumed);
        }
    }
}

bool HookClient::handleMessage(const uint8_t *buf, size_t len, int *fds, int nfds, uint64_t waitSeq,
                               bool *gotDone, uint32_t *doneStatus, uint32_t *doneFlags)
{
    if (len < sizeof(ff_msg_header)) {
        closeFds(fds, nfds);
        return false;
    }
    ff_msg_header hdr;
    std::memcpy(&hdr, buf, sizeof(hdr));
    switch (hdr.type) {
    case FF_MSG_CONFIG: {
        closeFds(fds, nfds);
        if (len < sizeof(ff_msg_config)) {
            return false;
        }
        ff_msg_config cfg;
        std::memcpy(&cfg, buf, sizeof(cfg));
        if (cfg.version != FF_HOOK_PROTOCOL_VERSION) {
            logf("protocol mismatch: flashfilter speaks v%u, we speak v%u", cfg.version, FF_HOOK_PROTOCOL_VERSION);
            return false;
        }
        m_impl->serverModifiers.assign(cfg.modifiers, cfg.modifiers + std::min(cfg.n_modifiers, FF_HOOK_MAX_MODIFIERS));
        m_wantsFailures = (cfg.flags & FF_CONFIG_WANTS_FAILURES) != 0;
        m_configured = true;
        m_serverActive = cfg.active != 0;
        m_leaveCaptures = (cfg.flags & FF_STATE_LEAVE_CAPTURES) != 0;
        setActive(m_serverActive);
        return true;
    }
    case FF_MSG_STATE: {
        closeFds(fds, nfds);
        if (len < sizeof(ff_msg_state)) {
            return false;
        }
        ff_msg_state st;
        std::memcpy(&st, buf, sizeof(st));
        m_serverActive = st.active != 0;
        if (!m_serverActive) {
            // Out of date by the time it's turned on again.
            for (auto &[name, o] : m_impl->outputs) {
                o.hasFiltered = false;
            }
        }
        m_leaveCaptures = (st.flags & FF_STATE_LEAVE_CAPTURES) != 0;
        // Still on: flashfilter's settings changed, so the screen has to be drawn again
        // even if nothing on it moves.
        if (active() && m_lastReportedActive && onActiveChanged) {
            onActiveChanged(true);
        }
        setActive(m_serverActive);
        return true;
    }
    case FF_MSG_DONE: {
        if (len < sizeof(ff_msg_done)) {
            closeFds(fds, nfds);
            return false;
        }
        ff_msg_done done;
        std::memcpy(&done, buf, sizeof(done));
        if (gotDone && done.seq == waitSeq) {
            *gotDone = true;
            *doneStatus = done.status;
            *doneFlags = done.flags;
            // Release fence: make the GPU (not this thread) wait for it before
            // our copy-back reads `out`.
            if ((done.flags & FF_DONE_HAS_RELEASE_FENCE) && nfds > 0 && m_impl->gl.createSync && m_impl->gl.waitSync) {
                const EGLint attribs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fds[0], EGL_NONE};
                EGLSyncKHR sync = m_impl->gl.createSync(m_impl->display, EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
                if (sync != EGL_NO_SYNC_KHR) {
                    fds[0] = -1; // EGL owns it now
                    m_impl->gl.waitSync(m_impl->display, sync, 0);
                    m_impl->gl.destroySync(m_impl->display, sync);
                }
            }
        }
        // The answer to a frame that was late: `out` now holds it.
        for (auto &[name, o] : m_impl->outputs) {
            if (o.id == done.output_id && o.lateSeq != 0 && o.lateSeq == done.seq) {
                o.lateSeq = 0;
                o.hasFiltered = m_serverActive && done.status == FF_DONE_FILTERED;
                if (o.hasFiltered) {
                    if ((done.flags & FF_DONE_HAS_RELEASE_FENCE) && nfds > 0) {
                        o.lateFence.reset(fds[0]);
                        fds[0] = -1;
                    }
                }
                break;
            }
        }
        // Anything else is a DONE for an output that has since gone away.
        closeFds(fds, nfds);
        return true;
    }
    default:
        closeFds(fds, nfds);
        logf("unexpected message type %u", hdr.type);
        return false;
    }
}

void HookClient::dispatch()
{
    uint8_t buf[sizeof(ff_msg_config)];
    int fds[4];
    int nfds = 0;
    while (m_fd >= 0) {
        const ssize_t n = recvMessage(m_fd, buf, sizeof(buf), fds, &nfds);
        if (n == 0) {
            return;
        }
        if (n < 0) {
            disconnect("connection closed");
            return;
        }
        if (!handleMessage(buf, size_t(n), fds, nfds, 0, nullptr, nullptr, nullptr)) {
            disconnect("protocol error");
            return;
        }
    }
}

static bool copyOut(HookClient::Impl &d, const OutputInfo &info, OutputState &o, unsigned targetFbo);

void HookClient::reportFailure(const std::string &name)
{
    OutputState &o = m_impl->outputs[name];
    if (!m_wantsFailures || o.failureReported) {
        return;
    }
    ff_msg_output_failed msg{};
    msg.hdr = {FF_MSG_OUTPUT_FAILED, sizeof(msg)};
    msg.output_id = outputId(name);
    std::snprintf(msg.name, sizeof(msg.name), "%s", name.c_str());
    o.failureReported = sendMessage(m_fd, &msg, sizeof(msg), nullptr, 0);
}

FrameResult HookClient::processFrame(const OutputInfo &info, unsigned targetFbo, uint64_t presentTimeNs,
                                     bool *wantsRepaint)
{
    if (wantsRepaint) {
        *wantsRepaint = false;
    }
    if (!active() || info.width <= 0 || info.height <= 0) {
        return FrameResult::Passthrough;
    }
    Impl &d = *m_impl;
    Gl &gl = d.gl;

    OutputState &o = d.outputs[info.name];
    if (o.width != info.width || o.height != info.height || !o.in.bo) {
        d.destroyBuffer(o.in, o.glContext == eglGetCurrentContext());
        d.destroyBuffer(o.out, o.glContext == eglGetCurrentContext());
        const bool reported = o.failureReported && o.width == info.width && o.height == info.height;
        o = OutputState{};
        o.failureReported = reported;
        o.id = outputId(info.name);
        o.width = info.width;
        o.height = info.height;
        const auto mods = d.commonModifiers();
        if (mods.empty()) {
            logf("no DRM modifier both the compositor and flashfilter support; passing %s through", info.name.c_str());
            o.broken = true;
        } else if (!d.allocate(o.in, info.width, info.height, mods) || !d.allocate(o.out, info.width, info.height, mods)) {
            o.broken = true;
        } else {
            o.modifier = gbm_bo_get_modifier(o.in.bo);
        }
    }
    if (o.broken) {
        reportFailure(info.name);
        return FrameResult::Passthrough;
    }
    if (!d.ensureGl(o)) {
        o.broken = true;
        reportFailure(info.name);
        return FrameResult::Passthrough;
    }

    if (!o.announced) {
        ff_msg_output msg{};
        msg.hdr = {FF_MSG_OUTPUT, sizeof(msg)};
        msg.output_id = o.id;
        msg.width = o.width;
        msg.height = o.height;
        msg.refresh_mhz = info.refreshMhz;
        msg.fourcc = kFourcc;
        msg.modifier = o.modifier;
        msg.in_offset = o.in.offset;
        msg.in_stride = o.in.stride;
        msg.out_offset = o.out.offset;
        msg.out_stride = o.out.stride;
        std::snprintf(msg.name, sizeof(msg.name), "%s", info.name.c_str());
        int fds[2] = {gbm_bo_get_fd_for_plane(o.in.bo, 0), gbm_bo_get_fd_for_plane(o.out.bo, 0)};
        const bool sent = fds[0] >= 0 && fds[1] >= 0 && sendMessage(m_fd, &msg, sizeof(msg), fds, 2);
        closeFds(fds, 2);
        if (!sent) {
            disconnect("send OUTPUT failed");
            return FrameResult::Passthrough;
        }
        o.announced = true;
        o.failureReported = false;
        logf("output %s: %dx%d, modifier 0x%llx", info.name.c_str(), o.width, o.height,
             static_cast<unsigned long long>(o.modifier));
    }

    GlStateGuard guard(gl);
    while (gl.getError() != GL_NO_ERROR) {
    }

    // 0. A frame flashfilter hasn't answered yet: don't stall the compositor
    // waiting on it again. Pick up its answer if it arrived; otherwise show
    // the last filtered frame and keep frames coming so we notice when it does.
    if (o.lateSeq != 0) {
        dispatch();
        if (m_fd < 0) {
            return FrameResult::Passthrough;
        }
        if (o.lateSeq != 0) {
            if (monotonicNs() - o.lateSinceNs >= kGiveUpNs) {
                disconnect("not responding");
                return FrameResult::Passthrough;
            }
            if (wantsRepaint) {
                *wantsRepaint = true;
            }
            return o.hasFiltered && copyOut(*m_impl, info, o, targetFbo) ? FrameResult::Filtered : FrameResult::Passthrough;
        }
        // It caught up: filter this frame as usual.
    }

    // 1. Composited frame -> `in`.
    gl.bindFramebuffer(GL_READ_FRAMEBUFFER, targetFbo);
    gl.bindFramebuffer(GL_DRAW_FRAMEBUFFER, o.in.fbo);
    gl.blitFramebuffer(0, 0, o.width, o.height, 0, 0, o.width, o.height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (const GLenum err = gl.getError(); err != GL_NO_ERROR) {
        // Typically a floating-point framebuffer (HDR / colour-managed
        // intermediate), which glBlitFramebuffer cannot convert to 8-bit.
        logf("copying %s's framebuffer failed (GL error 0x%x); passing it through", info.name.c_str(), err);
        o.broken = true;
        return FrameResult::Passthrough;
    }

    const bool dump = dumpDir() && (m_seq + 1) % dumpEvery() == 0;
    const std::string dumpBase = dump ? std::string(dumpDir()) + "/" + info.name + "-" + std::to_string(m_seq + 1) : "";
    if (dump) {
        dumpFramebuffer(gl, o.in.fbo, o.width, o.height, dumpBase + "-in.ppm");
    }

    // 2. Hand it over, with a fence that signals once the copy has landed.
    int fence = -1;
    if (gl.nativeFences()) {
        const EGLint attribs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, EGL_NO_NATIVE_FENCE_FD_ANDROID, EGL_NONE};
        EGLSyncKHR sync = gl.createSync(d.display, EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
        gl.flush();
        if (sync != EGL_NO_SYNC_KHR) {
            fence = gl.dupNativeFence(d.display, sync);
            gl.destroySync(d.display, sync);
        }
    }
    if (fence < 0) {
        gl.finish();
    }

    const uint64_t seq = ++m_seq;
    ff_msg_frame frame{};
    frame.hdr = {FF_MSG_FRAME, sizeof(frame)};
    frame.output_id = o.id;
    frame.seq = seq;
    frame.time_ns = presentTimeNs;
    frame.flags = fence >= 0 ? FF_FRAME_HAS_ACQUIRE_FENCE : 0;
    const bool sent = sendMessage(m_fd, &frame, sizeof(frame), &fence, fence >= 0 ? 1 : 0);
    if (fence >= 0) {
        close(fence);
    }
    if (!sent) {
        disconnect("send FRAME failed");
        return FrameResult::Passthrough;
    }

    // 3. Wait for the filtered frame.
    bool gotDone = false;
    uint32_t status = FF_DONE_PASSTHROUGH;
    uint32_t flags = 0;
    const uint64_t deadline = monotonicNs() + uint64_t(timeoutMs()) * 1'000'000ull;
    uint8_t buf[sizeof(ff_msg_config)];
    while (!gotDone && m_fd >= 0) {
        const uint64_t now = monotonicNs();
        if (now >= deadline) {
            break;
        }
        pollfd p{m_fd, POLLIN, 0};
        const int r = poll(&p, 1, int((deadline - now + 999'999) / 1'000'000));
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            break;
        }
        int fds[4];
        int nfds = 0;
        const ssize_t n = recvMessage(m_fd, buf, sizeof(buf), fds, &nfds);
        if (n == 0) {
            continue;
        }
        if (n < 0) {
            disconnect("connection closed");
            break;
        }
        if (!handleMessage(buf, size_t(n), fds, nfds, seq, &gotDone, &status, &flags)) {
            disconnect("protocol error");
            break;
        }
    }

    if (m_fd < 0) {
        return FrameResult::Passthrough; // flashfilter went away: show the desktop
    }
    if (!gotDone) {
        // Late, not (yet) dead. Show the last filtered frame rather than the
        // unfiltered one: `out` still holds it, or is being overwritten by the
        // late frame. Either way it is filtered content. Following frames
        // don't wait (step 0) until the answer arrives or we give up.
        logf("frame %llu on %s is late (no answer after %d ms)", static_cast<unsigned long long>(seq),
             info.name.c_str(), timeoutMs());
        o.lateSeq = seq;
        o.lateSinceNs = monotonicNs();
        if (wantsRepaint) {
            *wantsRepaint = true;
        }
        if (!o.hasFiltered) {
            return FrameResult::Passthrough; // nothing filtered to show yet
        }
    } else {
        if (wantsRepaint) {
            *wantsRepaint = (flags & FF_DONE_REPAINT) != 0;
        }
        // Unless the filter was turned off while we waited.
        o.hasFiltered = m_serverActive && status == FF_DONE_FILTERED;
        if (status != FF_DONE_FILTERED) {
            return FrameResult::Passthrough;
        }
    }

    // 4. `out` -> the framebuffer the compositor presents.
    if (!copyOut(*m_impl, info, o, targetFbo)) {
        return FrameResult::Passthrough;
    }
    if (dump) {
        dumpFramebuffer(gl, targetFbo, o.width, o.height, dumpBase + "-out.ppm");
    }
    return FrameResult::Filtered;
}

// `out` -> `targetFbo`, scaled when the target is another size (a capture of
// the output at a different resolution). With a GL context current.
static bool copyOut(HookClient::Impl &d, const OutputInfo &info, OutputState &o, unsigned targetFbo)
{
    Gl &gl = d.gl;
    if (o.lateFence.fd >= 0) {
        // Make the GPU (not this thread) wait until flashfilter wrote `out`.
        if (gl.createSync && gl.waitSync) {
            const EGLint attribs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, o.lateFence.fd, EGL_NONE};
            EGLSyncKHR sync = gl.createSync(d.display, EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
            if (sync != EGL_NO_SYNC_KHR) {
                o.lateFence.release(); // EGL owns it now
                gl.waitSync(d.display, sync, 0);
                gl.destroySync(d.display, sync);
            }
        }
        o.lateFence.reset(-1);
    }
    const bool scaled = info.width != o.width || info.height != o.height;
    gl.bindFramebuffer(GL_READ_FRAMEBUFFER, o.out.fbo);
    gl.bindFramebuffer(GL_DRAW_FRAMEBUFFER, targetFbo);
    gl.blitFramebuffer(0, 0, o.width, o.height, 0, 0, info.width, info.height, GL_COLOR_BUFFER_BIT,
                       scaled ? GL_LINEAR : GL_NEAREST);
    if (const GLenum err = gl.getError(); err != GL_NO_ERROR) {
        logf("copying the filtered frame to %s failed (GL error 0x%x)", info.name.c_str(), err);
        if (!scaled) {
            o.broken = true;
        }
        return false;
    }
    return true;
}

FrameResult HookClient::copyFilteredTo(const OutputInfo &info, unsigned targetFbo)
{
    if (!active() || m_leaveCaptures || info.width <= 0 || info.height <= 0) {
        return FrameResult::Passthrough;
    }
    auto it = m_impl->outputs.find(info.name);
    if (it == m_impl->outputs.end()) {
        return FrameResult::Passthrough;
    }
    OutputState &o = it->second;
    if (o.broken || !o.hasFiltered || o.glContext != eglGetCurrentContext()) {
        return FrameResult::Passthrough;
    }
    GlStateGuard guard(m_impl->gl);
    while (m_impl->gl.getError() != GL_NO_ERROR) {
    }
    if (!copyOut(*m_impl, info, o, targetFbo)) {
        return FrameResult::Passthrough;
    }
    if (!m_loggedCapture) {
        m_loggedCapture = true;
        logf("filtered frame copied into a recording or screenshot of %s (%dx%d)", info.name.c_str(), info.width,
             info.height);
    }
    return FrameResult::Filtered;
}

void HookClient::removeOutput(const std::string &name)
{
    auto it = m_impl->outputs.find(name);
    if (it == m_impl->outputs.end()) {
        return;
    }
    if (m_fd >= 0 && it->second.announced) {
        ff_msg_output_remove msg{};
        msg.hdr = {FF_MSG_OUTPUT_REMOVE, sizeof(msg)};
        msg.output_id = it->second.id;
        sendMessage(m_fd, &msg, sizeof(msg), nullptr, 0);
    }
    const bool current = it->second.glContext == eglGetCurrentContext();
    m_impl->destroyBuffer(it->second.in, current);
    m_impl->destroyBuffer(it->second.out, current);
    m_impl->outputs.erase(it);
}

void HookClient::releaseGpuResources()
{
    for (auto &[name, o] : m_impl->outputs) {
        const bool current = o.glContext == eglGetCurrentContext();
        m_impl->destroyBuffer(o.in, current);
        m_impl->destroyBuffer(o.out, current);
    }
    m_impl->outputs.clear();
}

} // namespace ff
