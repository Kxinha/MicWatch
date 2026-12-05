/* draw.h: paints the tray icon without Qt.
 *
 * A port of micwatch/icons.py (the 1.x QPainter code): the same 26 styles,
 * the same 25 animations, the same glyph coordinates in a 100 x 100 box.
 * Shapes are drawn from signed distance functions, which gives antialiased
 * edges for free: a pixel is covered by clamp(0.5 - distance, 0, 1).
 *
 * The icon is painted once at 44 px and averaged down to 22 px, so the 22 px
 * copy is 2 x 2 supersampled. Both go to the panel as IconPixmap.
 */
#ifndef MW_DRAW_H
#define MW_DRAW_H

#include "mwmath.h"

#define CV 44

struct col { double r, g, b, a; }; /* 0..1, not premultiplied */
struct mat { double a, b, c, d, e, f; };

struct anim {
    double scale, sx, sy, alpha, glow, rot, dx, dy, ripple, hue, glitch, phase;
};

static float cvs[CV * CV * 4]; /* premultiplied r g b a */
static struct mat M, mstack[8];
static int msp;
static double pts[2 * 600];

/* ------------------------------------------------------------ transforms */
static void tr_reset(double s) { M = (struct mat){s, 0, 0, s, 0, 0}; msp = 0; }
static void tr_save(void) { if (msp < 8) mstack[msp++] = M; }
static void tr_restore(void) { if (msp > 0) M = mstack[--msp]; }
static void tr_translate(double x, double y)
{
    M.e += M.a * x + M.c * y;
    M.f += M.b * x + M.d * y;
}
static void tr_scale(double sx, double sy)
{
    M.a *= sx, M.b *= sx, M.c *= sy, M.d *= sy;
}
/* QTransform::rotate: x' = cos x - sin y, y' = sin x + cos y (y points down) */
static void tr_rotate(double deg)
{
    double r = deg * MW_PI / 180.0, cs = mw_cos(r), sn = mw_sin(r);
    struct mat m = M;
    M.a = m.a * cs + m.c * sn;
    M.b = m.b * cs + m.d * sn;
    M.c = m.c * cs - m.a * sn;
    M.d = m.d * cs - m.b * sn;
}

/* ---------------------------------------------------------------- shapes */
enum { SH_RRECT, SH_CIRCLE, SH_LINE, SH_POLY };
struct shape {
    int kind, stroke, flat;
    double cx, cy, hw, hh, r; /* rrect: centre, half sizes, radius; circle: cx cy r */
    double half;              /* half the pen width for strokes */
    const double *p;          /* points for lines and polygons */
    int n;
};

static double seg_dist(double x, double y, double ax, double ay, double bx, double by)
{
    double ex = bx - ax, ey = by - ay, wx = x - ax, wy = y - ay;
    double ee = ex * ex + ey * ey, t = ee > 0 ? (wx * ex + wy * ey) / ee : 0;
    t = mw_clamp(t, 0, 1);
    double qx = wx - ex * t, qy = wy - ey * t;
    return qx * qx + qy * qy;
}

static double sdf(const struct shape *s, double x, double y)
{
    double d;
    switch (s->kind) {
    case SH_RRECT: {
        double qx = mw_fabs(x - s->cx) - (s->hw - s->r), qy = mw_fabs(y - s->cy) - (s->hh - s->r);
        double ox = mw_max(qx, 0), oy = mw_max(qy, 0);
        d = mw_sqrt(ox * ox + oy * oy) + mw_min(mw_max(qx, qy), 0) - s->r;
        break;
    }
    case SH_CIRCLE: {
        double dx = x - s->cx, dy = y - s->cy;
        d = mw_sqrt(dx * dx + dy * dy) - s->r;
        break;
    }
    case SH_LINE: {
        if (s->flat) { /* one segment with flat ends */
            double ex = s->p[2] - s->p[0], ey = s->p[3] - s->p[1];
            double len = mw_sqrt(ex * ex + ey * ey);
            if (len <= 0) return 1e9;
            ex /= len, ey /= len;
            double wx = x - s->p[0], wy = y - s->p[1];
            double u = wx * ex + wy * ey, v = mw_fabs(-wx * ey + wy * ex);
            return mw_max(v - s->half, mw_max(-u, u - len));
        }
        double best = 1e18;
        for (int i = 0; i + 1 < s->n; i++) {
            double q = seg_dist(x, y, s->p[2 * i], s->p[2 * i + 1], s->p[2 * i + 2], s->p[2 * i + 3]);
            if (q < best) best = q;
        }
        return mw_sqrt(best) - s->half;
    }
    default: { /* filled polygon, even-odd */
        const double *v = s->p;
        int n = s->n;
        double best = 1e18, sg = 1;
        for (int i = 0, j = n - 1; i < n; j = i, i++) {
            double ex = v[2 * j] - v[2 * i], ey = v[2 * j + 1] - v[2 * i + 1];
            double wx = x - v[2 * i], wy = y - v[2 * i + 1];
            double q = seg_dist(x, y, v[2 * i], v[2 * i + 1], v[2 * j], v[2 * j + 1]);
            if (q < best) best = q;
            int c1 = y >= v[2 * i + 1], c2 = y < v[2 * j + 1], c3 = ex * wy > ey * wx;
            if ((c1 && c2 && c3) || (!c1 && !c2 && !c3)) sg = -sg;
        }
        return sg * mw_sqrt(best);
    }
    }
    return s->stroke ? mw_fabs(d) - s->half : d;
}

