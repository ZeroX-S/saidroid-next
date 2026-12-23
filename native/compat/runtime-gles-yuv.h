/* GLSL preprocessor directives that observe the hidden extension. Keep the
 * driver's preprocessor in charge of macro expansion and branch selection. */
static const char sd_yuv_sampler[] = "__samplerExternal2DY2YEXT";
static const char sd_yuv_error[] = "#error GL_EXT_YUV_target is not supported";

static int sd_yuv_names(const char *s, size_t n) {
    return memmem(s, n, sd_yuv_target, sizeof(sd_yuv_target) - 1) ||
           memmem(s, n, sd_yuv_sampler, sizeof(sd_yuv_sampler) - 1);
}

static size_t sd_glsl_length(const char *s, const GLint *length, GLsizei i) {
    return length && length[i] >= 0 ? (size_t)length[i] : strlen(s);
}

/* No allocation for unrelated shaders. For fragments or line continuations,
 * search overlapping windows, retaining even one-byte fragments. Ignoring
 * backslashes and newlines here is conservative. The lexer checks the syntax. */
static int sd_glsl_candidate(GLsizei count, const GLchar *const *strings,
                             const GLint *length, size_t *total) {
    char window[512];
    const size_t overlap = sizeof(sd_yuv_sampler) - 2;
    size_t used = 0;
    int found = 0;
    *total = 0;
    for (GLsizei i = 0; i < count; ++i) {
        const char *s = strings[i];
        if (!s) return 0;
        size_t n = sd_glsl_length(s, length, i);
        if (n > SIZE_MAX - *total) return -1;
        *total += n;
        if (found) continue;
        if (count == 1 && !memchr(s, '\\', n)) return sd_yuv_names(s, n);
        for (size_t j = 0; j < n; ++j) {
            if (s[j] == '\\' || s[j] == '\n' || s[j] == '\r') continue;
            window[used++] = s[j];
            if (used == sizeof(window)) {
                found = sd_yuv_names(window, used);
                if (found) break;
                memmove(window, window + used - overlap, overlap);
                used = overlap;
            }
        }
    }
    return found || sd_yuv_names(window, used);
}

static int sd_glsl_eol(char c) {
    return c == '\r' || c == '\n';
}

static char *sd_glsl_splice(char *p, const char *end) {
    while (end - p >= 2 && *p == '\\' && sd_glsl_eol(p[1])) {
        p += 2;
        if (p < end && p[-1] == '\r' && *p == '\n') ++p;
    }
    return p;
}

static int sd_glsl_ident(char c) {
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9');
}

/* Keep one extra character so a longer identifier never matches a prefix. */
struct sd_glsl_token {
    char *begin, *end;
    char text[sizeof(sd_yuv_target) + 1];
};

/* Consume a preprocessing token or stop immediately before the logical EOL.
 * Splicing precedes comment recognition, including within comment delimiters. */
static struct sd_glsl_token sd_glsl_next(char **cursor, char *end) {
    char *p = *cursor;
    for (;;) {
        p = sd_glsl_splice(p, end);
        if (p == end || sd_glsl_eol(*p)) {
            *cursor = p;
            return (struct sd_glsl_token){ .begin = p, .end = p };
        }
        if (*p == ' ' || *p == '\t' || *p == '\v' || *p == '\f') {
            ++p;
            continue;
        }
        if (*p != '/') break;
        char *q = sd_glsl_splice(p + 1, end);
        if (q == end || (*q != '/' && *q != '*')) break;
        int block = *q == '*';
        p = q + 1;
        while ((p = sd_glsl_splice(p, end)) < end) {
            if (!block && sd_glsl_eol(*p)) break;
            if (block && *p == '*') {
                q = sd_glsl_splice(p + 1, end);
                if (q < end && *q == '/') { p = q + 1; break; }
            }
            ++p;
        }
    }
    struct sd_glsl_token tok = { .begin = p };
    size_t n = 0;
    int ident = sd_glsl_ident(*p);
    do {
        if (n < sizeof(tok.text) - 1) tok.text[n++] = *p;
        tok.end = ++p;
        p = sd_glsl_splice(p, end);
    } while (ident && p < end && sd_glsl_ident(*p));
    *cursor = p;
    return tok;
}

static void sd_glsl_put(struct sd_glsl_token tok, const char *value) {
    for (char *p = tok.begin; p < tok.end; p = sd_glsl_splice(p + 1, tok.end))
        *p = *value ? *value++ : ' ';
}

