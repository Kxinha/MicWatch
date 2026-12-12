/* pulse.h: a small client for the PulseAudio native protocol, the one
 * pipewire-pulse serves on $XDG_RUNTIME_DIR/pulse/native.
 *
 * Protocol version 23 without shared memory. Every packet is a 20 byte
 * descriptor (length, channel, offset high, offset low, flags, all big
 * endian) and a payload. Control packets travel on channel 0xffffffff and
 * carry a tagstruct; the record stream's audio arrives as plain memblock
 * packets on the stream's own channel. Field order follows
 * src/modules/module-protocol-pulse/pulse-server.c of PipeWire 1.6.
 *
 * One connection does everything MicWatch needs: the subscription that says
 * when something changed, the lists of sources and recording streams, the
 * mutes, the small record stream of the level meter, and the shortcut sounds,
 * which live in the server's sample cache so playing one is a single command.
 */
#ifndef MW_PULSE_H
#define MW_PULSE_H

#include "rt.h"

/* 23 rather than 22: only from 23 on does the server say when it killed a
 * record stream (its device went away); the lists read the same */
#define PA_VERSION 23
#define PA_INVALID 0xffffffffu
#define PA_CMD_ERROR 0
#define PA_CMD_REPLY 2
#define PA_CMD_CREATE_RECORD_STREAM 5
#define PA_CMD_DELETE_RECORD_STREAM 6
#define PA_CMD_AUTH 8
#define PA_CMD_SET_CLIENT_NAME 9
#define PA_CMD_CREATE_UPLOAD_STREAM 15
#define PA_CMD_FINISH_UPLOAD_STREAM 17
#define PA_CMD_PLAY_SAMPLE 18
#define PA_CMD_GET_SERVER_INFO 20
#define PA_CMD_GET_SOURCE_INFO_LIST 24
#define PA_CMD_GET_SOURCE_OUTPUT_INFO_LIST 32
#define PA_CMD_SUBSCRIBE 35
#define PA_CMD_SET_SOURCE_MUTE 40
#define PA_CMD_RECORD_STREAM_KILLED 65
#define PA_CMD_SUBSCRIBE_EVENT 66
#define PA_CMD_SET_SOURCE_OUTPUT_MUTE 99

#define PA_SUB_SOURCE 1
#define PA_SUB_SOURCE_OUTPUT 3
#define PA_SUB_SERVER 7
#define PA_SUB_MASK ((1u << PA_SUB_SOURCE) | (1u << PA_SUB_SOURCE_OUTPUT) | (1u << PA_SUB_SERVER))

#define PA_IN_STATIC 65536
#define PA_IN_MAX (8u << 20)
#define PA_OUT_BUF 16384

/* ------------------------------------------------------------ tagstruct */
struct pa_w { unsigned char *b; unsigned cap, len; int err; };

static void pw_put(struct pa_w *w, const void *p, unsigned n)
{
    if (w->err || n > w->cap - w->len) {
        w->err = 1;
        return;
    }
    memcpy(w->b + w->len, p, n);
    w->len += n;
}
static void pw_byte(struct pa_w *w, unsigned v)
{
    unsigned char c = (unsigned char)v;
    pw_put(w, &c, 1);
}
static void pa_be32(unsigned char *c, unsigned v)
{
    c[0] = (unsigned char)(v >> 24), c[1] = (unsigned char)(v >> 16);
    c[2] = (unsigned char)(v >> 8), c[3] = (unsigned char)v;
}
static unsigned pa_get32(const unsigned char *p)
{
    return (unsigned)p[0] << 24 | (unsigned)p[1] << 16 | (unsigned)p[2] << 8 | p[3];
}
static void pw_be32(struct pa_w *w, unsigned v)
{
    unsigned char c[4];
    pa_be32(c, v);
    pw_put(w, c, 4);
}
static void pt_u32(struct pa_w *w, unsigned v) { pw_byte(w, 'L'), pw_be32(w, v); }
static void pt_u8(struct pa_w *w, unsigned v) { pw_byte(w, 'B'), pw_byte(w, v); }
static void pt_bool(struct pa_w *w, int v) { pw_byte(w, v ? '1' : '0'); }
static void pt_str(struct pa_w *w, const char *s)
{
    if (!s) {
        pw_byte(w, 'N');
        return;
    }
    pw_byte(w, 't');
    pw_put(w, s, (unsigned)rt_strlen(s) + 1);
}
static void pt_arb(struct pa_w *w, const void *p, unsigned n)
{
    pw_byte(w, 'x');
    pw_be32(w, n);
    pw_put(w, p, n);
}
static void pt_prop(struct pa_w *w, const char *k, const char *v)
{
    unsigned n = (unsigned)rt_strlen(v) + 1;
    pt_str(w, k);
    pt_u32(w, n);
    pt_arb(w, v, n);
}

