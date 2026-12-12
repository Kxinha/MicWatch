/* MicWatch tray daemon.
 *
 * Shows when an application records from the microphone, how loud it is,
 * and lets you mute one application, a device or the whole microphone, with
 * global shortcuts and push to talk. It is the 1.x tray rewritten without Qt
 * and without Python: it talks D-Bus to the panel (StatusNotifierItem and
 * dbusmenu), the PulseAudio native protocol to pipewire-pulse, and reads the
 * keyboard through evdev. The settings window is a separate program that
 * only runs while it is open.
 *
 * Nothing runs on a timer while nothing happens: the process sleeps in
 * ppoll() until the sound server reports a change, the panel asks for
 * something, a watched key is pressed or the config file changes. The level
 * meter (a 16 kHz mono stream, one packet every 60 ms) only runs while an
 * application records, and the icon is only sent again when its pixels
 * actually changed.
 */
#include "rt.h"
#include "mwmath.h"
#include "dbus.h"
#include "pulse.h"
#include "json.h"
#include "draw.h"
#include "keys.h"

#define MW_VERSION "2.0.0"
#define SNI_PATH "/StatusNotifierItem"
#define MENU_PATH "/MenuBar"
#define WATCHER "org.kde.StatusNotifierWatcher"
#define METER_NAME "MicWatch Meter"
#define MIN_DB -60.0
#define METER_RATE 16000
#define METER_BLOCK 480 /* 30 ms, the block the 1.x meter used */
#define METER_FRAG 1920 /* two blocks per packet */
#define METER_WARMUP 4

#define MWI_ATTRIB 0x4
#define MWI_CLOSE_WRITE 0x8
#define MWI_MOVED_FROM 0x40
#define MWI_MOVED_TO 0x80
#define MWI_CREATE 0x100
#define MWI_DELETE 0x200
#define MWI_ONLYDIR 0x01000000

enum { ST_IDLE, ST_STANDBY, ST_ACTIVE, ST_MUTED };
static const char *const state_word[] = {"idle", "standby", "active", "muted"};

static long now_ms(void) { return rt_clock_ms(RT_CLOCK_MONOTONIC); }