static int sd_glsl_condition(char **cursor, char *end) {
    int changed = 0;
    for (;;) {
        struct sd_glsl_token word = sd_glsl_next(cursor, end);
        if (word.begin == word.end) return changed;
        if (!strcmp(word.text, sd_yuv_target)) {
            sd_glsl_put(word, "0");
            changed = 1;
        } else if (!strcmp(word.text, "defined")) {
            char *p = *cursor;
            struct sd_glsl_token arg = sd_glsl_next(&p, end);
            int parens = !strcmp(arg.text, "(");
            struct sd_glsl_token name = parens ? sd_glsl_next(&p, end) : arg;
            if (strcmp(name.text, sd_yuv_target)) continue;
            if (parens) {
                struct sd_glsl_token close = sd_glsl_next(&p, end);
                if (strcmp(close.text, ")")) continue;
                sd_glsl_put(arg, "");
                sd_glsl_put(close, "");
            }
            sd_glsl_put(word, "0");
            sd_glsl_put(name, "");
            *cursor = p;
            changed = 1;
        }
    }
}

struct sd_glsl_edit {
    const char *version;
    GLint version_len, length;
    int reject, changed;
    char *conditional;
};

/* Edit only directive tokens, leaving comments and physical line numbers in
 * place. An unconditional require can use a minimal shader. Within a conditional
 * the compiler must still decide whether to execute the #error. */
static void sd_glsl_filter(char *src, size_t size, struct sd_glsl_edit *edit) {
    char *p = src, *end = src + size, *from = src, *dst = NULL;
    edit->length = (GLint)size;
    size_t depth = 0;
    while (p < end) {
        struct sd_glsl_token hash = sd_glsl_next(&p, end);
        if (!strcmp(hash.text, "#")) {
            struct sd_glsl_token op = sd_glsl_next(&p, end);
            if (!strcmp(op.text, "version") && !edit->version) {
                edit->version = hash.begin;
                while (edit->version > src && (edit->version[-1] == ' ' || edit->version[-1] == '\t'))
                    --edit->version;
                while (p < end && !sd_glsl_eol(*p)) sd_glsl_next(&p, end);
                edit->version_len = p - edit->version;
            } else if (!strcmp(op.text, "extension")) {
                struct sd_glsl_token name = sd_glsl_next(&p, end);
                struct sd_glsl_token colon = sd_glsl_next(&p, end);
                struct sd_glsl_token behavior = sd_glsl_next(&p, end);
                int require = !strcmp(behavior.text, "require");
                if (!strcmp(name.text, sd_yuv_target) && !strcmp(colon.text, ":") &&
                    (require || !strcmp(behavior.text, "enable") ||
                     !strcmp(behavior.text, "warn") || !strcmp(behavior.text, "disable"))) {
                    if (require && !depth) {
                        edit->reject = 1;
                        return;
                    }
                    if (require) {
                        /* Each insertion costs less than twice the minimum
                         * directive length. The input size is bounded by GLint. */
                        if (!dst) {
                            dst = edit->conditional = malloc(3 * size);
                            if (!dst) { edit->changed = -1; return; }
                        }
                        memcpy(dst, from, hash.begin - from);
                        dst += hash.begin - from;
                        memcpy(dst, sd_yuv_error, sizeof(sd_yuv_error) - 1);
                        dst += sizeof(sd_yuv_error) - 1;
                        from = hash.begin;
                    }
                    sd_glsl_put(hash, "");
                    sd_glsl_put(op, "");
                    sd_glsl_put(name, "");
                    sd_glsl_put(colon, "");
                    sd_glsl_put(behavior, "");
                    edit->changed = 1;
                }
            } else if (!strcmp(op.text, "ifdef") || !strcmp(op.text, "ifndef")) {
                ++depth;
                struct sd_glsl_token name = sd_glsl_next(&p, end);
                if (!strcmp(name.text, sd_yuv_target)) {
                    sd_glsl_put(op, "if");
                    sd_glsl_put(name, !strcmp(op.text, "ifdef") ? "0" : "1");
                    edit->changed = 1;
                }
            } else if (!strcmp(op.text, "if") || !strcmp(op.text, "elif")) {
                if (!strcmp(op.text, "if")) ++depth;
                edit->changed |= sd_glsl_condition(&p, end);
            } else if (!strcmp(op.text, "endif") && depth) {
                --depth;
            }
        }
        /* Process comments even on non-directive lines. */
        while (p < end && !sd_glsl_eol(*p)) sd_glsl_next(&p, end);
        if (p < end) ++p;
    }
    if (dst) {
        size_t total = (dst - edit->conditional) + (end - from);
        if (total > INT_MAX) { edit->changed = -1; return; }
        memcpy(dst, from, end - from);
        edit->length = (GLint)total;
    }
}
