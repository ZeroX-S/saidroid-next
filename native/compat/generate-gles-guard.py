#!/usr/bin/env python3
"""Generate native/compat/runtime-gles-guard.inc from GLES 3.2 + gl2ext headers.

Android's AOSP libGLESv2.so routes calls made without a current EGL context to
gHooksNoContext (no-op stubs). On libhybris hosts, libGLESv2.so.2 forwards
directly into vendor GLES drivers (e.g. Adreno libGLESv2_adreno.so), which
dereference a NULL TLS dispatch pointer and crash with SIGSEGV whenever any
thread without a current EGL context (UI thread, FinalizerDaemon, background
teardown) invokes glDeleteTextures or other GLES entry points.

This generator emits atomic-cached bionic_gl* wrappers with an exact
eglGetCurrentContext() guard plus a sorted O(log N) lookup table for
bionic_eglGetProcAddress().
"""
from pathlib import Path
import re


REPO = Path(__file__).resolve().parents[2]
OUT_PATH = REPO / "native/compat/runtime-gles-guard.inc"

# Extra EXT/KHR/OES entry points beyond GLES 3.2 core that Android/HWUI/Skia/apps use.
EXTRA_EXTENSIONS = [
    "glBeginQueryEXT",
    "glBindVertexArrayOES",
    "glBlendBarrierKHR",
    "glBlendEquationSeparateiEXT",
    "glBlendEquationiEXT",
    "glBlendFuncSeparateiEXT",
    "glBlendFunciEXT",
    "glColorMaskiEXT",
    "glCopyImageSubDataEXT",
    "glDebugMessageControlKHR",
    "glDebugMessageInsertKHR",
    "glDeleteVertexArraysOES",
    "glDisableiEXT",
    "glDiscardFramebufferEXT",
    "glEGLImageTargetRenderbufferStorageOES",
    "glEGLImageTargetTexture2DOES",
    "glEnableiEXT",
    "glEndQueryEXT",
    "glFramebufferTexture2DMultisampleEXT",
    "glFramebufferTextureEXT",
    "glGenQueriesEXT",
    "glGenVertexArraysOES",
    "glGetQueryObjecti64vEXT",
    "glGetQueryObjectivEXT",
    "glGetSamplerParameterIivEXT",
    "glGetSamplerParameterIuivEXT",
    "glGetTexParameterIivEXT",
    "glGetTexParameterIuivEXT",
    "glInsertEventMarkerEXT",
    "glIsEnablediEXT",
    "glIsVertexArrayOES",
    "glMapBufferOES",
    "glMinSampleShadingOES",
    "glObjectLabelKHR",
    "glPatchParameteriEXT",
    "glPopDebugGroupKHR",
    "glPopGroupMarkerEXT",
    "glPrimitiveBoundingBoxEXT",
    "glProgramBinaryOES",
    "glPushDebugGroupKHR",
    "glPushGroupMarkerEXT",
    "glRenderbufferStorageMultisampleEXT",
    "glSamplerParameterIivEXT",
    "glSamplerParameterIuivEXT",
    "glTexBufferEXT",
    "glTexBufferRangeEXT",
    "glTexParameterIivEXT",
    "glTexParameterIuivEXT",
    "glTexStorage1DEXT",
    "glTexStorage2DEXT",
    "glTexStorage3DEXT",
    "glTexStorage3DMultisampleOES",
    "glUnmapBufferOES",
]

# Return value when called without a current EGL context (matches OpenGL ES 3.2 + AOSP gHooksNoContext).
NO_CONTEXT_RETURN = {
    "glGetAttribLocation": "-1",
    "glGetUniformLocation": "-1",
    "glGetFragDataLocation": "-1",
    "glGetProgramResourceLocation": "-1",
    "glGetUniformBlockIndex": "0xFFFFFFFFu",
    "glGetProgramResourceIndex": "0xFFFFFFFFu",
    "glClientWaitSync": "0x911Du",  # GL_WAIT_FAILED
}