/* ================================================================ text */
static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int ieq_n(const char *a, rt_size an, const char *b)
{
    rt_size i = 0;
    for (; i < an; i++)
        if (!b[i] || lc((unsigned char)a[i]) != lc((unsigned char)b[i])) return 0;
    return b[i] == 0;
}
static int ieq(const char *a, const char *b) { return ieq_n(a, rt_strlen(a), b); }
static int icontains_n(const char *hay, const char *needle, rt_size n)
{
    if (!n) return 1;
    for (; *hay; hay++) {
        rt_size i = 0;
        while (i < n && hay[i] && lc((unsigned char)hay[i]) == lc((unsigned char)needle[i])) i++;
        if (i == n) return 1;
    }
    return 0;
}
static int is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }
static void trim(const char *s, const char **a, rt_size *n)
{
    const char *e = s + rt_strlen(s);
    while (s < e && is_space(*s)) s++;
    while (e > s && is_space(e[-1])) e--;
    *a = s, *n = (rt_size)(e - s);
}
static void sb_int(struct rt_sb *s, long v)
{
    if (v < 0) sb_add(s, "-"), v = -v;
    sb_num(s, (unsigned long)v);
}
/* like Python's f"{x:.0f}" */
static void sb_round(struct rt_sb *s, double x)
{
    double r = mw_floor(x + 0.5);
    if (r - x == 0.5 && ((long)r & 1)) r -= 1;
    if (r == 0 && x < 0) {
        sb_add(s, "-0");
        return;
    }
    sb_int(s, (long)r);
}
static void sb_fixed6(struct rt_sb *s, double x)
{
    if (x < 0) x = 0;
    long whole = (long)x, frac = (long)((x - (double)whole) * 1e6 + 0.5);
    if (frac >= 1000000) whole++, frac -= 1000000;
    sb_int(s, whole);
    char d[8] = ".000000";
    for (int i = 6; i >= 1; i--) d[i] = (char)('0' + frac % 10), frac /= 10;
    sb_add(s, d);
}
static unsigned long hash_bytes(const void *p, rt_size n, unsigned long h)
{
    const unsigned char *b = p;
    for (rt_size i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211UL;
    return h;
}
static double to_db(double level)
{
    if (level <= 0.000001) return MIN_DB;
    double d = 20.0 * mw_log10(level);
    return d < MIN_DB ? MIN_DB : d;
}

/* ================================================================ files */
static char p_cfgdir[400], p_cfg[420], p_cfgtmp[430], p_autodir[400], p_auto[430];
static char p_rundir[400], p_status[420], p_statustmp[430], p_level[420], p_preview[420], p_lock[420];
static char p_sound[420];
static char self_exe[512], settings_exe[512];

static void path_join(char *out, rt_size cap, const char *a, const char *b)
{
    struct rt_sb s;
    sb_init(&s, out, cap);
    sb_add(&s, a), sb_add(&s, b);
    if (!s.ok) out[0] = 0;
}
static void mkdir_p(const char *path)
{
    char tmp[420];
    rt_size n = rt_strlen(path);
    if (n >= sizeof tmp) return;
    memcpy(tmp, path, n + 1);
    for (rt_size i = 1; i <= n; i++)
        if (tmp[i] == '/' || tmp[i] == 0) {
            char c = tmp[i];
            tmp[i] = 0;
            rt_mkdir(tmp, 0700);
            tmp[i] = c;
        }
}
/* the whole file into a fresh mapping; *len gets its size. 0 on failure */
static char *read_all(const char *path, rt_size *len, rt_size *cap)
{
    int fd = rt_open(path, RT_O_RDONLY | RT_O_CLOEXEC, 0);
    if (fd < 0) return 0;
    rt_size c = 65536, n = 0;
    char *b = rt_map(c);
    while (b) {
        if (n + 1 >= c) {
            if (c >= (4UL << 20)) break;
            char *nb = rt_map(c * 2);
            if (nb) memcpy(nb, b, n);
            rt_unmap(b, c);
            b = nb, c *= 2;
            if (!b) break;
        }
        rt_ssize k = rt_read(fd, b + n, c - 1 - n);
        if (k == -RT_EINTR) continue;
        if (k <= 0) break;
        n += (rt_size)k;
    }
    rt_close(fd);
    if (!b) return 0;
    b[n] = 0;
    *len = n, *cap = c;
    return b;
}
static int write_atomic(const char *path, const char *tmp, const char *data, rt_size n)
{
    int fd = rt_open(tmp, RT_O_WRONLY | RT_O_CREAT | RT_O_TRUNC | RT_O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    int bad = rt_write_all(fd, data, n);
    rt_close(fd);
    if (bad || rt_rename(tmp, path) < 0) {
        rt_unlink(tmp);
        return -1;
    }
    return 0;
}

/* ================================================================ config
 * The same config.json the settings window edits. The daemon keeps the
 * parsed document, reads every value through it with the 1.x defaults, and
 * only ever writes three keys of its own: muted_apps, known_apps and
 * ptt_enabled, merged into what is on disk at that moment. */
static struct jdoc cdoc;
static struct jv *croot;
static unsigned long cfg_written_hash;

static struct jv *cv(const char *k) { return jget(croot, k); }
static int c_bool(const char *k, int def)
{
    struct jv *v = cv(k);
    return v && (v->type == J_TRUE || v->type == J_FALSE) ? v->type == J_TRUE : def;
}
static double c_num(const char *k, double def)
{
    struct jv *v = cv(k);
    return v && v->type == J_NUM ? v->num : def;
}
/* an int key only takes an integer literal, like isinstance(v, int) */
static long c_int(const char *k, long def)
{
    struct jv *v = cv(k);
    if (!v || v->type != J_NUM || !v->s) return def;
    for (const char *p = v->s; *p; p++)
        if (*p == '.' || *p == 'e' || *p == 'E') return def;
    return (long)v->num;
}
static const char *c_str(const char *k, const char *def)
{
    struct jv *v = cv(k);
    return v && v->type == J_STR ? v->s : def;
}
static struct jv *c_list(const char *k)
{
    struct jv *v = cv(k);
    return v && v->type == J_ARR ? v : 0;
}
static struct jv *c_obj(const char *k)
{
    struct jv *v = cv(k);
    return v && v->type == J_OBJ ? v : 0;
}

/* the values used on every level update, parsed once per change */
static struct {
    int style, anim, fps, shade, hide_idle, show_standby, tip_level, thr_on, ignore_corked;
    int include_virtual, remember_mutes, feedback, ptt_enabled, ptt_feedback, ptt_talk_mode;
    int snd_on, ptt_snd, snd_vol;
    double size, speed, thr_db, hold, smoothing;
    long ptt_release_ms;
    struct col idle, standby, active, muted;
} C;

static int name_index(const char *const *names, const char *v, int def)
{
    for (int i = 0; names[i]; i++)
        if (rt_streq(names[i], v)) return i;
    return def;
}

static void conf_apply(void)
{
    C.style = name_index(STYLES, c_str("icon_style", "mic"), S_MIC);
    C.anim = name_index(ANIMS, c_str("animation", "glow"), A_NONE);
    C.size = c_num("icon_size", 1.0);
    C.idle = parse_color(c_str("color_idle", "#6e7681"));
    C.standby = parse_color(c_str("color_standby", "#e3b341"));
    C.active = parse_color(c_str("color_active", "#3fb950"));
    C.muted = parse_color(c_str("color_muted", "#e5534b"));
    C.speed = mw_max(0.1, c_num("animation_speed", 1.0));
    long fps = c_int("animation_fps", 20);
    C.fps = fps < 4 ? 4 : fps > 30 ? 30 : (int)fps;
    C.shade = c_bool("shade_by_level", 0);
    C.hide_idle = c_bool("hide_when_idle", 0);
    C.show_standby = c_bool("show_standby", 1);
    C.tip_level = c_bool("tooltip_show_level", 1);
    C.thr_on = c_bool("threshold_enabled", 1);
    C.thr_db = c_num("threshold_db", -42.0);
    C.hold = mw_max(0.0, (double)c_int("hold_ms", 700) / 1000.0);
    C.smoothing = mw_clamp(c_num("smoothing", 0.45), 0.0, 0.95);
    C.ignore_corked = c_bool("ignore_corked", 1);
    C.include_virtual = c_bool("include_virtual", 0);
    C.remember_mutes = c_bool("remember_mutes", 1);
    C.feedback = c_bool("shortcut_feedback", 1);
    C.ptt_enabled = c_bool("ptt_enabled", 0);
    C.ptt_feedback = c_bool("ptt_feedback", 0);
    C.snd_on = c_bool("shortcut_sound", 1);
    C.ptt_snd = c_bool("ptt_sound", 1);
    long vol = c_int("sound_volume", 70);
    C.snd_vol = vol < 0 ? 0 : vol > 100 ? 100 : (int)vol;
    C.ptt_talk_mode = !rt_streq(c_str("ptt_mode", "talk"), "mute");
    long rel = c_int("ptt_release_ms", 250);
    C.ptt_release_ms = rel < 0 ? 0 : rel;
}

static struct jv *jclone(struct jdoc *d, const struct jv *v)
{
    struct jv *c = jnew(d, v->type);
    if (!c) return 0;
    c->num = v->num;
    if (v->s) c->s = jstrdup(d, v->s);
    if (v->key) c->key = jstrdup(d, v->key);
    struct jv **pp = &c->first;
    for (const struct jv *k = v->first; k; k = k->next) {
        struct jv *kc = jclone(d, k);
        if (!kc) return 0;
        *pp = kc, pp = &kc->next;
    }
    return c;
}

/* parses text into a fresh document; 0 unless it is a JSON object */
static struct jv *cfg_parse(struct jdoc *d, const char *text, rt_size n)
{
    if (jdoc_init(d) < 0) return 0;
    struct jv *v = json_parse(d, text, n);
    if (!v || v->type != J_OBJ) {
        jdoc_free(d);
        return 0;
    }
    return v;
}

static void conf_changed(void);

/* reads config.json again; returns 1 when it was taken */
static int cfg_load(int initial)
{
    rt_size n = 0, cap = 0;
    char *text = read_all(p_cfg, &n, &cap);
    if (text) {
        unsigned long h = hash_bytes(text, n, 1469598103934665603UL);
        if (!initial && h == cfg_written_hash) { /* our own write */
            rt_unmap(text, cap);
            return 0;
        }
        struct jdoc nd;
        struct jv *root = cfg_parse(&nd, text, n);
        rt_unmap(text, cap);
        if (root) {
            if (croot) jdoc_free(&cdoc);
            cdoc = nd, croot = root;
            cfg_written_hash = h;
            conf_apply();
            return 1;
        }
        if (!initial) return 0; /* half written by an editor: keep what we have */
    }
    if (!croot) {
        if (jdoc_init(&cdoc) == 0) croot = jnew(&cdoc, J_OBJ);
        conf_apply();
    }
    return 1;
}

/* Changes our keys in what is on disk now, writes it, and takes the result
 * as the current config (so a change the settings window saved meanwhile
 * is not lost). */
typedef void (*cfg_edit)(struct jdoc *d, struct jv *root);
static void cfg_update(cfg_edit edit)
{
    struct jdoc nd;
    struct jv *root = 0;
    rt_size n = 0, cap = 0;
    char *text = read_all(p_cfg, &n, &cap);
    if (text) {
        root = cfg_parse(&nd, text, n);
        rt_unmap(text, cap);
    }
    if (!root) {
        if (jdoc_init(&nd) < 0) return;
        root = croot ? jclone(&nd, croot) : jnew(&nd, J_OBJ);
        if (!root) {
            jdoc_free(&nd);
            return;
        }
    }
    edit(&nd, root);
    rt_size outcap = 1UL << 20;
    char *out = rt_map(outcap);
    if (!out || nd.fail) {
        if (out) rt_unmap(out, outcap);
        jdoc_free(&nd);
        return;
    }
    struct jw w = {out, outcap - 2, 0, 0};
    jw_value(&w, root, 0);
    jw_put(&w, "\n", 1);
    if (!w.fail) {
        mkdir_p(p_cfgdir);
        if (write_atomic(p_cfg, p_cfgtmp, out, w.len) == 0) {
            cfg_written_hash = hash_bytes(out, w.len, 1469598103934665603UL);
            if (croot) jdoc_free(&cdoc);
            cdoc = nd, croot = root;
            conf_apply();
            rt_unmap(out, outcap);
            conf_changed();
            return;
        }
    }
    rt_unmap(out, outcap);
    jdoc_free(&nd);
}

/* ================================================================ audio */
static struct pa_conn pc = {.fd = -1};
static struct pa_src srcs[PA_MAX_SRC];
static int nsrc;
static struct pa_out raw[PA_MAX_OUT];
static int nraw;
static struct pa_out *all[PA_MAX_OUT]; /* streams on a real or virtual source, not ours */
static int nall;
static struct pa_out *cnt[PA_MAX_OUT]; /* the ones that count */
static int ncnt;
static char def_source[PA_NAME];
static unsigned auto_muted[PA_MAX_OUT];
static int nauto;
static int refresh_inflight, refresh_again;
static long t_refresh, t_reconnect, reconnect_ms = 500;

/* the counted streams last time, to tell when they changed */
struct snap { unsigned index, source; char app[PA_NAME]; int muted, corked; };
static struct snap prev[PA_MAX_OUT];
static int nprev;

static struct pa_src *src_by_index(unsigned i)
{
    for (int k = 0; k < nsrc; k++)
        if (srcs[k].index == i) return &srcs[k];
    return 0;
}
static struct pa_src *src_by_name(const char *n)
{
    for (int k = 0; k < nsrc; k++)
        if (rt_streq(srcs[k].name, n)) return &srcs[k];
    return 0;
}
static int is_meter(const struct pa_out *o)
{
    return rt_streq(o->app, METER_NAME) || rt_streq(o->node, METER_NAME) ||
           (pc.own_client != PA_INVALID && o->client == pc.own_client);
}

static int counts(const struct pa_out *o)
{
    struct pa_src *s = src_by_index(o->source);
    if (is_meter(o) || !s) return 0;
    if (s->virt && !C.include_virtual) return 0;
    if (o->corked && C.ignore_corked) return 0;
    struct jv *ig = c_list("ignore_apps");
    for (struct jv *a = ig ? ig->first : 0; a; a = a->next) {
        if (a->type != J_STR) continue;
        const char *t;
        rt_size n;
        trim(a->s, &t, &n);
        if (!n) continue;
        if (ieq_n(t, n, o->app) || ieq_n(t, n, o->binary) || icontains_n(o->app, t, n)) return 0;
    }
    return 1;
}

static int in_list_ci(struct jv *list, const char *name)
{
    for (struct jv *a = list ? list->first : 0; a; a = a->next)
        if (a->type == J_STR && ieq(a->s, name)) return 1;
    return 0;
}
static int in_list(struct jv *list, const char *name)
{
    for (struct jv *a = list ? list->first : 0; a; a = a->next)
        if (a->type == J_STR && rt_streq(a->s, name)) return 1;
    return 0;
}

/* apps recording now, first appearance order, no repeats */
static int recording_apps(const char **out, int max)
{
    int n = 0;
    for (int i = 0; i < ncnt; i++) {
        int dup = 0;
        for (int k = 0; k < n; k++)
            if (rt_streq(out[k], cnt[i]->app)) dup = 1;
        if (!dup && n < max) out[n++] = cnt[i]->app;
    }
    return n;
}

static int src_cmp_desc(const struct pa_src *a, const struct pa_src *b)
{
    const char *x = a->desc, *y = b->desc;
    for (;; x++, y++) {
        int c = lc((unsigned char)*x), d = lc((unsigned char)*y);
        if (c != d || !c) return c - d;
    }
}
/* every real capture device (and the virtual ones when asked), by name */
static int input_devices(struct pa_src **out, int with_virtual)
{
    int n = 0;
    for (int i = 0; i < nsrc; i++)
        if (srcs[i].real || (with_virtual && srcs[i].virt)) out[n++] = &srcs[i];
    for (int i = 1; i < n; i++) /* stable insertion sort, like sorted() */
        for (int k = i; k > 0 && src_cmp_desc(out[k - 1], out[k]) > 0; k--) {
            struct pa_src *t = out[k];
            out[k] = out[k - 1], out[k - 1] = t;
        }
    return n;
}
static int source_muted(const char *name)
{
    struct pa_src *s = src_by_name(name);
    return s ? s->muted : 0;
}
static int mic_muted(void)
{
    struct pa_src *d[PA_MAX_SRC];
    int n = input_devices(d, 0);
    if (!n) return 0;
    for (int i = 0; i < n; i++)
        if (!d[i]->muted) return 0;
    return 1;
}
/* which device the level meter listens to */
static const char *preferred_source(void)
{
    const char *chosen = c_str("meter_source", "auto");
    if (*chosen && !rt_streq(chosen, "auto")) return chosen;
    for (int i = 0; i < ncnt; i++) {
        struct pa_src *s = src_by_index(cnt[i]->source);
        if (s && !s->virt) return s->name;
    }
    for (int i = 0; i < ncnt; i++) {
        struct pa_src *s = src_by_index(cnt[i]->source);
        if (s) return s->name;
    }
    return def_source;
}
static void set_source_mute(const char *name, int mute)
{
    if (!name || !*name) return;
    if (pc.state == PA_READY) pa_set_source_mute(&pc, name, mute);
    struct pa_src *s = src_by_name(name);
    if (s) s->muted = mute;
}

static void refresh_soon(long delay)
{
    long t = now_ms() + delay;
    if (!t_refresh || t < t_refresh) t_refresh = t;
}
static void refresh_now(void)
{
    t_refresh = 0;
    if (pc.state != PA_READY) return;
    if (refresh_inflight) {
        refresh_again = 1;
        return;
    }
    refresh_inflight = 1;
    pa_get_server(&pc);
    pa_list_sources(&pc);
    pa_list_outputs(&pc);
}

/* ================================================================ state */
static int state = ST_IDLE;
static double level;
static long last_above = -1000000;
static double phase;
static long last_tick, t_anim;
static int preview;
static int meter_running;
static unsigned meter_chan = PA_INVALID, meter_index = PA_INVALID, meter_gen;
static int meter_pending;
static char meter_target[PA_NAME];
static int warm;
static short blockbuf[METER_BLOCK];
static int blocklen;
static unsigned char carry_byte;
static int has_carry;
static long t_meter_retry;

/* push to talk and shortcuts */
static int hk_listening, hk_ok;
static char hk_msg[600] = "Not listening: no shortcut configured yet.";
static int ptt_running, ptt_down;
static long t_ptt;
static char ptt_owned[PA_MAX_SRC][PA_NAME];
static int nowned;

static void evaluate(int force);
static void paint(void);
static void refresh_all(void);
static void status_write(void);
static void level_write(void);
static void notify(const char *text);

/* ---------------------------------------------------------- muted now */
static int ptt_wanted(void) { return C.ptt_enabled && *c_str("ptt_shortcut", ""); }
static int ptt_talking(void)
{
    if (!ptt_running) return 0;
    return C.ptt_talk_mode ? ptt_down : !ptt_down;
}
/* the devices push to talk holds shut: the chosen mic, or every one */
static int ptt_targets(struct pa_src **out)
{
    const char *chosen = c_str("ptt_device", "all");
    if (*chosen && !rt_streq(chosen, "all")) {
        int n = 0;
        for (int i = 0; i < nsrc; i++)
            if (rt_streq(srcs[i].name, chosen)) out[n++] = &srcs[i];
        return n;
    }
    return input_devices(out, 0);
}
static int stream_silent(const struct pa_out *o)
{
    struct pa_src *s = src_by_index(o->source);
    return o->muted || (s && s->muted);
}
static int muted_now(void)
{
    if (ncnt) {
        for (int i = 0; i < ncnt; i++)
            if (!stream_silent(cnt[i])) return 0;
        return 1;
    }
    struct pa_src *t[PA_MAX_SRC];
    if (ptt_running && !ptt_talking() && ptt_targets(t)) return 1;
    return mic_muted();
}
static const char *ptt_problem(void)
{
    if (!ptt_wanted()) return "";
    if (!hk_ok) return hk_msg;
    struct pa_src *t[PA_MAX_SRC];
    if (!ptt_targets(t)) {
        const char *chosen = c_str("ptt_device", "all");
        if (*chosen && !rt_streq(chosen, "all")) return "The microphone picked for push to talk is not connected.";
        return "No input device found to mute.";
    }
    return "";
}

/* ---------------------------------------------------------- the meter */
static void meter_stop(void)
{
    if (meter_chan != PA_INVALID && pc.state == PA_READY) pa_record_delete(&pc, meter_chan);
    if (meter_pending) meter_gen++; /* the reply still on its way gets dropped */
    meter_chan = meter_index = PA_INVALID;
    meter_pending = meter_running = 0;
    meter_target[0] = 0;
}
static void meter_failed(void)
{
    meter_stop();
    level = 0;
    level_write();
    evaluate(1);
    t_meter_retry = now_ms() + 1200; /* the device may come back: try again */
}
static void meter_start(const char *target)
{
    if (meter_running) {
        if (rt_streq(target, meter_target)) return;
        meter_stop();
    }
    if (!target || !*target) target = def_source;
    if (!*target || pc.state != PA_READY) return;
    pa_copy(meter_target, target, PA_NAME);
    meter_running = meter_pending = 1;
    warm = METER_WARMUP, blocklen = 0, has_carry = 0;
    pa_record(&pc, meter_target, METER_RATE, METER_FRAG, ++meter_gen);
}

/* one 30 ms block: fast attack, configurable release, like 1.x */
static void on_level(double value)
{
    if (value > level) level = level * 0.25 + value * 0.75;
    else level = level * C.smoothing + value * (1.0 - C.smoothing);
    if (to_db(level) >= C.thr_db) last_above = now_ms();
    level_write();
    evaluate(0);
}
static void meter_block(void)
{
    if (warm > 0) {
        warm--;
        return;
    }
    double total = 0;
    for (int i = 0; i < METER_BLOCK; i++) total += (double)blockbuf[i] * blockbuf[i];
    double rms = mw_sqrt(total / METER_BLOCK) / 32768.0;
    on_level(rms > 1.0 ? 1.0 : rms);
}
static void on_audio(struct pa_conn *c, unsigned chan, const unsigned char *p, unsigned n)
{
    (void)c;
    if (chan != meter_chan || !meter_running) return;
    unsigned i = 0;
    if (has_carry && n) {
        blockbuf[blocklen++] = (short)(carry_byte | p[0] << 8);
        has_carry = 0, i = 1;
        if (blocklen == METER_BLOCK) meter_block(), blocklen = 0;
    }
    for (; i + 1 < n; i += 2) {
        blockbuf[blocklen++] = (short)(p[i] | p[i + 1] << 8);
        if (blocklen == METER_BLOCK) meter_block(), blocklen = 0;
    }
    if (i < n) carry_byte = p[i], has_carry = 1;
}

/* ---------------------------------------------------------- known apps */
static double unix_now(void) { return (double)rt_clock_ms(RT_CLOCK_REALTIME) / 1000.0; }

static const char *entry_str(struct jv *e, const char *k)
{
    struct jv *v = jget(e, k);
    return v && v->type == J_STR ? v->s : 0;
}
static double entry_num(struct jv *e, const char *k)
{
    struct jv *v = jget(e, k);
    return v && v->type == J_NUM ? v->num : 0;
}

/* what changed since the last save, applied to the fresh document */
static struct { const char *app, *binary, *device; } ka_seen[PA_MAX_OUT];
static int nka_seen;
static const char *ka_gone[PA_MAX_OUT];
static int nka_gone;

static void edit_known(struct jdoc *d, struct jv *root)
{
    struct jv *list = jget(root, "known_apps");
    if (!list || list->type != J_ARR) {
        list = jnew(d, J_ARR);
        jset(root, "known_apps", list);
    }
    long now = (long)unix_now();
    for (int i = 0; i < nka_seen; i++) {
        struct jv *e = 0;
        for (struct jv *x = list->first; x; x = x->next)
            if (x->type == J_OBJ && entry_str(x, "name") && rt_streq(entry_str(x, "name"), ka_seen[i].app)) e = x;
        if (!e) {
            e = jnew(d, J_OBJ);
            jset(e, "name", jstr(d, ka_seen[i].app));
            jset(e, "binary", jstr(d, ka_seen[i].binary));
            jset(e, "device", jstr(d, ka_seen[i].device));
            jappend(list, e);
        } else if (!entry_str(e, "device") || !rt_streq(entry_str(e, "device"), ka_seen[i].device)) {
            jset(e, "device", jstr(d, ka_seen[i].device));
        }
        jset(e, "last_seen", jnum_int(d, now));
    }
    for (int i = 0; i < nka_gone; i++)
        for (struct jv *x = list->first; x; x = x->next)
            if (x->type == J_OBJ && entry_str(x, "name") && rt_streq(entry_str(x, "name"), ka_gone[i]))
                jset(x, "last_seen", jnum_int(d, now));
    /* newest first, at most 40, like sorted(..., reverse=True)[:40] */
    struct jv *items[256];
    int n = 0;
    for (struct jv *x = list->first; x && n < 256; x = x->next) items[n++] = x;
    for (int i = 1; i < n; i++)
        for (int k = i; k > 0 && entry_num(items[k - 1], "last_seen") < entry_num(items[k], "last_seen"); k--) {
            struct jv *t = items[k];
            items[k] = items[k - 1], items[k - 1] = t;
        }
    if (n > 40) n = 40;
    list->first = 0;
    for (int i = 0; i < n; i++) jappend(list, items[i]);
}

/* Keeps the list of everything that used the mic, so a shortcut can be bound
 * to an app that is not recording now. Saved when an app shows up, moves to
 * another device, or stops recording (its last_seen). */
static void remember_apps(void)
{
    struct jv *list = c_list("known_apps");
    int changed = 0;
    nka_seen = nka_gone = 0;
    for (int i = 0; i < ncnt; i++) {
        struct pa_out *o = cnt[i];
        struct pa_src *s = src_by_index(o->source);
        const char *desc = s ? s->desc : "";
        struct jv *e = 0;
        for (struct jv *x = list ? list->first : 0; x; x = x->next)
            if (x->type == J_OBJ && entry_str(x, "name") && rt_streq(entry_str(x, "name"), o->app)) e = x;
        if (!e || !entry_str(e, "device") || !rt_streq(entry_str(e, "device"), desc)) changed = 1;
        if (nka_seen < PA_MAX_OUT) ka_seen[nka_seen].app = o->app, ka_seen[nka_seen].binary = o->binary,
                                   ka_seen[nka_seen].device = desc, nka_seen++;
    }
    for (int i = 0; i < nprev; i++) {
        int still = 0;
        for (int k = 0; k < ncnt; k++)
            if (rt_streq(cnt[k]->app, prev[i].app)) still = 1;
        if (!still && nka_gone < PA_MAX_OUT) ka_gone[nka_gone++] = prev[i].app, changed = 1;
    }
    if (changed) cfg_update(edit_known);
}

/* ---------------------------------------------------- remembered mutes */
static void apply_remembered_mutes(void)
{
    if (!C.remember_mutes) return;
    struct jv *remembered = c_list("muted_apps");
    if (!remembered || !remembered->first) {
        nauto = 0;
        return;
    }
    int k = 0;
    for (int i = 0; i < nauto; i++) {
        int alive = 0;
        for (int j = 0; j < nall; j++)
            if (all[j]->index == auto_muted[i]) alive = 1;
        if (alive) auto_muted[k++] = auto_muted[i];
    }
    nauto = k;
    for (int j = 0; j < nall; j++) {
        struct pa_out *o = all[j];
        int done = 0;
        for (int i = 0; i < nauto; i++)
            if (auto_muted[i] == o->index) done = 1;
        if (done || !in_list_ci(remembered, o->app)) continue;
        if (nauto < PA_MAX_OUT) auto_muted[nauto++] = o->index;
        if (!o->muted) {
            pa_set_output_mute(&pc, o->index, 1);
            o->muted = 1;
        }
    }
}

/* sorts the raw lists into all[] and cnt[]; 1 when the counted set changed */
static int recount(void)
{
    nall = ncnt = 0;
    for (int i = 0; i < nraw; i++) {
        struct pa_src *s = src_by_index(raw[i].source);
        if (!s || (!s->real && !s->virt)) continue; /* monitor of a sink: not a microphone */
        if (is_meter(&raw[i])) continue;
        all[nall++] = &raw[i];
    }
    apply_remembered_mutes();
    for (int i = 0; i < nall; i++)
        if (counts(all[i])) cnt[ncnt++] = all[i];
    int changed = ncnt != nprev;
    for (int i = 0; !changed && i < ncnt; i++)
        changed = cnt[i]->index != prev[i].index || cnt[i]->source != prev[i].source ||
                  cnt[i]->muted != prev[i].muted || cnt[i]->corked != prev[i].corked ||
                  !rt_streq(cnt[i]->app, prev[i].app);
    return changed;
}
static void snapshot(void)
{
    nprev = ncnt;
    for (int i = 0; i < ncnt; i++) {
        prev[i].index = cnt[i]->index, prev[i].source = cnt[i]->source;
        prev[i].muted = cnt[i]->muted, prev[i].corked = cnt[i]->corked;
        pa_copy(prev[i].app, cnt[i]->app, PA_NAME);
    }
}

/* ---------------------------------------------------- push to talk */
static void owned_add(const char *name)
{
    for (int i = 0; i < nowned; i++)
        if (rt_streq(ptt_owned[i], name)) return;
    if (nowned < PA_MAX_SRC) pa_copy(ptt_owned[nowned++], name, PA_NAME);
}
/* mute or open the push to talk devices; the cache follows at once so the
 * icon follows the key instead of waiting for the server */
static void set_devices_muted(int mute)
{
    struct pa_src *t[PA_MAX_SRC];
    int n = ptt_targets(t);
    if (!mute) /* also whatever we hold that is no longer a target */
        for (int i = 0; i < nowned; i++) {
            int target = 0;
            for (int k = 0; k < n; k++)
                if (rt_streq(t[k]->name, ptt_owned[i])) target = 1;
            if (!target) set_source_mute(ptt_owned[i], 0);
        }
    if (!mute) nowned = 0;
    if (!n) return;
    for (int i = 0; i < n; i++) {
        if (t[i]->muted != mute || pc.state == PA_READY) set_source_mute(t[i]->name, mute);
        if (mute) owned_add(t[i]->name);
    }
    refresh_all();
    status_write();
}
static void ptt_apply(void)
{
    if (ptt_running) set_devices_muted(!ptt_talking());
}
/* start or stop driving the microphone, following config and keyboard */
static void apply_ptt(void)
{
    int want = ptt_wanted() && hk_ok;
    if (want && !ptt_running) {
        ptt_running = 1, ptt_down = 0;
        ptt_apply();
    } else if (want && ptt_running) {
        /* devices it held that are no longer targets go back first */
        struct pa_src *t[PA_MAX_SRC];
        int n = ptt_targets(t), k = 0;
        for (int i = 0; i < nowned; i++) {
            int target = 0;
            for (int j = 0; j < n; j++)
                if (rt_streq(t[j]->name, ptt_owned[i])) target = 1;
            if (target) {
                if (k != i) memcpy(ptt_owned[k], ptt_owned[i], PA_NAME);
                k++;
            } else {
                set_source_mute(ptt_owned[i], 0);
            }
        }
        nowned = k;
        ptt_apply();
    } else if (!want && ptt_running) {
        t_ptt = 0;
        ptt_running = ptt_down = 0;
        set_devices_muted(0);
    }
    status_write();
}
/* ---------------------------------------------------------- sounds */
/* A shortcut or push to talk gives a short tone: two notes going down when
 * the mic gets muted, up when it opens, one soft blip for push to talk. The
 * tones are made here once and kept in the sound server's sample cache, so
 * playing one later is a single small command and no process is started.
 * The volume is baked into the samples (pipewire-pulse ignores the volume of
 * PLAY_SAMPLE); a new volume uploads them again on the next play. They play
 * without the "event" role, so KDE's muted notification sounds leave them be. */
enum { SND_MUTE, SND_UNMUTE, SND_PTT_ON, SND_PTT_OFF, SND_N };
static const char *const snd_names[SND_N] = {"micwatch-mute", "micwatch-unmute", "micwatch-ptt-on",
                                             "micwatch-ptt-off"};
static const char *const snd_words[SND_N] = {"mute", "unmute", "ptt-on", "ptt-off"};
#define SND_RATE 24000
#define SND_MAX (SND_RATE / 4)
static const struct { double hz[2], ms[2]; int notes; } snd_shape[SND_N] = {
    {{784, 523}, {70, 110}, 2}, /* G5 then C5 */
    {{523, 784}, {70, 110}, 2}, /* C5 then G5 */
    {{988, 0}, {55, 0}, 1},     /* B5 */
    {{659, 0}, {55, 0}, 1},     /* E5 */
};
static unsigned char snd_pcm[SND_MAX * 2];
static int snd_state[SND_N]; /* 0 not on the server, 1 being uploaded, 2 there */
static int snd_queued[SND_N], snd_vol_up = -1, snd_broken;

/* renders one sound at volume `vol` (0 to 100, a cubic curve like the volume
 * sliders) into snd_pcm; returns its size in bytes */
static unsigned snd_render(int which, int vol)
{
    double v = vol / 100.0, amp = 0.8 * 32767.0 * v * v * v;
    unsigned n = 0;
    for (int k = 0; k < snd_shape[which].notes; k++) {
        unsigned len = (unsigned)(snd_shape[which].ms[k] * SND_RATE / 1000.0);
        double w = 2.0 * 3.14159265358979 * snd_shape[which].hz[k] / SND_RATE;
        double env = 1.0, decay = 1.0 - 3.2 / len; /* about -28 dB by the end */
        unsigned attack = SND_RATE / 250, fade = SND_RATE / 500;
        for (unsigned i = 0; i < len && n < SND_MAX; i++, n++) {
            double g = env;
            if (i < attack) g *= (double)i / attack;
            if (len - i < fade) g *= (double)(len - i) / fade;
            double x = mw_sin(w * i) + 0.18 * mw_sin(2.0 * w * i) + 0.06 * mw_sin(3.0 * w * i);
            long s = (long)(amp * g * x / 1.24);
            s = s > 32767 ? 32767 : s < -32767 ? -32767 : s;
            snd_pcm[2 * n] = (unsigned char)(s & 0xff);
            snd_pcm[2 * n + 1] = (unsigned char)((unsigned long)s >> 8 & 0xff);
            env *= decay;
        }
    }
    return n * 2;
}
static void snd_play(int which)
{
    if (which < 0 || which >= SND_N || pc.state != PA_READY || snd_broken || C.snd_vol <= 0) return;
    if (snd_vol_up != C.snd_vol) { /* what the server holds has the old volume */
        for (int i = 0; i < SND_N; i++)
            if (snd_state[i] == 2) snd_state[i] = 0;
        snd_vol_up = C.snd_vol;
    }
    if (snd_state[which] == 2) {
        pa_play_sample(&pc, snd_names[which], 0x10000);
        return;
    }
    snd_queued[which] = 1;
    if (snd_state[which] == 0) {
        unsigned bytes = snd_render(which, snd_vol_up);
        if (pa_upload_begin(&pc, snd_names[which], SND_RATE, bytes, (unsigned)which) == 0) snd_state[which] = 1;
        else snd_queued[which] = 0;
    }
}
/* the server gave the upload channel: send the tone and play it if waited for */
static void snd_uploading(unsigned which, struct pa_r *r)
{
    if (which >= SND_N) return;
    unsigned ch = r ? pr_u32(r) : PA_INVALID;
    if (!r || r->err || ch == PA_INVALID) { /* no sample cache on this server */
        snd_broken = !r;
        snd_state[which] = snd_queued[which] = 0;
        return;
    }
    unsigned bytes = snd_render((int)which, snd_vol_up);
    if (pa_upload_send(&pc, ch, snd_pcm, bytes) < 0 || pa_upload_finish(&pc, ch) < 0) {
        snd_state[which] = snd_queued[which] = 0;
        return;
    }
    snd_state[which] = 2;
    if (snd_queued[which]) {
        snd_queued[which] = 0;
        pa_play_sample(&pc, snd_names[which], 0x10000);
    }
}
static void snd_reset(void)
{
    for (int i = 0; i < SND_N; i++) snd_state[i] = snd_queued[i] = 0;
    snd_broken = 0;
}
/* the settings window's Test button: it writes a sound name into
 * $XDG_RUNTIME_DIR/micwatch/sound */
static void snd_file_check(void)
{
    char buf[32];
    int n = k_read_file(p_sound, buf, sizeof buf);
    if (n < 0) return;
    rt_unlink(p_sound);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' ' || buf[n - 1] == '\r')) n--;
    buf[n] = 0;
    for (int i = 0; i < SND_N; i++)
        if (rt_streq(buf, snd_words[i])) snd_play(i);
}

