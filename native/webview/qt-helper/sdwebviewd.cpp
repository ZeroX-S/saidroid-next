// Host-only WebView bridge: Qt/WPE stay outside the ART/bionic process.
// Supports W4b zero-readback transports (Path A: Mesa DMA-BUF + zwp_linux_dmabuf_v1;
// Path B: libhybris/Mesa sdwlproxy wl_subsurface), instant runtime shm3 fallback for
// overlays/Cover snapshots, and multi-WebView shared WPENetworkProcess multiplexing.
#include <QGuiApplication>
#include <QQmlEngine>
#include <QQmlContext>
#include <QQmlComponent>
#include <QQuickItem>
#include <QQuickWindow>
#include <QQuickRenderControl>
#include <QWindow>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOffscreenSurface>
#include <QOpenGLFramebufferObject>
#include <QSocketNotifier>
#include <QTimer>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDebug>
#include <QFileInfo>
#include <QHash>
#include <QLibrary>
#include <memory>
#include <vector>
#include <unistd.h>
#include <fcntl.h>
#include <cstring>
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <poll.h>
#include <signal.h>
#include <errno.h>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#define __WPE_H_INSIDE__
#define WPE_EXPORT
#include "include/wpe-input.h"
#undef WPE_EXPORT
#undef __WPE_H_INSIDE__
#include "include/webview-geometry.h"
#include "../../window/sdwebview-dmabuf.h"

static void logMessage(QtMsgType, const QMessageLogContext &, const QString &message)
{ fprintf(stderr, "%s\n", message.toUtf8().constData()); fflush(stderr); }

#include "webkit-boundary.h"
#include "webkit-ime.h"

static constexpr int maxFrameBytes = 2160 * 4096 * 4;
static constexpr int shmSlotCount = 3;
static constexpr int dmaBufSlotCount = 3;
static constexpr int maxQueuedBytes = maxFrameBytes + 15 * 1024 * 1024;
static constexpr int maxCommandBytes = 16 * 1024 * 1024 - 4;
static constexpr int maxViewsPerDaemon = 16;

// Minimal EGL types/constants resolved dynamically via dlsym / getProcAddress so
// sdwebviewd requires zero new DT_NEEDED dependencies across SFOS & Ubuntu.
typedef void *SdEglDisplay;
typedef void *SdEglContext;
typedef void *SdEglImageKHR;
typedef void *SdEglClientBuffer;
typedef unsigned int SdEglEnum;
typedef int SdEglInt;
typedef unsigned int SdEglBoolean;
static constexpr SdEglEnum kEglGlTexture2DKhr = 0x30B1;

enum class TransportMode {
    Shm3,
    DmaBuf,
    Subsurface,
};

static const char *transportModeName(TransportMode m) {
    switch (m) {
        case TransportMode::DmaBuf: return "dmabuf";
        case TransportMode::Subsurface: return "subsurface";
        case TransportMode::Shm3:
        default: return "shm3";
    }
}

// Self-contained AF_UNIX + SCM_RIGHTS helpers matching sdwebview-dmabuf.c wire format.
static int sdwvClientSend(int fd, const struct sdwv_msg *msg, const int *fds, int nfds) {
    if (fd < 0 || !msg || nfds < 0 || nfds > int(SDWV_MAX_PLANES + 1)) return -1;
    struct iovec iov = { const_cast<struct sdwv_msg *>(msg), sizeof(*msg) };
    struct msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    union {
        char buf[CMSG_SPACE(sizeof(int) * (SDWV_MAX_PLANES + 1))];
        struct cmsghdr align;
    } cmsgU{};
    if (nfds > 0 && fds) {
        mh.msg_control = cmsgU.buf;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * size_t(nfds));
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&mh);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int) * size_t(nfds));
        std::memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * size_t(nfds));
    }
    size_t sent = 0;
    while (sent < sizeof(*msg)) {
        iov.iov_base = reinterpret_cast<char *>(const_cast<struct sdwv_msg *>(msg)) + sent;
        iov.iov_len = sizeof(*msg) - sent;
        if (sent > 0) { mh.msg_control = nullptr; mh.msg_controllen = 0; }
        ssize_t n = ::sendmsg(fd, &mh, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += size_t(n);
    }
    return 0;
}

static int sdwvClientRecv(int fd, struct sdwv_msg *msg, bool blocking) {
    if (fd < 0 || !msg) return -1;
    size_t got = 0;
    while (got < sizeof(*msg)) {
        struct iovec iov = { reinterpret_cast<char *>(msg) + got, sizeof(*msg) - got };
        struct msghdr mh{};
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        int flags = (!blocking && got == 0) ? MSG_DONTWAIT : 0;
        ssize_t n = ::recvmsg(fd, &mh, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (!blocking && (errno == EAGAIN || errno == EWOULDBLOCK) && got == 0) return 0;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd{ fd, POLLIN, 0 };
                if (::poll(&pfd, 1, 200) > 0) continue;
            }
            return -1;
        }
        if (n == 0) return -1;
        got += size_t(n);
    }
    return 1;
}