static void local_box(const struct shape *s, double *x0, double *y0, double *x1, double *y1)
{
    double pad = s->stroke || s->kind == SH_LINE ? s->half : 0;
    if (s->kind == SH_RRECT) {
        *x0 = s->cx - s->hw, *x1 = s->cx + s->hw, *y0 = s->cy - s->hh, *y1 = s->cy + s->hh;
    } else if (s->kind == SH_CIRCLE) {
        *x0 = s->cx - s->r, *x1 = s->cx + s->r, *y0 = s->cy - s->r, *y1 = s->cy + s->r;
    } else {
        *x0 = *x1 = s->p[0], *y0 = *y1 = s->p[1];
        for (int i = 1; i < s->n; i++) {
            *x0 = mw_min(*x0, s->p[2 * i]), *x1 = mw_max(*x1, s->p[2 * i]);
            *y0 = mw_min(*y0, s->p[2 * i + 1]), *y1 = mw_max(*y1, s->p[2 * i + 1]);
        }
    }
    *x0 -= pad, *y0 -= pad, *x1 += pad, *y1 += pad;
}

/* Paints one shape with the current transform. clear: Qt's CompositionMode_Clear. */
static void raster(const struct shape *s, struct col c, int clear)
{
    double det = M.a * M.d - M.b * M.c;
    if (mw_fabs(det) < 1e-9) return;
    double sc = mw_sqrt(mw_fabs(det));
    double lx0, ly0, lx1, ly1, X0 = 1e9, Y0 = 1e9, X1 = -1e9, Y1 = -1e9;
    local_box(s, &lx0, &ly0, &lx1, &ly1);
    for (int k = 0; k < 4; k++) {
        double lx = k & 1 ? lx1 : lx0, ly = k & 2 ? ly1 : ly0;
        double X = M.a * lx + M.c * ly + M.e, Y = M.b * lx + M.d * ly + M.f;
        X0 = mw_min(X0, X), X1 = mw_max(X1, X), Y0 = mw_min(Y0, Y), Y1 = mw_max(Y1, Y);
    }
    int px0 = (int)mw_floor(X0 - 1), px1 = (int)mw_floor(X1 + 1);
    int py0 = (int)mw_floor(Y0 - 1), py1 = (int)mw_floor(Y1 + 1);
    if (px0 < 0) px0 = 0;
    if (py0 < 0) py0 = 0;
    if (px1 > CV - 1) px1 = CV - 1;
    if (py1 > CV - 1) py1 = CV - 1;
    double a = mw_clamp(c.a, 0, 1);
    float pr = (float)(c.r * a), pg = (float)(c.g * a), pb = (float)(c.b * a), pa = (float)a;
    for (int py = py0; py <= py1; py++)
        for (int px = px0; px <= px1; px++) {
            double X = px + 0.5 - M.e, Y = py + 0.5 - M.f;
            double x = (M.d * X - M.c * Y) / det, y = (-M.b * X + M.a * Y) / det;
            double cov = 0.5 - sdf(s, x, y) * sc;
            if (cov <= 0) continue;
            if (cov > 1) cov = 1;
            float *d = cvs + 4 * (py * CV + px), k = (float)cov;
            if (clear) {
                float keep = 1 - k;
                d[0] *= keep, d[1] *= keep, d[2] *= keep, d[3] *= keep;
            } else {
                float sa = pa * k, keep = 1 - sa;
                d[0] = pr * k + d[0] * keep, d[1] = pg * k + d[1] * keep;
                d[2] = pb * k + d[2] * keep, d[3] = sa + d[3] * keep;
            }
        }
}