static void hotkey_feedback(const char *text)
{
    if (C.feedback) notify(text);
}
static void ptt_notify(void)
{
    if (C.ptt_snd) snd_play(ptt_talking() ? SND_PTT_ON : SND_PTT_OFF);
    if (C.ptt_feedback) hotkey_feedback(ptt_talking() ? "Microphone open" : "Microphone muted");
}
static void shortcut_sound(int mute)
{
    if (C.snd_on) snd_play(mute ? SND_MUTE : SND_UNMUTE);
}
static void ptt_close(void)
{
    t_ptt = 0;
    if (ptt_down) {
        ptt_down = 0;
        ptt_apply();
        ptt_notify();
    }
}
static void on_hold(int pressed)
{
    if (pressed) {
        t_ptt = 0;
        if (ptt_running && !ptt_down) {
            ptt_down = 1;
            ptt_apply();
            ptt_notify();
        }
        return;
    }
    if (!ptt_down) return;
    if (C.ptt_release_ms) t_ptt = now_ms() + C.ptt_release_ms; /* do not clip the last syllable */
    else ptt_close();
}

/* ---------------------------------------------------- app mutes */
static void edit_muted_list(struct jdoc *d, struct jv *root);
static const char *mute_app_name;
static int mute_app_on;

static void edit_muted_list(struct jdoc *d, struct jv *root)
{
    struct jv *old = jget(root, "muted_apps"), *list = jnew(d, J_ARR);
    int present = 0;
    for (struct jv *a = old && old->type == J_ARR ? old->first : 0; a; a = a->next) {
        if (a->type == J_STR && rt_streq(a->s, mute_app_name)) {
            if (!mute_app_on) continue;
            present = 1;
        }
        jappend(list, a->type == J_STR ? jstr(d, a->s) : jclone(d, a));
    }
    if (mute_app_on && !present) jappend(list, jstr(d, mute_app_name));
    jset(root, "muted_apps", list);
}

/* one application's capture streams; every other app keeps recording */
static void set_app_mute(const char *app, int mute)
{
    char name[PA_NAME];
    pa_copy(name, app, PA_NAME);
    for (int i = 0; i < nall; i++)
        if (rt_streq(all[i]->app, name)) {
            if (pc.state == PA_READY) pa_set_output_mute(&pc, all[i]->index, mute);
            all[i]->muted = mute;
        }
    struct jv *remembered = c_list("muted_apps");
    int listed = in_list(remembered, name);
    if ((mute && C.remember_mutes && !listed) || (!mute && listed)) {
        mute_app_name = name, mute_app_on = mute;
        cfg_update(edit_muted_list);
    }
    refresh_all();
    refresh_soon(150);
}
static int app_is_muted(const char *app)
{
    int any = 0;
    for (int i = 0; i < nall; i++)
        if (rt_streq(all[i]->app, app)) {
            any = 1;
            if (!all[i]->muted) return 0;
        }
    if (any) return 1;
    return in_list(c_list("muted_apps"), app);
}
/* the microphone itself: every input device, for every application */
static void set_mic_mute(int mute)
{
    struct pa_src *d[PA_MAX_SRC];
    int n = input_devices(d, 0);
    for (int i = 0; i < n; i++) set_source_mute(d[i]->name, mute);
    refresh_all();
    refresh_soon(150);
}
static void set_device_mute(const char *name, int mute)
{
    set_source_mute(*name ? name : preferred_source(), mute);
    refresh_all();
    refresh_soon(150);
}

