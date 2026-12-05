/* keys.h: global shortcuts read straight from the kernel input devices.
 *
 * Same rules as hotkeys.py of MicWatch 1.x. A shortcut fires once, when its
 * key goes down with exactly its modifiers held. A hold (push to talk)
 * reports the press, when its modifiers are among the ones held, and the
 * release, when its key comes up whatever else is still down. Nothing is
 * grabbed and nothing is logged.
 *
 * What is new: every device gets an event mask (EVIOCSMASK), so the kernel
 * only queues the few keys a binding uses. Typing anything else, moving the
 * mouse or holding Shift in a game never wakes MicWatch up.
 */
#ifndef MW_KEYS_H
#define MW_KEYS_H

#include "rt.h"

#define K_CTRL 1
#define K_ALT 2
#define K_SHIFT 4
#define K_META 8
#define K_NCODES 768 /* KEY_MAX + 1 */
#define K_MAXDEV 32

#define K_EVIOCGBIT_KEY (0x80000000UL | (96UL << 16) | 0x4500 | 0x21)
#define K_EVIOCGKEY (0x80000000UL | (96UL << 16) | 0x4518)
#define K_EVIOCSMASK 0x40104593UL

struct k_combo { unsigned mods; int code; };

static const struct { const char *name; int code; } k_special[] = {
    {"Space", 57}, {"Return", 28}, {"Enter", 96}, {"Backspace", 14}, {"Esc", 1}, {"Escape", 1},
    {"Tab", 15}, {"Backtab", 15}, {"Ins", 110}, {"Insert", 110}, {"Del", 111}, {"Delete", 111},
    {"Home", 102}, {"End", 107}, {"PgUp", 104}, {"PgDown", 109}, {"Up", 103}, {"Down", 108},
    {"Left", 105}, {"Right", 106}, {"Print", 99}, {"SysReq", 99}, {"ScrollLock", 70}, {"Pause", 119},
    {"Menu", 127}, {"CapsLock", 58}, {"NumLock", 69}, {"-", 12}, {"=", 13}, {"+", 13}, {"[", 26},
    {"]", 27}, {";", 39}, {"'", 40}, {",", 51}, {".", 52}, {"/", 53}, {"\\", 43}, {"`", 41},
};
static const unsigned char k_letters[26] = {30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
                                            49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44};
static const unsigned char k_digits[10] = {11, 2, 3, 4, 5, 6, 7, 8, 9, 10};
static const int k_mod_codes[4][2] = {{29, 97}, {56, 100}, {42, 54}, {125, 126}}; /* Ctrl Alt Shift Meta */
static const char *const k_mod_names[4] = {"Ctrl", "Alt", "Shift", "Meta"};

static int k_streq_n(const char *a, rt_size n, const char *b)
{
    rt_size i = 0;
    for (; i < n; i++)
        if (!b[i] || a[i] != b[i]) return 0;
    return b[i] == 0;
}

/* one Qt key name (n bytes at s) to an evdev code, -1 when unknown */
static int k_trigger(const char *s, rt_size n)
{
    if (!n) return -1;
    for (unsigned i = 0; i < sizeof k_special / sizeof k_special[0]; i++)
        if (k_streq_n(s, n, k_special[i].name)) return k_special[i].code;
    if (n == 1) {
        char c = s[0];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (c >= 'A' && c <= 'Z') return k_letters[c - 'A'];
        if (c >= '0' && c <= '9') return k_digits[c - '0'];
        return -1;
    }
    if (s[0] == 'F' || s[0] == 'f') {
        int v = 0;
        for (rt_size i = 1; i < n; i++) {
            if (s[i] < '0' || s[i] > '9' || v > 100) return -1;
            v = v * 10 + (s[i] - '0');
        }
        if (v >= 1 && v <= 10) return 58 + v;
        if (v == 11 || v == 12) return 76 + v;
        if (v >= 13 && v <= 24) return 170 + v;
    }
    return -1;
}

static int k_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