struct pa_r { const unsigned char *b; unsigned len, pos; int err; };

static unsigned pr_raw32(struct pa_r *r)
{
    if (r->err || r->len - r->pos < 4) {
        r->err = 1;
        return 0;
    }
    unsigned v = pa_get32(r->b + r->pos);
    r->pos += 4;
    return v;
}
static unsigned pr_byte(struct pa_r *r)
{
    if (r->err || r->pos >= r->len) {
        r->err = 1;
        return 0;
    }
    return r->b[r->pos++];
}
static int pr_expect(struct pa_r *r, unsigned tag)
{
    if (pr_byte(r) != tag) r->err = 1;
    return !r->err;
}
static void pr_skip(struct pa_r *r, unsigned n)
{
    if (r->err || r->len - r->pos < n) r->err = 1;
    else r->pos += n;
}
static unsigned pr_u32(struct pa_r *r) { return pr_expect(r, 'L') ? pr_raw32(r) : 0; }
static unsigned pr_u8(struct pa_r *r) { return pr_expect(r, 'B') ? pr_byte(r) : 0; }
static int pr_bool(struct pa_r *r)
{
    unsigned t = pr_byte(r);
    if (t == '1') return 1;
    if (t != '0') r->err = 1;
    return 0;
}
/* a string, or 0 for a null one (or on error) */
static const char *pr_str(struct pa_r *r)
{
    unsigned t = pr_byte(r);
    if (r->err || t == 'N') return 0;
    if (t != 't') {
        r->err = 1;
        return 0;
    }
    const char *s = (const char *)r->b + r->pos;
    unsigned n = 0, left = r->len - r->pos;
    while (n < left && s[n]) n++;
    if (n >= left) {
        r->err = 1;
        return 0;
    }
    r->pos += n + 1;
    return s;
}
static void pr_usec(struct pa_r *r) { if (pr_expect(r, 'U')) pr_skip(r, 8); }
static void pr_ss(struct pa_r *r) { if (pr_expect(r, 'a')) pr_skip(r, 6); }
static void pr_map(struct pa_r *r) { if (pr_expect(r, 'm')) pr_skip(r, pr_byte(r)); }
static void pr_cvol(struct pa_r *r) { if (pr_expect(r, 'v')) pr_skip(r, 4 * pr_byte(r)); }
static void pr_vol(struct pa_r *r) { if (pr_expect(r, 'V')) pr_skip(r, 4); }

typedef void (*pa_prop_fn)(void *ctx, const char *key, const char *val);
/* a proplist; values that are not plain text are skipped */
static void pr_props(struct pa_r *r, pa_prop_fn fn, void *ctx)
{
    if (!pr_expect(r, 'P')) return;
    for (int i = 0; i < 4096 && !r->err; i++) {
        unsigned t = pr_byte(r);
        if (t == 'N') return;
        r->pos--;
        const char *k = pr_str(r);
        unsigned n = pr_u32(r);
        if (!pr_expect(r, 'x')) return;
        unsigned m = pr_raw32(r);
        if (r->err || !k || m != n || r->len - r->pos < n) {
            r->err = 1;
            return;
        }
        const char *v = (const char *)r->b + r->pos;
        r->pos += n;
        if (fn && n && v[n - 1] == 0 && rt_strlen(v) == n - 1) fn(ctx, k, v);
    }
    r->err = 1;
}
static void pr_format(struct pa_r *r)
{
    if (!pr_expect(r, 'f')) return;
    pr_u8(r);
    pr_props(r, 0, 0);
}