static unsigned char *mapPrivateShm(const char *path, size_t *outSize) {
    if (!path || !path[0]) return nullptr;
    const int fd = ::open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    struct stat st{};
    const size_t expected = size_t(maxFrameBytes) * size_t(shmSlotCount);
    unsigned char *mapped = nullptr;
    if (fd >= 0 && ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_uid == ::getuid() && (st.st_mode & 077) == 0 && size_t(st.st_size) >= expected) {
        void *ptr = ::mmap(nullptr, expected, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (ptr != MAP_FAILED) {
            mapped = static_cast<unsigned char *>(ptr);
            if (outSize) *outSize = expected;
        }
    }
    if (fd >= 0) ::close(fd);
    return mapped;
}

class WebDaemon;

// One WebView instance inside the shared Qt/WPE daemon. All sessions share one
// QQmlEngine (single WPENetworkProcess), one QOpenGLContext, and one IPC pipe.
class WebViewSession : public QObject {
    Q_OBJECT
    friend class WebDaemon;

    struct DmaBufSlot {
        std::unique_ptr<QOpenGLFramebufferObject> fbo;
        int width = 0, height = 0;
        uint32_t fourcc = 0;
        uint32_t nPlanes = 0;
        int fds[SDWV_MAX_PLANES] = {-1, -1, -1, -1};
        uint32_t strides[SDWV_MAX_PLANES] = {0, 0, 0, 0};
        uint32_t offsets[SDWV_MAX_PLANES] = {0, 0, 0, 0};
        uint64_t modifiers[SDWV_MAX_PLANES] = {0, 0, 0, 0};
        bool exported = false;
        bool inFlight = false;
        quint64 inflightSeq = 0;

        void reset() {
            for (uint32_t i = 0; i < SDWV_MAX_PLANES; ++i) {
                if (fds[i] >= 0) { ::close(fds[i]); fds[i] = -1; }
                strides[i] = 0; offsets[i] = 0; modifiers[i] = 0;
            }
            fourcc = 0; nPlanes = 0; exported = false; inFlight = false; inflightSeq = 0;
            width = 0; height = 0;
            fbo.reset();
        }
        ~DmaBufSlot() { reset(); }
    };

    WebDaemon *daemon;
    int viewId;
    QQuickRenderControl control;
    QQuickWindow window;
    std::unique_ptr<QOpenGLFramebufferObject> fbo;
    std::unique_ptr<QOpenGLFramebufferObject> flipFbo;
    std::unique_ptr<QWindow> subWindow;
    DmaBufSlot dmabufSlots[dmaBufSlotCount];
    std::unique_ptr<WebBoundary> boundary;
    std::unique_ptr<WebIme> ime;
    QQuickItem *root = nullptr;
    QObject *cachedWebObject = nullptr;
    void *cachedWpeBackend = nullptr;
    QTimer renderTimer, watchdog;
    std::vector<unsigned char> readbackScratch;
    std::vector<unsigned char> pipeScratch;
    int width, height;
    bool renderPending = true, frameDirty = false, awaitingAck = false;
    bool initialized = false, configured = false, terminationHooked = false, active = true;
    bool snapshotPending = false;
    bool dmaBufDisabledForSession = false;
    bool subsurfaceDisabledForSession = false;
    TransportMode activeTransport = TransportMode::Shm3;
    quint64 serial = 0, renders = 0, sentFrames = 0;
    QElapsedTimer lifetime, lastRenderTime;
    bool touchActive = false;
    int touchX = 0, touchY = 0;
    int writeSlot = 0;
    unsigned char *shmBase = nullptr;
    size_t shmSize = 0;

    void emitPacket(const QJsonObject &obj, const QByteArray &payload = QByteArray());
    QObject *webObject() {
        if (!cachedWebObject && root) cachedWebObject = root->findChild<QObject *>("web");
        return cachedWebObject;
    }
    void releaseUnusedShmTail(int activeFrameBytes) {
        if (!shmBase || activeFrameBytes <= 0 || activeFrameBytes >= maxFrameBytes) return;
        const size_t pageSize = size_t(::sysconf(_SC_PAGESIZE) > 0 ? ::sysconf(_SC_PAGESIZE) : 4096);
        const size_t alignedUsed = (size_t(activeFrameBytes) + pageSize - 1) & ~(pageSize - 1);
        if (alignedUsed >= size_t(maxFrameBytes)) return;
        const size_t tailLen = (size_t(maxFrameBytes) - alignedUsed) & ~(pageSize - 1);
        if (tailLen == 0) return;
        for (int s = 0; s < shmSlotCount; ++s) {
            ::madvise(shmBase + size_t(s) * size_t(maxFrameBytes) + alignedUsed, tailLen, MADV_DONTNEED);
        }
    }
    static void flipAndUnpremultiplyRows(unsigned char *dstBase, const unsigned char *srcBase, int w, int h) {
        const size_t stride = size_t(w) * 4;
        static constexpr quint64 kAlphaMask64 = 0xff000000ff000000ULL;
        for (int y = 0; y < h; ++y) {
            const unsigned char *src = srcBase + size_t(h - 1 - y) * stride;
            unsigned char *dst = dstBase + size_t(y) * stride;
            bool allOpaque = true;
            size_t i = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
            uint8x16_t minAlpha = vdupq_n_u8(255);
            for (; i + 64 <= stride; i += 64) {
                uint8x16x4_t px = vld4q_u8(src + i);
                minAlpha = vandq_u8(minAlpha, px.val[3]);
            }
            if (vminvq_u8(minAlpha) != 255) allOpaque = false;
#endif
            if (allOpaque) {
                for (; i + 16 <= stride; i += 16) {
                    quint64 w0 = 0, w1 = 0;
                    std::memcpy(&w0, src + i, sizeof(w0));
                    std::memcpy(&w1, src + i + 8, sizeof(w1));
                    if (((w0 & w1) & kAlphaMask64) != kAlphaMask64) { allOpaque = false; break; }
                }
            }
            if (allOpaque) {
                for (size_t k = i + 3; k < stride; k += 4) {
                    if (src[k] != 255) { allOpaque = false; break; }
                }
            }
            if (allOpaque) {
                std::memcpy(dst, src, stride);
            } else {
                for (size_t p = 0; p < stride; p += 4) {
                    const unsigned char a = src[p + 3];
                    if (a == 255 || a == 0) {
                        dst[p] = src[p]; dst[p + 1] = src[p + 1]; dst[p + 2] = src[p + 2]; dst[p + 3] = a;
                    } else {
                        const unsigned int r = (static_cast<unsigned int>(src[p]) * 255u + (a >> 1)) / a;
                        const unsigned int g = (static_cast<unsigned int>(src[p + 1]) * 255u + (a >> 1)) / a;
                        const unsigned int b = (static_cast<unsigned int>(src[p + 2]) * 255u + (a >> 1)) / a;
                        dst[p] = static_cast<unsigned char>(r > 255u ? 255u : r);
                        dst[p + 1] = static_cast<unsigned char>(g > 255u ? 255u : g);
                        dst[p + 2] = static_cast<unsigned char>(b > 255u ? 255u : b);
                        dst[p + 3] = a;
                    }
                }
            }
        }
    }

    void resetDmaBufSlots();
    void hideSubsurfaceIfNeeded();
    TransportMode resolvePreferredTransport(const QString &requested);
    void setTransportMode(const QString &requested, bool emitEvent);
    bool exportSlotDmaBuf(DmaBufSlot &slot);
    bool presentDmaBuf();
    bool presentSubsurface();
    bool readbackGpuFlipped(unsigned char *dst);
    void emitShmOrPipeFrame(bool isSnapshot);
    void onDmaBufReleased(quint64 seq);
    void schedule();
    void render();
    void dispatch(const QJsonObject &object);

public:
    WebViewSession(WebDaemon *parentDaemon, int id, int w, int h, const char *shmPath);
    bool start(const QString &scene);
    ~WebViewSession() override;

public slots:
    void event(const QString &json) {
        const auto doc = QJsonDocument::fromJson(json.toUtf8());
        if (doc.isObject()) {
            const QJsonObject obj = doc.object();
            const QString evName = sdJsonStr(obj.value("event"));
            if (boundary && evName == "history") { boundary->history(); return; }
            if (boundary && evName == "load") {
                const int status = obj.value("status").toInt();
                if (status == 2) { boundary->loaded(obj); return; }
                if (status == 0) boundary->flushFinishedLoads();
            }
            if (boundary && (evName == "title" || evName == "url")) {
                boundary->history();
            }
            emitPacket(obj);
        }
    }
};

class WebDaemon : public QObject {
    Q_OBJECT
    friend class WebViewSession;

    QOpenGLContext context;
    QOffscreenSurface surface;
    QQmlEngine engine;
    QSocketNotifier input, output;
    std::unique_ptr<QSocketNotifier> dmabufNotifier;
    QByteArray incoming, outgoing;
    QString scenePath;
    QHash<int, WebViewSession *> sessions;
    bool multiplexed = false;

    // Shared GPU flip/blit shader resources on the shared QOpenGLContext.
    GLuint flipProg = 0, flipVbo = 0;
    GLint flipPosLoc = -1, flipTexLoc = -1;
    bool gpuFlipEnabled = false;

    // Path A: Mesa DMA-BUF export + SDWV Unix socket.
    bool dmaBufExtAvailable = false;
    bool dmaBufHostReady = false;
    uint32_t dmaBufHostCaps = 0;
    int dmaBufSockFd = -1;
    SdEglDisplay (*fnGetCurrentDisplay)() = nullptr;
    SdEglContext (*fnGetCurrentContext)() = nullptr;
    SdEglImageKHR (*fnCreateImageKHR)(SdEglDisplay, SdEglContext, SdEglEnum, SdEglClientBuffer, const SdEglInt *) = nullptr;
    SdEglBoolean (*fnDestroyImageKHR)(SdEglDisplay, SdEglImageKHR) = nullptr;
    SdEglBoolean (*fnExportQueryMESA)(SdEglDisplay, SdEglImageKHR, int *, int *, uint64_t *) = nullptr;
    SdEglBoolean (*fnExportMESA)(SdEglDisplay, SdEglImageKHR, int *, int *, int *) = nullptr;

    // Path B: sdwlproxy MODE_WEBVIEW connection (established by native-host.cpp).
    bool wlProxyConnected = false;
    QString envModePreference; // "auto" | "dmabuf" | "subsurface" | "shm3"
    bool envForceShm3 = false;

    void destroyGpuFlipResources() {
        if (QOpenGLFunctions *gl = context.functions()) {
            if (flipVbo) { gl->glDeleteBuffers(1, &flipVbo); flipVbo = 0; }
            if (flipProg) { gl->glDeleteProgram(flipProg); flipProg = 0; }
        }
        flipPosLoc = -1;
        flipTexLoc = -1;
        gpuFlipEnabled = false;
    }

    void initGpuFlipPipeline() {
        const char *noFlip = ::getenv("SAILDROID_WEBVIEW_NO_GPU_FLIP");
        if (noFlip && std::strcmp(noFlip, "1") == 0) return;
        QOpenGLFunctions *gl = context.functions();
        if (!gl) return;
        auto compile = [gl](GLenum type, const char *src) -> GLuint {
            GLuint sh = gl->glCreateShader(type);
            if (!sh) return 0;
            gl->glShaderSource(sh, 1, &src, nullptr);
            gl->glCompileShader(sh);
            GLint ok = 0;
            gl->glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
            if (!ok) { gl->glDeleteShader(sh); return 0; }
            return sh;
        };
        static const char *kVs =
            "attribute vec2 aPos;\n"
            "varying vec2 vUv;\n"
            "void main() {\n"
            "  vUv = vec2(aPos.x * 0.5 + 0.5, 0.5 - aPos.y * 0.5);\n"
            "  gl_Position = vec4(aPos, 0.0, 1.0);\n"
            "}\n";
        static const char *kFs =
            "precision highp float;\n"
            "varying vec2 vUv;\n"
            "uniform sampler2D uTex;\n"
            "void main() {\n"
            "  vec4 c = texture2D(uTex, vUv);\n"
            "  if (c.a > 0.0 && c.a < 1.0) {\n"
            "    c.rgb = clamp(c.rgb / c.a, 0.0, 1.0);\n"
            "  }\n"
            "  gl_FragColor = c;\n"
            "}\n";
        GLuint vs = compile(GL_VERTEX_SHADER, kVs);
        GLuint fs = compile(GL_FRAGMENT_SHADER, kFs);
        if (!vs || !fs) {
            if (vs) gl->glDeleteShader(vs);
            if (fs) gl->glDeleteShader(fs);
            return;
        }
        flipProg = gl->glCreateProgram();
        gl->glAttachShader(flipProg, vs);
        gl->glAttachShader(flipProg, fs);
        gl->glLinkProgram(flipProg);
        gl->glDeleteShader(vs);
        gl->glDeleteShader(fs);
        GLint linked = 0;
        gl->glGetProgramiv(flipProg, GL_LINK_STATUS, &linked);
        if (!linked) { destroyGpuFlipResources(); return; }
        flipPosLoc = gl->glGetAttribLocation(flipProg, "aPos");
        flipTexLoc = gl->glGetUniformLocation(flipProg, "uTex");
        if (flipPosLoc < 0) { destroyGpuFlipResources(); return; }
        static const float kQuad[8] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
        gl->glGenBuffers(1, &flipVbo);
        gl->glBindBuffer(GL_ARRAY_BUFFER, flipVbo);
        gl->glBufferData(GL_ARRAY_BUFFER, sizeof(kQuad), kQuad, GL_STATIC_DRAW);
        gl->glBindBuffer(GL_ARRAY_BUFFER, 0);
        gpuFlipEnabled = true;
    }

    void drawFlippedQuad(GLuint texId, int w, int h) {
        QOpenGLFunctions *gl = context.functions();
        gl->glViewport(0, 0, w, h);
        gl->glDisable(GL_BLEND);
        gl->glDisable(GL_DEPTH_TEST);
        gl->glDisable(GL_SCISSOR_TEST);
        gl->glDisable(GL_CULL_FACE);
        gl->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glBindTexture(GL_TEXTURE_2D, texId);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gl->glUseProgram(flipProg);
        if (flipTexLoc >= 0) gl->glUniform1i(flipTexLoc, 0);
        gl->glBindBuffer(GL_ARRAY_BUFFER, flipVbo);
        gl->glEnableVertexAttribArray(GLuint(flipPosLoc));
        gl->glVertexAttribPointer(GLuint(flipPosLoc), 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        gl->glDisableVertexAttribArray(GLuint(flipPosLoc));
        gl->glBindBuffer(GL_ARRAY_BUFFER, 0);
        gl->glBindTexture(GL_TEXTURE_2D, 0);
        gl->glUseProgram(0);
    }

    void probeTransports() {
        const char *modeEnv = ::getenv("SAILDROID_WEBVIEW_MODE");
        const char *dmabufEnv = ::getenv("SAILDROID_WEBVIEW_DMABUF");
        if (modeEnv && modeEnv[0]) {
            envModePreference = QString::fromLatin1(modeEnv).trimmed().toLower();
        } else if (dmabufEnv && dmabufEnv[0] == '0') {
            envModePreference = QStringLiteral("shm3");
        } else {
            envModePreference = QStringLiteral("auto");
        }
        envForceShm3 = (envModePreference == QStringLiteral("shm3"));

        const char *wlConn = ::getenv("SAILDROID_WEBVIEW_WLPROXY_CONNECTED");
        wlProxyConnected = (wlConn && std::strcmp(wlConn, "1") == 0);

        fnGetCurrentDisplay = reinterpret_cast<SdEglDisplay (*)()>(::dlsym(RTLD_DEFAULT, "eglGetCurrentDisplay"));
        fnGetCurrentContext = reinterpret_cast<SdEglContext (*)()>(::dlsym(RTLD_DEFAULT, "eglGetCurrentContext"));
        fnCreateImageKHR = reinterpret_cast<decltype(fnCreateImageKHR)>(
            context.getProcAddress(QByteArrayLiteral("eglCreateImageKHR")));
        fnDestroyImageKHR = reinterpret_cast<decltype(fnDestroyImageKHR)>(
            context.getProcAddress(QByteArrayLiteral("eglDestroyImageKHR")));
        fnExportQueryMESA = reinterpret_cast<decltype(fnExportQueryMESA)>(
            context.getProcAddress(QByteArrayLiteral("eglExportDMABUFImageQueryMESA")));
        fnExportMESA = reinterpret_cast<decltype(fnExportMESA)>(
            context.getProcAddress(QByteArrayLiteral("eglExportDMABUFImageMESA")));
        dmaBufExtAvailable = (fnGetCurrentDisplay && fnGetCurrentContext &&
                              fnCreateImageKHR && fnDestroyImageKHR &&
                              fnExportQueryMESA && fnExportMESA);

        const char *sockPath = ::getenv("SAILDROID_WEBVIEW_DMABUF_SOCK");
        if (!envForceShm3 && dmaBufExtAvailable && sockPath && sockPath[0] == '/' &&
            std::strlen(sockPath) < sizeof(sockaddr_un::sun_path)) {
            int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd >= 0) {
                struct timeval tv{0, 500000};
                ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                sockaddr_un addr{};
                addr.sun_family = AF_UNIX;
                std::memcpy(addr.sun_path, sockPath, std::strlen(sockPath) + 1);
                if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0) {
                    struct sdwv_msg capsMsg{};
                    if (sdwvClientRecv(fd, &capsMsg, true) == 1 &&
                        capsMsg.magic == SDWV_MAGIC && capsMsg.version == SDWV_PROTO_VER &&
                        capsMsg.type == SDWV_MSG_CAPS && (capsMsg.flags & SDWV_CAP_DMABUF)) {
                        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
                        dmaBufSockFd = fd;
                        dmaBufHostCaps = capsMsg.flags;
                        dmaBufHostReady = true;
                        dmabufNotifier.reset(new QSocketNotifier(dmaBufSockFd, QSocketNotifier::Read, this));
                        connect(dmabufNotifier.get(), SIGNAL(activated(int)), this, SLOT(readDmaBufReplies()));
                        fd = -1;
                    }
                }
                if (fd >= 0) ::close(fd);
            }
        }

        const QSurfaceFormat fmt = context.format();
        qWarning("SDWEBHOST=transport|pref=%s|dmabuf_ext=%d|dmabuf_host=%d|wlproxy=%d|gles=%d.%d|gpu_flip=%d",
                 envModePreference.toLatin1().constData(),
                 dmaBufExtAvailable ? 1 : 0,
                 dmaBufHostReady ? 1 : 0,
                 wlProxyConnected ? 1 : 0,
                 fmt.majorVersion(), fmt.minorVersion(),
                 gpuFlipEnabled ? 1 : 0);
    }

private slots:
    void readDmaBufReplies() {
        if (dmaBufSockFd < 0) return;
        for (int i = 0; i < 32; ++i) {
            struct sdwv_msg msg{};
            int rc = sdwvClientRecv(dmaBufSockFd, &msg, false);
            if (rc == 0) return;
            if (rc < 0) {
                qWarning("SDWEBHOST=dmabuf_socket_closed");
                dmabufNotifier.reset();
                ::close(dmaBufSockFd);
                dmaBufSockFd = -1;
                dmaBufHostReady = false;
                for (auto *s : sessions) {
                    if (s && s->activeTransport == TransportMode::DmaBuf) {
                        s->dmaBufDisabledForSession = true;
                        s->setTransportMode(QStringLiteral("auto"), true);
                    }
                }
                return;
            }
            if (msg.magic == SDWV_MAGIC && msg.type == SDWV_MSG_RELEASE) {
                WebViewSession *s = sessions.value(int(msg.view_id), nullptr);
                if (s) s->onDmaBufReleased(msg.seq);
            }
        }
    }

private:
    void sendDmaBufControl(uint16_t type, int viewId) {
        if (dmaBufSockFd < 0 || !dmaBufHostReady) return;
        struct sdwv_msg msg{};
        msg.magic = SDWV_MAGIC;
        msg.version = SDWV_PROTO_VER;
        msg.type = type;
        msg.view_id = uint32_t(viewId);
        (void)sdwvClientSend(dmaBufSockFd, &msg, nullptr, 0);
    }

    void packet(const QJsonObject &object, const QByteArray &payload = QByteArray()) {
        const QByteArray json = QJsonDocument(object).toJson(QJsonDocument::Compact);
        quint32 length = quint32(json.size());
        char header[4] = { char(length >> 24), char(length >> 16), char(length >> 8), char(length) };
        outgoing.append(header, 4); outgoing.append(json); outgoing.append(payload);
        if (outgoing.size() > maxQueuedBytes) { qCritical("SDWEBHOST=output_overflow"); QCoreApplication::exit(11); return; }
        flush();
    }

private slots:
    void flush() {
        while (!outgoing.isEmpty()) {
            struct iovec buffer = { const_cast<char *>(outgoing.constData()), size_t(outgoing.size()) };
            ssize_t size = ::writev(output.socket(), &buffer, 1);
            if (size > 0) outgoing.remove(0, int(size));
            else if (size < 0 && errno == EINTR) continue;
            else if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            else { QCoreApplication::exit(12); return; }
        }
        output.setEnabled(!outgoing.isEmpty());
    }

private:
    void dispatchCommand(const QJsonObject &object) {
        const QString op = sdJsonStr(object.value("op"));
        if (op == "quit") { QCoreApplication::quit(); return; }
        if (op == "create_view") {
            const int vid = object.value("view").toInt(-1);
            const int w = object.value("width").toInt();
            const int h = object.value("height").toInt();
            if (vid < 0 || sessions.contains(vid) || sessions.size() >= maxViewsPerDaemon ||
                w < 1 || h < 1 || w > 2160 || h > 4096 || qint64(w) * h * 4 > maxFrameBytes) {
                packet(sdJsonObj({{"event","error"},{"view",vid},{"message","invalid create_view"}}));
                return;
            }
            multiplexed = true;
            const QByteArray shmPath = sdJsonStr(object.value("shm_path")).toUtf8();
            auto *session = new WebViewSession(this, vid, w, h, shmPath.isEmpty() ? nullptr : shmPath.constData());
            if (!session->start(scenePath)) {
                delete session;
                packet(sdJsonObj({{"event","error"},{"view",vid},{"message","create_view start failed"}}));
                return;
            }
            sessions.insert(vid, session);
            return;
        }
        if (op == "destroy_view") {
            const int vid = object.value("view").toInt(0);
            if (WebViewSession *s = sessions.take(vid)) {
                sendDmaBufControl(SDWV_MSG_DESTROY_VIEW, vid);
                delete s;
                packet(sdJsonObj({{"event","view_destroyed"},{"view",vid}}));
            }
            return;
        }
        const int vid = object.value("view").toInt(0);
        WebViewSession *target = sessions.value(vid, nullptr);
        if (!target) {
            packet(sdJsonObj({{"event","error"},{"view",vid},{"message","unknown view id"}}));
            return;
        }
        target->dispatch(object);
    }

private slots:
    void readCommands() {
        char buffer[16384];
        for (;;) {
            ssize_t count = ::read(STDIN_FILENO, buffer, sizeof(buffer));
            if (count > 0) incoming.append(buffer, int(count));
            else if (count == 0) { QCoreApplication::quit(); return; }
            else if (errno == EINTR) continue;
            else if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            else { QCoreApplication::exit(13); return; }
            for (;;) {
                if (incoming.size() < 4) break;
                const auto *p = reinterpret_cast<const unsigned char *>(incoming.constData());
                quint32 length = (quint32(p[0]) << 24) | (quint32(p[1]) << 16) | (quint32(p[2]) << 8) | p[3];
                if (length == 0 || length > maxCommandBytes) {
                    qCritical("SDWEBHOST=invalid_command_length|bytes=%u|max=%d", length, maxCommandBytes);
                    QCoreApplication::exit(15); return;
                }
                if (incoming.size() < int(length) + 4) break;
                QJsonParseError error;
                const auto doc = QJsonDocument::fromJson(incoming.mid(4, int(length)), &error);
                incoming.remove(0, int(length) + 4);
                if (error.error != QJsonParseError::NoError || !doc.isObject()) { QCoreApplication::exit(16); return; }
                dispatchCommand(doc.object());
            }
        }
    }

public:
    WebDaemon(int protocolFd)
        : input(STDIN_FILENO, QSocketNotifier::Read),
          output(protocolFd, QSocketNotifier::Write) {
        output.setEnabled(false);
        ::fcntl(STDIN_FILENO, F_SETFL, ::fcntl(STDIN_FILENO, F_GETFL) | O_NONBLOCK);
        ::fcntl(protocolFd, F_SETFL, ::fcntl(protocolFd, F_GETFL) | O_NONBLOCK);
        connect(&input, SIGNAL(activated(int)), this, SLOT(readCommands()));
        connect(&output, SIGNAL(activated(int)), this, SLOT(flush()));
    }

    bool start(const QString &scene, int w, int h) {
        scenePath = scene;
        QSurfaceFormat format;
        format.setRenderableType(QSurfaceFormat::OpenGLES);
        format.setVersion(2, 0);
        format.setDepthBufferSize(24);
        format.setStencilBufferSize(8);
        context.setFormat(format);
        if (!context.create()) return false;
        surface.setFormat(context.format());
        surface.create();
        if (!surface.isValid() || !context.makeCurrent(&surface)) return false;
        initGpuFlipPipeline();
        probeTransports();

        const char *vidEnv = ::getenv("SAILDROID_WEBVIEW_VIEW_ID");
        const int primaryId = vidEnv ? QString::fromLatin1(vidEnv).toInt() : 0;
        const char *shmPath = ::getenv("SAILDROID_WEBVIEW_SHM_PATH");
        auto *primary = new WebViewSession(this, primaryId, w, h, shmPath);
        if (!primary->start(scene)) {
            delete primary;
            return false;
        }
        sessions.insert(primaryId, primary);
        return true;
    }

    ~WebDaemon() override {
        dmabufNotifier.reset();
        const auto keys = sessions.keys();
        for (int k : keys) {
            delete sessions.take(k);
        }
        if (context.makeCurrent(&surface)) {
            destroyGpuFlipResources();
        }
        if (dmaBufSockFd >= 0) { ::close(dmaBufSockFd); dmaBufSockFd = -1; }
    }
};