/* ------------------------------------------------- QPainter-like helpers */
static void fill_rrect(double x, double y, double w, double h, double r, struct col c)
{
    r = mw_min(r, mw_min(w, h) / 2);
    struct shape s = {SH_RRECT, 0, 0, x + w / 2, y + h / 2, w / 2, h / 2, r, 0, 0, 0};
    raster(&s, c, 0);
}
static void stroke_rrect(double x, double y, double w, double h, double r, double pen, struct col c)
{
    r = mw_min(r, mw_min(w, h) / 2);
    struct shape s = {SH_RRECT, 1, 0, x + w / 2, y + h / 2, w / 2, h / 2, r, pen / 2, 0, 0};
    raster(&s, c, 0);
}
static void fill_circle(double cx, double cy, double r, struct col c)
{
    struct shape s = {SH_CIRCLE, 0, 0, cx, cy, 0, 0, r, 0, 0, 0};
    raster(&s, c, 0);
}
static void stroke_circle(double cx, double cy, double r, double pen, struct col c)
{
    struct shape s = {SH_CIRCLE, 1, 0, cx, cy, 0, 0, r, pen / 2, 0, 0};
    raster(&s, c, 0);
}
static void stroke_path(const double *p, int n, double pen, struct col c)
{
    struct shape s = {SH_LINE, 1, 0, 0, 0, 0, 0, 0, pen / 2, p, n};
    raster(&s, c, 0);
}
static void stroke_line(double x0, double y0, double x1, double y1, double pen, struct col c)
{
    double p[4] = {x0, y0, x1, y1};
    stroke_path(p, 2, pen, c);
}
static void fill_poly(const double *p, int n, struct col c)
{
    struct shape s = {SH_POLY, 0, 0, 0, 0, 0, 0, 0, 0, p, n};
    raster(&s, c, 0);
}
/* points of an arc of the ellipse in box (x, y, w, h), angles in degrees,
 * 0 at 3 o'clock and positive counter-clockwise, like QPainter::drawArc */
static int arc_points(double *out, int at, double x, double y, double w, double h, double start, double span)
{
    double cx = x + w / 2, cy = y + h / 2, rx = w / 2, ry = h / 2;
    int steps = (int)(mw_fabs(span) / 5.0) + 2;
    for (int i = 0; i <= steps && at < 590; i++, at++) {
        double t = (start + span * i / steps) * MW_PI / 180.0;
        out[2 * at] = cx + rx * mw_cos(t);
        out[2 * at + 1] = cy - ry * mw_sin(t);
    }
    return at;
}
static void stroke_arc(double x, double y, double w, double h, double start16, double span16, double pen,
                       struct col c)
{
    int n = arc_points(pts, 0, x, y, w, h, start16 / 16.0, span16 / 16.0);
    stroke_path(pts, n, pen, c);
}
static void fill_pie(double x, double y, double w, double h, double start16, double span16, struct col c)
{
    pts[0] = x + w / 2, pts[1] = y + h / 2;
    int n = arc_points(pts, 1, x, y, w, h, start16 / 16.0, span16 / 16.0);
    fill_poly(pts, n, c);
}
/* quadratic Bezier from (x0, y0), appended to pts at index at */
static int quad_points(int at, double x0, double y0, double qx, double qy, double x1, double y1)
{
    for (int i = 1; i <= 16 && at < 590; i++, at++) {
        double t = i / 16.0, u = 1 - t;
        pts[2 * at] = u * u * x0 + 2 * u * t * qx + t * t * x1;
        pts[2 * at + 1] = u * u * y0 + 2 * u * t * qy + t * t * y1;
    }
    return at;
}

/* ---------------------------------------------------------------- colours */
static struct col rgb255(int r, int g, int b) { return (struct col){r / 255.0, g / 255.0, b / 255.0, 1}; }
static struct col with_alpha(struct col c, double a) { c.a = a; return c; }

static int hexv(char ch)
{
    return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10
         : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
}
/* "#rgb", "#rrggbb" or "#aarrggbb" (QColor names); anything else is grey */
static struct col parse_color(const char *s)
{
    int v[8], n = 0;
    if (s && *s == '#')
        for (s++; *s && n < 8; s++) {
            int h = hexv(*s);
            if (h < 0) break;
            v[n++] = h;
        }
    if (n == 3) return rgb255(v[0] * 17, v[1] * 17, v[2] * 17);
    if (n == 6) return rgb255(v[0] * 16 + v[1], v[2] * 16 + v[3], v[4] * 16 + v[5]);
    if (n == 8) return with_alpha(rgb255(v[2] * 16 + v[3], v[4] * 16 + v[5], v[6] * 16 + v[7]), (v[0] * 16 + v[1]) / 255.0);
    return rgb255(0x6e, 0x76, 0x81);
}