/* "Ctrl+Shift+B" -> combo, like hotkeys.parse(); 0 when it is not a usable shortcut */
static int k_parse(const char *text, struct k_combo *out)
{
    if (!text) return 0;
    const char *a = text, *b = text + rt_strlen(text);
    while (a < b && k_space(*a)) a++;
    while (b > a && k_space(b[-1])) b--;
    if (a == b) return 0;
    /* split on '+'; a trailing '+' means the key itself is '+' */
    const char *part[16];
    rt_size len[16];
    int n = 0;
    const char *p = a;
    for (;;) {
        const char *q = p;
        while (q < b && *q != '+') q++;
        if (n == 16) return 0;
        part[n] = p, len[n] = (rt_size)(q - p), n++;
        if (q == b) break;
        p = q + 1;
    }
    if (len[n - 1] == 0) {
        n--;
        if (n && len[n - 1] == 0) n--;
        part[n] = "+", len[n] = 1, n++;
    }
    int code = k_trigger(part[n - 1], len[n - 1]);
    if (code < 0) return 0;
    unsigned mods = 0;
    for (int i = 0; i < n - 1; i++) {
        if (!len[i]) continue;
        int known = -1;
        for (int m = 0; m < 4; m++)
            if (k_streq_n(part[i], len[i], k_mod_names[m])) known = m;
        if (known < 0 || (mods & (1u << known))) return 0; /* unknown or repeated */
        mods |= 1u << known;
    }
    out->mods = mods, out->code = code;
    return 1;
}

/* ------------------------------------------------------------ devices */
struct k_dev {
    int fd;
    unsigned long rdev; /* identifies the node across rescans */
    char path[32];
    unsigned char held[K_NCODES / 8];
};

static struct k_dev k_devs[K_MAXDEV];
static int k_ndev;
static unsigned char k_wanted[K_NCODES / 8]; /* triggers of every binding */
static int k_need_mods;                      /* shortcuts compare modifiers */

static int k_bit(const unsigned char *m, int c) { return c >= 0 && c < K_NCODES && (m[c >> 3] >> (c & 7)) & 1; }
static void k_set(unsigned char *m, int c, int v)
{
    if (c < 0 || c >= K_NCODES) return;
    if (v) m[c >> 3] |= (unsigned char)(1 << (c & 7));
    else m[c >> 3] &= (unsigned char)~(1 << (c & 7));
}

struct k_mask { unsigned type, size; unsigned long ptr; };

/* only the keys we care about reach this file descriptor */
static void k_apply_mask(int fd)
{
    unsigned char types[4] = {0x03, 0, 0, 0}; /* EV_SYN and EV_KEY */
    unsigned char codes[K_NCODES / 8];
    memcpy(codes, k_wanted, sizeof codes);
    if (k_need_mods)
        for (int m = 0; m < 4; m++) k_set(codes, k_mod_codes[m][0], 1), k_set(codes, k_mod_codes[m][1], 1);
    struct k_mask t = {0, sizeof types, (unsigned long)types};
    struct k_mask k = {1, sizeof codes, (unsigned long)codes};
    rt_ioctl(fd, K_EVIOCSMASK, &k);
    rt_ioctl(fd, K_EVIOCSMASK, &t);
}

/* the keys this device holds down right now, of the ones we watch */
static void k_sync_held(struct k_dev *d)
{
    unsigned char now[K_NCODES / 8];
    memset(now, 0, sizeof now);
    if (rt_ioctl(d->fd, K_EVIOCGKEY, now) < 0) memset(now, 0, sizeof now);
    memcpy(d->held, now, sizeof now);
}

static int k_any_held(int code)
{
    for (int i = 0; i < k_ndev; i++)
        if (k_bit(k_devs[i].held, code)) return 1;
    return 0;
}
static unsigned k_active_mods(void)
{
    unsigned m = 0;
    for (int i = 0; i < 4; i++)
        if (k_any_held(k_mod_codes[i][0]) || k_any_held(k_mod_codes[i][1])) m |= 1u << i;
    return m;
}

/* the inode's device number, to tell a node that stayed from a new one */
static unsigned long k_rdev_of(int fd)
{
    unsigned char st[144];
#ifdef MW_LIBC
    struct stat s;
    if (fstat(fd, &s) < 0) return 0;
    (void)st;
    return (unsigned long)s.st_rdev;
#else
    if (RT_SC2(__NR_fstat, fd, st) < 0) return 0;
    return *(unsigned long *)(st + 40); /* st_rdev on x86_64 */
#endif
}