/* ------------------------------------------------------------ the model */
#define PA_MAX_SRC 48
#define PA_MAX_OUT 64
#define PA_NAME 160

struct pa_src {
    unsigned index;
    char name[PA_NAME], desc[PA_NAME];
    int real, virt, muted;
};
struct pa_out {
    unsigned index, client, source;
    char app[PA_NAME], node[PA_NAME], binary[PA_NAME];
    int corked, muted;
};

/* bounded copy that never ends inside a UTF-8 sequence */
static void pa_copy(char *dst, const char *src, unsigned cap)
{
    unsigned i = 0;
    if (!src) src = "";
    while (src[i] && i + 1 < cap) dst[i] = src[i], i++;
    if (src[i])
        while (i > 0 && ((unsigned char)src[i] & 0xc0) == 0x80) i--;
    dst[i] = 0;
}

struct pa_src_ctx { const char *cls; };
static void pa_src_prop(void *ctx, const char *k, const char *v)
{
    if (rt_streq(k, "media.class")) ((struct pa_src_ctx *)ctx)->cls = v;
}

/* GET_SOURCE_INFO_LIST reply, version 23; returns how many were read or -1 */
static int pa_parse_sources(struct pa_r *r, struct pa_src *out, int max)
{
    int n = 0;
    while (!r->err && r->pos < r->len) {
        struct pa_src s;
        struct pa_src_ctx cx = {0};
        s.index = pr_u32(r);
        const char *name = pr_str(r), *desc = pr_str(r);
        pr_ss(r), pr_map(r), pr_u32(r), pr_cvol(r);
        s.muted = pr_bool(r);
        unsigned monitor_of = pr_u32(r);
        pr_str(r), pr_usec(r), pr_str(r), pr_u32(r);
        pr_props(r, pa_src_prop, &cx);
        pr_usec(r), pr_vol(r), pr_u32(r), pr_u32(r), pr_u32(r);
        unsigned ports = pr_u32(r);
        for (unsigned i = 0; i < ports && !r->err; i++) pr_str(r), pr_str(r), pr_u32(r);
        pr_str(r);
        unsigned formats = pr_u8(r);
        for (unsigned i = 0; i < formats && !r->err; i++) pr_format(r);
        if (r->err) return -1;
        pa_copy(s.name, name, PA_NAME);
        pa_copy(s.desc, desc && *desc ? desc : name, PA_NAME);
        s.real = cx.cls && rt_streq(cx.cls, "Audio/Source") && monitor_of == PA_INVALID;
        s.virt = cx.cls && rt_streq(cx.cls, "Audio/Source/Virtual");
        if (n < max) out[n++] = s;
    }
    return r->err ? -1 : n;
}

struct pa_out_ctx { const char *app, *node, *binary; };
static void pa_out_prop(void *ctx, const char *k, const char *v)
{
    struct pa_out_ctx *c = ctx;
    if (rt_streq(k, "application.name")) c->app = v;
    else if (rt_streq(k, "node.name")) c->node = v;
    else if (rt_streq(k, "application.process.binary")) c->binary = v;
}

