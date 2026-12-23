#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <assert.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Resolve every call as the guest would. Direct imports and dynamic lookup must agree.
static void *proc(const char *name) {
    static void *(*lookup)(const char *);
    if (!lookup) lookup = dlsym(RTLD_DEFAULT, "bionic_eglGetProcAddress");
    assert(lookup);
    void *p = lookup(name);
    char sym[96];
    snprintf(sym, sizeof sym, "bionic_%s", name);
    void *direct = dlsym(RTLD_DEFAULT, sym);
    if (!p || (direct && p != direct) || (name[0] == 'g' && !direct)) {
        fprintf(stderr, "Missing or inconsistent GLES/EGL entry %s\n", name);
        abort();
    }
    return p;
}
#define API(f) ((__typeof__(&f))proc(#f))
#define REQUIRE(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s failed at line %d, EGL %#x GL %#x\n", #expr, __LINE__, \
            API(eglGetError)(), API(glGetError)()); abort(); } } while (0)

static GLuint shader(GLenum stage, const char *src) {
    GLuint id = API(glCreateShader)(stage);
    GLint size = (GLint)strlen(src), ok;
    API(glShaderSource)(id, 1, &src, &size);
    API(glCompileShader)(id);
    API(glGetShaderiv)(id, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char message[1024];
        API(glGetShaderInfoLog)(id, sizeof message, NULL, message);
        fprintf(stderr, "%s\n", message);
        abort();
    }
    return id;
}

static GLuint program(const char *frag) {
    GLuint id = API(glCreateProgram)();
    GLuint vs = shader(GL_VERTEX_SHADER, "attribute vec2 p; varying vec2 tc;"
            "void main(){tc=(p+1.)*.5; gl_Position=vec4(p,0.,1.);}");
    GLuint fs = shader(GL_FRAGMENT_SHADER, frag);
    API(glAttachShader)(id, vs);
    API(glAttachShader)(id, fs);
    API(glBindAttribLocation)(id, 0, "p");
    API(glLinkProgram)(id);
    GLint ok;
    API(glGetProgramiv)(id, GL_LINK_STATUS, &ok);
    REQUIRE(ok);
    API(glDeleteShader)(vs);
    API(glDeleteShader)(fs);
    API(glUseProgram)(id);
    static const float positions[] = {-1,-1, 1,-1, -1,1, 1,1};
    API(glVertexAttribPointer)(0, 2, GL_FLOAT, GL_FALSE, 0, positions);
    API(glEnableVertexAttribArray)(0);
    return id;
}

#define CONVERT "vec3 convert(vec3 s) {float y=1.164*(s.r-16./255.); vec2 c=s.gb-.5;" \
    "return vec3(y+1.793*c.y,y-.213*c.x-.533*c.y,y+2.112*c.x);}"
static const char planar[] =
    "precision highp float; varying vec2 tc; uniform sampler2D luma,blue,red;" CONVERT
    "void main(){gl_FragColor=vec4(convert(vec3(texture2D(luma,tc).r,"
    "texture2D(blue,tc).r,texture2D(red,tc).r)),1.);}";
static const char external[] =
    "#extension GL_OES_EGL_image_external : require\n"
    "precision highp float; varying vec2 tc; uniform samplerExternalOES rgb;"
    "uniform int twice;" CONVERT
    "void main(){vec3 s=texture2D(rgb,tc).rgb;gl_FragColor=vec4(twice==0?s:convert(s),1.);}";