/* QColor::getHsv: h 0..359 or -1, s and v 0..255 */
static void get_hsv(struct col c, int *h, int *s, int *v)
{
    double mx = mw_max(c.r, mw_max(c.g, c.b)), mn = mw_min(c.r, mw_min(c.g, c.b)), dl = mx - mn;
    *v = (int)(mx * 255 + 0.5);
    if (dl < 1e-6) {
        *h = -1, *s = 0;
        return;
    }
    *s = (int)(dl / mx * 255 + 0.5);
    double hue;
    if (c.r == mx) hue = (c.g - c.b) / dl;
    else if (c.g == mx) hue = 2 + (c.b - c.r) / dl;
    else hue = 4 + (c.r - c.g) / dl;
    hue *= 60;
    if (hue < 0) hue += 360;
    *h = (int)((int)(hue * 100 + 0.5) / 100);
}
/* QColor::fromHsv */
static struct col from_hsv(int hh, int s, int v, double a)
{
    double sv = s / 255.0, vv = v / 255.0;
    if (s == 0 || hh < 0) return (struct col){vv, vv, vv, a};
    double h = (hh % 360) / 60.0, f, p, q, t, r, g, b;
    int i = (int)h;
    f = h - i, p = vv * (1 - sv), q = vv * (1 - sv * f), t = vv * (1 - sv * (1 - f));
    switch (i) {
    case 0: r = vv, g = t, b = p; break;
    case 1: r = q, g = vv, b = p; break;
    case 2: r = p, g = vv, b = t; break;
    case 3: r = p, g = q, b = vv; break;
    case 4: r = t, g = p, b = vv; break;
    default: r = vv, g = p, b = q; break;
    }
    return (struct col){r, g, b, a};
}
static struct col shift_hue(struct col c, double degrees)
{
    if (degrees == 0) return c;
    int h, s, v;
    get_hsv(c, &h, &s, &v);
    if (h < 0) {
        h = 0;
        if (s < 160) s = 160;
    }
    double x = h + degrees;
    x -= 360.0 * mw_floor(x / 360.0);
    return from_hsv((int)x, s, v, c.a);
}
static struct col blend(struct col a, struct col b, double t)
{
    t = mw_clamp(t, 0, 1);
    int r = (int)(a.r * 255 + (b.r * 255 - a.r * 255) * t + 0.5);
    int g = (int)(a.g * 255 + (b.g * 255 - a.g * 255) * t + 0.5);
    int bl = (int)(a.b * 255 + (b.b * 255 - a.b * 255) * t + 0.5);
    return rgb255(r, g, bl);
}
/* dark glyph on a light colour, white on a dark one */
static struct col contrast(struct col c)
{
    double mx = mw_max(c.r, mw_max(c.g, c.b)), mn = mw_min(c.r, mw_min(c.g, c.b));
    struct col g = (mx + mn) / 2 > 0.65 ? rgb255(24, 26, 30) : rgb255(255, 255, 255);
    g.a = c.a;
    return g;
}

/* -------------------------------------------------------------- animation */
static double noise(double seed)
{
    double v = mw_sin(seed * 127.1) * 43758.5453;
    return v - mw_floor(v);
}

static const char *const ANIMS[] = {
    "none", "pulse", "breathe", "blink", "flash", "glow", "ripple", "bounce", "wobble", "spin",
    "heartbeat", "level", "level_glow", "rainbow", "siren", "crazy_rainbow", "glitch",
    "hard_glitch", "neon", "jelly", "shake", "swing", "zoom", "orbit", "vhs", 0};
enum {
    A_NONE, A_PULSE, A_BREATHE, A_BLINK, A_FLASH, A_GLOW, A_RIPPLE, A_BOUNCE, A_WOBBLE, A_SPIN,
    A_HEART, A_LEVEL, A_LEVEL_GLOW, A_RAINBOW, A_SIREN, A_CRAZY, A_GLITCH, A_HARD_GLITCH,
    A_NEON, A_JELLY, A_SHAKE, A_SWING, A_ZOOM, A_ORBIT, A_VHS
};

static struct anim anim_plain(double alpha)
{
    return (struct anim){1, 1, 1, alpha, 0, 0, 0, 0, -1, 0, 0, 0};
}