// ---------------- WebViewSession implementation ----------------

void WebViewSession::emitPacket(const QJsonObject &obj, const QByteArray &payload) {
    if (daemon->multiplexed || viewId != 0) {
        QJsonObject copy(obj);
        copy.insert(QStringLiteral("view"), viewId);
        daemon->packet(copy, payload);
        return;
    }
    daemon->packet(obj, payload);
}

WebViewSession::WebViewSession(WebDaemon *parentDaemon, int id, int w, int h, const char *shmPath)
    : daemon(parentDaemon), viewId(id), window(&control), width(w), height(h) {
    lifetime.start();
    shmBase = mapPrivateShm(shmPath, &shmSize);
    renderTimer.setSingleShot(true);
    connect(&renderTimer, &QTimer::timeout, this, [this] { render(); });
    watchdog.setSingleShot(true);
    connect(&watchdog, &QTimer::timeout, this, [] { qCritical("SDWEBHOST=consumer_timeout"); QCoreApplication::exit(18); });
    connect(&control, &QQuickRenderControl::renderRequested, this, [this] { schedule(); });
    connect(&control, &QQuickRenderControl::sceneChanged, this, [this] { schedule(); });
}

void WebViewSession::resetDmaBufSlots() {
    for (int i = 0; i < dmaBufSlotCount; ++i) {
        dmabufSlots[i].reset();
    }
}