/* GET_SOURCE_OUTPUT_INFO_LIST reply, version 23 */
static int pa_parse_outputs(struct pa_r *r, struct pa_out *out, int max)
{
    int n = 0;
    while (!r->err && r->pos < r->len) {
        struct pa_out o;
        struct pa_out_ctx cx = {0, 0, 0};
        o.index = pr_u32(r);
        pr_str(r), pr_u32(r);
        o.client = pr_u32(r);
        o.source = pr_u32(r);
        pr_ss(r), pr_map(r), pr_usec(r), pr_usec(r), pr_str(r), pr_str(r);
        pr_props(r, pa_out_prop, &cx);
        o.corked = pr_bool(r);
        pr_cvol(r);
        o.muted = pr_bool(r);
        pr_bool(r), pr_bool(r), pr_format(r);
        if (r->err) return -1;
        /* like `app = application.name or node.name or binary or "Unknown"` */
        const char *app = cx.app && *cx.app ? cx.app : cx.node && *cx.node ? cx.node
                        : cx.binary && *cx.binary ? cx.binary : "Unknown";
        pa_copy(o.app, app, PA_NAME);
        pa_copy(o.node, cx.node, PA_NAME);
        pa_copy(o.binary, cx.binary, PA_NAME);
        if (n < max) out[n++] = o;
    }
    return r->err ? -1 : n;
}

/* GET_SERVER_INFO reply: only the default source matters */
static int pa_parse_server(struct pa_r *r, char *def_source, unsigned cap)
{
    pr_str(r), pr_str(r), pr_str(r), pr_str(r), pr_ss(r), pr_str(r);
    const char *src = pr_str(r);
    if (r->err) return -1;
    pa_copy(def_source, src, cap);
    return 0;
}

/* ------------------------------------------------------- the connection */
enum { PA_DOWN, PA_AUTHING, PA_NAMING, PA_SUBSCRIBING, PA_READY };

/* what a reply is for */
enum { PQ_AUTH = 1, PQ_NAME, PQ_SUB, PQ_SERVER, PQ_SOURCES, PQ_OUTPUTS, PQ_RECORD, PQ_UPLOAD };

struct pa_conn;
struct pa_handlers {
    /* a reply to one of the requests below; r is 0 when the server said no */
    void (*reply)(struct pa_conn *, unsigned what, unsigned arg, struct pa_r *r);
    void (*event)(struct pa_conn *, unsigned facility, unsigned type, unsigned index);
    void (*killed)(struct pa_conn *, unsigned channel);
    void (*audio)(struct pa_conn *, unsigned channel, const unsigned char *p, unsigned n);
    void (*ready)(struct pa_conn *);
};

struct pa_pending { unsigned tag, what, arg; };

struct pa_conn {
    int fd, state;
    unsigned next_tag, own_client;
    unsigned char *in;        /* pa_in_static, or a mapping for a huge packet */
    unsigned incap, inlen;
    unsigned char out[PA_OUT_BUF];
    unsigned olen;
    struct pa_pending pend[32];
    unsigned npend;
};

static unsigned char pa_in_static[PA_IN_STATIC];
static unsigned char pa_cmd[4096];

static void pa_close(struct pa_conn *c)
{
    if (c->fd >= 0) rt_close(c->fd);
    if (c->in && c->in != pa_in_static) rt_unmap(c->in, c->incap);
    c->fd = -1, c->state = PA_DOWN, c->in = pa_in_static, c->incap = PA_IN_STATIC;
    c->inlen = c->olen = c->npend = 0;
}

static int pa_queue(struct pa_conn *c, const unsigned char *p, unsigned n)
{
    if (!c->olen)
        while (n) {
            rt_ssize k = rt_send_nb(c->fd, p, n);
            if (k == -RT_EINTR) continue;
            if (k == -RT_EAGAIN) break;
            if (k <= 0) return -1;
            p += k, n -= (unsigned)k;
        }
    if (!n) return 0;
    if (n > PA_OUT_BUF - c->olen) return -1;
    memcpy(c->out + c->olen, p, n);
    c->olen += n;
    return 0;
}

/* writes what is queued, once poll says the socket takes more */
static int pa_flush(struct pa_conn *c)
{
    unsigned off = 0;
    while (off < c->olen) {
        rt_ssize k = rt_send_nb(c->fd, c->out + off, c->olen - off);
        if (k == -RT_EINTR) continue;
        if (k == -RT_EAGAIN) break;
        if (k <= 0) return -1;
        off += (unsigned)k;
    }
    memmove(c->out, c->out + off, c->olen - off);
    c->olen -= off;
    return 0;
}