static struct anim anim_state(int a, double phase, double level)
{
    double t = mw_frac(phase), wave = 0.5 + 0.5 * mw_sin(t * 2 * MW_PI), loud = mw_min(1, level * 8);
    struct anim st = anim_plain(1);
    switch (a) {
    case A_PULSE: st.scale = 0.90 + 0.20 * wave; break;
    case A_BREATHE: st.alpha = 0.40 + 0.60 * wave, st.scale = 0.96 + 0.06 * wave; break;
    case A_BLINK: st.alpha = t < 0.5 ? 1.0 : 0.15; break;
    case A_FLASH: st.alpha = mw_frac(t * 4.0) < 0.5 ? 1.0 : 0.12; break;
    case A_GLOW: st.glow = 0.30 + 0.70 * wave, st.scale = 0.98 + 0.04 * wave; break;
    case A_RIPPLE: st.ripple = t, st.scale = 0.96 + 0.06 * (1 - t), st.glow = 0.25 * (1 - t); break;
    case A_BOUNCE: st.dy = -7.0 * mw_fabs(mw_sin(t * MW_PI)); break;
    case A_WOBBLE: st.rot = 10.0 * mw_sin(t * 2 * MW_PI); break;
    case A_SPIN: st.rot = t * 360.0; break;
    case A_HEART:
        if (t < 0.16) st.scale = 1.0 + 0.20 * mw_sin(t / 0.16 * MW_PI);
        else if (t < 0.34) st.scale = 1.0 + 0.12 * mw_sin((t - 0.18) / 0.16 * MW_PI);
        st.glow = 0.35 * mw_max(0, st.scale - 1.0) * 5;
        break;
    case A_LEVEL: st.scale = 0.92 + 0.22 * loud; break;
    case A_LEVEL_GLOW: st.scale = 0.96 + 0.10 * loud, st.glow = 0.20 + 0.80 * loud; break;
    case A_RAINBOW: st.hue = t * 360.0; break;
    case A_SIREN: st.hue = 45.0 * mw_sin(t * 2 * MW_PI), st.glow = 0.25 + 0.45 * wave; break;
    case A_CRAZY:
        st.hue = mw_frac(t * 3.0) * 360.0;
        st.scale = 0.90 + 0.18 * (0.5 + 0.5 * mw_sin(t * 6 * MW_PI));
        st.rot = 14.0 * mw_sin(t * 4 * MW_PI);
        st.glow = 0.35 + 0.5 * wave;
        break;
    case A_GLITCH:
        st.glitch = 0.45 + 0.55 * noise(t * 7.0);
        st.dx = (noise(t * 13.0) - 0.5) * 5.0;
        st.hue = 22.0 * (noise(t * 3.0) - 0.5);
        break;
    case A_HARD_GLITCH:
        st.glitch = 1.0;
        st.dx = (noise(t * 23.0) - 0.5) * 12.0;
        st.dy = (noise(t * 29.0) - 0.5) * 6.0;
        st.hue = 90.0 * (noise(t * 5.0) - 0.5);
        st.alpha = 0.65 + 0.35 * noise(t * 17.0);
        st.scale = 0.94 + 0.12 * noise(t * 11.0);
        break;
    case A_NEON: {
        double fl = noise(t * 19.0);
        st.alpha = fl > 0.86 ? 0.35 : 1.0;
        st.glow = 0.25 + 0.75 * (fl > 0.86 ? 0.0 : 0.6 + 0.4 * wave);
        break;
    }
    case A_JELLY: {
        double sq = 0.16 * mw_sin(t * 4 * MW_PI);
        st.sx = 1.0 + sq, st.sy = 1.0 - sq;
        st.dy = -4.0 * mw_fabs(mw_sin(t * 2 * MW_PI));
        break;
    }
    case A_SHAKE:
        st.dx = (noise(t * 41.0) - 0.5) * 9.0;
        st.dy = (noise(t * 37.0) - 0.5) * 9.0;
        break;
    case A_SWING: {
        double s = mw_sin(t * 2 * MW_PI);
        st.rot = 18.0 * s * s * s;
        st.dy = -2.0 * mw_fabs(s);
        break;
    }
    case A_ZOOM: st.scale = 0.72 + 0.42 * wave; break;
    case A_ORBIT: st.dx = 7.0 * mw_cos(t * 2 * MW_PI), st.dy = 7.0 * mw_sin(t * 2 * MW_PI); break;
    case A_VHS:
        st.glitch = 0.30;
        st.dy = (noise(t * 3.0) - 0.5) * 10.0;
        st.alpha = 0.8 + 0.2 * wave;
        st.hue = 12.0 * mw_sin(t * 8 * MW_PI);
        break;
    default: break;
    }
    st.phase = t;
    return st;
}

/* ----------------------------------------------------------------- glyphs */
static const char *const STYLES[] = {
    "mic", "mic_filled", "mic_round", "badge", "mic_boom", "mic_stand", "dot", "dot_ring", "led",
    "record", "ring", "ring_dual", "gauge", "bars", "bars_wide", "waveform", "radar", "pulse_line",
    "mic_hex", "diamond", "pill", "eye", "tower", "bubble", "radial_bars", "pie", 0};
enum {
    S_MIC, S_MIC_FILLED, S_MIC_ROUND, S_BADGE, S_MIC_BOOM, S_MIC_STAND, S_DOT, S_DOT_RING, S_LED,
    S_RECORD, S_RING, S_RING_DUAL, S_GAUGE, S_BARS, S_BARS_WIDE, S_WAVEFORM, S_RADAR, S_PULSE_LINE,
    S_MIC_HEX, S_DIAMOND, S_PILL, S_EYE, S_TOWER, S_BUBBLE, S_RADIAL_BARS, S_PIE
};
/* the styles whose drawing follows the level, so they repaint as it moves */
static int style_reactive(int s)
{
    switch (s) {
    case S_DOT: case S_DOT_RING: case S_LED: case S_RECORD: case S_RING: case S_RING_DUAL:
    case S_GAUGE: case S_BARS: case S_BARS_WIDE: case S_WAVEFORM: case S_RADAR: case S_PULSE_LINE:
    case S_MIC_BOOM:
        return 1;
    default:
        return 0;
    }
}

static void g_mic(struct col c, int filled, double weight)
{
    if (filled) fill_rrect(33, 6, 34, 52, 17, c);
    else stroke_rrect(33, 6, 34, 52, 17, weight, c);
    stroke_arc(19, 28, 62, 56, 180 * 16, 180 * 16, weight, c);
    stroke_line(50, 84, 50, 90, weight, c);
    stroke_line(33, 93, 67, 93, weight, c);
}
static void g_inner_mic(struct col c, double k)
{
    tr_save();
    tr_translate(50, 50), tr_scale(k, k), tr_translate(-50, -50);
    g_mic(contrast(c), 0, 9.0);
    tr_restore();
}
static void g_polygon(double cx, double cy, double r, int sides, double rot)
{
    for (int i = 0; i < sides; i++) {
        double a = rot + i * 2 * MW_PI / sides;
        pts[2 * i] = cx + r * mw_cos(a), pts[2 * i + 1] = cy + r * mw_sin(a);
    }
}
static void g_bars(struct col c, double level, const double *f, int n, double width, double gap)
{
    double total = width * n + gap * (n - 1), x = 50 - total / 2, loud = mw_min(1, level * 5);
    for (int i = 0; i < n; i++) {
        double base = 18.0 + 30.0 * f[i];
        double h = mw_max(14.0, mw_min(96.0, base + (96.0 - base) * loud * f[i]));
        fill_rrect(x, 50 - h / 2, width, h, width / 2, c);
        x += width + gap;
    }
}