void WebViewSession::hideSubsurfaceIfNeeded() {
    if (subWindow && subWindow->isVisible()) {
        subWindow->hide();
    }
    daemon->sendDmaBufControl(SDWV_MSG_HIDE, viewId);
}

TransportMode WebViewSession::resolvePreferredTransport(const QString &requested) {
    if (daemon->envForceShm3 || requested == QStringLiteral("shm3")) {
        return TransportMode::Shm3;
    }
    const bool canDmaBuf = daemon->dmaBufHostReady && daemon->dmaBufExtAvailable && !dmaBufDisabledForSession;
    const bool canSubsurface = daemon->wlProxyConnected && !subsurfaceDisabledForSession &&
                               !daemon->multiplexed && daemon->gpuFlipEnabled;
    if (requested == QStringLiteral("dmabuf")) {
        return canDmaBuf ? TransportMode::DmaBuf : (canSubsurface ? TransportMode::Subsurface : TransportMode::Shm3);
    }
    if (requested == QStringLiteral("subsurface")) {
        return canSubsurface ? TransportMode::Subsurface : (canDmaBuf ? TransportMode::DmaBuf : TransportMode::Shm3);
    }
    // "auto": prefer Path A (Mesa DMA-BUF), else stable GPU-flipped shm3.
    // Path B (wl_subsurface QWindow) stays explicit opt-in ("subsurface") to avoid
    // Sailfish Qt 5.6 / libhybris non-exposed QWindow swapBuffers segfaults.
    if (canDmaBuf) return TransportMode::DmaBuf;
    return TransportMode::Shm3;
}