/* opens a node when it can type, or can emit a key we were asked to watch */
static int k_try_open(const char *path, struct k_dev *d)
{
    int fd = rt_open(path, RT_O_RDONLY | RT_O_NONBLOCK | RT_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    unsigned char keys[K_NCODES / 8];
    memset(keys, 0, sizeof keys);
    if (rt_ioctl(fd, K_EVIOCGBIT_KEY, keys) < 0) {
        rt_close(fd);
        return -1;
    }
    int typing = k_bit(keys, 30) && k_bit(keys, 42); /* KEY_A and KEY_LEFTSHIFT */
    int wanted = 0;
    for (unsigned i = 0; i < sizeof keys; i++)
        if (keys[i] & k_wanted[i]) wanted = 1;
    if (!typing && !wanted) {
        rt_close(fd);
        return -1;
    }
    d->fd = fd;
    d->rdev = k_rdev_of(fd);
    struct rt_sb s;
    sb_init(&s, d->path, sizeof d->path);
    sb_add(&s, path);
    k_apply_mask(fd);
    k_sync_held(d);
    return 0;
}

static void k_close_all(void)
{
    for (int i = 0; i < k_ndev; i++) rt_close(k_devs[i].fd);
    k_ndev = 0;
}

static const char *k_input_dir = "/dev/input";

/* rebuilds the device set; keeps the nodes that are still there so a held
 * key on them stays held. Returns how many devices are open now. */
static int k_rescan(void)
{
    struct k_dev keep[K_MAXDEV];
    int nkeep = 0;
    /* a test may hand in one FIFO instead of the real devices */
    const char *fake = rt_getenv("MICWATCH_TEST_KEYS");
    if (fake && *fake) {
        if (k_ndev) return k_ndev;
        int fd = rt_open(fake, RT_O_RDWR | RT_O_NONBLOCK | RT_O_CLOEXEC, 0);
        if (fd < 0) return 0;
        memset(&k_devs[0], 0, sizeof k_devs[0]);
        k_devs[0].fd = fd;
        k_ndev = 1;
        return 1;
    }
    int dfd = rt_open_dir(k_input_dir);
    char buf[4096];
    struct k_dev fresh[K_MAXDEV];
    int nfresh = 0;
    char seen[K_MAXDEV][32];
    int nseen = 0;
    if (dfd >= 0) {
        for (;;) {
            rt_ssize n = rt_getdents(dfd, buf, sizeof buf);
            if (n <= 0) break;
            for (rt_ssize off = 0; off < n;) {
                unsigned short reclen = *(unsigned short *)(buf + off + 16);
                const char *name = buf + off + 19;
                off += reclen;
                if (!rt_startswith(name, "event") || rt_strlen(name) > 12 || nseen == K_MAXDEV) continue;
                struct rt_sb s;
                sb_init(&s, seen[nseen], sizeof seen[nseen]);
                sb_add(&s, k_input_dir), sb_add(&s, "/"), sb_add(&s, name);
                nseen++;
            }
        }
        rt_close(dfd);
    }
    for (int i = 0; i < nseen; i++) {
        int found = -1;
        for (int j = 0; j < k_ndev; j++)
            if (k_devs[j].fd >= 0 && rt_streq(k_devs[j].path, seen[i])) found = j;
        if (found >= 0) {
            /* the same path may now be a different device: compare the node */
            int fd = rt_open(seen[i], RT_O_RDONLY | RT_O_NONBLOCK | RT_O_CLOEXEC, 0);
            unsigned long rdev = fd >= 0 ? k_rdev_of(fd) : 0;
            if (fd >= 0) rt_close(fd);
            if (fd >= 0 && rdev == k_devs[found].rdev) {
                k_apply_mask(k_devs[found].fd); /* the wanted keys may have changed */
                keep[nkeep++] = k_devs[found];
                k_devs[found].fd = -1;
                continue;
            }
        }
        if (nfresh + nkeep < K_MAXDEV && k_try_open(seen[i], &fresh[nfresh]) == 0) nfresh++;
    }
    for (int j = 0; j < k_ndev; j++)
        if (k_devs[j].fd >= 0) rt_close(k_devs[j].fd);
    k_ndev = 0;
    for (int i = 0; i < nkeep; i++) k_devs[k_ndev++] = keep[i];
    for (int i = 0; i < nfresh; i++) k_devs[k_ndev++] = fresh[i];
    return k_ndev;
}

/* ------------------------------------------------- why nothing is open */
static int k_read_file(const char *path, char *buf, int cap)
{
    int fd = rt_open(path, RT_O_RDONLY | RT_O_CLOEXEC, 0);
    if (fd < 0) return -1;
    int n = 0;
    for (;;) {
        rt_ssize k = rt_read(fd, buf + n, (rt_size)(cap - 1 - n));
        if (k == -RT_EINTR) continue;
        if (k <= 0) break;
        n += (int)k;
        if (n >= cap - 1) break;
    }
    rt_close(fd);
    buf[n] = 0;
    return n;
}

static unsigned k_atou(const char *s, const char *end)
{
    unsigned v = 0;
    while (s < end && *s >= '0' && *s <= '9') v = v * 10 + (unsigned)(*s++ - '0');
    return v;
}

/* /etc/group: the name of gid (or the gid of name); members of the line */
static int k_group(char *db, unsigned *gid, char *name, int name_cap, const char *user, int *member)
{
    for (char *line = db; *line;) {
        char *eol = line;
        while (*eol && *eol != '\n') eol++;
        char *f[4];
        int nf = 0;
        char *p = line;
        f[nf++] = p;
        while (p < eol && nf < 4) {
            if (*p == ':') f[nf++] = p + 1;
            p++;
        }
        if (nf == 4) {
            rt_size nlen = (rt_size)(f[1] - 1 - f[0]);
            unsigned g = k_atou(f[2], f[3] - 1);
            int match = *name ? k_streq_n(f[0], nlen, name) : g == *gid;
            if (match) {
                if (!*name) {
                    rt_size i = 0;
                    for (; i < nlen && (int)i < name_cap - 1; i++) name[i] = f[0][i];
                    name[i] = 0;
                }
                *gid = g;
                *member = 0;
                for (char *m = f[3]; m < eol;) {
                    char *e = m;
                    while (e < eol && *e != ',') e++;
                    if (user && *user && k_streq_n(m, (rt_size)(e - m), user)) *member = 1;
                    m = e + 1;
                }
                return 1;
            }
        }
        line = *eol ? eol + 1 : eol;
    }
    return 0;
}

/* Why nothing could be opened, told apart so the advice actually applies
 * (hotkeys._no_keyboard_reason). Groups are fixed at login, so someone
 * already added to the group only has to log in again. */
static void k_no_keyboard_reason(char *out, int cap)
{
    struct rt_sb s;
    sb_init(&s, out, (rt_size)cap);
    char first[48] = "";
    int dfd = rt_open_dir(k_input_dir);
    if (dfd >= 0) {
        char buf[4096];
        rt_ssize n;
        while ((n = rt_getdents(dfd, buf, sizeof buf)) > 0)
            for (rt_ssize off = 0; off < n;) {
                const char *name = buf + off + 19;
                off += *(unsigned short *)(buf + off + 16);
                if (!rt_startswith(name, "event") || rt_strlen(name) > 12) continue;
                /* the first in sorted order, like sorted(glob(...)) */
                char cand[48];
                struct rt_sb c;
                sb_init(&c, cand, sizeof cand);
                sb_add(&c, k_input_dir), sb_add(&c, "/"), sb_add(&c, name);
                int smaller = !*first;
                for (int i = 0; !smaller && (cand[i] || first[i]); i++)
                    if (cand[i] != first[i]) {
                        smaller = (unsigned char)cand[i] < (unsigned char)first[i];
                        break;
                    }
                if (smaller) {
                    struct rt_sb f;
                    sb_init(&f, first, sizeof first);
                    sb_add(&f, cand);
                }
            }
        rt_close(dfd);
    }
    if (!*first) {
        sb_add(&s, "No input devices in /dev/input at all.");
        return;
    }
    static char db[65536];
    if (k_read_file("/etc/group", db, sizeof db) < 0) db[0] = 0;
    unsigned gid = 0, mode = 0;
    char group[64] = "";
    int member = 0;
    const char *user = rt_getenv("USER");
    if (rt_stat_gid(first, &gid, &mode) < 0 || !k_group(db, &gid, group, sizeof group, user, &member)) {
        struct rt_sb g;
        sb_init(&g, group, sizeof group);
        sb_add(&g, "input");
    }
    gid = 0;
    if (!k_group(db, &gid, group, sizeof group, user, &member)) {
        sb_add(&s, "No readable keyboard in /dev/input, and this system has no '"), sb_add(&s, group);
        sb_add(&s, "' group. Check who owns /dev/input/event*.");
        return;
    }
    unsigned groups[256];
    int ng = rt_getgroups(256, groups);
    int in_session = rt_getgid() == gid;
    for (int i = 0; i < ng; i++)
        if (groups[i] == gid) in_session = 1;
    if (in_session) {
        sb_add(&s, "No readable keyboard in /dev/input even though MicWatch is in the '"), sb_add(&s, group);
        sb_add(&s, "' group. Check the permissions on /dev/input/event*.");
        return;
    }
    if (member) {
        sb_add(&s, "You are already in the '"), sb_add(&s, group);
        sb_add(&s, "' group, but this session still has the old groups. Log out and back in, or reboot, "
                   "and shortcuts will work.");
        return;
    }
    sb_add(&s, "No readable keyboard in /dev/input. Add your user to the '"), sb_add(&s, group);
    sb_add(&s, "' group (sudo usermod -aG "), sb_add(&s, group), sb_add(&s, " $USER) and log back in.");
}

#endif