// Four 2x4 bars include a dark neutral, a warm tone, a cool tone and white.
static const GLubyte samples[4][3] = {{28,128,128},{70,110,146},{150,159,102},{235,128,128}};
static void check_pixels(int alias, int twice) {
    GLubyte pixels[4][8][4];
    API(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
    API(glReadPixels)(0, 0, 8, 4, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    REQUIRE(API(glGetError)() == GL_NO_ERROR);
    for (int i = 0; i < 4; ++i) {
        double rgb[3] = {samples[i][0], samples[i][alias ? 0 : 1], samples[i][alias ? 0 : 2]};
        for (int pass = 0; pass <= twice; ++pass) {
            double y = 1.164*(rgb[0]-16), u = rgb[1]-127.5, v = rgb[2]-127.5;
            rgb[0] = y + 1.793*v;
            rgb[1] = y - .213*u - .533*v;
            rgb[2] = y + 2.112*u;
            for (int k = 0; k < 3; ++k) rgb[k] = round(fmin(255, fmax(0, rgb[k])));
        }
        for (int y = 0; y < 4; ++y) for (int x = 2*i; x < 2*i+2; ++x)
            for (int k = 0; k < 3; ++k)
                REQUIRE(fabs(pixels[y][x][k] - rgb[k]) <= (twice ? 4 : 1));
    }
    if (alias || twice) {
        REQUIRE(pixels[0][0][0] == 0 && pixels[0][0][1] > 70 && pixels[0][0][2] == 0);
        REQUIRE(pixels[0][7][0] > 250 && pixels[0][7][1] < 200 && pixels[0][7][2] > 250);
    }
}

static void params(GLenum target) {
    API(glTexParameteri)(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    API(glTexParameteri)(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    API(glTexParameteri)(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    API(glTexParameteri)(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

int main(int argc, char **argv) {
    assert(argc == 3);
    int version = atoi(argv[1]), alpha = atoi(argv[2]);
    EGLDisplay d = API(eglGetDisplay)(EGL_DEFAULT_DISPLAY);
    REQUIRE(d && API(eglInitialize)(d, NULL, NULL));
    EGLint config[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
        version == 3 ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, alpha, EGL_NONE};
    EGLConfig configs[64], cfg = NULL;
    EGLint n;
    REQUIRE(API(eglChooseConfig)(d, config, configs, 64, &n));
    for (int i = 0; i < n; ++i) {
        EGLint a, b;
        REQUIRE(API(eglGetConfigAttrib)(d, configs[i], EGL_ALPHA_SIZE, &a));
        REQUIRE(API(eglGetConfigAttrib)(d, configs[i], EGL_BUFFER_SIZE, &b));
        if (a == alpha && b == 24 + alpha) { cfg = configs[i]; break; }
    }
    REQUIRE(cfg);
    EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION, version, EGL_NONE};
    EGLContext producer = API(eglCreateContext)(d, cfg, EGL_NO_CONTEXT, attrs);
    EGLContext consumer = API(eglCreateContext)(d, cfg, EGL_NO_CONTEXT, attrs);
    EGLSurface surface = API(eglCreateWindowSurface)(d, cfg, (EGLNativeWindowType)1, NULL);
    REQUIRE(surface && producer && consumer);
    REQUIRE(API(eglMakeCurrent)(d, surface, surface, producer));
    REQUIRE(API(eglGetCurrentContext)() == producer);
    const char *ext = (const char *)API(glGetString)(GL_EXTENSIONS);
    REQUIRE(ext && strstr(ext, "GL_OES_EGL_image_external") && !strstr(ext, "GL_EXT_YUV_target"));
    if (version == 3) {
        GLint count = 0;
        API(glGetIntegerv)(GL_NUM_EXTENSIONS, &count);
        REQUIRE(count > 0);
        for (GLint i = 0; i < count; ++i)
            REQUIRE(strcmp((const char *)API(glGetStringi)(GL_EXTENSIONS, i), "GL_EXT_YUV_target"));
    }
    GLuint p = program(planar), tex[4];
    GLint loc[3];
    const char *names[] = {"luma", "blue", "red"};
    API(glGenTextures)(4, tex);
    API(glPixelStorei)(GL_UNPACK_ALIGNMENT, 4);
    for (int i = 0; i < 3; ++i) {
        int w = i ? 4 : 8, h = i ? 2 : 4;
        GLubyte data[32];
        for (int j = 0; j < w*h; ++j) data[j] = samples[(j%w)*4/w][i];
        API(glActiveTexture)(GL_TEXTURE0+i);
        API(glBindTexture)(GL_TEXTURE_2D, tex[i]);
        params(GL_TEXTURE_2D);
        if (version == 3) API(glTexStorage2D)(GL_TEXTURE_2D, 1, GL_R8, w, h);
        else API(glTexImage2D)(GL_TEXTURE_2D, 0, GL_LUMINANCE, w, h, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, NULL);
        API(glTexSubImage2D)(GL_TEXTURE_2D, 0, 0, 0, w, h,
                version == 3 ? GL_RED : GL_LUMINANCE, GL_UNSIGNED_BYTE, data);
        loc[i] = API(glGetUniformLocation)(p, names[i]);
        REQUIRE(loc[i] >= 0);
        API(glUniform1i)(loc[i], i);
    }
    check_pixels(0, 0);
    API(glUniform1i)(loc[1], 0);
    API(glUniform1i)(loc[2], 0);
    check_pixels(1, 0);
    API(glUniform1i)(loc[1], 1);
    API(glUniform1i)(loc[2], 2);
    check_pixels(0, 0);

    // Substitute a texture-backed image for the native gralloc allocation.
    API(glActiveTexture)(GL_TEXTURE3);
    API(glBindTexture)(GL_TEXTURE_2D, tex[3]);
    params(GL_TEXTURE_2D);
    API(glCopyTexImage2D)(GL_TEXTURE_2D, 0, alpha ? GL_RGBA : GL_RGB, 0, 0, 8, 4, 0);
    GLuint fbo;
    API(glGenFramebuffers)(1, &fbo);
    API(glBindFramebuffer)(GL_FRAMEBUFFER, fbo);
    API(glFramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[3], 0);
    REQUIRE(API(glCheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    API(glBindFramebuffer)(GL_FRAMEBUFFER, 0);
    API(glFinish)();
    EGLint preserved[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    EGLImageKHR image = ((PFNEGLCREATEIMAGEKHRPROC)proc("eglCreateImageKHR"))(
        d, producer, EGL_GL_TEXTURE_2D_KHR, (EGLClientBuffer)(uintptr_t)tex[3], preserved);
    REQUIRE(image && API(eglSwapBuffers)(d, surface));
    REQUIRE(API(eglMakeCurrent)(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    REQUIRE(!API(glGetString)(GL_VERSION));
    EGLint dims[] = {EGL_WIDTH, 8, EGL_HEIGHT, 4, EGL_NONE};
    EGLSurface dest = API(eglCreatePbufferSurface)(d, cfg, dims);
    REQUIRE(dest && API(eglMakeCurrent)(d, dest, dest, consumer));
    GLuint q = program(external), imported;
    API(glGenTextures)(1, &imported);
    API(glActiveTexture)(GL_TEXTURE0);
    API(glBindTexture)(GL_TEXTURE_EXTERNAL_OES, imported);
    params(GL_TEXTURE_EXTERNAL_OES);
    ((PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)proc("glEGLImageTargetTexture2DOES"))(GL_TEXTURE_EXTERNAL_OES, image);
    API(glUniform1i)(API(glGetUniformLocation)(q, "rgb"), 0);
    GLint mode = API(glGetUniformLocation)(q, "twice");
    for (int i = 0; i < 3; ++i) {
        API(glUniform1i)(mode, i%2);
        check_pixels(0, i%2);
    }
    REQUIRE(((PFNEGLDESTROYIMAGEKHRPROC)proc("eglDestroyImageKHR"))(d, image));
    REQUIRE(API(eglMakeCurrent)(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    REQUIRE(API(eglDestroySurface)(d, surface) && API(eglDestroySurface)(d, dest));
    REQUIRE(API(eglDestroyContext)(d, producer) && API(eglDestroyContext)(d, consumer));
    REQUIRE(API(eglTerminate)(d));
    printf("EGL_PRODUCER=PASS|client=%d|alpha=%d|software=1|planes=3|external=1|alias_control=1|double_control=1\n", version, alpha);
    return 0;
}
