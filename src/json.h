/* json.h: reads and writes ~/.config/micwatch/config.json.
 *
 * The settings window (Python) and the tray (this program) share the file,
 * so the writer produces exactly what Python's json.dumps(indent=2) does,
 * keys stay in the order they had, and numbers keep the text they were read
 * with. A document lives in one arena that goes back to the kernel when the
 * caller is done with it.
 */
#ifndef MW_JSON_H
#define MW_JSON_H

#include "rt.h"

enum { J_NULL, J_FALSE, J_TRUE, J_NUM, J_STR, J_ARR, J_OBJ };

struct jv {
    int type;
    const char *s;          /* string value (UTF-8) or the number's text */
    double num;
    struct jv *first, *next; /* children of arrays and objects, siblings */
    const char *key;         /* member name inside an object */
};

struct jdoc {
    char *mem;
    rt_size cap, used;
    int fail;
};

#define JSON_ARENA (256 * 1024)

static int jdoc_init(struct jdoc *d)
{
    d->mem = rt_map(JSON_ARENA);
    d->cap = d->mem ? JSON_ARENA : 0, d->used = 0, d->fail = !d->mem;
    return d->mem ? 0 : -1;
}
static void jdoc_free(struct jdoc *d)
{
    if (d->mem) rt_unmap(d->mem, d->cap);
    d->mem = 0;
}
static void *jalloc(struct jdoc *d, rt_size n)
{
    n = (n + 7) & ~(rt_size)7;
    if (d->fail || n > d->cap - d->used) {
        d->fail = 1;
        return 0;
    }
    void *p = d->mem + d->used;
    d->used += n;
    memset(p, 0, n);
    return p;
}
static struct jv *jnew(struct jdoc *d, int type)
{
    struct jv *v = jalloc(d, sizeof *v);
    if (v) v->type = type;
    return v;
}
static const char *jstrdup(struct jdoc *d, const char *s)
{
    rt_size n = rt_strlen(s);
    char *p = jalloc(d, n + 1);
    if (p) memcpy(p, s, n + 1);
    return p ? p : "";
}

/* ------------------------------------------------------------------ parse */
struct jp { const char *p, *end; struct jdoc *d; int depth; };

static void jws(struct jp *j)
{
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\n' || *j->p == '\r' || *j->p == '\t')) j->p++;
}
static int jhex4(const char *p, unsigned *out)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        int h = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (h < 0) return -1;
        v = v * 16 + (unsigned)h;
    }
    *out = v;
    return 0;
}
static char *jutf8(char *o, unsigned cp)
{
    if (cp < 0x80) *o++ = (char)cp;
    else if (cp < 0x800) *o++ = (char)(0xc0 | cp >> 6), *o++ = (char)(0x80 | (cp & 63));
    else if (cp < 0x10000) *o++ = (char)(0xe0 | cp >> 12), *o++ = (char)(0x80 | ((cp >> 6) & 63)), *o++ = (char)(0x80 | (cp & 63));
    else *o++ = (char)(0xf0 | cp >> 18), *o++ = (char)(0x80 | ((cp >> 12) & 63)), *o++ = (char)(0x80 | ((cp >> 6) & 63)), *o++ = (char)(0x80 | (cp & 63));
    return o;
}
static const char *jstring(struct jp *j)
{
    if (j->p >= j->end || *j->p != '"') return 0;
    const char *s = ++j->p;
    rt_size n = 0;
    while (s + n < j->end && s[n] != '"') n += s[n] == '\\' ? 2 : 1;
    if (s + n >= j->end) return 0;
    char *out = jalloc(j->d, n + 4), *o = out;
    if (!out) return 0;
    while (j->p < j->end && *j->p != '"') {
        char c = *j->p++;
        if ((unsigned char)c < 0x20) return 0;
        if (c != '\\') {
            *o++ = c;
            continue;
        }
        if (j->p >= j->end) return 0;
        c = *j->p++;
        switch (c) {
        case '"': case '\\': case '/': *o++ = c; break;
        case 'b': *o++ = '\b'; break;
        case 'f': *o++ = '\f'; break;
        case 'n': *o++ = '\n'; break;
        case 'r': *o++ = '\r'; break;
        case 't': *o++ = '\t'; break;
        case 'u': {
            unsigned cp, lo;
            if (j->end - j->p < 4 || jhex4(j->p, &cp)) return 0;
            j->p += 4;
            if (cp >= 0xd800 && cp < 0xdc00 && j->end - j->p >= 6 && j->p[0] == '\\' && j->p[1] == 'u' &&
                !jhex4(j->p + 2, &lo) && lo >= 0xdc00 && lo < 0xe000) {
                cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                j->p += 6;
            }
            if (cp == 0) cp = 0xfffd; /* no embedded nul */
            o = jutf8(o, cp);
            break;
        }
        default: return 0;
        }
    }
    if (j->p >= j->end) return 0;
    j->p++;
    *o = 0;
    return out;
}
static double jatof(const char *s)
{
    double v = 0, sign = 1, scale = 1;
    int ex = 0, esign = 1;
    if (*s == '-') sign = -1, s++;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    if (*s == '.')
        for (s++; *s >= '0' && *s <= '9'; s++) scale /= 10, v += (*s - '0') * scale;
    if (*s == 'e' || *s == 'E') {
        s++;
        if (*s == '-') esign = -1, s++;
        else if (*s == '+') s++;
        while (*s >= '0' && *s <= '9' && ex < 400) ex = ex * 10 + (*s++ - '0');
    }
    while (ex-- > 0) v = esign > 0 ? v * 10 : v / 10;
    return sign * v;
}