void WebViewSession::setTransportMode(const QString &requested, bool emitEvent) {
    const TransportMode next = resolvePreferredTransport(requested);
    const bool changed = (next != activeTransport);
    if (changed) {
        if (activeTransport == TransportMode::DmaBuf && next != TransportMode::DmaBuf) {
            daemon->sendDmaBufControl(SDWV_MSG_HIDE, viewId);
        }
        if (activeTransport == TransportMode::Subsurface && next != TransportMode::Subsurface && subWindow) {
            subWindow->hide();
        }
        activeTransport = next;
        qWarning("SDWEBHOST=session_transport|view=%d|mode=%s|req=%s",
                 viewId, transportModeName(activeTransport), requested.toLatin1().constData());
        if (activeTransport == TransportMode::Subsurface && subWindow) {
            subWindow->resize(width, height);
            if (active && !subWindow->isVisible()) subWindow->show();
        }
        if (activeTransport == TransportMode::Shm3 && initialized) {
            frameDirty = true;
            if (active && !awaitingAck && !renderTimer.isActive()) renderTimer.start(0);
        } else if (initialized && active) {
            frameDirty = true;
            schedule();
        }
    }
    if (emitEvent) {
        emitPacket(sdJsonObj({{"event","transport"},{"mode",QString::fromLatin1(transportModeName(activeTransport))}}));
    }
}

bool WebViewSession::exportSlotDmaBuf(DmaBufSlot &slot) {
    if (!daemon->dmaBufExtAvailable) return false;
    if (!slot.fbo || slot.width != width || slot.height != height || !slot.fbo->isValid()) {
        slot.reset();
        slot.fbo.reset(new QOpenGLFramebufferObject(QSize(width, height), QOpenGLFramebufferObject::CombinedDepthStencil));
        if (!slot.fbo || !slot.fbo->isValid()) return false;
        slot.width = width;
        slot.height = height;
    }
    if (slot.exported) return true;

    SdEglDisplay dpy = daemon->fnGetCurrentDisplay();
    SdEglContext ctx = daemon->fnGetCurrentContext();
    if (!dpy || !ctx) return false;
    SdEglImageKHR img = daemon->fnCreateImageKHR(
        dpy, ctx, kEglGlTexture2DKhr,
        reinterpret_cast<SdEglClientBuffer>(uintptr_t(slot.fbo->texture())), nullptr);
    if (!img) return false;

    int fourcc = 0, nPlanes = 0;
    uint64_t modifiers[SDWV_MAX_PLANES] = {0, 0, 0, 0};
    int fds[SDWV_MAX_PLANES] = {-1, -1, -1, -1};
    int strides[SDWV_MAX_PLANES] = {0, 0, 0, 0};
    int offsets[SDWV_MAX_PLANES] = {0, 0, 0, 0};

    bool ok = daemon->fnExportQueryMESA(dpy, img, &fourcc, &nPlanes, modifiers) != 0 &&
              nPlanes >= 1 && nPlanes <= int(SDWV_MAX_PLANES) &&
              daemon->fnExportMESA(dpy, img, fds, strides, offsets) != 0;
    daemon->fnDestroyImageKHR(dpy, img);
    if (!ok) {
        for (int i = 0; i < int(SDWV_MAX_PLANES); ++i) {
            if (fds[i] >= 0) ::close(fds[i]);
        }
        return false;
    }
    slot.fourcc = uint32_t(fourcc);
    slot.nPlanes = uint32_t(nPlanes);
    for (int i = 0; i < nPlanes; ++i) {
        if (fds[i] < 0 || strides[i] <= 0) {
            for (int j = 0; j < nPlanes; ++j) if (fds[j] >= 0) ::close(fds[j]);
            return false;
        }
        slot.fds[i] = fds[i];
        slot.strides[i] = uint32_t(strides[i]);
        slot.offsets[i] = uint32_t(offsets[i]);
        slot.modifiers[i] = modifiers[i];
    }
    slot.exported = true;
    return true;
}

bool WebViewSession::presentDmaBuf() {
    if (!daemon->dmaBufHostReady || daemon->dmaBufSockFd < 0 || !fbo || !fbo->isValid()) return false;
    int pick = -1;
    for (int i = 0; i < dmaBufSlotCount; ++i) {
        if (!dmabufSlots[i].inFlight) { pick = i; break; }
    }
    if (pick < 0) return true; // Back-pressured until compositor releases a buffer; do not drop to shm3.

    DmaBufSlot &slot = dmabufSlots[pick];
    if (!exportSlotDmaBuf(slot)) {
        qWarning("SDWEBHOST=dmabuf_fallback|view=%d|reason=export_failed", viewId);
        dmaBufDisabledForSession = true;
        setTransportMode(QStringLiteral("auto"), true);
        return false;
    }

    // Blit current rendered WPE fbo into the exported DMA-BUF slot. If host supports
    // Y_INVERT we could render directly, but GPU quad copy is <0.25ms and preserves
    // `fbo` intact for instant on-demand Cover snapshots & shm3 overlay fallback.
    QOpenGLFunctions *gl = daemon->context.functions();
    while (gl->glGetError() != GL_NO_ERROR) {}
    if (!daemon->gpuFlipEnabled || !slot.fbo->bind()) {
        qWarning("SDWEBHOST=dmabuf_fallback|view=%d|reason=slot_bind_failed", viewId);
        dmaBufDisabledForSession = true;
        setTransportMode(QStringLiteral("auto"), true);
        return false;
    }
    daemon->drawFlippedQuad(fbo->texture(), width, height);
    slot.fbo->release();
    gl->glFlush();
    window.resetOpenGLState();
    if (gl->glGetError() != GL_NO_ERROR) {
        qWarning("SDWEBHOST=dmabuf_fallback|view=%d|reason=gl_error", viewId);
        dmaBufDisabledForSession = true;
        setTransportMode(QStringLiteral("auto"), true);
        return false;
    }

    int dupFds[SDWV_MAX_PLANES] = {-1, -1, -1, -1};
    for (uint32_t i = 0; i < slot.nPlanes; ++i) {
        dupFds[i] = ::fcntl(slot.fds[i], F_DUPFD_CLOEXEC, 3);
        if (dupFds[i] < 0) {
            for (uint32_t j = 0; j < i; ++j) ::close(dupFds[j]);
            return false;
        }
    }
    ++serial; ++sentFrames;
    struct sdwv_msg msg{};
    msg.magic = SDWV_MAGIC;
    msg.version = SDWV_PROTO_VER;
    msg.type = SDWV_MSG_PRESENT_DMABUF;
    msg.view_id = uint32_t(viewId);
    msg.flags = 0u; // Already vertically oriented by drawFlippedQuad.
    msg.seq = serial;
    msg.width = uint32_t(width);
    msg.height = uint32_t(height);
    msg.fourcc = slot.fourcc;
    msg.n_planes = slot.nPlanes;
    for (uint32_t i = 0; i < slot.nPlanes; ++i) {
        msg.strides[i] = slot.strides[i];
        msg.offsets[i] = slot.offsets[i];
        msg.modifiers[i] = slot.modifiers[i];
    }
    const int rc = sdwvClientSend(daemon->dmaBufSockFd, &msg, dupFds, int(slot.nPlanes));
    for (uint32_t i = 0; i < slot.nPlanes; ++i) ::close(dupFds[i]);
    if (rc != 0) {
        qWarning("SDWEBHOST=dmabuf_fallback|view=%d|reason=send_failed", viewId);
        dmaBufDisabledForSession = true;
        setTransportMode(QStringLiteral("auto"), true);
        return false;
    }

    slot.inFlight = true;
    slot.inflightSeq = serial;
    frameDirty = false;
    emitPacket(sdJsonObj({{"event","frame"},{"seq",double(serial)},{"width",width},{"height",height},
                          {"bytes",0},{"format","dmabuf"}}));
    return true;
}

