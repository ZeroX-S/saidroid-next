/* Keep the software driver's compiler, binaries, object lifetimes and errors.
 * Supply the extension advertisement, a supported predefined GLSL extension
 * in its place, and a selectable reflected sampler type. */
#include <EGL/egl.h>
#include <GLES3/gl31.h>
#include <GLES2/gl2ext.h>
#include <assert.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#define REAL(f) ((__typeof__(&f))eglGetProcAddress(#f))
static const char target[] = "GL_EXT_YUV_target";
static const char alias[] = "GL_OES_EGL_image_external_essl3";
static GLenum reflected_type;
unsigned mock_queries, mock_core, mock_oes;
void mock_reflect(GLenum type) {
    reflected_type = type;
    mock_queries = 0;
}

const GLubyte *glGetString(GLenum name) {
    return name == GL_EXTENSIONS ? (const GLubyte *)target : REAL(glGetString)(name);
}
const GLubyte *glGetStringi(GLenum name, GLuint i) {
    if (name == GL_EXTENSIONS && i == 0) return (const GLubyte *)target;
    return REAL(glGetStringi)(name, i);
}
void glGetIntegerv(GLenum name, GLint *value) {
    if (name == GL_NUM_EXTENSIONS) *value = 1;
    else REAL(glGetIntegerv)(name, value);
}

static int identifier(unsigned char c) { return isalnum(c) || c == '_'; }

void glShaderSource(GLuint shader, GLsizei count, const GLchar *const *strings, const GLint *length) {
    /* Alias only complete tokens, leaving the text of #error messages alone. */
    size_t n = 0;
    for (int i = 0; i < count; ++i)
        n += length && length[i] >= 0 ? (size_t)length[i] : strlen(strings[i]);
    char *input = malloc(n + 1), *out = malloc(n * 2 + 1);
    assert(input && out);
    char *p = input;
    for (int i = 0; i < count; ++i) {
        size_t len = length && length[i] >= 0 ? (size_t)length[i] : strlen(strings[i]);
        memcpy(p, strings[i], len);
        p += len;
    }
    *p = 0;
    char *dst = out;
    int error = 0;
    for (p = input; *p;) {
        if (*p == '\n') error = 0;
        if (!strncmp(p, "#error", 6)) error = 1;
        if (!error && (p == input || !identifier(p[-1])) &&
            !strncmp(p, target, sizeof(target) - 1) && !identifier(p[sizeof(target) - 1])) {
            memcpy(dst, alias, sizeof(alias) - 1);
            dst += sizeof(alias) - 1;
            p += sizeof(target) - 1;
        } else *dst++ = *p++;
    }
    *dst = 0;
    const char *translated = out;
    REAL(glShaderSource)(shader, 1, &translated, NULL);
    free(out);
    free(input);
}

void glProgramBinary(GLuint program, GLenum format, const void *data, GLsizei len) {
    ++mock_core;
    REAL(glProgramBinary)(program, format, data, len);
}
void glProgramBinaryOES(GLuint program, GLenum format, const void *data, GLint len) {
    ++mock_oes;
    REAL(glProgramBinaryOES)(program, format, data, len);
}
void glGetActiveUniform(GLuint program, GLuint index, GLsizei bufsize, GLsizei *len,
                        GLint *size, GLenum *type, GLchar *name) {
    assert(bufsize > 0 && name && size && type);
    REAL(glGetActiveUniform)(program, index, bufsize, len, size, type, name);
    ++mock_queries;
    if (reflected_type && index == 1) *type = reflected_type;
}