static struct jv *jvalue(struct jp *j);

static struct jv *jcontainer(struct jp *j, int obj)
{
    struct jv *v = jnew(j->d, obj ? J_OBJ : J_ARR), **tail;
    if (!v || ++j->depth > 64) return 0;
    tail = &v->first;
    j->p++;
    jws(j);
    if (j->p < j->end && *j->p == (obj ? '}' : ']')) {
        j->p++;
        j->depth--;
        return v;
    }
    for (;;) {
        const char *key = 0;
        jws(j);
        if (obj) {
            key = jstring(j);
            jws(j);
            if (!key || j->p >= j->end || *j->p != ':') return 0;
            j->p++;
        }
        struct jv *c = jvalue(j);
        if (!c) return 0;
        c->key = key;
        *tail = c, tail = &c->next;
        jws(j);
        if (j->p >= j->end) return 0;
        if (*j->p == ',') {
            j->p++;
            continue;
        }
        if (*j->p != (obj ? '}' : ']')) return 0;
        j->p++;
        j->depth--;
        return v;
    }
}

static struct jv *jvalue(struct jp *j)
{
    jws(j);
    if (j->p >= j->end) return 0;
    char c = *j->p;
    if (c == '{' || c == '[') return jcontainer(j, c == '{');
    if (c == '"') {
        struct jv *v = jnew(j->d, J_STR);
        if (v && !(v->s = jstring(j))) return 0;
        return v;
    }
    static const char *const lits[] = {"null", "false", "true"};
    for (int i = 0; i < 3; i++) {
        rt_size n = rt_strlen(lits[i]);
        if ((rt_size)(j->end - j->p) >= n && memcmp(j->p, lits[i], n) == 0) {
            j->p += n;
            return jnew(j->d, J_NULL + i);
        }
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        const char *s = j->p;
        while (j->p < j->end && ((*j->p >= '0' && *j->p <= '9') || *j->p == '-' || *j->p == '+' ||
                                 *j->p == '.' || *j->p == 'e' || *j->p == 'E'))
            j->p++;
        struct jv *v = jnew(j->d, J_NUM);
        char *t = jalloc(j->d, (rt_size)(j->p - s) + 1);
        if (!v || !t) return 0;
        memcpy(t, s, (rt_size)(j->p - s));
        v->s = t, v->num = jatof(t);
        return v;
    }
    return 0;
}

static struct jv *json_parse(struct jdoc *d, const char *text, rt_size n)
{
    struct jp j = {text, text + n, d, 0};
    struct jv *v = jvalue(&j);
    jws(&j);
    return v && j.p == j.end && !d->fail ? v : 0;
}