static void draw_style(int style, struct col c, double level)
{
    static const double BARS[] = {0.45, 0.72, 1.0, 0.68, 0.4};
    static const double WIDE[] = {0.3, 0.55, 0.8, 1.0, 0.78, 0.52, 0.28};
    switch (style) {
    case S_MIC_FILLED: g_mic(c, 1, 9.0); break;
    case S_MIC_ROUND: fill_circle(50, 50, 49, c); g_inner_mic(c, 0.68); break;
    case S_BADGE: fill_rrect(2, 2, 96, 96, 28, c); g_inner_mic(c, 0.70); break;
    case S_MIC_BOOM: {
        stroke_arc(11, 8, 78, 68, 20 * 16, 140 * 16, 10, c);
        fill_rrect(6, 42, 21, 34, 9, c);
        fill_rrect(73, 42, 21, 34, 9, c);
        pts[0] = 83, pts[1] = 74;
        int n = quad_points(1, 83, 74, 78, 92, 58, 92);
        stroke_path(pts, n, 10, c);
        double r = 10 + 5 * mw_min(1, level * 6);
        fill_circle(50, 92, r, c);
        break;
    }
    case S_MIC_STAND: {
        fill_rrect(26, 4, 48, 58, 24, c);
        struct col grid = contrast(c);
        grid.a = c.a * 0.75;
        for (int y = 20; y <= 44; y += 12) stroke_line(36, y, 64, y, 5, grid);
        stroke_line(50, 62, 50, 88, 9, c);
        stroke_line(26, 94, 74, 94, 9, c);
        break;
    }
    case S_DOT: case S_DOT_RING: {
        double r = 32 + 14 * mw_min(1, level * 6);
        if (style == S_DOT_RING) {
            stroke_circle(50, 50, 45, 8, with_alpha(c, c.a * 0.45));
            r = mw_min(r, 32);
        }
        fill_circle(50, 50, r, c);
        break;
    }
    case S_LED: {
        double sz = 76 + 20 * mw_min(1, level * 6);
        fill_rrect(50 - sz / 2, 50 - sz / 2, sz, sz, 16, c);
        break;
    }
    case S_RECORD:
        stroke_circle(50, 50, 45, 9, with_alpha(c, c.a * 0.40));
        fill_circle(50, 50, 29 + 7 * mw_min(1, level * 6), c);
        break;
    case S_RING: case S_RING_DUAL: {
        stroke_circle(50, 50, 39, 12, with_alpha(c, c.a * 0.28));
        int span = (int)(360 * 16 * mw_max(0.02, mw_min(1, level * 5)));
        if (style == S_RING_DUAL) {
            int half = span / 2;
            stroke_arc(11, 11, 78, 78, 90 * 16, -half, 12, c);
            stroke_arc(11, 11, 78, 78, 270 * 16, -half, 12, c);
        } else {
            stroke_arc(11, 11, 78, 78, 90 * 16, -span, 12, c);
        }
        break;
    }
    case S_GAUGE: {
        stroke_arc(7, 14, 86, 86, 180 * 16, -180 * 16, 13, with_alpha(c, c.a * 0.30));
        double filled = mw_min(1, level * 5);
        stroke_arc(7, 14, 86, 86, 180 * 16, (int)(-180 * 16 * mw_max(0.02, filled)), 13, c);
        double ang = MW_PI - MW_PI * filled;
        stroke_line(50, 57, 50 + 33 * mw_cos(ang), 57 - 33 * mw_sin(ang), 8, c);
        break;
    }
    case S_BARS: g_bars(c, level, BARS, 5, 13.0, 6.0); break;
    case S_BARS_WIDE: g_bars(c, level, WIDE, 7, 10.0, 4.0); break;
    case S_WAVEFORM: {
        double amp = 8 + 38 * mw_min(1, level * 5);
        pts[0] = 5, pts[1] = 50;
        for (int i = 1; i <= 48; i++) {
            pts[2 * i] = 5 + 90.0 * i / 48;
            pts[2 * i + 1] = 50 - amp * mw_sin(i / 48.0 * 3.2 * MW_PI);
        }
        stroke_path(pts, 49, 10, c);
        break;
    }
    case S_RADAR: {
        double reach = mw_min(1, level * 5) * 3.0;
        static const double R[] = {23, 40, 57};
        for (int i = 0; i < 3; i++) {
            double k = reach >= i + 1 ? 1.0 : mw_max(0.18, reach - i), r = R[i];
            stroke_arc(50 - r, 74 - r, r * 2, r * 2, 40 * 16, 100 * 16, 10, with_alpha(c, c.a * k));
        }
        fill_circle(50, 80, 10, c);
        break;
    }
    case S_PULSE_LINE: {
        double amp = 12 + 34 * mw_min(1, level * 5);
        double p[14] = {4, 50, 28, 50, 37, 50 - amp, 46, 50 + amp * 0.8, 55, 50 - amp * 0.35, 64, 50, 96, 50};
        stroke_path(p, 7, 10, c);
        break;
    }
    case S_MIC_HEX:
        g_polygon(50, 50, 50, 6, -MW_PI / 2);
        fill_poly(pts, 6, c);
        g_inner_mic(c, 0.60);
        break;
    case S_DIAMOND:
        g_polygon(50, 50, 38 + 12 * mw_min(1, level * 6), 4, -MW_PI / 2);
        fill_poly(pts, 4, c);
        break;
    case S_PILL:
        fill_rrect(4, 34, 92, 32, 16, with_alpha(c, c.a * 0.28));
        fill_rrect(4, 34, mw_max(20.0, 92 * mw_min(1, level * 5)), 32, 16, c);
        break;
    case S_EYE: {
        pts[0] = 4, pts[1] = 50;
        int n = quad_points(1, 4, 50, 50, 4, 96, 50);
        n = quad_points(n, 96, 50, 50, 96, 4, 50);
        stroke_path(pts, n, 9, c);
        double r = 14 + 8 * mw_min(1, level * 6);
        fill_circle(50, 50, r, c);
        break;
    }
    case S_TOWER: {
        double loud = mw_min(1, level * 5);
        static const double R[] = {17, 30};
        for (int i = 0; i < 2; i++) {
            double k = loud * 2.0 >= i + 1 ? 1.0 : mw_max(0.2, loud * 2.0 - i), r = R[i];
            struct col a = with_alpha(c, c.a * k);
            stroke_arc(50 - r, 30 - r, r * 2, r * 2, 25 * 16, 60 * 16, 8, a);
            stroke_arc(50 - r, 30 - r, r * 2, r * 2, 95 * 16, 60 * 16, 8, a);
        }
        stroke_line(50, 22, 50, 36, 9, c);
        stroke_line(32, 94, 46, 40, 9, c);
        stroke_line(68, 94, 54, 40, 9, c);
        stroke_line(41, 62, 59, 62, 7, c);
        stroke_line(36, 80, 64, 80, 7, c);
        break;
    }
    case S_BUBBLE: {
        fill_rrect(4, 12, 92, 62, 22, c);
        double tail[6] = {30, 70, 30, 96, 56, 70};
        fill_poly(tail, 3, c);
        struct col dot = contrast(c);
        double loud = mw_min(1, level * 5);
        for (int i = 0; i < 3; i++) {
            double r = 5 + 4 * loud * (0.6 + 0.4 * ((i + 1) % 3) / 2);
            fill_circle(30 + 20 * i, 43, r, dot);
        }
        break;
    }
    case S_RADIAL_BARS: {
        double loud = mw_min(1, level * 5);
        for (int i = 0; i < 12; i++) {
            double ang = i * 2 * MW_PI / 12, f = 0.45 + 0.55 * mw_fabs(mw_sin(i * 1.7));
            double len = 14 + 26 * loud * f + 6 * f;
            tr_save();
            tr_translate(50, 50);
            tr_rotate(ang * 180.0 / MW_PI);
            fill_rrect(16.0, -4.5, len, 9, 4.5, c);
            tr_restore();
        }
        break;
    }
    case S_PIE: {
        fill_circle(50, 50, 44, with_alpha(c, c.a * 0.25));
        int span = (int)(360 * 16 * mw_max(0.04, mw_min(1, level * 5)));
        fill_pie(6, 6, 88, 88, 90 * 16, -span, c);
        break;
    }
    default: g_mic(c, 0, 9.0); break;
    }
}