/* ================================================================ shortcuts */
enum { B_APP, B_ALL, B_DEVICE };
struct bind { struct k_combo c; int kind; char app[PA_NAME]; };
static struct bind binds[48];
static int nbinds;
static struct k_combo hold_combo;
static int hold_on, hold_down;
static int ino_fd = -1, wd_input = -1, wd_cfg = -1, wd_run = -1;
static long t_rescan;

static void set_hk_status(int ok, const char *msg)
{
    int changed = ok != hk_ok || !rt_streq(msg, hk_msg);
    hk_ok = ok;
    pa_copy(hk_msg, msg, sizeof hk_msg);
    if (changed) apply_ptt(); /* no keyboard means no key-ups: give the mic back */
    status_write();
}
static void hk_update_status(void)
{
    if (!hk_listening) {
        set_hk_status(0, "Not listening: no shortcut configured yet.");
        return;
    }
    if (!k_ndev) {
        char why[600];
        k_no_keyboard_reason(why, sizeof why);
        set_hk_status(0, why);
        return;
    }
    char msg[80];
    struct rt_sb s;
    sb_init(&s, msg, sizeof msg);
    sb_add(&s, "Listening on "), sb_int(&s, k_ndev), sb_add(&s, k_ndev == 1 ? " keyboard." : " keyboards.");
    set_hk_status(1, msg);
}
static void hold_release_all(void)
{
    if (hold_down) {
        hold_down = 0;
        on_hold(0);
    }
}
static void apply_shortcuts(void)
{
    int any = 0;
    nbinds = 0;
    struct jv *apps = c_obj("app_shortcuts");
    for (struct jv *a = apps ? apps->first : 0; a; a = a->next) {
        if (a->type != J_STR || !*a->s) continue;
        any = 1;
        if (nbinds < 48 && k_parse(a->s, &binds[nbinds].c)) {
            binds[nbinds].kind = B_APP;
            pa_copy(binds[nbinds].app, a->key, PA_NAME);
            nbinds++;
        }
    }
    const char *all_s = c_str("shortcut_mute_all", ""), *dev_s = c_str("shortcut_mute_device", "");
    if (*all_s) {
        any = 1;
        if (nbinds < 48 && k_parse(all_s, &binds[nbinds].c)) binds[nbinds++].kind = B_ALL;
    }
    if (*dev_s) {
        any = 1;
        if (nbinds < 48 && k_parse(dev_s, &binds[nbinds].c)) binds[nbinds++].kind = B_DEVICE;
    }
    int had_hold = hold_on;
    hold_on = 0;
    if (ptt_wanted()) {
        any = 1;
        hold_on = k_parse(c_str("ptt_shortcut", ""), &hold_combo);
    }
    if (had_hold && !hold_on) hold_release_all(); /* a binding that vanished counts as released */
    memset(k_wanted, 0, sizeof k_wanted);
    for (int i = 0; i < nbinds; i++) k_set(k_wanted, binds[i].c.code, 1);
    if (hold_on) k_set(k_wanted, hold_combo.code, 1);
    k_need_mods = nbinds > 0 || (hold_on && hold_combo.mods);
    if (any) {
        hk_listening = 1;
        if (wd_input < 0 && ino_fd >= 0 && !rt_getenv("MICWATCH_TEST_KEYS"))
            wd_input = rt_inotify_add(ino_fd, k_input_dir, MWI_CREATE | MWI_DELETE | MWI_ATTRIB | MWI_ONLYDIR);
        k_rescan();
        if (hold_down && !k_any_held(hold_combo.code)) hold_release_all();
    } else {
        hk_listening = 0;
        if (wd_input >= 0) rt_inotify_rm(ino_fd, wd_input), wd_input = -1;
        k_close_all();
        hold_release_all();
    }
    hk_update_status();
}

static void on_shortcut(struct bind *b)
{
    char text[600];
    struct rt_sb s;
    sb_init(&s, text, sizeof text);
    if (b->kind == B_APP) {
        int mute = !app_is_muted(b->app);
        set_app_mute(b->app, mute);
        shortcut_sound(mute);
        sb_add(&s, b->app), sb_add(&s, mute ? " muted" : " unmuted");
        hotkey_feedback(text);
    } else if (b->kind == B_ALL) {
        const char *apps[PA_MAX_OUT];
        int n = recording_apps(apps, PA_MAX_OUT);
        struct jv *rem = c_list("muted_apps");
        if (!n)
            for (struct jv *a = rem ? rem->first : 0; a && n < PA_MAX_OUT; a = a->next)
                if (a->type == J_STR) apps[n++] = a->s;
        if (!n) {
            hotkey_feedback("Nothing is recording");
            return;
        }
        /* copy the names: muting rewrites the config they point into */
        static char names[PA_MAX_OUT][PA_NAME];
        for (int i = 0; i < n; i++) pa_copy(names[i], apps[i], PA_NAME);
        int mute = 0;
        for (int i = 0; i < n; i++)
            if (!app_is_muted(names[i])) mute = 1;
        for (int i = 0; i < n; i++) set_app_mute(names[i], mute);
        shortcut_sound(mute);
        sb_add(&s, mute ? "Muted: " : "Unmuted: ");
        for (int i = 0; i < n; i++) sb_add(&s, i ? ", " : ""), sb_add(&s, names[i]);
        hotkey_feedback(text);
    } else {
        int mute = !mic_muted();
        set_mic_mute(mute);
        shortcut_sound(mute);
        hotkey_feedback(mute ? "Microphone muted" : "Microphone unmuted");
    }
}

struct k_event { long sec, usec; unsigned short type, code; int value; };

static void key_event(struct k_dev *d, const struct k_event *e)
{
    if (e->type == 0 && e->code == 3) { /* SYN_DROPPED: read the state again */
        k_sync_held(d);
        if (hold_down && !k_any_held(hold_combo.code)) hold_release_all();
        return;
    }
    if (e->type != 1) return;
    if (e->value == 0) {
        k_set(d->held, e->code, 0);
        /* a key came up: release the hold it triggers, whatever is still down */
        if (hold_on && hold_down && e->code == hold_combo.code) hold_release_all();
        return;
    }
    if (e->value != 1) return; /* 2 is auto repeat: it is already down */
    k_set(d->held, e->code, 1);
    unsigned active = k_active_mods();
    for (int i = 0; i < nbinds; i++)
        if (e->code == binds[i].c.code && active == binds[i].c.mods) {
            struct bind b = binds[i];
            on_shortcut(&b);
        }
    /* a hold only needs its modifiers present: you may hold Shift to run while you talk */
    if (hold_on && e->code == hold_combo.code && (hold_combo.mods & active) == hold_combo.mods && !hold_down) {
        hold_down = 1;
        on_hold(1);
    }
}
static void keys_read(int i)
{
    struct k_dev *d = &k_devs[i];
    struct k_event ev[64];
    for (;;) {
        rt_ssize n = rt_read(d->fd, ev, sizeof ev);
        if (n == -RT_EINTR) continue;
        if (n == -RT_EAGAIN) return;
        if (n <= 0) { /* unplugged: drop it and look again */
            rt_close(d->fd);
            k_devs[i] = k_devs[--k_ndev];
            if (hold_down && !k_any_held(hold_combo.code)) hold_release_all();
            t_rescan = now_ms() + 300;
            hk_update_status();
            return;
        }
        for (int k = 0; k < (int)(n / (rt_ssize)sizeof ev[0]); k++) key_event(d, &ev[k]);
        if (n < (rt_ssize)sizeof ev) return;
    }
}

/* ================================================================ D-Bus */
static struct db_conn sess;
static unsigned char rep_buf[24576], sig_buf[2048];
static char sni_name[64];
static int sni_shown;
static unsigned menu_rev = 1;
static unsigned char icon44[CV * CV * 4], icon22[(CV / 2) * (CV / 2) * 4];
static unsigned long shown_icon_hash;
static char tip_now[700], tip_sent[700];
static char tip_head_sent[400];
static long tip_sent_at;
static char activation_token[256];
static unsigned notify_serial, notify_id;
static int want_quit;

static void emit(const char *path, const char *iface, const char *member, const char *sig, const struct db_w *body)
{
    db_send(&sess, DB_SIGNAL, 0, 0, path, iface, member, 0, 0, sig, body);
}
static void bus_call_name(const char *member, int flags_arg)
{
    struct db_w w;
    dw_init(&w, sig_buf, sizeof sig_buf);
    dw_str(&w, sni_name);
    if (flags_arg) dw_u32(&w, 4); /* DBUS_NAME_FLAG_DO_NOT_QUEUE */
    db_call(&sess, 0, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", member,
            flags_arg ? "su" : "s", &w);
}
static void register_sni(void)
{
    struct db_w w;
    dw_init(&w, sig_buf, sizeof sig_buf);
    dw_str(&w, sni_name);
    db_call(&sess, 0, WATCHER, "/StatusNotifierWatcher", WATCHER, "RegisterStatusNotifierItem", "s", &w);
}
/* hide when idle: drop the name, so the panel removes the item for good */
static void sni_show(void)
{
    if (sni_shown) return;
    sni_shown = 1;
    bus_call_name("RequestName", 1);
    register_sni();
}
static void sni_hide(void)
{
    if (!sni_shown) return;
    sni_shown = 0;
    bus_call_name("ReleaseName", 0);
}

static void notify(const char *text)
{
    struct db_w w;
    dw_init(&w, sig_buf, sizeof sig_buf);
    dw_str(&w, "MicWatch");
    dw_u32(&w, notify_id);
    dw_str(&w, "audio-input-microphone");
    dw_str(&w, "MicWatch");
    dw_str(&w, text);
    unsigned a = dw_abegin(&w, 4);
    dw_aend(&w, a, 4);
    a = dw_abegin(&w, 8);
    dw_pad(&w, 8), dw_str(&w, "desktop-entry"), dw_var_s(&w, "micwatch");
    dw_pad(&w, 8), dw_str(&w, "transient"), dw_var_b(&w, 1);
    dw_aend(&w, a, 8);
    dw_u32(&w, 2000);
    notify_serial = db_call(&sess, 0, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                            "org.freedesktop.Notifications", "Notify", "susssasa{sv}i", &w);
}

/* ---------------------------------------------------------- status */
static void status_text(char *out, rt_size cap, int with_level)
{
    struct rt_sb s;
    sb_init(&s, out, cap);
    const char *apps[PA_MAX_OUT];
    int n = recording_apps(apps, PA_MAX_OUT);
    if (state == ST_IDLE) sb_add(&s, "Microphone idle");
    else sb_add(&s, state == ST_MUTED ? "Microphone muted" : state == ST_STANDBY ? "Mic open, below threshold"
                                                                                : "Microphone in use");
    if (state != ST_IDLE && n) {
        sb_add(&s, " · ");
        for (int i = 0; i < n; i++) sb_add(&s, i ? ", " : ""), sb_add(&s, apps[i]);
    }
    if (with_level && C.tip_level && state != ST_MUTED && (meter_running || preview)) {
        sb_add(&s, "\nLevel "), sb_round(&s, to_db(level));
        sb_add(&s, " dB, threshold "), sb_round(&s, C.thr_db), sb_add(&s, " dB");
    }
}
/* NewToolTip only when the text changed, and at most once a second when
 * all that changed is the level reading */
static void update_tooltip(void)
{
    char head[400];
    status_text(tip_now, sizeof tip_now, 1);
    if (rt_streq(tip_now, tip_sent)) return;
    status_text(head, sizeof head, 0);
    int has_level = 0;
    for (const char *p = tip_now; *p; p++)
        if (*p == '\n') has_level = 1;
    int sent_level = 0;
    for (const char *p = tip_sent; *p; p++)
        if (*p == '\n') sent_level = 1;
    long t = now_ms();
    if (rt_streq(head, tip_head_sent) && has_level == sent_level && t - tip_sent_at < 1000) return;
    memcpy(tip_sent, tip_now, sizeof tip_sent);
    memcpy(tip_head_sent, head, sizeof head);
    tip_sent_at = t;
    if (sni_shown) emit(SNI_PATH, "org.kde.StatusNotifierItem", "NewToolTip", "", 0);
}

/* $XDG_RUNTIME_DIR/micwatch/status, for the settings window */
static char status_last[1600];
static void status_write(void)
{
    if (!*p_status) return;
    char buf[1600];
    struct jw w = {buf, sizeof buf - 1, 0, 0};
    char num[24];
    struct rt_sb s;
    sb_init(&s, num, sizeof num);
    sb_num(&s, (unsigned long)rt_getpid());
    jw_s(&w, "{\n  \"pid\": "), jw_s(&w, num);
    jw_s(&w, ",\n  \"version\": \"" MW_VERSION "\"");
    jw_s(&w, ",\n  \"hotkeys_ok\": "), jw_s(&w, hk_ok ? "true" : "false");
    jw_s(&w, ",\n  \"hotkeys_message\": "), jw_str(&w, hk_msg);
    jw_s(&w, ",\n  \"ptt_running\": "), jw_s(&w, ptt_running ? "true" : "false");
    jw_s(&w, ",\n  \"ptt_talking\": "), jw_s(&w, ptt_talking() ? "true" : "false");
    jw_s(&w, ",\n  \"ptt_problem\": "), jw_str(&w, ptt_problem());
    jw_s(&w, "\n}\n");
    if (w.fail) return;
    buf[w.len] = 0;
    if (rt_streq(buf, status_last)) return;
    if (write_atomic(p_status, p_statustmp, buf, w.len) == 0) memcpy(status_last, buf, w.len + 1);
}
/* $XDG_RUNTIME_DIR/micwatch/level: the smoothed level and the state, only
 * while the settings window shows its live meter */