bool WebViewSession::presentSubsurface() {
    if (!daemon->gpuFlipEnabled || !fbo || !fbo->isValid()) return false;
    if (!subWindow) {
        subWindow.reset(new QWindow());
        subWindow->setSurfaceType(QSurface::OpenGLSurface);
        subWindow->setFormat(daemon->context.format());
        subWindow->setFlags(Qt::FramelessWindowHint);
        subWindow->resize(width, height);
        subWindow->create();
        subWindow->show();
    } else {
        if (subWindow->width() != width || subWindow->height() != height) {
            subWindow->resize(width, height);
        }
        if (!subWindow->isVisible()) subWindow->show();
    }
    if (!daemon->context.makeCurrent(subWindow.get())) {
        qWarning("SDWEBHOST=subsurface_fallback|view=%d|reason=make_current_failed", viewId);
        subsurfaceDisabledForSession = true;
        setTransportMode(QStringLiteral("shm3"), true);
        return false;
    }
    QOpenGLFunctions *gl = daemon->context.functions();
    while (gl->glGetError() != GL_NO_ERROR) {}
    gl->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    daemon->drawFlippedQuad(fbo->texture(), width, height);
    daemon->context.swapBuffers(subWindow.get());
    const GLenum err = gl->glGetError();
    daemon->context.makeCurrent(&daemon->surface);
    window.resetOpenGLState();
    if (err != GL_NO_ERROR) {
        qWarning("SDWEBHOST=subsurface_fallback|view=%d|reason=gl_error", viewId);
        subsurfaceDisabledForSession = true;
        setTransportMode(QStringLiteral("shm3"), true);
        return false;
    }
    ++serial; ++sentFrames;
    frameDirty = false;
    emitPacket(sdJsonObj({{"event","frame"},{"seq",double(serial)},{"width",width},{"height",height},
                          {"bytes",0},{"format","subsurface"}}));
    return true;
}

bool WebViewSession::readbackGpuFlipped(unsigned char *dst) {
    if (!daemon->gpuFlipEnabled || !dst || !fbo || !fbo->isValid()) return false;
    if (!flipFbo || flipFbo->width() != width || flipFbo->height() != height || !flipFbo->isValid()) {
        flipFbo.reset(new QOpenGLFramebufferObject(QSize(width, height), QOpenGLFramebufferObject::NoAttachment));
        if (!flipFbo || !flipFbo->isValid()) return false;
    }
    QOpenGLFunctions *gl = daemon->context.functions();
    while (gl->glGetError() != GL_NO_ERROR) {}
    if (!flipFbo->bind()) return false;
    daemon->drawFlippedQuad(fbo->texture(), width, height);
    gl->glPixelStorei(GL_PACK_ALIGNMENT, 4);
    gl->glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, dst);
    flipFbo->release();
    const GLenum err = gl->glGetError();
    window.resetOpenGLState();
    return (err == GL_NO_ERROR);
}

void WebViewSession::emitShmOrPipeFrame(bool isSnapshot) {
    if (!fbo || !fbo->isValid()) { QCoreApplication::exit(17); return; }
    const int frameBytes = width * height * 4;
    const bool useShm = (shmBase && size_t(frameBytes) <= size_t(maxFrameBytes));
    const int slot = writeSlot;
    unsigned char *directDst = nullptr;
    if (useShm) {
        directDst = shmBase + size_t(slot) * size_t(maxFrameBytes);
    } else {
        if (pipeScratch.size() < size_t(frameBytes)) pipeScratch.resize(size_t(frameBytes));
        directDst = pipeScratch.data();
    }
    if (!readbackGpuFlipped(directDst)) {
        if (readbackScratch.size() < size_t(frameBytes)) readbackScratch.resize(size_t(frameBytes));
        fbo->bind();
        QOpenGLFunctions *gl = daemon->context.functions();
        gl->glPixelStorei(GL_PACK_ALIGNMENT, 4);
        gl->glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, readbackScratch.data());
        if (gl->glGetError() != GL_NO_ERROR) { QCoreApplication::exit(17); return; }
        flipAndUnpremultiplyRows(directDst, readbackScratch.data(), width, height);
    }
    ++serial; ++sentFrames; awaitingAck = true;
    if (!isSnapshot) frameDirty = false;
    if (useShm) {
        QJsonObject ev = sdJsonObj({{"event","frame"},{"seq",double(serial)},{"width",width},{"height",height},
                                    {"bytes",frameBytes},{"format","shm_rgba8888"},{"slot",slot}});
        if (isSnapshot) ev.insert(QStringLiteral("snapshot"), true);
        emitPacket(ev);
    } else {
        QJsonObject ev = sdJsonObj({{"event","frame"},{"seq",double(serial)},{"width",width},{"height",height},
                                    {"bytes",frameBytes},{"format","rgba8888"}});
        if (isSnapshot) ev.insert(QStringLiteral("snapshot"), true);
        emitPacket(ev, QByteArray(reinterpret_cast<const char *>(directDst), frameBytes));
    }
    watchdog.start(15000);
}

void WebViewSession::onDmaBufReleased(quint64 seq) {
    for (int i = 0; i < dmaBufSlotCount; ++i) {
        if (dmabufSlots[i].inFlight && dmabufSlots[i].inflightSeq == seq) {
            dmabufSlots[i].inFlight = false;
            break;
        }
    }
    if (active && (renderPending || frameDirty) && !renderTimer.isActive()) {
        renderTimer.start(0);
    }
}

void WebViewSession::schedule() {
    renderPending = true;
    if (initialized && active && !renderTimer.isActive()) {
        int delay = 0;
        if (lastRenderTime.isValid()) {
            const qint64 elapsed = lastRenderTime.elapsed();
            if (elapsed < 16) delay = int(16 - elapsed);
        }
        renderTimer.start(delay);
    }
}

void WebViewSession::render() {
    if (!initialized) return;
    if (!active && !snapshotPending) return;
    if (renderPending && active) {
        renderPending = false;
        lastRenderTime.restart();
        if (!daemon->context.makeCurrent(&daemon->surface)) return;
        control.polishItems(); control.sync();
        if (!daemon->context.makeCurrent(&daemon->surface)) return;
        fbo->bind(); control.render();
        daemon->context.functions()->glFlush();
        QMetaObject::invokeMethod(&window, "frameSwapped", Qt::DirectConnection);
        ++renders; frameDirty = true;
    }
    if (snapshotPending && !awaitingAck) {
        snapshotPending = false;
        if (daemon->context.makeCurrent(&daemon->surface)) {
            emitShmOrPipeFrame(true);
        }
        return;
    }
    if (!active || !frameDirty) return;
    if (activeTransport == TransportMode::DmaBuf) {
        if (!daemon->context.makeCurrent(&daemon->surface)) return;
        if (presentDmaBuf()) return;
        // Fell back dynamically: fall through to shm3/subsurface on same frame.
    }
    if (activeTransport == TransportMode::Subsurface) {
        if (presentSubsurface()) return;
    }
    if (!awaitingAck) {
        if (!daemon->context.makeCurrent(&daemon->surface)) return;
        emitShmOrPipeFrame(false);
    }
}