static struct pa_w pa_begin(struct pa_conn *c, unsigned cmd, unsigned *tag)
{
    struct pa_w w = {pa_cmd + 20, sizeof pa_cmd - 20, 0, 0};
    *tag = c->next_tag++;
    if (c->next_tag == PA_INVALID) c->next_tag = 0;
    pt_u32(&w, cmd);
    pt_u32(&w, *tag);
    return w;
}
/* sends the command; what != 0 remembers the tag to route the reply */
static int pa_end(struct pa_conn *c, struct pa_w *w, unsigned tag, unsigned what, unsigned arg)
{
    if (c->fd < 0 || w->err) return -1;
    pa_be32(pa_cmd, w->len);
    pa_be32(pa_cmd + 4, PA_INVALID);
    memset(pa_cmd + 8, 0, 12);
    if (what) {
        if (c->npend == sizeof c->pend / sizeof c->pend[0]) {
            memmove(c->pend, c->pend + 1, sizeof c->pend - sizeof c->pend[0]);
            c->npend--;
        }
        c->pend[c->npend++] = (struct pa_pending){tag, what, arg};
    }
    return pa_queue(c, pa_cmd, 20 + w->len);
}

static int pa_simple(struct pa_conn *c, unsigned cmd, unsigned what)
{
    unsigned tag;
    struct pa_w w = pa_begin(c, cmd, &tag);
    return pa_end(c, &w, tag, what, 0);
}
static int pa_get_server(struct pa_conn *c) { return pa_simple(c, PA_CMD_GET_SERVER_INFO, PQ_SERVER); }
static int pa_list_sources(struct pa_conn *c) { return pa_simple(c, PA_CMD_GET_SOURCE_INFO_LIST, PQ_SOURCES); }
static int pa_list_outputs(struct pa_conn *c) { return pa_simple(c, PA_CMD_GET_SOURCE_OUTPUT_INFO_LIST, PQ_OUTPUTS); }

static int pa_set_source_mute(struct pa_conn *c, const char *name, int mute)
{
    unsigned tag;
    struct pa_w w = pa_begin(c, PA_CMD_SET_SOURCE_MUTE, &tag);
    pt_u32(&w, PA_INVALID);
    pt_str(&w, name);
    pt_bool(&w, mute);
    return pa_end(c, &w, tag, 0, 0);
}
static int pa_set_output_mute(struct pa_conn *c, unsigned index, int mute)
{
    unsigned tag;
    struct pa_w w = pa_begin(c, PA_CMD_SET_SOURCE_OUTPUT_MUTE, &tag);
    pt_u32(&w, index);
    pt_bool(&w, mute);
    return pa_end(c, &w, tag, 0, 0);
}