# Hooks run inside the current-context guard, using the resolved host entry.
CALL_HOOKS = {
    "glShaderSource": "sd_shader_source(fn, a0, a1, a2, a3)",
}
PRE_CALL_HOOKS = {
    "glBindFramebuffer": (
        "    if (__builtin_expect(a1 == 0 && g_sd_rot_fbo != 0, 0)) {\n"
        "        a1 = g_sd_rot_fbo;\n"
        "    }\n"
    ),
    "glDrawBuffers": (
        "    GLenum sd_rot_bufs[8];\n"
        "    if (__builtin_expect(g_sd_rot_fbo != 0 && a0 > 0 && a1 != NULL && sd_rot_fbo_is_bound(0x8CA9), 0)) {\n"
        "        a1 = sd_rot_translate_draw_buffers(a0, a1, sd_rot_bufs, 8);\n"
        "    }\n"
    ),
    "glReadBuffer": (
        "    if (__builtin_expect(g_sd_rot_fbo != 0 && a0 == 0x0405 && sd_rot_fbo_is_bound(0x8CA8), 0)) {\n"
        "        a0 = 0x8CE0;\n"
        "    }\n"
    ),
    "glGetFramebufferAttachmentParameteriv": (
        "    if (__builtin_expect(g_sd_rot_fbo != 0 && sd_rot_fbo_is_bound(a0), 0)) {\n"
        "        a1 = sd_rot_translate_attachment(a1);\n"
        "    }\n"
    ),
    "glInvalidateFramebuffer": (
        "    GLenum sd_rot_att[8];\n"
        "    if (__builtin_expect(g_sd_rot_fbo != 0 && a1 > 0 && a2 != NULL && sd_rot_fbo_is_bound(a0), 0)) {\n"
        "        a2 = sd_rot_translate_attachments(a1, a2, sd_rot_att, 8);\n"
        "    }\n"
    ),
    "glInvalidateSubFramebuffer": (
        "    GLenum sd_rot_att[8];\n"
        "    if (__builtin_expect(g_sd_rot_fbo != 0 && a1 > 0 && a2 != NULL && sd_rot_fbo_is_bound(a0), 0)) {\n"
        "        a2 = sd_rot_translate_attachments(a1, a2, sd_rot_att, 8);\n"
        "    }\n"
    ),
    "glDiscardFramebufferEXT": (
        "    GLenum sd_rot_att[8];\n"
        "    if (__builtin_expect(g_sd_rot_fbo != 0 && a1 > 0 && a2 != NULL && sd_rot_fbo_is_bound(a0), 0)) {\n"
        "        a2 = sd_rot_translate_attachments(a1, a2, sd_rot_att, 8);\n"
        "    }\n"
    ),
}
POST_CALL_HOOKS = {
    "glProgramBinary": "    sd_filter_program_binary(a0);\n",
    "glProgramBinaryOES": "    sd_filter_program_binary(a0);\n",
    "glGetIntegerv": (
        "    if (a0 == SD_GL_NUM_EXTENSIONS && a1 && *a1 > 0) sd_filter_extension_count(a1);\n"
        "    if (__builtin_expect(g_sd_rot_fbo != 0 && a1 != NULL && (a0 == 0x8CA6 || a0 == 0x8CAA) && (GLuint)*a1 == g_sd_rot_fbo, 0)) {\n"
        "        *a1 = 0;\n"
        "    }\n"
    ),
}
RETURN_FILTER_HOOKS = {
    "glGetString": "a0 == SD_GL_EXTENSIONS ? sd_filter_extensions(ret_val) : sd_normalize_mesa_gl_string(a0, ret_val, fn)",
}


def parse_headers(headers: list[Path]) -> dict[str, tuple[str, str]]:
    protos: dict[str, tuple[str, str]] = {}
    pat = re.compile(
        r"GL_APICALL\s+([^\n;]+?)\s*GL_APIENTRY\s+(gl\w+)\s*\(([^;]*?)\)\s*;",
        re.S,
    )
    for hdr in headers:
        text = hdr.read_text(encoding="utf-8")
        for m in pat.finditer(text):
            ret = " ".join(m.group(1).split())
            name = m.group(2)
            params = " ".join(m.group(3).split())
            if name not in protos:
                protos[name] = (ret, params)
    return protos


def split_params(params: str) -> list[tuple[str, str]]:
    params = params.strip()
    if not params or params == "void":
        return []
    out: list[tuple[str, str]] = []
    for idx, raw in enumerate(params.split(",")):
        p = raw.strip()
        # Strip trailing parameter identifier if present, preserving pointers and const qualifiers.
        # Handle pointers like "const GLchar *const*string" or "const void *pixels" or "GLint x".
        # Remove optional trailing identifier token.
        m = re.match(r"^(.*?)(\b[A-Za-z_][A-Za-z0-9_]*)$", p)
        if m and m.group(1).strip() and m.group(2) not in (
            "void", "char", "short", "int", "long", "float", "double", "const",
            "GLenum", "GLuint", "GLint", "GLsizei", "GLboolean", "GLfloat",
            "GLclampf", "GLchar", "GLbyte", "GLubyte", "GLshort", "GLushort",
            "GLbitfield", "GLintptr", "GLsizeiptr", "GLint64", "GLuint64",
            "GLfixed", "GLeglImageOES", "GLsync", "GLDEBUGPROC", "GLDEBUGPROCKHR",
        ):
            ptype = m.group(1).strip()
        else:
            ptype = p
        out.append((ptype, f"a{idx}"))
    return out


def default_return(name: str, ret: str) -> str:
    if name in NO_CONTEXT_RETURN:
        return NO_CONTEXT_RETURN[name]
    if ret == "void":
        return ""
    if "*" in ret or ret == "GLsync":
        return "NULL"
    return "0"