void WebViewSession::dispatch(const QJsonObject &object) {
    const QString op = sdJsonStr(object.value("op"));
    if (ime && ime->command(object)) return;
    if (boundary && boundary->command(object)) return;
    if (op == "stats") {
        emitPacket(sdJsonObj({{"event","stats"},{"frames",double(sentFrames)},{"renders",double(renders)},
                              {"elapsed_ms",double(lifetime.elapsed())},
                              {"transport",QString::fromLatin1(transportModeName(activeTransport))}}));
        return;
    }
    if (op == "transport") {
        setTransportMode(object.value("mode").toString(QStringLiteral("auto")).trimmed().toLower(), true);
        return;
    }
    if (op == "snapshot") {
        snapshotPending = true;
        if (initialized && !awaitingAck && !renderTimer.isActive()) renderTimer.start(0);
        return;
    }
    if (op == "frame_ack") {
        if (object.value("seq").toDouble() != double(serial)) return;
        const int nextSlot = object.value("next_slot").toInt(-1);
        writeSlot = (nextSlot >= 0 && nextSlot < shmSlotCount) ? nextSlot : ((writeSlot + 1) % shmSlotCount);
        awaitingAck = false; watchdog.stop();
        if ((active && (renderPending || frameDirty)) || snapshotPending) {
            if (!renderTimer.isActive()) renderTimer.start(0);
        }
        return;
    }
    if (op == "resize") {
        const int w = object.value("width").toInt(), h = object.value("height").toInt();
        if (w < 1 || h < 1 || w > 2160 || h > 4096 || qint64(w) * h * 4 > maxFrameBytes) {
            emitPacket(sdJsonObj({{"event","error"},{"message","invalid viewport"}})); return;
        }
        if (w != width || h != height) {
            const int oldBytes = width * height * 4;
            width = w; height = h;
            daemon->context.makeCurrent(&daemon->surface);
            flipFbo.reset();
            resetDmaBufSlots();
            if (subWindow) subWindow->resize(w, h);
            window.setGeometry(0, 0, w, h); window.contentItem()->setSize(QSizeF(w, h));
            root->setSize(QSizeF(w, h));
            fbo.reset(new QOpenGLFramebufferObject(QSize(w, h), QOpenGLFramebufferObject::CombinedDepthStencil));
            window.setRenderTarget(fbo.get()); frameDirty = false;
            if (w * h * 4 < oldBytes) releaseUnusedShmTail(w * h * 4);
        }
        schedule(); return;
    }
    if (op == "settings") {
        using Getter = void *(*)(const void *);
        using SettingsGetter = void *(*)(void *);
        using ObjectSet = void (*)(void *, const char *, ...);
        static Getter getter = SdWebApi::qtwpe<Getter>("_ZNK9WPEQtView7webViewEv");
        static SettingsGetter settingsGetter = SdWebApi::web<SettingsGetter>("webkit_web_view_get_settings");
        static ObjectSet objectSet = SdWebApi::object<ObjectSet>("g_object_set");
        QObject *web = webObject();
        void *view = getter && web ? getter(web) : nullptr;
        void *settings = view && settingsGetter ? settingsGetter(view) : nullptr;
        if (!settings || !objectSet) {
            configured = false;
            emitPacket(sdJsonObj({{"event","error"},{"message","WebKit settings ABI unavailable"}})); return;
        }
        if (!boundary) {
            boundary.reset(new WebBoundary(
                view,
                [this](const QJsonObject &ev) { emitPacket(ev); },
                [this](const QJsonObject &cmd) { QVariant arg = cmd.toVariantMap(); QMetaObject::invokeMethod(root, "command", Q_ARG(QVariant, arg)); },
                this));
            if (!boundary->initialize()) {
                emitPacket(sdJsonObj({{"event","error"},{"message","WebKit navigation/script/cookie ABI unavailable"}}));
                boundary.reset(); return;
            }
        }
        if (!ime) {
            ime.reset(new WebIme(view, [this](const QJsonObject &ev) { emitPacket(ev); }));
            if (!ime->initialize()) {
                emitPacket(sdJsonObj({{"event","error"},{"message","WebKit input method ABI unavailable"}}));
                ime.reset(); return;
            }
        }
        if (!terminationHooked) {
            using Connect = unsigned long (*)(void *, const char *, void (*)(), void *, void *, int);
            static Connect hook = SdWebApi::object<Connect>("g_signal_connect_data");
            if (!hook) { emitPacket(sdJsonObj({{"event","error"},{"message","termination hook unavailable"}})); return; }
            hook(view, "web-process-terminated", reinterpret_cast<void (*)()>(+[](void *, int reason, void *data) {
                auto *sess = static_cast<WebViewSession *>(data);
                sess->emitPacket(sdJsonObj({{"event","error"},{"message",QString("web process terminated: %1").arg(reason)}}));
                QCoreApplication::exit(19);
            }), this, nullptr, 0);
            terminationHooked = true;
        }
        const qreal scale = object.value("deviceScale").toDouble(1.0);
        if (scale < 0.5 || scale > 4.0 || !QMetaObject::invokeMethod(web, "setDeviceScaleFactor", Q_ARG(qreal, scale))) {
            emitPacket(sdJsonObj({{"event","error"},{"message","device scale API unavailable"}})); return;
        }
        const QByteArray ua = sdJsonStr(object.value("userAgent")).toUtf8();
        objectSet(settings, "enable-javascript", int(object.value("javascript").toBool()),
                  "auto-load-images", int(object.value("images").toBool(true)),
                  "enable-html5-local-storage", int(object.value("storage").toBool()),
                  "javascript-can-open-windows-automatically", int(object.value("javascriptWindows").toBool()),
                  "enable-write-console-messages-to-stdout",
                  int(::getenv("SAILDROID_WEBVIEW_CONSOLE") && std::strcmp(::getenv("SAILDROID_WEBVIEW_CONSOLE"), "1") == 0),
                  "user-agent", ua.isEmpty() ? nullptr : ua.constData(), nullptr);
        configured = true;
        emitPacket(sdJsonObj({{"event","settings"},{"javascript",object.value("javascript").toBool()}})); return;
    }
    if (op == "load" && !configured) {
        emitPacket(sdJsonObj({{"event","error"},{"message","settings required before load"}})); return;
    }
    if (op == "visibility") {
        active = object.value("active").toBool();
        if (!active) {
            renderTimer.stop();
            watchdog.stop();
            hideSubsurfaceIfNeeded();
        }
        using Visibility = void (*)(void *, bool);
        static Visibility setVisible = SdWebApi::qtwpe<Visibility>("_ZN9WPEQtView16setWebKitVisibleEb");
        QObject *web = webObject();
        if (!setVisible || !web) { emitPacket(sdJsonObj({{"event","error"},{"message","visibility ABI unavailable"}})); return; }
        setVisible(web, active);
        if (active) {
            if (activeTransport == TransportMode::Subsurface && subWindow && !subWindow->isVisible()) {
                subWindow->show();
            }
            if (awaitingAck) watchdog.start(15000);
            schedule();
        }
        emitPacket(sdJsonObj({{"event","visibility"},{"active",active}})); return;
    }
    if (op == "touch") {
        using Getter = void *(*)(const void *);
        using GetObject = void *(*)(void *);
        using Dispatch = void (*)(void *, const struct wpe_input_touch_event *);
        static Getter getView = SdWebApi::qtwpe<Getter>("_ZNK9WPEQtView7webViewEv");
        static GetObject getBackend = SdWebApi::web<GetObject>("webkit_web_view_get_backend");
        static GetObject getWpeBackend = SdWebApi::web<GetObject>("webkit_web_view_backend_get_wpe_backend");
        static Dispatch dispatchTouch = SdWebApi::wpe<Dispatch>("wpe_view_backend_dispatch_touch_event");
        if (!cachedWpeBackend) {
            QObject *web = webObject();
            void *view = getView && web ? getView(web) : nullptr;
            void *viewBackend = view && getBackend ? getBackend(view) : nullptr;
            cachedWpeBackend = viewBackend && getWpeBackend ? getWpeBackend(viewBackend) : nullptr;
        }
        if (!cachedWpeBackend || !dispatchTouch) {
            emitPacket(sdJsonObj({{"event","error"},{"message","WPE input API unavailable"}})); return;
        }
        const int action = object.value("action").toInt();
        if (action < 0 || action > 3) return;
        if (action == 0) touchActive = true;
        if (!touchActive) return;
        if (action == 0 || action == 2) {
            touchX = qRound(sd_webview_coordinate(object.value("x").toDouble(), object.value("viewWidth").toInt(), width));
            touchY = qRound(sd_webview_coordinate(object.value("y").toDouble(), object.value("viewHeight").toInt(), height));
        }
        const uint32_t time = uint32_t(object.value("time").toDouble(lifetime.elapsed()));
        const auto type = action == 0 ? wpe_input_touch_event_type_down :
                          (action == 2 ? wpe_input_touch_event_type_motion : wpe_input_touch_event_type_up);
        struct wpe_input_touch_event_raw point = {type, time, 0, touchX, touchY};
        struct wpe_input_touch_event ev = {&point, 1, type, 0, time, 0};
        dispatchTouch(cachedWpeBackend, &ev);
        if (action == 1 || action == 3) touchActive = false;
        if (action != 2) emitPacket(sdJsonObj({{"event","touch"},{"action",action},{"accepted",true}}));
        return;
    }
    QVariant argument = object.toVariantMap();
    if (!QMetaObject::invokeMethod(root, "command", Q_ARG(QVariant, argument))) {
        emitPacket(sdJsonObj({{"event","error"},{"message","command dispatch unavailable"}}));
    }
}