/* the level meter: s16 mono, `rate` Hz, `frag` bytes per packet; source 0 = default */
static int pa_record(struct pa_conn *c, const char *source, unsigned rate, unsigned frag, unsigned arg)
{
    unsigned tag;
    struct pa_w w = pa_begin(c, PA_CMD_CREATE_RECORD_STREAM, &tag);
    pw_byte(&w, 'a'), pw_byte(&w, 3 /* S16LE */), pw_byte(&w, 1), pw_be32(&w, rate);
    pw_byte(&w, 'm'), pw_byte(&w, 1), pw_byte(&w, 0 /* mono */);
    pt_u32(&w, PA_INVALID);
    pt_str(&w, source && *source ? source : 0);
    pt_u32(&w, frag * 4); /* maxlength */
    pt_bool(&w, 0);       /* corked */
    pt_u32(&w, frag);     /* fragsize */
    for (int i = 0; i < 7; i++) pt_bool(&w, 0); /* no_remap .. variable_rate */
    pt_bool(&w, 0), pt_bool(&w, 0);             /* peak_detect, adjust_latency */
    pw_byte(&w, 'P');
    pt_prop(&w, "media.name", "MicWatch level meter");
    pt_prop(&w, "application.name", "MicWatch Meter");
    pt_prop(&w, "node.name", "MicWatch Meter");
    pt_prop(&w, "node.description", "MicWatch level meter");
    pt_str(&w, 0);
    pt_u32(&w, PA_INVALID);       /* direct_on_input */
    pt_bool(&w, 0);               /* early_requests */
    pt_bool(&w, 0), pt_bool(&w, 0); /* dont_inhibit_auto_suspend, fail_on_suspend */
    pt_u8(&w, 0);                 /* no extra formats */
    pw_byte(&w, 'v'), pw_byte(&w, 1), pw_be32(&w, 0x10000);
    for (int i = 0; i < 5; i++) pt_bool(&w, 0); /* muted .. passthrough */
    return pa_end(c, &w, tag, PQ_RECORD, arg);
}
static int pa_record_delete(struct pa_conn *c, unsigned channel)
{
    unsigned tag;
    struct pa_w w = pa_begin(c, PA_CMD_DELETE_RECORD_STREAM, &tag);
    pt_u32(&w, channel);
    return pa_end(c, &w, tag, 0, 0);
}
/* channel and source output index of a new record stream */
static int pa_parse_record(struct pa_r *r, unsigned *channel, unsigned *index)
{
    *channel = pr_u32(r);
    *index = pr_u32(r);
    return r->err ? -1 : 0;
}

/* ------------------------------------------------------ the sample cache */
/* a sound for the cache, s16le mono: the reply carries the channel the bytes
 * go to, then pa_upload_send and pa_upload_finish store it under `name` */
static int pa_upload_begin(struct pa_conn *c, const char *name, unsigned rate, unsigned bytes, unsigned arg)
{
    unsigned tag;
    struct pa_w w = pa_begin(c, PA_CMD_CREATE_UPLOAD_STREAM, &tag);
    pt_str(&w, name);
    pw_byte(&w, 'a'), pw_byte(&w, 3 /* S16LE */), pw_byte(&w, 1), pw_be32(&w, rate);
    pw_byte(&w, 'm'), pw_byte(&w, 1), pw_byte(&w, 0 /* mono */);
    pt_u32(&w, bytes);
    pw_byte(&w, 'P');
    pt_prop(&w, "media.name", name); /* pipewire-pulse names the sample after these */
    pt_prop(&w, "event.id", name);
    pt_prop(&w, "application.name", "MicWatch");
    pt_prop(&w, "application.icon_name", "audio-input-microphone");
    pt_str(&w, 0);
    return pa_end(c, &w, tag, PQ_UPLOAD, arg);
}
/* the bytes, as memblock packets on the upload channel */
static int pa_upload_send(struct pa_conn *c, unsigned channel, const unsigned char *p, unsigned n)
{
    unsigned char d[20];
    while (n) {
        unsigned k = n > 4096 ? 4096 : n;
        pa_be32(d, k);
        pa_be32(d + 4, channel);
        memset(d + 8, 0, 12);
        if (c->fd < 0 || pa_queue(c, d, 20) < 0 || pa_queue(c, p, k) < 0) return -1;
        p += k, n -= k;
    }
    return 0;
}
static int pa_upload_finish(struct pa_conn *c, unsigned channel)
{
    unsigned tag;
    struct pa_w w = pa_begin(c, PA_CMD_FINISH_UPLOAD_STREAM, &tag);
    pt_u32(&w, channel);
    return pa_end(c, &w, tag, 0, 0);
}
/* plays a cached sound on the default output; volume 0x10000 = as stored */
static int pa_play_sample(struct pa_conn *c, const char *name, unsigned volume)
{
    unsigned tag;
    struct pa_w w = pa_begin(c, PA_CMD_PLAY_SAMPLE, &tag);
    pt_u32(&w, PA_INVALID);
    pt_str(&w, 0);
    pt_u32(&w, volume);
    pt_str(&w, name);
    pw_byte(&w, 'P');
    pt_prop(&w, "media.name", "MicWatch shortcut sound");
    pt_prop(&w, "application.name", "MicWatch");
    pt_prop(&w, "application.icon_name", "audio-input-microphone");
    pt_str(&w, 0);
    return pa_end(c, &w, tag, 0, 0);
}

