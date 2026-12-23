/* Exercise the packaged wrappers with surfaceless software GLES, then repeat
 * with an extension-capable reflection shim over the same driver. */
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl31.h>
#include <GLES2/gl2ext.h>
#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void *entry(const char *name, const char *symbol) {
    void *(*proc)(const char *) = dlsym(RTLD_DEFAULT, "bionic_eglGetProcAddress");
    void *direct = dlsym(RTLD_DEFAULT, symbol);
    if (!proc || !direct || proc(name) != direct) {
        fprintf(stderr, "Missing or inconsistent entry %s\n", name);
        abort();
    }
    return direct;
}
#define API(f) ((__typeof__(&f))entry(#f, "bionic_" #f))
#define ALLOW "SAILDROID_ALLOW_GL_EXT_YUV_TARGET"
#define VERSION "#version 310 es\n"
#define BODY "layout(local_size_x=1) in;\nvoid main() {}\n"
#define REQUIRED "#extension GL_EXT_YUV_target : require\n"
#define DIAGNOSTIC "GL_EXT_YUV_target is not supported"

static int shim;
static int compiled;
static GLuint check(GLenum stage, GLsizei count, const char *const *parts, const GLint *lengths,
                    int expected, const char *source) {
    GLuint id = API(glCreateShader)(stage);
    assert(id);
    API(glShaderSource)(id, count, parts, lengths);
    assert(API(glGetError)() == GL_NO_ERROR);
    char actual[4096] = {0}, log[2048] = {0};
    API(glGetShaderSource)(id, sizeof(actual), NULL, actual);
    API(glCompileShader)(id);
    GLint ok = -1;
    API(glGetShaderiv)(id, GL_COMPILE_STATUS, &ok);
    API(glGetShaderInfoLog)(id, sizeof(log), NULL, log);
    assert(API(glGetError)() == GL_NO_ERROR);
    if (ok != expected || (source && strcmp(source, actual)) ||
        (!expected && source && !strstr(log, DIAGNOSTIC))) {
        fprintf(stderr, "Case %d: expected compile=%d, got %d\nsource=[%s]\nlog=[%s]\n",
                compiled + 1, expected, ok, actual, log);
        abort();
    }
    ++compiled;
    return id;
}

static void shader(const char *src, int expected, const char *source) {
    API(glDeleteShader)(check(GL_COMPUTE_SHADER, 1, &src, NULL, expected, source));
}