static const char kEmbeddedWebViewEngineQml[] = R"QML(import QtQuick 2.2
import org.wpewebkit.qtwpe 1.0
Item {
    id: root
    function report(o) { bridge.event(JSON.stringify(o)) }
    function command(o) {
        if (o.op === "load") {
            if (o.html !== undefined) web.loadHtml(o.html, o.base || "about:blank")
            else web.url = o.url
        } else if (o.op === "post") {
            var data = JSON.stringify({url:o.url,body:o.body}).replace(/<\//g,"<\\/")
            var html = "<!doctype html><meta charset='utf-8'><script>(function(){var d=" + data + ";var f=document.createElement('form');f.method='POST';f.action=d.url;new URLSearchParams(atob(d.body)).forEach(function(v,k){var i=document.createElement('input');i.type='hidden';i.name=k;i.value=v;f.appendChild(i)});document.documentElement.appendChild(f);f.submit()})();<" + "/script>"
            web.loadHtml(html,o.url)
        } else if (o.op === "eval") {
            web.runJavaScript(o.script, function(value) {
                report({event:"eval",id:o.id,result:JSON.stringify(value) === undefined ? "null" : JSON.stringify(value)})
            })
        } else if (o.op === "back") web.goBack()
        else if (o.op === "forward") web.goForward()
        else if (o.op === "reload") web.reload()
        else if (o.op === "stop") web.stop()
        else report({event:"unsupported",op:o.op})
    }
    WPEView {
        id: web
        objectName: "web"
        anchors.fill: parent
        onWebViewCreated: root.report({event:"engine_created"})
        onTitleChanged: root.report({event:"title",title:title})
        onUrlChanged: root.report({event:"url",url:url.toString()})
        onLoadProgressChanged: root.report({event:"progress",value:loadProgress})
        onLoadingChanged: root.report({event:"load",status:loadRequest.status,error:loadRequest.errorString,url:loadRequest.url.toString()})
        onScrollPositionChanged: root.report({event:"scroll",y:scrollY,height:scrollHeight,viewport:innerHeight})
        onBackForwardChanged: root.report({event:"history",back:canGoBack,forward:canGoForward})
    }
}
)QML";

bool WebViewSession::start(const QString &scene) {
    window.setGeometry(0, 0, width, height);
    window.contentItem()->setSize(QSizeF(width, height));
    if (!daemon->context.makeCurrent(&daemon->surface)) return false;
    fbo.reset(new QOpenGLFramebufferObject(QSize(width, height), QOpenGLFramebufferObject::CombinedDepthStencil));
    if (!fbo->isValid()) return false;
    QQmlContext *ctx = new QQmlContext(daemon->engine.rootContext(), this);
    ctx->setContextProperty("bridge", this);
    QQmlComponent component(&daemon->engine);
    if (scene.isEmpty() || scene == QLatin1String(":embedded")) {
        component.setData(QByteArray::fromRawData(kEmbeddedWebViewEngineQml,
                                                  sizeof(kEmbeddedWebViewEngineQml) - 1),
                          QUrl(QStringLiteral("qrc:/saildroid/webview-engine.qml")));
    } else {
        component.loadUrl(QUrl::fromLocalFile(scene));
    }
    if (component.isError()) { qCritical() << component.errors(); return false; }
    root = qobject_cast<QQuickItem *>(component.create(ctx));
    if (!root) { qCritical() << component.errors(); return false; }
    root->setParentItem(window.contentItem()); root->setSize(QSizeF(width, height));
    control.initialize(&daemon->context);
    window.setRenderTarget(fbo.get());
    initialized = true;
    setTransportMode(daemon->envModePreference, false);
    emitPacket(sdJsonObj({{"event","ready"},
                          {"protocol", daemon->multiplexed ? 2 : 1},
                          {"multiplex_capable", true},
                          {"visible_windows", 0},
                          {"dmabuf_capable", daemon->dmaBufExtAvailable},
                          {"dmabuf_active", activeTransport == TransportMode::DmaBuf},
                          {"subsurface_active", activeTransport == TransportMode::Subsurface},
                          {"transport", QString::fromLatin1(transportModeName(activeTransport))}}));
    schedule();
    return true;
}

WebViewSession::~WebViewSession() {
    renderTimer.stop(); watchdog.stop();
    ime.reset(); boundary.reset();
    hideSubsurfaceIfNeeded();
    if (daemon->context.makeCurrent(&daemon->surface)) {
        resetDmaBufSlots();
        flipFbo.reset();
        delete root; root = nullptr; cachedWebObject = nullptr; cachedWpeBackend = nullptr;
        control.invalidate();
        fbo.reset();
    } else {
        resetDmaBufSlots();
        flipFbo.reset();
        delete root; root = nullptr; cachedWebObject = nullptr; cachedWpeBackend = nullptr;
        fbo.reset();
    }
    subWindow.reset();
    if (shmBase) { ::munmap(shmBase, shmSize); shmBase = nullptr; shmSize = 0; }
    qWarning("SDWEBHOST=closed|view=%d|transport=%s|frames=%llu|renders=%llu|elapsed_ms=%lld",
             viewId, transportModeName(activeTransport),
             (unsigned long long)sentFrames, (unsigned long long)renders, (long long)lifetime.elapsed());
}

int main(int argc, char **argv) {
    ::signal(SIGPIPE, SIG_IGN);
    ::prctl(PR_SET_PDEATHSIG, SIGTERM);
    // Reserve the binary IPC pipe before EGL, Qt or WebKit can print diagnostics.
    const int protocolFd = ::fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    if (protocolFd < 0 || ::dup2(STDERR_FILENO, STDOUT_FILENO) < 0) return 2;
    qInstallMessageHandler(logMessage);
    QGuiApplication app(argc, argv);
    // Ensure child WPEWebProcess never inherits the sdwlproxy WAYLAND_SOCKET fd.
    ::unsetenv("WAYLAND_SOCKET");
    if (argc != 4) return 2;
    bool okW = false, okH = false;
    int w = QString::fromLocal8Bit(argv[2]).toInt(&okW);
    int h = QString::fromLocal8Bit(argv[3]).toInt(&okH);
    if (!okW || !okH || w < 1 || h < 1 || w > 2160 || h > 4096 || qint64(w) * h * 4 > maxFrameBytes) return 2;
    WebDaemon daemon(protocolFd);
    if (!daemon.start(QString::fromLocal8Bit(argv[1]), w, h)) return 3;
    return app.exec();
}
#include "sdwebviewd.moc"