static void pa_socket_path(char *out, unsigned cap)
{
    struct rt_sb s;
    const char *ps = rt_getenv("PULSE_SERVER");
    sb_init(&s, out, cap);
    if (ps && rt_startswith(ps, "unix:")) {
        sb_add(&s, ps + 5);
    } else if (ps && *ps == '/') {
        sb_add(&s, ps);
    } else {
        const char *rd = rt_getenv("XDG_RUNTIME_DIR");
        sb_add(&s, rd ? rd : "/run/user/"), sb_add(&s, "/pulse/native");
    }
}

/* starts connecting; the rest of the handshake runs from pa_read */
static int pa_open(struct pa_conn *c)
{
    char path[256];
    struct rt_sockaddr_un sa;
    pa_close(c);
    pa_socket_path(path, sizeof path);
    rt_size n = rt_strlen(path);
    if (n >= sizeof sa.sun_path) return -1;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = RT_AF_UNIX;
    memcpy(sa.sun_path, path, n);
    int fd = rt_socket_unix();
    if (fd < 0) return -1;
    if (rt_connect(fd, &sa, (int)(2 + n + 1)) < 0) {
        rt_close(fd);
        return -1;
    }
    c->fd = fd, c->next_tag = 0;
    /* pipewire-pulse checks only the cookie's length; a real PulseAudio
     * server wants the user's cookie, so send it when there is one */
    unsigned char cookie[256];
    memset(cookie, 0, sizeof cookie);
    char cp[300];
    struct rt_sb s;
    const char *home = rt_getenv("HOME"), *xc = rt_getenv("XDG_CONFIG_HOME");
    sb_init(&s, cp, sizeof cp);
    if (xc && *xc == '/') sb_add(&s, xc), sb_add(&s, "/pulse/cookie");
    else sb_add(&s, home ? home : ""), sb_add(&s, "/.config/pulse/cookie");
    int cf = rt_open(cp, RT_O_RDONLY | RT_O_CLOEXEC, 0);
    if (cf >= 0) {
        rt_read(cf, cookie, sizeof cookie);
        rt_close(cf);
    }
    unsigned tag;
    struct pa_w w = pa_begin(c, PA_CMD_AUTH, &tag);
    pt_u32(&w, PA_VERSION);
    pt_arb(&w, cookie, sizeof cookie);
    c->state = PA_AUTHING;
    if (pa_end(c, &w, tag, PQ_AUTH, 0) < 0) {
        pa_close(c);
        return -1;
    }
    return 0;
}

static int pa_take_pending(struct pa_conn *c, unsigned tag, struct pa_pending *out)
{
    for (unsigned i = 0; i < c->npend; i++)
        if (c->pend[i].tag == tag) {
            *out = c->pend[i];
            memmove(c->pend + i, c->pend + i + 1, (c->npend - i - 1) * sizeof c->pend[0]);
            c->npend--;
            return 1;
        }
    return 0;
}