/* ------------------------------------------------------------------ access */
static struct jv *jget(const struct jv *o, const char *key)
{
    if (!o || o->type != J_OBJ) return 0;
    for (struct jv *c = o->first; c; c = c->next)
        if (rt_streq(c->key, key)) return c;
    return 0;
}
/* replaces (in place, keeping the key's position) or appends a member */
static void jset(struct jv *o, const char *key, struct jv *v)
{
    if (!o || o->type != J_OBJ || !v) return;
    v->key = key;
    struct jv **pp = &o->first;
    for (; *pp; pp = &(*pp)->next)
        if (rt_streq((*pp)->key, key)) {
            v->next = (*pp)->next;
            *pp = v;
            return;
        }
    v->next = 0;
    *pp = v;
}
static void jappend(struct jv *a, struct jv *v)
{
    if (!a || !v) return;
    struct jv **pp = &a->first;
    while (*pp) pp = &(*pp)->next;
    v->next = 0;
    *pp = v;
}
static struct jv *jstr(struct jdoc *d, const char *s)
{
    struct jv *v = jnew(d, J_STR);
    if (v) v->s = jstrdup(d, s);
    return v;
}
static struct jv *jnum_int(struct jdoc *d, long n)
{
    char b[24];
    struct rt_sb s;
    sb_init(&s, b, sizeof b);
    if (n < 0) sb_add(&s, "-"), n = -n;
    sb_num(&s, (unsigned long)n);
    struct jv *v = jnew(d, J_NUM);
    if (v) v->s = jstrdup(d, b), v->num = (double)n;
    return v;
}

/* ------------------------------------------------------------------- write */
struct jw { char *b; rt_size cap, len; int fail; };

static void jw_put(struct jw *w, const char *s, rt_size n)
{
    if (w->fail || n > w->cap - w->len) {
        w->fail = 1;
        return;
    }
    memcpy(w->b + w->len, s, n);
    w->len += n;
}
static void jw_s(struct jw *w, const char *s) { jw_put(w, s, rt_strlen(s)); }
static void jw_indent(struct jw *w, int depth)
{
    jw_put(w, "\n", 1);
    for (int i = 0; i < depth; i++) jw_put(w, "  ", 2);
}
static void jw_u(struct jw *w, unsigned cp)
{
    static const char hex[] = "0123456789abcdef";
    char e[6] = {'\\', 'u', hex[(cp >> 12) & 15], hex[(cp >> 8) & 15], hex[(cp >> 4) & 15], hex[cp & 15]};
    jw_put(w, e, 6);
}
/* Python's ensure_ascii: everything outside space..~ is escaped */
static void jw_str(struct jw *w, const char *s)
{
    jw_put(w, "\"", 1);
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned c = *p, cp;
        if (c == '"') jw_put(w, "\\\"", 2), p++;
        else if (c == '\\') jw_put(w, "\\\\", 2), p++;
        else if (c == '\n') jw_put(w, "\\n", 2), p++;
        else if (c == '\r') jw_put(w, "\\r", 2), p++;
        else if (c == '\t') jw_put(w, "\\t", 2), p++;
        else if (c == '\b') jw_put(w, "\\b", 2), p++;
        else if (c == '\f') jw_put(w, "\\f", 2), p++;
        else if (c >= 0x20 && c < 0x7f) jw_put(w, (const char *)p, 1), p++;
        else {
            int extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
            cp = extra == 3 ? c & 7 : extra == 2 ? c & 15 : extra == 1 ? c & 31 : c;
            p++;
            for (int i = 0; i < extra && (*p & 0xc0) == 0x80; i++) cp = cp << 6 | (*p++ & 63);
            if (cp >= 0x10000) {
                cp -= 0x10000;
                jw_u(w, 0xd800 + (cp >> 10));
                jw_u(w, 0xdc00 + (cp & 0x3ff));
            } else {
                jw_u(w, cp);
            }
        }
    }
    jw_put(w, "\"", 1);
}
static void jw_value(struct jw *w, const struct jv *v, int depth)
{
    switch (v->type) {
    case J_NULL: jw_s(w, "null"); break;
    case J_FALSE: jw_s(w, "false"); break;
    case J_TRUE: jw_s(w, "true"); break;
    case J_NUM: jw_s(w, v->s); break;
    case J_STR: jw_str(w, v->s); break;
    default: {
        int obj = v->type == J_OBJ;
        if (!v->first) {
            jw_s(w, obj ? "{}" : "[]");
            break;
        }
        jw_s(w, obj ? "{" : "[");
        for (const struct jv *c = v->first; c; c = c->next) {
            jw_indent(w, depth + 1);
            if (obj) jw_str(w, c->key ? c->key : ""), jw_s(w, ": ");
            jw_value(w, c, depth + 1);
            if (c->next) jw_s(w, ",");
        }
        jw_indent(w, depth);
        jw_s(w, obj ? "}" : "]");
    }
    }
}

#endif