static void draw_glyph(int style, struct col c, double level, const struct anim *st, double zoom, double dx,
                       double dy)
{
    tr_save();
    tr_translate(50 + dx, 50 + dy);
    if (st->rot != 0) tr_rotate(st->rot);
    tr_scale(zoom * st->sx, zoom * st->sy);
    tr_translate(-50, -50);
    draw_style(style, c, level);
    tr_restore();
}

/* radial glow around the glyph: QRadialGradient(centre, 52) on a 50 circle */
static void draw_glow(double cx, double cy, struct col c, double g)
{
    double s = M.a, a0 = 0.55 * g, a1 = 0.22 * g;
    for (int py = 0; py < CV; py++)
        for (int px = 0; px < CV; px++) {
            double x = (px + 0.5 - M.e) / s - cx, y = (py + 0.5 - M.f) / s - cy;
            double d = mw_sqrt(x * x + y * y), cov = 0.5 - (d - 50) * s;
            if (cov <= 0) continue;
            if (cov > 1) cov = 1;
            double t = d / 52, a = t <= 0.55 ? a0 + (a1 - a0) * t / 0.55 : t < 1 ? a1 * (1 - (t - 0.55) / 0.45) : 0;
            float k = (float)(a * cov), *o = cvs + 4 * (py * CV + px), keep = 1 - k;
            o[0] = (float)c.r * k + o[0] * keep, o[1] = (float)c.g * k + o[1] * keep;
            o[2] = (float)c.b * k + o[2] * keep, o[3] = k + o[3] * keep;
        }
}