def main() -> None:
    gl32 = Path("/usr/include/GLES3/gl32.h")
    gl2ext = Path("/usr/include/GLES2/gl2ext.h")
    core_protos = parse_headers([gl32])
    all_protos = parse_headers([gl32, gl2ext])

    target_names = sorted((set(core_protos.keys()) | set(EXTRA_EXTENSIONS)) - {"glGetError"})
    missing = [n for n in target_names if n not in all_protos]
    assert not missing, f"Missing prototypes in headers: {missing}"

    lines = [
        "/* Generated by native/compat/generate-gles-guard.py from GLES3/gl32.h + GLES2/gl2ext.h.",
        " * Guards every GLES entry point with gl_has_current_context() so calling OpenGL ES",
        " * without a current EGL context behaves as an AOSP-compatible no-op instead of",
        " * crashing in vendor libGLESv2 TLS dispatch under libhybris. */",
        "",
    ]

    for name in target_names:
        ret, raw_params = all_protos[name]
        parsed = split_params(raw_params)
        if parsed:
            decl_params = ", ".join(f"{t} {v}" for t, v in parsed)
            type_params = ", ".join(t for t, _ in parsed)
            call_args = ", ".join(v for _, v in parsed)
        else:
            decl_params = "void"
            type_params = "void"
            call_args = ""
        dret = default_return(name, ret)
        pre = PRE_CALL_HOOKS.get(name, "")
        post = POST_CALL_HOOKS.get(name, "")
        if ret == "void":
            call = CALL_HOOKS.get(name, f"fn({call_args})")
            lines.append(
                f"void bionic_{name}({decl_params}) {{\n"
                f"    if (__builtin_expect(!gl_has_current_context(), 0)) {{\n"
                f"        gl_log_no_context(\"{name}\");\n"
                f"        return;\n"
                f"    }}\n"
                f"{pre}"
                f"    typedef void (*fn_t)({type_params});\n"
                f"    static fn_t cached;\n"
                f"    fn_t fn = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);\n"
                f"    if (__builtin_expect(!fn, 0)) {{\n"
                f"        fn = (fn_t)entry(\"{name}\");\n"
                f"        if (!fn) {{ gl_error = 0x0502; return; }}\n"
                f"        __atomic_store_n(&cached, fn, __ATOMIC_RELEASE);\n"
                f"    }}\n"
                f"    {call};\n"
                f"{post}"
                f"}}"
            )
        else:
            rfilter = RETURN_FILTER_HOOKS.get(name, "")
            if name == "glGetStringi":
                ret_stmt = "    return sd_get_string_i(a0, a1, fn);\n"
            elif rfilter:
                ret_stmt = (
                    f"    {ret} ret_val = fn({call_args});\n"
                    f"    return {rfilter};\n"
                )
            else:
                ret_stmt = f"    return fn({call_args});\n"
            lines.append(
                f"{ret} bionic_{name}({decl_params}) {{\n"
                f"    if (__builtin_expect(!gl_has_current_context(), 0)) {{\n"
                f"        gl_log_no_context(\"{name}\");\n"
                f"        return {dret};\n"
                f"    }}\n"
                f"{pre}"
                f"    typedef {ret} (*fn_t)({type_params});\n"
                f"    static fn_t cached;\n"
                f"    fn_t fn = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);\n"
                f"    if (__builtin_expect(!fn, 0)) {{\n"
                f"        fn = (fn_t)entry(\"{name}\");\n"
                f"        if (!fn) {{ gl_error = 0x0502; return {dret}; }}\n"
                f"        __atomic_store_n(&cached, fn, __ATOMIC_RELEASE);\n"
                f"    }}\n"
                f"{ret_stmt}"
                f"}}"
            )

    all_override_names = sorted(target_names + ["glGetError"])
    lines.append("")
    lines.append("struct sd_gles_override { const char *name; void *fn; };")
    lines.append("static const struct sd_gles_override sd_gles_overrides[] = {")
    for name in all_override_names:
        lines.append(f"    {{\"{name}\", (void *)bionic_{name}}},")
    lines.append("};")
    lines.append(
        "static void *sd_lookup_gles_override(const char *name) {\n"
        "    size_t lo = 0, hi = sizeof(sd_gles_overrides) / sizeof(sd_gles_overrides[0]);\n"
        "    while (lo < hi) {\n"
        "        size_t mid = lo + (hi - lo) / 2;\n"
        "        int cmp = strcmp(name, sd_gles_overrides[mid].name);\n"
        "        if (cmp == 0) return sd_gles_overrides[mid].fn;\n"
        "        if (cmp < 0) hi = mid;\n"
        "        else lo = mid + 1;\n"
        "    }\n"
        "    return NULL;\n"
        "}"
    )
    lines.append("")

    OUT_PATH.write_text("\n".join(lines), encoding="utf-8")
    print(f"GENERATED {OUT_PATH} funcs={len(target_names)} overrides={len(all_override_names)}")


if __name__ == "__main__":
    main()