static void shaders(void) {
    const char *reject = VERSION "#error " DIAGNOSTIC "\n";
    shader(VERSION REQUIRED BODY, 0, reject);
    shader(" \t# extension\tGL_EXT_YUV_target:require\n", 0, "#error " DIAGNOSTIC "\n");
    shader("/* lead */\n#version 310 es\n#\textension/*a*/GL_EXT_YUV_target /*b*/: require\n", 0, reject);
    shader("\t#version 310 es // original\n" REQUIRED BODY, 0,
           "\t#version 310 es // original\n#error " DIAGNOSTIC "\n");
    shader(VERSION "#exte\\\nnsion GL_EXT_\\\r\nYUV_target:re\\\nquire\n", 0, reject);
    /* No terminators on the short fragments. The final one has excluded bytes. */
    const char a[4] = "GL_E", b[1] = "X", c[4] = "T_YU";
    const char *parts[] = { "#vers", "ion 310 es\n#extension ", a, b, "", c, "V_target : require_extra" };
    const GLint sizes[] = {-1, -3, sizeof(a), sizeof(b), 0, sizeof(c), sizeof("V_target : require") - 1};
    API(glDeleteShader)(check(GL_COMPUTE_SHADER, 7, parts, sizes, 0, reject));
    const char *split[] = {VERSION "#extension GL_EXT_YUV_tar", "get", " : require\n"};
    API(glDeleteShader)(check(GL_COMPUTE_SHADER, 3, split, NULL, 0, reject));
    const char *ignored[] = {VERSION BODY REQUIRED};
    const GLint end[] = {sizeof(VERSION BODY) - 1};
    API(glDeleteShader)(check(GL_COMPUTE_SHADER, 1, ignored, end, 1, VERSION BODY));
    shader(VERSION "// " REQUIRED "/* " REQUIRED "*/\n" BODY, 1, NULL);
    shader(VERSION "// continuation\\\n" REQUIRED "/* a\n" REQUIRED "*/\n" BODY, 1, NULL);
    shader(VERSION "#if 0\n" REQUIRED "#endif\n#ifdef GL_EXT_YUV_target\n" REQUIRED "#endif\n" BODY, 1, NULL);
    shader(VERSION "#if 1\n" REQUIRED "#endif\n" BODY, 0, NULL);
    const char *boundaries = VERSION "#ifdef USE_GL_EXT_YUV_target\n#error unexpected\n#endif\n"
           "#define USE_GL_EXT_YUV_target 1\n#ifdef USE_GL_EXT_YUV_target\n"
           "#else\n#error missing user macro\n#endif\n"
           "#if !defined(USE_GL_EXT_YUV_target) || !USE_GL_EXT_YUV_target || defined(GL_EXT_YUV_target_extra_TEST)\n"
           "#error prefix\n#endif\n#ifdef GL_EXT_YUV_target_extra_TEST\n#error suffix\n#endif\n" BODY;
    shader(boundaries, 1, boundaries);
    shader(VERSION "#ifdef GL_EXT_YUV_target\n#error ifdef\n#endif\n"
           "#ifndef GL_EXT_YUV_target\n#else\n#error ifndef\n#endif\n"
           "#if defined(GL_EXT_YUV_target) || defined /*gap*/ GL_EXT_YUV_target\n#error defined\n"
           "#elif defined ( /*gap*/ GL_EXT_YUV_target ) || GL_EXT_YUV_target\n#error elif\n#endif\n"
           "#if GL_EXT_YUV_tar\\\nget || !defined(GL_ES)\n#error bare\n#endif\n" BODY, 1, NULL);
    const char *behaviors[] = {"enable", "warn", "disable"};
    for (int i = 0; i < 3; ++i) {
        char src[1024], expected[1024];
        snprintf(src, sizeof(src), VERSION "#extension GL_EXT_YUV_target : %s\n" BODY, behaviors[i]);
        strcpy(expected, src);
        char *line = expected + strlen(VERSION);
        memset(line, ' ', strcspn(line, "\n"));
        shader(src, 1, expected);
        snprintf(src, sizeof(src), VERSION "# extension GL_EXT_YUV_target : %s\n"
                 "#ifdef GL_EXT_YUV_target\n#error raw path\n#else\n" BODY "#endif\n", behaviors[i]);
        shader(src, 1, NULL);
        snprintf(src, sizeof(src), VERSION "#extension GL_EXT_YUV_target : %s\n"
                 "uniform highp __samplerExternal2DY2YEXT raw;\n" BODY, behaviors[i]);
        shader(src, 0, NULL);
        snprintf(src, sizeof(src), VERSION "#extension GL_EXT_YUV_target : %s\n"
                 "layout(yuv) out highp vec4 color;\nvoid main(){color=vec4(1.0);}\n", behaviors[i]);
        const char *fragment = src;
        API(glDeleteShader)(check(GL_FRAGMENT_SHADER, 1, &fragment, NULL, 0, NULL));
    }
    shader(VERSION "#extension /*tag*/ GL_EXT_YUV_target : \\\n enable // retained\n"
           "#if __LINE__ != 4\n#error lines\n#endif\n" BODY, 1, NULL);
    if (shim) {
        setenv(ALLOW, "1", 1);
        shader(VERSION REQUIRED "#ifndef GL_EXT_YUV_target\n#error missing\n#endif\n" BODY, 1, NULL);
        shader(VERSION "#ifdef GL_EXT_YUV_target\n#error visible\n#endif\n" BODY, 0, NULL);
        unsetenv(ALLOW);
    } else {
        setenv(ALLOW, "1", 1);
        const char *src = VERSION REQUIRED BODY;
        /* This host may itself lack the extension. Verify the exact bytes. */
        GLuint s = API(glCreateShader)(GL_COMPUTE_SHADER);
        API(glShaderSource)(s, 1, &src, NULL);
        char original[512];
        API(glGetShaderSource)(s, sizeof(original), NULL, original);
        assert(!strcmp(original, src));
        API(glDeleteShader)(s);
        unsetenv(ALLOW);
    }
}

static GLint query(GLuint program, GLenum what) {
    GLint value = -1;
    API(glGetProgramiv)(program, what, &value);
    return value;
}

static GLuint compute_program(GLuint *attached) {
    const char *src = VERSION
        "layout(local_size_x=1) in;\n"
        "layout(std430, binding=0) buffer Result { vec4 color; };\n"
        "uniform highp sampler2D tex; uniform highp float scale;\n"
        "void main() { color = texelFetch(tex, ivec2(0), 0) * scale; }\n";
    GLuint s = check(GL_COMPUTE_SHADER, 1, &src, NULL, 1, NULL);
    GLuint program = API(glCreateProgram)();
    API(glAttachShader)(program, s);
    API(glDeleteShader)(s);
    if (attached) *attached = s;
    return program;
}