static int level_fd = -1;
static void level_write(void)
{
    if (level_fd < 0) return;
    char buf[40];
    struct rt_sb s;
    sb_init(&s, buf, sizeof buf);
    sb_fixed6(&s, level), sb_add(&s, " "), sb_add(&s, state_word[state]);
    while (s.len < 24) sb_add(&s, " ");
    sb_add(&s, "\n");
    rt_pwrite(level_fd, buf, s.len, 0);
}

/* ---------------------------------------------------------- painting */
static struct col colors(void)
{
    if (state == ST_IDLE) return C.idle;
    if (state == ST_MUTED) return C.muted;
    if (state == ST_STANDBY) return C.show_standby ? C.standby : C.idle;
    if (C.shade && C.thr_on) {
        double headroom = mw_max(3.0, mw_fabs(C.thr_db) * 0.5);
        double over = to_db(level) - C.thr_db;
        return blend(C.standby, C.active, mw_max(0.35, mw_min(1.0, over / headroom)));
    }
    return C.active;
}
static int style_uses_level(int s)
{
    return !(s == S_MIC || s == S_MIC_FILLED || s == S_MIC_ROUND || s == S_BADGE || s == S_MIC_STAND || s == S_MIC_HEX);
}
static double painted_key[24];
static int painted_valid;

static void paint(void)
{
    if (C.hide_idle && state == ST_IDLE) {
        sni_hide();
        return;
    }
    int was_shown = sni_shown;
    sni_show();
    struct anim st = state == ST_ACTIVE ? anim_state(C.anim, phase, level)
                   : state == ST_MUTED ? anim_plain(1)
                   : anim_plain(state == ST_STANDBY ? 0.85 : 0.75);
    int metering = meter_running || preview;
    double lv = metering ? level : state == ST_ACTIVE ? 0.28 : 0.0;
    struct col c = colors();
    /* the drawing only depends on these: skip it when none moved */
    double key[24] = {C.style, c.r, c.g, c.b, c.a, style_uses_level(C.style) ? lv : 0, C.size,
                      state == ST_MUTED, st.scale, st.sx, st.sy, st.alpha, st.glow, st.rot, st.dx, st.dy,
                      st.ripple, st.hue, st.glitch, st.glitch > 0.01 ? st.phase : 0, 0, 0, 0, 0};
    if (painted_valid && was_shown && !memcmp(key, painted_key, sizeof key)) return;
    memcpy(painted_key, key, sizeof key);
    painted_valid = 1;
    render_icon(C.style, c, lv, &st, C.size, state == ST_MUTED);
    export_pixmaps(icon44, icon22);
    unsigned long h = hash_bytes(icon44, sizeof icon44, hash_bytes(icon22, sizeof icon22, 1469598103934665603UL));
    if (h != shown_icon_hash || !was_shown) {
        shown_icon_hash = h;
        if (was_shown) emit(SNI_PATH, "org.kde.StatusNotifierItem", "NewIcon", "", 0);
    }
}

static void sync_animation(void)
{
    /* only the phase needs a clock; level driven drawing repaints when the
     * level moves, which the meter already wakes us up for */
    int animated = state == ST_ACTIVE && C.anim != A_NONE;
    if (animated) {
        if (!t_anim) {
            last_tick = now_ms();
            t_anim = last_tick + 1000 / C.fps;
        }
    } else {
        t_anim = 0;
        phase = 0;
    }
}
static void anim_tick(void)
{
    long t = now_ms();
    double dt = (double)(t - last_tick) / 1000.0;
    last_tick = t;
    phase = mw_frac(phase + dt * C.speed * 0.8);
    t_anim = t + 1000 / C.fps;
    evaluate(0);
    paint();
}

static void evaluate(int force)
{
    int s;
    if (!ncnt) s = muted_now() ? ST_MUTED : ST_IDLE; /* a hard muted mic shows even when idle */
    else if (muted_now()) s = ST_MUTED;
    else if (!C.thr_on) s = ST_ACTIVE;
    else {
        int above = to_db(level) >= C.thr_db;
        s = above || (double)(now_ms() - last_above) / 1000.0 <= C.hold ? ST_ACTIVE : ST_STANDBY;
    }
    int changed = s != state;
    state = s;
    if (changed) {
        sync_animation();
        level_write();
    }
    update_tooltip();
    if (changed || force || !t_anim) paint();
}

static const char *wanted_meter_target(void)
{
    if (preview) return preferred_source();
    if (ncnt && C.thr_on && !muted_now()) return preferred_source();
    return 0;
}
static void refresh_all(void)
{
    const char *target = wanted_meter_target();
    t_meter_retry = 0;
    if (target) {
        meter_start(target);
    } else if (meter_running) {
        meter_stop();
        level = 0;
        level_write();
    }
    evaluate(1);
}

/* ---------------------------------------------------------- the menu */
enum {
    MI_ROOT, MI_STATUS, MI_SEP1, MI_MIC, MI_PTT, MI_SEP2, MI_SEP3, MI_DEVONE, MI_DEVSUB, MI_SEP4,
    MI_SETTINGS, MI_AUTO, MI_UPDATES, MI_ABOUT, MI_SEP5, MI_QUIT, MI_FIXED
};
enum { MK_FIXED, MK_APP, MK_UNMUTE, MK_DEVICE };
struct mitem {
    int id, parent, fixed, kind;
    signed char toggle; /* -1 plain, 0 or 1 checkmark */
    char enabled, sep, sub;
    const char *icon;
    char label[220], arg[PA_NAME];
};
#define MAX_ITEMS 160
static struct mitem menu[MAX_ITEMS], build[MAX_ITEMS];
static int nmenu, nbuild, dyn_id = 1000;

static int autostart_enabled(void);

/* '_' marks a mnemonic in dbusmenu labels */
static void label_set(char *dst, rt_size cap, const char *a, const char *b, const char *c)
{
    rt_size n = 0;
    const char *parts[3] = {a, b, c};
    for (int k = 0; k < 3; k++)
        for (const char *p = parts[k]; p && *p; p++) {
            int twice = *p == '_';
            if (n + 1 + (rt_size)twice >= cap) break;
            dst[n++] = *p;
            if (twice) dst[n++] = '_';
        }
    if (n >= cap) n = cap - 1;
    while (n > 0 && ((unsigned char)dst[n] & 0xc0) == 0x80 && n < cap - 1 && 0) n--;
    dst[n] = 0;
}
static struct mitem *add_item(int fixed, int kind, int parent)
{
    if (nbuild == MAX_ITEMS) return 0;
    struct mitem *m = &build[nbuild++];
    memset(m, 0, sizeof *m);
    m->fixed = fixed, m->kind = kind, m->parent = parent, m->toggle = -1, m->enabled = 1;
    return m;
}
static void add_sep(int fixed)
{
    struct mitem *m = add_item(fixed, MK_FIXED, MI_ROOT);
    if (m) m->sep = 1;
}

/* the app list changes as programs start and stop recording */
static int menu_rebuild(void)
{
    nbuild = 0;
    struct mitem *m;
    char text[700];
    status_text(text, sizeof text, 1);
    if ((m = add_item(MI_STATUS, MK_FIXED, MI_ROOT))) {
        /* "  ·  " between the lines, like the 1.x menu */
        char flat[760];
        struct rt_sb s;
        sb_init(&s, flat, sizeof flat);
        for (const char *p = text; *p; p++) {
            if (*p == '\n') sb_add(&s, "  ·  ");
            else {
                char one[2] = {*p, 0};
                sb_add(&s, one);
            }
        }
        label_set(m->label, sizeof m->label, flat, 0, 0);
        m->enabled = 0;
    }
    add_sep(MI_SEP1);
    if ((m = add_item(MI_MIC, MK_FIXED, MI_ROOT))) {
        label_set(m->label, sizeof m->label, "Mute Mic", 0, 0);
        m->toggle = (signed char)mic_muted();
        m->icon = "microphone-sensitivity-muted";
    }
    const char *ptt_key = c_str("ptt_shortcut", "");
    if (*ptt_key && (m = add_item(MI_PTT, MK_FIXED, MI_ROOT))) {
        label_set(m->label, sizeof m->label, C.ptt_talk_mode ? "Push to talk, hold " : "Push to mute, hold ",
                  ptt_key, 0);
        m->toggle = (signed char)C.ptt_enabled;
    }
    add_sep(MI_SEP2);
    const char *apps[PA_MAX_OUT];
    int napps = recording_apps(apps, PA_MAX_OUT);
    for (int i = 0; i < napps; i++)
        if ((m = add_item(0, MK_APP, MI_ROOT))) {
            label_set(m->label, sizeof m->label, "Mute ", apps[i], 0);
            int any = 0, allm = 1;
            for (int k = 0; k < nall; k++)
                if (rt_streq(all[k]->app, apps[i])) any = 1, allm &= all[k]->muted;
            m->toggle = (signed char)(any && allm);
            pa_copy(m->arg, apps[i], PA_NAME);
        }
    struct jv *rem = c_list("muted_apps");
    int nrem = 0;
    for (struct jv *a = rem ? rem->first : 0; a; a = a->next) {
        if (a->type != J_STR) continue;
        nrem++;
        int recording = 0;
        for (int i = 0; i < napps; i++)
            if (rt_streq(apps[i], a->s)) recording = 1;
        if (!recording && (m = add_item(0, MK_UNMUTE, MI_ROOT))) {
            label_set(m->label, sizeof m->label, "Unmute ", a->s, " (remembered)");
            pa_copy(m->arg, a->s, PA_NAME);
        }
    }
    if (napps || nrem) add_sep(MI_SEP3);
    struct pa_src *devs[PA_MAX_SRC];
    int nd = input_devices(devs, C.include_virtual);
    const char *def = preferred_source();
    if (nd == 1 && (m = add_item(MI_DEVONE, MK_DEVICE, MI_ROOT))) {
        label_set(m->label, sizeof m->label, "Mute ", devs[0]->desc, 0);
        m->toggle = (signed char)devs[0]->muted;
        pa_copy(m->arg, devs[0]->name, PA_NAME);
    } else if (nd > 1) {
        if ((m = add_item(MI_DEVSUB, MK_FIXED, MI_ROOT))) {
            label_set(m->label, sizeof m->label, "Microphone devices", 0, 0);
            m->sub = 1;
        }
        for (int i = 0; i < nd; i++)
            if ((m = add_item(0, MK_DEVICE, MI_DEVSUB))) {
                int in_use = 0;
                for (int k = 0; k < ncnt; k++)
                    if (cnt[k]->source == devs[i]->index) in_use = 1;
                const char *mark = in_use ? "  (in use)" : rt_streq(devs[i]->name, def) ? "  (default)" : "";
                label_set(m->label, sizeof m->label, "Mute ", devs[i]->desc, mark);
                m->toggle = (signed char)devs[i]->muted;
                pa_copy(m->arg, devs[i]->name, PA_NAME);
            }
    }
    add_sep(MI_SEP4);
    if ((m = add_item(MI_SETTINGS, MK_FIXED, MI_ROOT))) label_set(m->label, sizeof m->label, "Settings…", 0, 0);
    if ((m = add_item(MI_AUTO, MK_FIXED, MI_ROOT))) {
        label_set(m->label, sizeof m->label, "Start on login", 0, 0);
        m->toggle = (signed char)autostart_enabled();
    }
    if ((m = add_item(MI_UPDATES, MK_FIXED, MI_ROOT))) label_set(m->label, sizeof m->label, "Check for updates…", 0, 0);
    if ((m = add_item(MI_ABOUT, MK_FIXED, MI_ROOT))) label_set(m->label, sizeof m->label, "About MicWatch", 0, 0);
    add_sep(MI_SEP5);
    if ((m = add_item(MI_QUIT, MK_FIXED, MI_ROOT))) label_set(m->label, sizeof m->label, "Quit", 0, 0);

    /* the same menu as before keeps its ids and revision */
    int same = nbuild == nmenu;
    for (int i = 0; same && i < nbuild; i++) {
        struct mitem *a = &build[i], *b = &menu[i];
        same = a->fixed == b->fixed && a->kind == b->kind && a->parent == b->parent && a->toggle == b->toggle &&
               a->enabled == b->enabled && a->sep == b->sep && a->sub == b->sub && a->icon == b->icon &&
               rt_streq(a->label, b->label) && rt_streq(a->arg, b->arg);
    }
    if (same) return 0;
    for (int i = 0; i < nbuild; i++) build[i].id = build[i].fixed ? build[i].fixed : dyn_id++;
    if (dyn_id > 1000000000) dyn_id = 1000;
    memcpy(menu, build, sizeof menu[0] * (rt_size)nbuild);
    nmenu = nbuild;
    menu_rev++;
    return 1;
}
static struct mitem *item_by_id(int id)
{
    for (int i = 0; i < nmenu; i++)
        if (menu[i].id == id) return &menu[i];
    return 0;
}

static void dict_s(struct db_w *w, const char *k, const char *v) { dw_pad(w, 8), dw_str(w, k), dw_var_s(w, v); }
static void dict_i(struct db_w *w, const char *k, int v) { dw_pad(w, 8), dw_str(w, k), dw_var_i(w, v); }
static void dict_b(struct db_w *w, const char *k, int v) { dw_pad(w, 8), dw_str(w, k), dw_var_b(w, v); }