/* one complete packet; returns -1 when the connection has to go */
static int pa_packet(struct pa_conn *c, const struct pa_handlers *h, unsigned chan, const unsigned char *p,
                     unsigned n)
{
    if (chan != PA_INVALID) {
        if (h->audio) h->audio(c, chan, p, n);
        return 0;
    }
    struct pa_r r = {p, n, 0, 0};
    unsigned cmd = pr_u32(&r), tag = pr_u32(&r);
    if (r.err) return -1;
    if (cmd == PA_CMD_REPLY || cmd == PA_CMD_ERROR) {
        struct pa_pending q;
        if (!pa_take_pending(c, tag, &q)) return 0; /* a mute: nothing to do */
        int ok = cmd == PA_CMD_REPLY;
        if (q.what == PQ_AUTH || q.what == PQ_NAME || q.what == PQ_SUB) {
            if (!ok) return -1;
            unsigned t;
            struct pa_w w;
            if (q.what == PQ_AUTH) {
                w = pa_begin(c, PA_CMD_SET_CLIENT_NAME, &t);
                pw_byte(&w, 'P');
                pt_prop(&w, "application.name", "MicWatch");
                pt_prop(&w, "application.id", "micwatch");
                pt_prop(&w, "application.icon_name", "audio-input-microphone");
                pt_str(&w, 0);
                c->state = PA_NAMING;
                return pa_end(c, &w, t, PQ_NAME, 0);
            }
            if (q.what == PQ_NAME) {
                c->own_client = pr_u32(&r);
                if (r.err) c->own_client = PA_INVALID;
                w = pa_begin(c, PA_CMD_SUBSCRIBE, &t);
                pt_u32(&w, PA_SUB_MASK);
                c->state = PA_SUBSCRIBING;
                return pa_end(c, &w, t, PQ_SUB, 0);
            }
            c->state = PA_READY;
            if (h->ready) h->ready(c);
            return 0;
        }
        if (h->reply) h->reply(c, q.what, q.arg, ok ? &r : 0);
        return 0;
    }
    if (cmd == PA_CMD_SUBSCRIBE_EVENT) {
        unsigned ev = pr_u32(&r), index = pr_u32(&r);
        if (!r.err && h->event) h->event(c, ev & 0x0f, ev & 0x30, index);
        return 0;
    }
    if (cmd == PA_CMD_RECORD_STREAM_KILLED) {
        unsigned ch = pr_u32(&r);
        if (!r.err && h->killed) h->killed(c, ch);
        return 0;
    }
    return 0; /* suspended, moved, buffer attr changed, stream events: not needed */
}

/* reads what is there; returns -1 when the connection is gone */
static int pa_read(struct pa_conn *c, const struct pa_handlers *h)
{
    for (;;) {
        unsigned want = c->incap - c->inlen;
        rt_ssize k = rt_recv(c->fd, c->in + c->inlen, want, RT_MSG_DONTWAIT);
        if (k == -RT_EINTR) continue;
        if (k == -RT_EAGAIN) return 0;
        if (k <= 0) return -1;
        c->inlen += (unsigned)k;
        while (c->inlen >= 20) {
            unsigned len = pa_get32(c->in), chan = pa_get32(c->in + 4), flags = pa_get32(c->in + 16);
            if (len > PA_IN_MAX || (flags & 0xff000000u)) return -1; /* never asked for shm */
            unsigned total = 20 + len;
            if (total > c->incap) { /* a huge list: grow for this one packet */
                unsigned cap = (total + 4095) & ~4095u;
                unsigned char *big = rt_map(cap);
                if (!big) return -1;
                memcpy(big, c->in, c->inlen);
                if (c->in != pa_in_static) rt_unmap(c->in, c->incap);
                c->in = big, c->incap = cap;
                break;
            }
            if (c->inlen < total) break;
            if (pa_packet(c, h, chan, c->in + 20, len) < 0) return -1;
            if (c->fd < 0) return -1;
            memmove(c->in, c->in + total, c->inlen - total);
            c->inlen -= total;
        }
        if (c->in != pa_in_static && c->inlen <= PA_IN_STATIC && c->inlen < 20 + PA_IN_STATIC) {
            unsigned need = c->inlen >= 20 ? 20 + pa_get32(c->in) : 0;
            if (need <= PA_IN_STATIC) {
                memcpy(pa_in_static, c->in, c->inlen);
                rt_unmap(c->in, c->incap);
                c->in = pa_in_static, c->incap = PA_IN_STATIC;
            }
        }
        /* a short read means the socket is drained: skip the extra EAGAIN call */
        if ((unsigned)k < want) return 0;
    }
}

#endif