/* slices the finished icon into bands and shoves them sideways */
static void tear(const struct anim *st)
{
    static float src[CV * CV * 4];
    memcpy(src, cvs, sizeof src);
    int bands = 2 + (int)(st->glitch * 2);
    for (int i = 0; i < bands; i++) {
        double pick = noise(st->phase * 31.0 + i * 7.13), size = noise(st->phase * 17.0 + i * 3.77);
        int h = (int)(CV * (0.05 + 0.11 * size));
        if (h < 2) h = 2;
        int top = (int)(pick * (CV - h > 1 ? CV - h : 1));
        int shift = (int)((size - 0.5) * CV * 0.26 * st->glitch);
        for (int y = top; y < top + h && y < CV; y++)
            for (int x = 0; x < CV; x++) {
                float *o = cvs + 4 * (y * CV + x);
                int sx = x - shift;
                if (sx >= 0 && sx < CV) memcpy(o, src + 4 * (y * CV + sx), 4 * sizeof(float));
                else o[0] = o[1] = o[2] = o[3] = 0;
            }
    }
}

/* the whole icon, like render_pixmap() in icons.py */
static void render_icon(int style, struct col color, double level, const struct anim *st, double size, int muted)
{
    memset(cvs, 0, sizeof cvs);
    tr_reset(CV / 100.0);
    struct col paint = shift_hue(color, st->hue);
    paint.a = mw_clamp(st->alpha, 0, 1);
    double cx = 50 + st->dx, cy = 50 + st->dy;
    if (st->glow > 0.01) draw_glow(cx, cy, paint, st->glow);
    if (st->ripple >= 0) {
        double r = 26 + 24 * st->ripple;
        stroke_circle(cx, cy, r, 6, with_alpha(paint, mw_max(0, 0.75 * (1 - st->ripple))));
    }
    double zoom = st->scale * mw_clamp(size, 0.4, 1.0);
    if (st->glitch > 0.01) {
        double ga = 0.55 * mw_max(0.35, st->alpha);
        draw_glyph(style, with_alpha(rgb255(255, 45, 120), ga), level, st, zoom, st->dx - 5.0 * st->glitch, st->dy);
        draw_glyph(style, with_alpha(rgb255(45, 230, 255), ga), level, st, zoom, st->dx + 5.0 * st->glitch, st->dy);
    }
    draw_glyph(style, paint, level, st, zoom, st->dx, st->dy);
    if (muted) {
        /* carve a gap out of the glyph first, so the slash reads at 22 px */
        double p[4] = {12, 12, 88, 88};
        struct shape s = {SH_LINE, 1, 1, 0, 0, 0, 0, 0, 10, p, 2};
        raster(&s, paint, 1);
        stroke_line(14, 14, 86, 86, 11, paint);
    }
    if (st->glitch > 0.01) tear(st);
}

/* premultiplied float pixels -> ARGB32 big endian, not premultiplied */
static void put_argb(unsigned char *o, float r, float g, float b, float a)
{
    if (a <= 0.0005f) {
        o[0] = o[1] = o[2] = o[3] = 0;
        return;
    }
    if (a > 1) a = 1;
    float k = 255.0f / a;
    int R = (int)(r * k + 0.5f), G = (int)(g * k + 0.5f), B = (int)(b * k + 0.5f);
    o[0] = (unsigned char)(int)(a * 255 + 0.5f);
    o[1] = (unsigned char)(R > 255 ? 255 : R < 0 ? 0 : R);
    o[2] = (unsigned char)(G > 255 ? 255 : G < 0 ? 0 : G);
    o[3] = (unsigned char)(B > 255 ? 255 : B < 0 ? 0 : B);
}
static void export_pixmaps(unsigned char *big, unsigned char *small)
{
    for (int i = 0; i < CV * CV; i++) put_argb(big + 4 * i, cvs[4 * i], cvs[4 * i + 1], cvs[4 * i + 2], cvs[4 * i + 3]);
    int h = CV / 2;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < h; x++) {
            float s[4] = {0, 0, 0, 0};
            for (int k = 0; k < 4; k++) {
                const float *p = cvs + 4 * ((2 * y + (k >> 1)) * CV + 2 * x + (k & 1));
                s[0] += p[0], s[1] += p[1], s[2] += p[2], s[3] += p[3];
            }
            put_argb(small + 4 * (y * h + x), s[0] / 4, s[1] / 4, s[2] / 4, s[3] / 4);
        }
}

#endif