/* one property as a variant (key given) or all of them as a{sv} */
static int item_props(struct db_w *w, int id, const char *key)
{
    struct mitem *m = id == MI_ROOT ? 0 : item_by_id(id);
    if (id != MI_ROOT && !m) return 0;
    struct { const char *k; char t; const char *s; int i; } p[8];
    int n = 0;
    if (!m || m->sub) p[n++] = (typeof(p[0])){"children-display", 's', "submenu", 0};
    if (m && m->sep) p[n++] = (typeof(p[0])){"type", 's', "separator", 0};
    if (m && !m->sep) p[n++] = (typeof(p[0])){"label", 's', m->label, 0};
    if (m && !m->enabled) p[n++] = (typeof(p[0])){"enabled", 'b', 0, 0};
    if (m && m->toggle >= 0) {
        p[n++] = (typeof(p[0])){"toggle-type", 's', "checkmark", 0};
        p[n++] = (typeof(p[0])){"toggle-state", 'i', 0, m->toggle};
    }
    if (m && m->icon) p[n++] = (typeof(p[0])){"icon-name", 's', m->icon, 0};
    unsigned a = 0;
    if (!key) a = dw_abegin(w, 8);
    for (int i = 0; i < n; i++) {
        if (key && !rt_streq(key, p[i].k)) continue;
        if (!key) {
            if (p[i].t == 's') dict_s(w, p[i].k, p[i].s);
            else if (p[i].t == 'i') dict_i(w, p[i].k, p[i].i);
            else dict_b(w, p[i].k, p[i].i);
            continue;
        }
        if (p[i].t == 's') dw_var_s(w, p[i].s);
        else if (p[i].t == 'i') dw_var_i(w, p[i].i);
        else dw_var_b(w, p[i].i);
        return 1;
    }
    if (key) return 0;
    dw_aend(w, a, 8);
    return 1;
}
static void put_item(struct db_w *w, int id, int depth)
{
    dw_pad(w, 8);
    dw_u32(w, (unsigned)id);
    item_props(w, id, 0);
    unsigned a = dw_abegin(w, 1);
    if (depth != 0)
        for (int i = 0; i < nmenu; i++)
            if (menu[i].parent == id && menu[i].id != id) {
                dw_sig(w, "(ia{sv}av)");
                put_item(w, menu[i].id, depth > 0 ? depth - 1 : -1);
            }
    dw_aend(w, a, 1);
}

/* ---------------------------------------------------------- actions */
static int autostart_enabled(void)
{
    char buf[4096];
    if (!*p_auto || k_read_file(p_auto, buf, sizeof buf) < 0) return 0;
    for (char *line = buf; *line;) {
        char *eol = line;
        while (*eol && *eol != '\n') eol++;
        char *eq = line;
        while (eq < eol && *eq != '=') eq++;
        if (eq < eol) {
            const char *k, *v;
            rt_size kn, vn;
            char kb[64], vb[64];
            rt_size kl = (rt_size)(eq - line) < 63 ? (rt_size)(eq - line) : 63;
            rt_size vl = (rt_size)(eol - eq - 1) < 63 ? (rt_size)(eol - eq - 1) : 63;
            memcpy(kb, line, kl), kb[kl] = 0;
            memcpy(vb, eq + 1, vl), vb[vl] = 0;
            trim(kb, &k, &kn), trim(vb, &v, &vn);
            if (k_streq_n(k, kn, "Hidden") && ieq_n(v, vn, "true")) return 0;
            if (k_streq_n(k, kn, "X-GNOME-Autostart-enabled") && ieq_n(v, vn, "false")) return 0;
        }
        line = *eol ? eol + 1 : eol;
    }
    return 1;
}
/* how to start this same installation again */
static void exec_line(struct rt_sb *s)
{
    char local[420];
    const char *home = rt_getenv("HOME"), *appimage = rt_getenv("APPIMAGE");
    const char *cmd = self_exe;
    if (appimage && *appimage == '/') cmd = appimage;
    else if (home) {
        path_join(local, sizeof local, home, "/.local/bin/micwatch");
        if (*local && rt_access(local, 1) == 0 && !rt_startswith(self_exe, "/usr/")) cmd = local;
    }
    int quote = 0;
    for (const char *p = cmd; *p; p++)
        if (*p == ' ' || *p == '"' || *p == '\'' || *p == '\\' || *p == '$' || *p == '`') quote = 1;
    if (!quote) {
        sb_add(s, cmd);
        return;
    }
    sb_add(s, "\"");
    for (const char *p = cmd; *p; p++) {
        char one[3] = {'\\', *p, 0};
        sb_add(s, (*p == '"' || *p == '`' || *p == '$' || *p == '\\') ? one : one + 1);
    }
    sb_add(s, "\"");
}
static void set_autostart(int on)
{
    if (!*p_auto) return;
    if (!on) {
        rt_unlink(p_auto);
        return;
    }
    char text[2048];
    struct rt_sb s;
    sb_init(&s, text, sizeof text);
    sb_add(&s, "[Desktop Entry]\nType=Application\nName=MicWatch\nGenericName=Microphone Indicator\n"
               "Comment=Tray indicator that lights up when the microphone is in use\nExec=");
    exec_line(&s);
    sb_add(&s, "\nIcon=audio-input-microphone\nTerminal=false\nNoDisplay=false\nHidden=false\n"
               "X-GNOME-Autostart-enabled=true\nX-KDE-autostart-after=panel\nStartupNotify=false\n");
    if (!s.ok) return;
    mkdir_p(p_autodir);
    char tmp[440];
    path_join(tmp, sizeof tmp, p_auto, ".tmp");
    write_atomic(p_auto, tmp, text, s.len);
}

static int child_pids[16];
static void spawn_settings(const char *arg)
{
    if (!*settings_exe) {
        notify("The settings window is not installed (micwatch-settings).");
        return;
    }
    static char *envp[512];
    static char token_env[300];
    int n = 0;
    for (char **e = rt_envp; e && *e && n < 500; e++)
        if (!rt_startswith(*e, "XDG_ACTIVATION_TOKEN=") && !rt_startswith(*e, "DESKTOP_STARTUP_ID=")) envp[n++] = *e;
    if (*activation_token) {
        struct rt_sb s;
        sb_init(&s, token_env, sizeof token_env);
        sb_add(&s, "XDG_ACTIVATION_TOKEN="), sb_add(&s, activation_token);
        if (s.ok) envp[n++] = token_env;
    }
    envp[n] = 0;
    char *argv[3] = {"micwatch-settings", (char *)arg, 0};
    int pid = rt_fork();
    if (pid == 0) {
        unsigned long none = 0;
        rt_sigmask(RT_SIG_SETMASK, &none);
        rt_setsid();
        rt_execve(settings_exe, argv, envp);
        rt_exit(127);
    }
    activation_token[0] = 0;
    for (int i = 0; pid > 0 && i < 16; i++)
        if (!child_pids[i]) {
            child_pids[i] = pid;
            break;
        }
}
static void reap_children(void)
{
    int st;
    while (rt_wait(-1, &st, RT_WNOHANG) > 0) {
    }
}

static void quit_soon(void) { want_quit = 1; }

static void on_click(int id)
{
    struct mitem *m = item_by_id(id);
    if (!m || m->sep || !m->enabled) return;
    int checked = m->toggle == 1;
    char arg[PA_NAME];
    pa_copy(arg, m->arg, PA_NAME);
    if (m->kind == MK_APP) set_app_mute(arg, !checked);
    else if (m->kind == MK_UNMUTE) set_app_mute(arg, 0);
    else if (m->kind == MK_DEVICE) set_device_mute(arg, !checked);
    else
        switch (m->fixed) {
        case MI_MIC: set_mic_mute(!checked); break;
        case MI_PTT: {
            extern void set_ptt_enabled(int);
            set_ptt_enabled(!checked);
            break;
        }
        case MI_SETTINGS: spawn_settings(0); break;
        case MI_AUTO: set_autostart(!checked); break;
        case MI_UPDATES: spawn_settings("--check-updates"); break;
        case MI_ABOUT: spawn_settings("--about"); break;
        case MI_QUIT: quit_soon(); break;
        }
}

static int ptt_set_value;
static void edit_ptt(struct jdoc *d, struct jv *root) { jset(root, "ptt_enabled", jnew(d, ptt_set_value ? J_TRUE : J_FALSE)); }
void set_ptt_enabled(int on)
{
    ptt_set_value = on;
    cfg_update(edit_ptt); /* conf_changed() applies shortcuts and push to talk */
}

/* ---------------------------------------------------------- SNI glue */
#define STD_IFACES                                                                           \
    "<interface name=\"org.freedesktop.DBus.Properties\">"                                   \
    "<method name=\"Get\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>" \
    "<arg type=\"v\" direction=\"out\"/></method>"                                           \
    "<method name=\"GetAll\"><arg type=\"s\" direction=\"in\"/>"                             \
    "<arg type=\"a{sv}\" direction=\"out\"/></method>"                                       \
    "<method name=\"Set\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>" \
    "<arg type=\"v\" direction=\"in\"/></method>"                                            \
    "<signal name=\"PropertiesChanged\"><arg type=\"s\"/><arg type=\"a{sv}\"/><arg type=\"as\"/></signal>" \
    "</interface>"                                                                           \
    "<interface name=\"org.freedesktop.DBus.Introspectable\"><method name=\"Introspect\">"   \
    "<arg type=\"s\" direction=\"out\"/></method></interface>"                               \
    "<interface name=\"org.freedesktop.DBus.Peer\"><method name=\"Ping\"/>"                  \
    "<method name=\"GetMachineId\"><arg type=\"s\" direction=\"out\"/></method></interface>"
#define XML_HEAD                                                                             \
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\" "      \
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n<node>"
#define P(n, t) "<property name=\"" n "\" type=\"" t "\" access=\"read\"/>"
#define XY "<arg type=\"i\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/>"

static const char xml_root[] = XML_HEAD STD_IFACES "<node name=\"StatusNotifierItem\"/><node name=\"MenuBar\"/></node>";
static const char xml_sni[] = XML_HEAD STD_IFACES
    "<interface name=\"org.kde.StatusNotifierItem\">"
    P("Category", "s") P("Id", "s") P("Title", "s") P("Status", "s") P("WindowId", "i")
    P("IconThemePath", "s") P("Menu", "o") P("ItemIsMenu", "b") P("IconName", "s")
    P("IconPixmap", "a(iiay)") P("OverlayIconName", "s") P("OverlayIconPixmap", "a(iiay)")
    P("AttentionIconName", "s") P("AttentionIconPixmap", "a(iiay)") P("AttentionMovieName", "s")
    P("ToolTip", "(sa(iiay)ss)")
    "<method name=\"ContextMenu\">" XY "</method><method name=\"Activate\">" XY "</method>"
    "<method name=\"SecondaryActivate\">" XY "</method>"
    "<method name=\"Scroll\"><arg type=\"i\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/></method>"
    "<method name=\"ProvideXdgActivationToken\"><arg type=\"s\" direction=\"in\"/></method>"
    "<signal name=\"NewTitle\"/><signal name=\"NewIcon\"/><signal name=\"NewAttentionIcon\"/>"
    "<signal name=\"NewOverlayIcon\"/><signal name=\"NewToolTip\"/>"
    "<signal name=\"NewStatus\"><arg type=\"s\"/></signal></interface></node>";
static const char xml_menu[] = XML_HEAD STD_IFACES
    "<interface name=\"com.canonical.dbusmenu\">"
    P("Version", "u") P("TextDirection", "s") P("Status", "s") P("IconThemePath", "as")
    "<method name=\"GetLayout\"><arg type=\"i\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/>"
    "<arg type=\"as\" direction=\"in\"/><arg type=\"u\" direction=\"out\"/>"
    "<arg type=\"(ia{sv}av)\" direction=\"out\"/></method>"
    "<method name=\"GetGroupProperties\"><arg type=\"ai\" direction=\"in\"/>"
    "<arg type=\"as\" direction=\"in\"/><arg type=\"a(ia{sv})\" direction=\"out\"/></method>"
    "<method name=\"GetProperty\"><arg type=\"i\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>"
    "<arg type=\"v\" direction=\"out\"/></method>"
    "<method name=\"Event\"><arg type=\"i\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>"
    "<arg type=\"v\" direction=\"in\"/><arg type=\"u\" direction=\"in\"/></method>"
    "<method name=\"EventGroup\"><arg type=\"a(isvu)\" direction=\"in\"/>"
    "<arg type=\"ai\" direction=\"out\"/></method>"
    "<method name=\"AboutToShow\"><arg type=\"i\" direction=\"in\"/>"
    "<arg type=\"b\" direction=\"out\"/></method>"
    "<method name=\"AboutToShowGroup\"><arg type=\"ai\" direction=\"in\"/>"
    "<arg type=\"ai\" direction=\"out\"/><arg type=\"ai\" direction=\"out\"/></method>"
    "<signal name=\"ItemsPropertiesUpdated\"><arg type=\"a(ia{sv})\"/><arg type=\"a(ia{sv}as)\"/></signal>"
    "<signal name=\"LayoutUpdated\"><arg type=\"u\"/><arg type=\"i\"/></signal>"
    "<signal name=\"ItemActivationRequested\"><arg type=\"i\"/><arg type=\"u\"/></signal>"
    "</interface></node>";

static const char *const sni_props[] = {
    "Category", "Id", "Title", "Status", "WindowId", "IconThemePath", "Menu", "ItemIsMenu",
    "IconName", "IconPixmap", "OverlayIconName", "OverlayIconPixmap", "AttentionIconName",
    "AttentionIconPixmap", "AttentionMovieName", "ToolTip", 0};
static const char *const menu_props[] = {"Version", "TextDirection", "Status", "IconThemePath", 0};

static void put_pixmap(struct db_w *w, int size, const unsigned char *px)
{
    dw_pad(w, 8);
    dw_u32(w, (unsigned)size);
    dw_u32(w, (unsigned)size);
    dw_u32(w, (unsigned)(size * size * 4));
    dw_put(w, px, (unsigned)(size * size * 4));
}
static int sni_prop(struct db_w *w, const char *n)
{
    if (rt_streq(n, "Category")) dw_var_s(w, "ApplicationStatus");
    else if (rt_streq(n, "Id")) dw_var_s(w, "MicWatch");
    else if (rt_streq(n, "Title")) dw_var_s(w, "MicWatch");
    else if (rt_streq(n, "Status")) dw_var_s(w, "Active");
    else if (rt_streq(n, "WindowId")) dw_var_i(w, 0);
    else if (rt_streq(n, "Menu")) dw_var_o(w, MENU_PATH);
    else if (rt_streq(n, "ItemIsMenu")) dw_var_b(w, 0);
    else if (rt_streq(n, "IconName") || rt_streq(n, "IconThemePath") || rt_streq(n, "OverlayIconName") ||
             rt_streq(n, "AttentionIconName") || rt_streq(n, "AttentionMovieName"))
        dw_var_s(w, "");
    else if (rt_streq(n, "IconPixmap")) {
        dw_sig(w, "a(iiay)");
        unsigned a = dw_abegin(w, 8);
        put_pixmap(w, CV / 2, icon22);
        put_pixmap(w, CV, icon44);
        dw_aend(w, a, 8);
    } else if (rt_streq(n, "OverlayIconPixmap") || rt_streq(n, "AttentionIconPixmap"))
        dw_sig(w, "a(iiay)"), dw_empty_pixmaps(w);
    else if (rt_streq(n, "ToolTip")) {
        dw_sig(w, "(sa(iiay)ss)");
        dw_pad(w, 8);
        dw_str(w, "");
        dw_empty_pixmaps(w);
        dw_str(w, "MicWatch");
        dw_str(w, tip_sent);
    } else
        return 0;
    return 1;
}
static int menu_prop(struct db_w *w, const char *n)
{
    if (rt_streq(n, "Version")) dw_sig(w, "u"), dw_u32(w, 3);
    else if (rt_streq(n, "TextDirection")) dw_var_s(w, "ltr");
    else if (rt_streq(n, "Status")) dw_var_s(w, "normal");
    else if (rt_streq(n, "IconThemePath")) {
        dw_sig(w, "as");
        unsigned a = dw_abegin(w, 4);
        dw_aend(w, a, 4);
    } else
        return 0;
    return 1;
}