static void binaries(void *gles) {
    void (*reflect)(GLenum) = dlsym(gles, "mock_reflect");
    unsigned *queries = dlsym(gles, "mock_queries");
    unsigned *calls[] = {dlsym(gles, "mock_core"), dlsym(gles, "mock_oes")};
    if (shim) assert(reflect && queries && calls[0] && calls[1]);
    GLuint src = compute_program(NULL);
    API(glProgramParameteri)(src, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    API(glLinkProgram)(src);
    assert(query(src, GL_LINK_STATUS) && query(src, GL_ACTIVE_UNIFORMS) == 2);
    GLsizei n = query(src, GL_PROGRAM_BINARY_LENGTH);
    assert(n > 0);
    void *blob = malloc(n);
    assert(blob);
    GLenum fmt = 0;
    API(glGetProgramBinary)(src, n, &n, &fmt, blob);
    assert(n > 0 && API(glGetError)() == GL_NO_ERROR);
    API(glDeleteProgram)(src);
    PFNGLPROGRAMBINARYPROC load[] = {API(glProgramBinary), API(glProgramBinaryOES)};
    const GLenum types[] = {GL_SAMPLER_2D, GL_SAMPLER_EXTERNAL_OES, GL_SAMPLER_EXTERNAL_2D_Y2Y_EXT};
    int cases = 0;
    for (int oes = 0; oes <= 1; ++oes) {
        for (int attached = 0; attached <= 1; ++attached) {
            for (int i = 0; i < (shim ? 3 : 1); ++i) {
                for (int allow = 0; allow <= 1; ++allow) {
                    GLuint saved = 0;
                    GLuint p = attached ? compute_program(&saved) : API(glCreateProgram)();
                    if (allow) setenv(ALLOW, "1", 1);
                    else unsetenv(ALLOW);
                    if (shim) reflect(types[i]);
                    unsigned before = shim ? *calls[oes] : 0;
                    load[oes](p, fmt, blob, n);
                    assert(API(glGetError)() == GL_NO_ERROR);
                    if (shim) {
                        assert(*calls[oes] == before + 1);
                        assert(*queries == (allow ? 0u : 2u));
                    }
                    int rejected = shim && !allow && types[i] == GL_SAMPLER_EXTERNAL_2D_Y2Y_EXT;
                    assert(query(p, GL_LINK_STATUS) == !rejected);
                    assert(query(p, GL_ATTACHED_SHADERS) == attached);
                    if (shim && !rejected) {
                        char name[16];
                        GLint size;
                        GLenum type;
                        API(glGetActiveUniform)(p, 1, sizeof(name), NULL, &size, &type, name);
                        assert(type == types[i]);
                    }
                    if (attached) {
                        GLuint actual = 0;
                        API(glGetAttachedShaders)(p, 1, NULL, &actual);
                        assert(saved == actual && API(glIsShader)(saved));
                        API(glLinkProgram)(p);
                        assert(query(p, GL_LINK_STATUS) == GL_TRUE);
                    } else if (!rejected) {
                        /* Prove the reset on the unmodified software driver too. */
                        API(glLinkProgram)(p);
                        assert(query(p, GL_LINK_STATUS) == GL_FALSE);
                    }
                    API(glDeleteProgram)(p);
                    assert(API(glGetError)() == GL_NO_ERROR);
                    ++cases;
                }
            }
        }
        unsetenv(ALLOW);
        if (shim) {
            GLuint p = API(glCreateProgram)();
            reflect(GL_SAMPLER_EXTERNAL_2D_Y2Y_EXT);
            API(glEnable)(0xffffffffu);
            load[oes](p, fmt, blob, n);
            assert(!query(p, GL_LINK_STATUS));
            assert(API(glGetError)() == GL_INVALID_ENUM);
            assert(API(glGetError)() == GL_NO_ERROR);
            /* A failed driver load must not trigger uniform probes. */
            reflect(GL_SAMPLER_EXTERNAL_2D_Y2Y_EXT);
            load[oes](p, fmt, blob, 1);
            assert(!query(p, GL_LINK_STATUS) && !*queries);
            assert(API(glGetError)() == GL_NO_ERROR);
            API(glDeleteProgram)(p);
        }
    }
    free(blob);
    printf("GLES_YUV_BINARY=PASS|shim=%d|cases=%d|core=1|oes=1|attached=1|gl_error=0\n", shim, cases);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    shim = atoi(argv[1]);
    unsetenv(ALLOW);
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    assert(display && eglInitialize(display, NULL, NULL));
    EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ctx = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
    assert(ctx && eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
    void *gles = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
    assert(gles);
    if (shim) {
        setenv(ALLOW, "1", 1);
        assert(!strcmp((const char *)API(glGetString)(GL_EXTENSIONS), "GL_EXT_YUV_target"));
        assert(!strcmp((const char *)API(glGetStringi)(GL_EXTENSIONS, 0), "GL_EXT_YUV_target"));
        unsetenv(ALLOW);
        GLint count = -1;
        API(glGetIntegerv)(GL_NUM_EXTENSIONS, &count);
        assert(count == 0 && !*API(glGetString)(GL_EXTENSIONS));
    }
    shaders();
    printf("GLES_YUV_SHADER=PASS|shim=%d|compiled=%d|software=1|direct_proc=1\n", shim, compiled);
    binaries(gles);
    assert(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    assert(eglDestroyContext(display, ctx));
    assert(eglTerminate(display));
    return 0;
}