static void reply(struct db_msg *m, const char *sig, const struct db_w *w)
{
    if (m->flags & DB_NO_REPLY) return;
    db_send(&sess, DB_RETURN, 0, m->sender, 0, 0, 0, m->serial, 0, sig, w);
}
static void reply_error(struct db_msg *m, const char *name, const char *text)
{
    struct db_w w;
    if (m->flags & DB_NO_REPLY) return;
    dw_init(&w, sig_buf, sizeof sig_buf);
    dw_str(&w, text);
    db_send(&sess, DB_ERROR, 0, m->sender, 0, 0, 0, m->serial, name, "s", &w);
}

static void handle_properties(struct db_msg *m, int sni, struct db_r *r, struct db_w *w)
{
    const char *want_iface = sni ? "org.kde.StatusNotifierItem" : "com.canonical.dbusmenu";
    int (*one)(struct db_w *, const char *) = sni ? sni_prop : menu_prop;
    const char *const *list = sni ? sni_props : menu_props;
    if (rt_streq(m->member, "Get") && rt_streq(m->sig, "ss")) {
        const char *iface = dr_str(r), *name = dr_str(r);
        if (*iface && !rt_streq(iface, want_iface))
            reply_error(m, "org.freedesktop.DBus.Error.UnknownInterface", "Unknown interface");
        else if (one(w, name))
            reply(m, "v", w);
        else
            reply_error(m, "org.freedesktop.DBus.Error.UnknownProperty", "Unknown property");
    } else if (rt_streq(m->member, "GetAll") && rt_streq(m->sig, "s")) {
        const char *iface = dr_str(r);
        unsigned a = dw_abegin(w, 8);
        if (!*iface || rt_streq(iface, want_iface))
            for (int i = 0; list[i]; i++) {
                dw_pad(w, 8);
                dw_str(w, list[i]);
                one(w, list[i]);
            }
        dw_aend(w, a, 8);
        reply(m, "a{sv}", w);
    } else if (rt_streq(m->member, "Set")) {
        reply_error(m, "org.freedesktop.DBus.Error.PropertyReadOnly", "Properties are read only");
    } else {
        reply_error(m, "org.freedesktop.DBus.Error.UnknownMethod", "Unknown method");
    }
}

static void handle_menu(struct db_msg *m, struct db_r *r, struct db_w *w)
{
    const char *mb = m->member, *sig = m->sig;
    if (!nmenu) menu_rebuild();
    if (rt_streq(mb, "GetLayout") && rt_streq(sig, "iias")) {
        int parent = (int)dr_u32(r), depth = (int)dr_u32(r);
        if (parent != MI_ROOT && !item_by_id(parent)) {
            reply_error(m, "org.freedesktop.DBus.Error.InvalidArgs", "Unknown menu item");
            return;
        }
        dw_u32(w, menu_rev);
        put_item(w, parent, depth);
        reply(m, "u(ia{sv}av)", w);
    } else if (rt_streq(mb, "GetGroupProperties") && rt_streq(sig, "aias")) {
        unsigned n = dr_u32(r), end = r->pos + n;
        unsigned a = dw_abegin(w, 8);
        if (!r->err && n <= r->len - r->pos) {
            if (!n)
                for (int i = 0; i < nmenu; i++) dw_pad(w, 8), dw_u32(w, (unsigned)menu[i].id), item_props(w, menu[i].id, 0);
            while (!r->err && r->pos < end) {
                int id = (int)dr_u32(r);
                if (!r->err && (id == MI_ROOT || item_by_id(id))) dw_pad(w, 8), dw_u32(w, (unsigned)id), item_props(w, id, 0);
            }
        }
        dw_aend(w, a, 8);
        reply(m, "a(ia{sv})", w);
    } else if (rt_streq(mb, "GetProperty") && rt_streq(sig, "is")) {
        int id = (int)dr_u32(r);
        const char *name = dr_str(r);
        if (!r->err && item_props(w, id, name)) reply(m, "v", w);
        else reply_error(m, "org.freedesktop.DBus.Error.InvalidArgs", "Unknown property");
    } else if (rt_streq(mb, "Event") && rt_streq(sig, "isvu")) {
        int id = (int)dr_u32(r);
        int clicked = rt_streq(dr_str(r), "clicked") && !r->err;
        reply(m, "", 0);
        if (clicked) on_click(id);
    } else if (rt_streq(mb, "EventGroup") && rt_streq(sig, "a(isvu)")) {
        int clicks[8], nc = 0;
        unsigned n = dr_u32(r);
        if (!r->err && !dr_pad(r, 8) && n <= r->len - r->pos) {
            unsigned end = r->pos + n;
            while (!r->err && r->pos < end) {
                dr_pad(r, 8);
                int id = (int)dr_u32(r);
                int clicked = rt_streq(dr_str(r), "clicked");
                dr_skip(r, "v", 0);
                dr_u32(r);
                if (!r->err && clicked && nc < 8) clicks[nc++] = id;
            }
        }
        unsigned a = dw_abegin(w, 4);
        dw_aend(w, a, 4);
        reply(m, "ai", w);
        for (int i = 0; i < nc; i++) on_click(clicks[i]);
    } else if (rt_streq(mb, "AboutToShow") && rt_streq(sig, "i")) {
        dw_u32(w, (unsigned)menu_rebuild());
        reply(m, "b", w);
    } else if (rt_streq(mb, "AboutToShowGroup") && rt_streq(sig, "ai")) {
        int changed = menu_rebuild();
        unsigned a = dw_abegin(w, 4);
        if (changed) dw_u32(w, 0);
        dw_aend(w, a, 4);
        a = dw_abegin(w, 4);
        dw_aend(w, a, 4);
        reply(m, "aiai", w);
    } else {
        reply_error(m, "org.freedesktop.DBus.Error.UnknownMethod", "Unknown method");
    }
}

static void handle_call(struct db_msg *m)
{
    struct db_w w;
    struct db_r r = {m->body, m->body_len, 0, 0};
    const char *ifc = m->iface ? m->iface : "", *mb = m->member;
    int sni = rt_streq(m->path, SNI_PATH), isme = rt_streq(m->path, MENU_PATH);
    dw_init(&w, rep_buf, sizeof rep_buf);
    if (rt_streq(ifc, "org.freedesktop.DBus.Peer") || (!*ifc && (rt_streq(mb, "Ping") || rt_streq(mb, "GetMachineId")))) {
        if (rt_streq(mb, "Ping")) {
            reply(m, "", 0);
        } else if (rt_streq(mb, "GetMachineId")) {
            char id[64];
            int n = k_read_file("/etc/machine-id", id, sizeof id);
            while (n > 0 && (id[n - 1] == '\n' || id[n - 1] == ' ')) id[--n] = 0;
            dw_str(&w, n > 0 ? id : "");
            reply(m, "s", &w);
        } else {
            reply_error(m, "org.freedesktop.DBus.Error.UnknownMethod", "Unknown method");
        }
    } else if (rt_streq(mb, "Introspect") && (!*ifc || rt_streq(ifc, "org.freedesktop.DBus.Introspectable"))) {
        dw_str(&w, sni ? xml_sni : isme ? xml_menu : rt_streq(m->path, "/") ? xml_root : XML_HEAD "</node>");
        reply(m, "s", &w);
    } else if (!sni && !isme) {
        reply_error(m, "org.freedesktop.DBus.Error.UnknownObject", "No such object");
    } else if (rt_streq(ifc, "org.freedesktop.DBus.Properties") ||
               (!*ifc && (rt_streq(mb, "Get") || rt_streq(mb, "GetAll") || rt_streq(mb, "Set")))) {
        handle_properties(m, sni, &r, &w);
    } else if (sni && (!*ifc || rt_streq(ifc, "org.kde.StatusNotifierItem"))) {
        if (rt_streq(mb, "ProvideXdgActivationToken") && rt_streq(m->sig, "s")) {
            const char *t = dr_str(&r);
            if (!r.err) pa_copy(activation_token, t, sizeof activation_token);
            reply(m, "", 0);
        } else if (rt_streq(mb, "Activate")) {
            reply(m, "", 0);
            spawn_settings(0);
        } else if (rt_streq(mb, "SecondaryActivate") || rt_streq(mb, "ContextMenu") || rt_streq(mb, "Scroll")) {
            reply(m, "", 0);
        } else {
            reply_error(m, "org.freedesktop.DBus.Error.UnknownMethod", "Unknown method");
        }
    } else if (isme && (!*ifc || rt_streq(ifc, "com.canonical.dbusmenu"))) {
        handle_menu(m, &r, &w);
    } else {
        reply_error(m, "org.freedesktop.DBus.Error.UnknownInterface", "Unknown interface");
    }
}

static void on_session_msg(struct db_conn *c, struct db_msg *m)
{
    (void)c;
    if (m->type == DB_CALL) {
        handle_call(m);
    } else if (m->type == DB_RETURN && notify_serial && m->reply_serial == notify_serial) {
        struct db_r r = {m->body, m->body_len, 0, 0};
        unsigned id = rt_streq(m->sig, "u") ? dr_u32(&r) : 0;
        if (!r.err && id) notify_id = id;
        notify_serial = 0;
    } else if (m->type == DB_SIGNAL && rt_streq(m->member, "NameOwnerChanged") &&
               rt_streq(m->sender, "org.freedesktop.DBus") && rt_streq(m->sig, "sss")) {
        struct db_r r = {m->body, m->body_len, 0, 0};
        const char *name = dr_str(&r);
        dr_str(&r);
        const char *owner = dr_str(&r);
        if (!r.err && rt_streq(name, WATCHER) && *owner && sni_shown) register_sni();
    }
}

/* ================================================================ pulse glue */
static void ptt_resync(void)
{
    /* a device plugged in while push to talk holds the mic gets the same */
    if (!ptt_running) return;
    struct pa_src *t[PA_MAX_SRC];
    int n = ptt_targets(t), want = !ptt_talking();
    for (int i = 0; i < n; i++)
        if (t[i]->muted != want) {
            pa_set_source_mute(&pc, t[i]->name, want);
            t[i]->muted = want;
        }
    if (want)
        for (int i = 0; i < n; i++) owned_add(t[i]->name);
}

static void on_pa_reply(struct pa_conn *c, unsigned what, unsigned arg, struct pa_r *r)
{
    (void)c;
    if (what == PQ_SERVER) {
        if (r) pa_parse_server(r, def_source, sizeof def_source);
    } else if (what == PQ_SOURCES) {
        if (r) {
            int n = pa_parse_sources(r, srcs, PA_MAX_SRC);
            if (n >= 0) nsrc = n;
        }
    } else if (what == PQ_OUTPUTS) {
        if (r) {
            int n = pa_parse_outputs(r, raw, PA_MAX_OUT);
            if (n >= 0) nraw = n;
        }
        refresh_inflight = 0;
        int changed = recount();
        if (changed) remember_apps();
        snapshot();
        ptt_resync();
        refresh_all();
        status_write();
        if (refresh_again) {
            refresh_again = 0;
            refresh_soon(0);
        }
    } else if (what == PQ_RECORD) {
        unsigned ch = PA_INVALID, ix = PA_INVALID;
        if (r) pa_parse_record(r, &ch, &ix);
        if (arg != meter_gen || !meter_running) { /* given up meanwhile */
            if (r && ch != PA_INVALID) pa_record_delete(&pc, ch);
            return;
        }
        meter_pending = 0;
        if (!r || ch == PA_INVALID) {
            meter_failed();
            return;
        }
        meter_chan = ch, meter_index = ix;
    } else if (what == PQ_UPLOAD) {
        snd_uploading(arg, r);
    }
}
static void on_pa_event(struct pa_conn *c, unsigned facility, unsigned type, unsigned index)
{
    (void)c, (void)type;
    if (facility == PA_SUB_SOURCE_OUTPUT && index == meter_index && meter_index != PA_INVALID) return;
    refresh_soon(50);
}
static void on_pa_killed(struct pa_conn *c, unsigned ch)
{
    (void)c;
    if (ch == meter_chan) {
        meter_chan = PA_INVALID;
        meter_failed();
    }
}
static void on_pa_ready(struct pa_conn *c)
{
    (void)c;
    reconnect_ms = 500;
    refresh_now();
}
static const struct pa_handlers pa_h = {on_pa_reply, on_pa_event, on_pa_killed, on_audio, on_pa_ready};

static void pa_lost(void)
{
    pa_close(&pc);
    meter_chan = meter_index = PA_INVALID;
    meter_pending = meter_running = 0;
    refresh_inflight = refresh_again = 0;
    snd_reset();
    nsrc = nraw = nall = ncnt = 0;
    level = 0;
    t_reconnect = now_ms() + reconnect_ms;
    reconnect_ms = reconnect_ms * 2 > 10000 ? 10000 : reconnect_ms * 2;
    evaluate(1);
}
static void pa_try(void)
{
    t_reconnect = 0;
    if (pa_open(&pc) < 0) {
        t_reconnect = now_ms() + reconnect_ms;
        reconnect_ms = reconnect_ms * 2 > 10000 ? 10000 : reconnect_ms * 2;
    }
}

/* ================================================================ preview */
static int preview_pid, preview_fd = -1;

static void preview_set(int on)
{
    if (on == preview) return;
    preview = on;
    if (on) {
        level_fd = rt_open(p_level, RT_O_WRONLY | RT_O_CREAT | RT_O_TRUNC | RT_O_CLOEXEC, 0600);
        level_write();
    } else {
        if (level_fd >= 0) rt_close(level_fd);
        level_fd = -1;
        rt_unlink(p_level);
        if (preview_fd >= 0) rt_close(preview_fd);
        preview_fd = -1, preview_pid = 0;
    }
    refresh_all();
    sync_animation();
}
/* the settings window wrote its pid there: follow it until it goes */
static void preview_check(void)
{
    char buf[32];
    int n = k_read_file(p_preview, buf, sizeof buf);
    int pid = 0;
    for (int i = 0; i < n && buf[i] >= '0' && buf[i] <= '9'; i++) pid = pid * 10 + (buf[i] - '0');
    if (n < 0 || pid <= 0) {
        preview_set(0);
        return;
    }
    if (pid == preview_pid && preview) return;
    int fd = rt_pidfd_open(pid);
    if (fd < 0) { /* already gone, or a stale file */
        rt_unlink(p_preview);
        preview_set(0);
        return;
    }
    if (preview_fd >= 0) rt_close(preview_fd);
    preview_fd = fd, preview_pid = pid;
    preview_set(1);
}

/* ================================================================ config watch */
static void conf_changed(void)
{
    apply_shortcuts();
    apply_ptt();
    if (pc.state == PA_READY) {
        recount();
        snapshot();
    }
    painted_valid = 0;
    refresh_all();
    sync_animation();
    status_write();
}
static void inotify_read(void)
{
    char buf[4096] __attribute__((aligned(8)));
    for (;;) {
        rt_ssize n = rt_read(ino_fd, buf, sizeof buf);
        if (n == -RT_EINTR) continue;
        if (n <= 0) return;
        int cfg = 0, prev_ev = 0, snd_ev = 0;
        for (rt_ssize off = 0; off + 16 <= n;) {
            int wd = *(int *)(buf + off);
            unsigned len = *(unsigned *)(buf + off + 12);
            const char *name = len ? buf + off + 16 : "";
            if (wd == wd_cfg && rt_streq(name, "config.json")) cfg = 1;
            else if (wd == wd_run && rt_streq(name, "preview")) prev_ev = 1;
            else if (wd == wd_run && rt_streq(name, "sound")) snd_ev = 1;
            else if (wd == wd_input && rt_startswith(name, "event")) t_rescan = now_ms() + 400;
            off += 16 + len;
        }
        if (cfg && cfg_load(0)) conf_changed();
        if (prev_ev) preview_check();
        if (snd_ev) snd_file_check();
    }
}

/* ================================================================ main */
static void init_paths(void)
{
    const char *cfg = rt_getenv("XDG_CONFIG_HOME"), *home = rt_getenv("HOME"), *rd = rt_getenv("XDG_RUNTIME_DIR");
    char base[360];
    if (cfg && *cfg == '/') path_join(base, sizeof base, cfg, "");
    else if (home && *home == '/') path_join(base, sizeof base, home, "/.config");
    else base[0] = 0;
    if (*base) {
        path_join(p_cfgdir, sizeof p_cfgdir, base, "/micwatch");
        path_join(p_cfg, sizeof p_cfg, base, "/micwatch/config.json");
        path_join(p_cfgtmp, sizeof p_cfgtmp, base, "/micwatch/config.json.tmp");
        path_join(p_autodir, sizeof p_autodir, base, "/autostart");
        path_join(p_auto, sizeof p_auto, base, "/autostart/micwatch.desktop");
    }
    if (rd && *rd == '/') {
        path_join(p_rundir, sizeof p_rundir, rd, "/micwatch");
        path_join(p_lock, sizeof p_lock, rd, "/micwatch.lock");
    } else {
        struct rt_sb s;
        sb_init(&s, p_rundir, sizeof p_rundir);
        sb_add(&s, "/tmp/micwatch-"), sb_num(&s, rt_getuid());
        path_join(p_lock, sizeof p_lock, p_rundir, ".lock");
    }
    path_join(p_status, sizeof p_status, p_rundir, "/status");
    path_join(p_statustmp, sizeof p_statustmp, p_rundir, "/status.tmp");
    path_join(p_level, sizeof p_level, p_rundir, "/level");
    path_join(p_preview, sizeof p_preview, p_rundir, "/preview");
    path_join(p_sound, sizeof p_sound, p_rundir, "/sound");
    rt_ssize n = rt_readlink("/proc/self/exe", self_exe, sizeof self_exe - 1);
    self_exe[n > 0 ? n : 0] = 0;
    if (n <= 0) path_join(self_exe, sizeof self_exe, "micwatch", "");

    /* the settings window: MICWATCH_SETTINGS, next to this binary, or on PATH */
    const char *env = rt_getenv("MICWATCH_SETTINGS");
    if (env && *env == '/') {
        path_join(settings_exe, sizeof settings_exe, env, "");
        return;
    }
    char dir[512];
    path_join(dir, sizeof dir, self_exe, "");
    rt_size k = rt_strlen(dir);
    while (k > 0 && dir[k - 1] != '/') k--;
    dir[k] = 0;
    path_join(settings_exe, sizeof settings_exe, dir, "micwatch-settings");
    if (rt_access(settings_exe, 1) == 0) return;
    settings_exe[0] = 0;
    const char *path = rt_getenv("PATH");
    for (const char *p = path ? path : "/usr/local/bin:/usr/bin:/bin"; *p;) {
        const char *e = p;
        while (*e && *e != ':') e++;
        char cand[512];
        struct rt_sb s;
        sb_init(&s, cand, sizeof cand);
        for (const char *q = p; q < e; q++) {
            char one[2] = {*q, 0};
            sb_add(&s, one);
        }
        sb_add(&s, "/micwatch-settings");
        if (s.ok && e > p && rt_access(cand, 1) == 0) {
            path_join(settings_exe, sizeof settings_exe, cand, "");
            return;
        }
        p = *e ? e + 1 : e;
    }
}

static int single_instance(void)
{
    if (!*p_lock) return 1;
    int fd = rt_open(p_lock, RT_O_WRONLY | RT_O_CREAT | RT_O_CLOEXEC, 0600);
    return fd >= 0 && rt_flock(fd, RT_LOCK_EX | RT_LOCK_NB) == 0;
}

static void shutdown_now(void)
{
    if (ptt_running) { /* hand the microphone back before leaving */
        t_ptt = 0;
        ptt_running = ptt_down = 0;
        set_devices_muted(0);
    }
    for (int i = 0; i < nowned; i++) set_source_mute(ptt_owned[i], 0);
    nowned = 0;
    if (pc.fd >= 0) {
        for (int tries = 0; pc.olen && tries < 50; tries++) {
            struct rt_pollfd f = {pc.fd, RT_POLLOUT, 0};
            struct rt_timespec t = {0, 20000000};
            if (rt_poll(&f, 1, &t) > 0) pa_flush(&pc);
        }
    }
    if (level_fd >= 0) rt_close(level_fd), rt_unlink(p_level);
    rt_unlink(p_status);
}

static void usage(int fd)
{
    static const char use[] =
        "usage: micwatch [--settings | --version | --help]\n"
        "Tray indicator that lights up when an application records from the microphone.\n"
        "The menu mutes one application, a device or the whole microphone; global shortcuts\n"
        "and push to talk are set in the settings window (micwatch-settings).\n";
    rt_write_all(fd, use, sizeof use - 1);
}

int main(int argc, char **argv)
{
    int open_settings = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (rt_streq(a, "--version")) {
            rt_write_all(1, "micwatch " MW_VERSION "\n", sizeof("micwatch " MW_VERSION "\n") - 1);
            return 0;
        }
        if (rt_streq(a, "--help") || rt_streq(a, "-h")) {
            usage(1);
            return 0;
        }
        if (rt_streq(a, "--settings")) open_settings = 1;
        else {
            usage(2);
            return 2;
        }
    }
    init_paths();
    mkdir_p(p_rundir);
    if (!single_instance()) {
        if (open_settings) spawn_settings(0);
        else rt_log("already running", 0);
        return 0;
    }
    unsigned long mask = 1UL << (RT_SIGHUP - 1) | 1UL << (RT_SIGINT - 1) | 1UL << (RT_SIGTERM - 1) |
                         1UL << (RT_SIGCHLD - 1) | 1UL << (RT_SIGPIPE - 1);
    rt_sigmask(RT_SIG_BLOCK, &mask);
    int sfd = rt_signalfd(&mask);
    if (sfd < 0) {
        rt_log("signalfd failed", 0);
        return 1;
    }

    const char *addr = rt_getenv("DBUS_SESSION_BUS_ADDRESS");
    char fallback[420];
    if (!addr) {
        const char *rd = rt_getenv("XDG_RUNTIME_DIR");
        struct rt_sb a;
        sb_init(&a, fallback, sizeof fallback);
        sb_add(&a, "unix:path="), sb_add(&a, rd ? rd : ""), sb_add(&a, "/bus");
        addr = fallback;
    }
    if (db_open(&sess, addr) < 0) {
        rt_log("cannot connect to the session bus", 0);
        return 1;
    }
    struct rt_sb s;
    sb_init(&s, sni_name, sizeof sni_name);
    sb_add(&s, "org.kde.StatusNotifierItem-"), sb_num(&s, (unsigned long)rt_getpid()), sb_add(&s, "-1");
    struct db_w w;
    dw_init(&w, sig_buf, sizeof sig_buf);
    dw_str(&w, "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',"
               "member='NameOwnerChanged',path='/org/freedesktop/DBus',arg0='" WATCHER "'");
    db_call(&sess, 0, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "AddMatch", "s", &w);

    ino_fd = rt_inotify_init();
    mkdir_p(p_cfgdir);
    cfg_load(1);
    if (ino_fd >= 0) {
        if (*p_cfgdir) wd_cfg = rt_inotify_add(ino_fd, p_cfgdir, MWI_CLOSE_WRITE | MWI_MOVED_TO | MWI_ONLYDIR);
        wd_run = rt_inotify_add(ino_fd, p_rundir, MWI_CLOSE_WRITE | MWI_MOVED_TO | MWI_DELETE | MWI_MOVED_FROM | MWI_ONLYDIR);
    }
    pc.fd = -1, pc.in = pa_in_static, pc.incap = PA_IN_STATIC, pc.own_client = PA_INVALID;
    apply_shortcuts();
    apply_ptt();
    evaluate(1); /* draws the idle icon and shows the item */
    pa_try();
    status_write();
    preview_check();
    if (open_settings) spawn_settings(0);

    struct rt_pollfd f[6 + K_MAXDEV];
    for (;;) {
        if (want_quit) break;
        long t = now_ms(), next = 0;
        if (t_anim && t >= t_anim - 8) anim_tick(); /* coalesced with whatever woke us */
        if (t_refresh && t >= t_refresh) refresh_now();
        if (t_reconnect && t >= t_reconnect) pa_try();
        if (t_ptt && t >= t_ptt) ptt_close();
        if (t_meter_retry && t >= t_meter_retry) {
            t_meter_retry = 0;
            refresh_all();
        }
        if (t_rescan && t >= t_rescan) {
            t_rescan = 0;
            k_rescan();
            if (hold_down && !k_any_held(hold_combo.code)) hold_release_all();
            hk_update_status();
        }
        long timers[6] = {t_anim, t_refresh, t_reconnect, t_ptt, t_meter_retry, t_rescan};
        for (int i = 0; i < 6; i++)
            if (timers[i] && (!next || timers[i] < next)) next = timers[i];
        int nf = 0;
        f[nf++] = (struct rt_pollfd){sess.fd, RT_POLLIN, 0};
        f[nf++] = (struct rt_pollfd){sfd, RT_POLLIN, 0};
        f[nf++] = (struct rt_pollfd){ino_fd, RT_POLLIN, 0};
        f[nf++] = (struct rt_pollfd){pc.fd, (short)(RT_POLLIN | (pc.olen ? RT_POLLOUT : 0)), 0};
        f[nf++] = (struct rt_pollfd){preview_fd, RT_POLLIN, 0};
        int kbase = nf;
        for (int i = 0; i < k_ndev; i++) f[nf++] = (struct rt_pollfd){k_devs[i].fd, RT_POLLIN, 0};
        struct rt_timespec ts, *tp = 0;
        if (next) {
            long d = next - now_ms();
            if (d < 0) d = 0;
            ts.tv_sec = d / 1000, ts.tv_nsec = (d % 1000) * 1000000L;
            tp = &ts;
        }
        int r = rt_poll(f, nf, tp);
        if (r == -RT_EINTR || r == 0) continue;
        if (r < 0) break;
        if (f[1].revents) {
            struct rt_sigfd_info si;
            while (rt_read(sfd, &si, sizeof si) == (rt_ssize)sizeof si) {
                if (si.signo == RT_SIGCHLD) reap_children();
                else if (si.signo != RT_SIGPIPE) want_quit = 1;
            }
        }
        if (f[0].revents && db_read(&sess, on_session_msg) < 0) break;
        if (f[2].revents) inotify_read();
        if (pc.fd >= 0 && f[3].fd == pc.fd && f[3].revents) {
            if ((f[3].revents & RT_POLLOUT) && pa_flush(&pc) < 0) pa_lost();
            else if ((f[3].revents & (RT_POLLIN | RT_POLLHUP | RT_POLLERR)) && pa_read(&pc, &pa_h) < 0) pa_lost();
        }
        if (preview_fd >= 0 && f[4].fd == preview_fd && f[4].revents) { /* the settings window is gone */
            rt_unlink(p_preview);
            preview_set(0);
        }
        int ndev = k_ndev;
        for (int i = ndev - 1; i >= 0; i--)
            if (i < k_ndev && f[kbase + i].fd == k_devs[i].fd && f[kbase + i].revents) keys_read(i);
    }
    shutdown_now();
    return 0;
}
