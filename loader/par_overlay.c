// par_overlay.c - portable core of the in-game overlay, see par_overlay.h.
#include "par_overlay.h"
#include "par_overlay_font.h"
#include <ctype.h>
#include <stdarg.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// What the overlay calls the physics engine and the untouched mode. The PhysX games keep these defaults;
// the Jolt mini-game (playground/standalone/overlay_ui.c) defines its own before including this file.
#ifndef OVL_ENGINE_NAME
#define OVL_ENGINE_NAME "PHYSX"
#endif
#ifndef OVL_ORIGINAL_NAME
#define OVL_ORIGINAL_NAME "ORIGINAL"
#endif
#ifndef OVL_LEVEL0_LINE
#define OVL_LEVEL0_LINE "THE GAME'S OWN PHYSX, ONE THREAD"
#endif
#ifndef OVL_EXACT_DETAIL
#define OVL_EXACT_DETAIL "ORIGINAL EFFECTS"
#endif
#ifdef OVL_PLAYGROUND_PHYSX_FPS
// Steps per second the physics could sustain, from the mean step time. Thousands are shortened (1.2K), so a
// nearly free step does not print a four-digit number that looks like a measurement.
static void rate_text(char* out, size_t size, double step_ms)
{
    double v = step_ms > 0.0 ? 1000.0 / step_ms : 0.0;
    if (v <= 0.0) snprintf(out, size, "--");
    else if (v < 999.5) snprintf(out, size, "%d", (int)(v + 0.5));
    else if (v < 9950.0) snprintf(out, size, "%.1fK", v / 1000.0);
    else if (v < 99500.0) snprintf(out, size, "%dK", (int)(v / 1000.0 + 0.5));
    else snprintf(out, size, "99K+");
}
#endif

// ================================================================================================ frame statistics
static int cmp_float(const void* a, const void* b) { float x = *(const float*)a, y = *(const float*)b; return x < y ? -1 : (x > y ? 1 : 0); }

void ovl_stats(const OvlFrame* ring, unsigned ring_size, unsigned total, unsigned now_ms, unsigned window_ms, OvlStats* o)
{
    float tmp[4096];
    unsigned avail, lim = window_ms > 1000u ? window_ms : 1000u;
    double sum = 0, sum_on = 0, sum_off = 0, sum_1s = 0; int n1s = 0, n = 0;
    memset(o, 0, sizeof(*o));
    if (!ring || ring_size < 64 || total == 0) return;
    avail = total < ring_size ? total : ring_size;
    if (avail >= ring_size) avail = ring_size - 32;                      // a full ring: its oldest slots may be overwritten while we read
    if (avail > 4096) avail = 4096;
    for (unsigned i = 0; i < avail; ++i) {
        const OvlFrame* f = &ring[(total - 1u - i) % ring_size];
        float ms = f->ms; unsigned flags = f->flags;
        int age = (int)(now_ms - f->t_ms); if (age < 0) age = 0;          // a frame stamped just after "now" is simply the newest
        if ((unsigned)age > lim) break;                                    // older than anything we use (the ring is in time order)
        if (!(ms > 0.0f)) continue;                                        // also rejects NaN
        if (age < 1000) { n1s++; sum_1s += ms; }
        if ((unsigned)age > window_ms || ms > 2000.0f) continue;           // loading screens and pauses do not count
        tmp[n++] = ms; sum += ms;
        if (flags & 1u) { sum_on += ms; o->n_on++; } else { sum_off += ms; o->n_off++; }
    }
    o->valid = n1s > 0;
    o->fps_now = (double)n1s;
    o->frame_ms = n1s ? sum_1s / n1s : 0.0;
    o->n = n;
    if (n > 0) {
        int worst = n / 100; double w = 0;
        if (worst < 1) worst = 1;
        o->fps_avg = 1000.0 / (sum / n);
        qsort(tmp, (size_t)n, sizeof(float), cmp_float);
        for (int k = 0; k < worst; ++k) w += tmp[n - 1 - k];
        o->fps_low1 = 1000.0 / (w / worst);
    }
    if (o->n_on > 0) o->fps_on = 1000.0 / (sum_on / o->n_on);
    if (o->n_off > 0) o->fps_off = 1000.0 / (sum_off / o->n_off);
}

// ================================================================================================ options
static int ieq(const char* a, const char* b) { for (; *a && *b; ++a, ++b) if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0; return *a == *b; }
static int iprefix(const char* s, const char* prefix) { for (; *prefix; ++s, ++prefix) if (!*s || tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return 0; return 1; }

// The words after pos=: the eight anchors (two letters: top / middle / bottom, then left / middle / right, so "tm" is top middle, "ml" the left side) and a few spellings of them.
static const struct { const char* word; int pos; } k_pos_words[] = {
    { "tl", OVL_POS_TL }, { "tm", OVL_POS_TM }, { "tc", OVL_POS_TM }, { "top", OVL_POS_TM }, { "tr", OVL_POS_TR },
    { "ml", OVL_POS_ML }, { "lm", OVL_POS_ML }, { "left", OVL_POS_ML }, { "mr", OVL_POS_MR }, { "rm", OVL_POS_MR }, { "right", OVL_POS_MR },
    { "bl", OVL_POS_BL }, { "bm", OVL_POS_BM }, { "bc", OVL_POS_BM }, { "bottom", OVL_POS_BM }, { "br", OVL_POS_BR } };

static int percent_to_permille(const char* s, int* out)         // "37", "37.5", ".5": 0 .. 100 percent; 0 when it is not a number in that range
{
    char* end; double v;
    if (!(isdigit((unsigned char)s[0]) || (s[0] == '.' && isdigit((unsigned char)s[1])))) return 0;
    v = strtod(s, &end);
    if (*end || v < 0.0 || v > 100.0) return 0;
    *out = (int)(v * 10.0 + 0.5);
    return 1;
}

void ovl_parse_config(const char* text, OvlConfig* cfg, void (*note)(const char* msg))
{
    char line[512], msg[160]; const char* p = text ? text : "";
    while (*p) {
        size_t n = 0; char *t, *hash;
        while (p[n] && p[n] != '\n' && n < sizeof(line) - 1) { line[n] = p[n]; ++n; }
        line[n] = 0; p += n;
        while (*p && *p != '\n') ++p;                                        // the rest of an over-long line is dropped
        if (*p == '\n') ++p;
        hash = strchr(line, '#'); if (hash) *hash = 0;
        for (t = strtok(line, " \t\r,;"); t; t = strtok(NULL, " \t\r,;")) {
            msg[0] = 0;
            if (iprefix(t, "pos=")) {
                int found = -1;
                for (size_t i = 0; i < sizeof(k_pos_words) / sizeof(k_pos_words[0]); ++i) if (ieq(t + 4, k_pos_words[i].word)) { found = k_pos_words[i].pos; break; }
                if (found >= 0) { cfg->pos = found; ovl_pos_anchor(found, &cfg->pos_x, &cfg->pos_y); }
                else if (ieq(t + 4, "center") || ieq(t + 4, "centre") || ieq(t + 4, "middle")) { cfg->pos = -1; cfg->pos_x = cfg->pos_y = OVL_POS_MAX / 2; }
                else snprintf(msg, sizeof(msg), "pos must be tl, tm, tr, ml, mr, bl, bm, br or center (got '%.40s')", t + 4);
            } else if (iprefix(t, "x=") || iprefix(t, "y=")) {
                int v; int* axis = (t[0] == 'x' || t[0] == 'X') ? &cfg->pos_x : &cfg->pos_y;
                if (percent_to_permille(t + 2, &v)) *axis = v;
                else snprintf(msg, sizeof(msg), "%c must be 0 .. 100 percent (got '%.40s')", (char)tolower((unsigned char)t[0]), t + 2);
            } else if (iprefix(t, "scale=")) {
                float s = (float)atof(t + 6);
                if (s >= 0.5f && s <= 4.0f) cfg->scale = s; else snprintf(msg, sizeof(msg), "scale must be 0.5 .. 4 (got '%.40s')", t + 6);
            } else if (iprefix(t, "interval=")) {
                int v = atoi(t + 9);
                if (v >= 100 && v <= 5000) cfg->interval_ms = v; else snprintf(msg, sizeof(msg), "interval must be 100 .. 5000 ms (got '%.40s')", t + 9);
            } else if (iprefix(t, "states=")) {
                if (ieq(t + 7, "all")) cfg->states = 1; else if (ieq(t + 7, "min")) cfg->states = 2;
                else snprintf(msg, sizeof(msg), "states must be all or min (got '%.40s')", t + 7);
            } else if (iprefix(t, "popup=")) {
                int v = atoi(t + 6);
                if (ieq(t + 6, "off") || ieq(t + 6, "0")) cfg->popup_ms = 0;
                else if (ieq(t + 6, "on")) cfg->popup_ms = OVL_POPUP_HOLD_MS;
                else if (v >= 1 && v <= 30) cfg->popup_ms = v * 1000;
                else snprintf(msg, sizeof(msg), "popup must be off, on or 1 .. 30 seconds (got '%.40s')", t + 6);
            } else if (ieq(t, "off") || ieq(t, "0")) cfg->mode = OVL_MODE_OFF;
            else if (ieq(t, "simple") || ieq(t, "1")) cfg->mode = OVL_MODE_SIMPLE;
            else if (ieq(t, "full") || ieq(t, "2")) { cfg->mode = OVL_MODE_FULL; cfg->full = 1; }
            else snprintf(msg, sizeof(msg), "ignored unknown option '%.40s'", t);
            if (msg[0] && note) note(msg);
        }
    }
}

// ================================================================================================ placement
static const struct { int fx, fy; const char* name; } k_anchor[OVL_POS_COUNT] = {            // indexed by OVL_POS_*
    { 0, 0, "top-left" }, { OVL_POS_MAX, 0, "top-right" }, { 0, OVL_POS_MAX, "bottom-left" }, { OVL_POS_MAX, OVL_POS_MAX, "bottom-right" },
    { OVL_POS_MAX / 2, 0, "top middle" }, { OVL_POS_MAX / 2, OVL_POS_MAX, "bottom middle" }, { 0, OVL_POS_MAX / 2, "left side" }, { OVL_POS_MAX, OVL_POS_MAX / 2, "right side" } };
static const int k_clockwise[OVL_POS_COUNT] = { OVL_POS_TL, OVL_POS_TM, OVL_POS_TR, OVL_POS_MR, OVL_POS_BR, OVL_POS_BM, OVL_POS_BL, OVL_POS_ML };
#define ANCHOR_SLACK 25                                                      // permille on each axis (2.5 %) that still counts as being at an anchor

static int clamp_permille(int v) { return v < 0 ? 0 : (v > OVL_POS_MAX ? OVL_POS_MAX : v); }

int ovl_pos_anchor(int pos, int* fx, int* fy)
{
    int ok = pos >= 0 && pos < OVL_POS_COUNT;
    if (!ok) pos = OVL_POS_TL;
    *fx = k_anchor[pos].fx; *fy = k_anchor[pos].fy;
    return ok;
}

int ovl_pos_match(int fx, int fy)
{
    for (int i = 0; i < OVL_POS_COUNT; ++i) if (abs(fx - k_anchor[i].fx) <= ANCHOR_SLACK && abs(fy - k_anchor[i].fy) <= ANCHOR_SLACK) return i;
    return -1;
}

void ovl_pos_next(int fx, int fy, int* nx, int* ny)
{
    int at = ovl_pos_match(fx, fy), k, target;
    if (at >= 0) {
        for (k = 0; k < OVL_POS_COUNT && k_clockwise[k] != at; ++k) { }
        target = k_clockwise[(k + 1) % OVL_POS_COUNT];
    } else {                                                                 // somewhere free: the nearest anchor first, so that the next presses walk the ring from there
        long best = -1;
        target = OVL_POS_TL;
        for (k = 0; k < OVL_POS_COUNT; ++k) {
            long dx = fx - k_anchor[k_clockwise[k]].fx, dy = fy - k_anchor[k_clockwise[k]].fy, d = dx * dx + dy * dy;
            if (best < 0 || d < best) { best = d; target = k_clockwise[k]; }
        }
    }
    ovl_pos_anchor(target, nx, ny);
}

void ovl_pos_name(int fx, int fy, char* out, int n)
{
    int at = ovl_pos_match(fx, fy);
    if (!out || n <= 0) return;
    if (at >= 0) snprintf(out, (size_t)n, "%s", k_anchor[at].name);
    else if (abs(fx - OVL_POS_MAX / 2) <= ANCHOR_SLACK && abs(fy - OVL_POS_MAX / 2) <= ANCHOR_SLACK) snprintf(out, (size_t)n, "centre");
    else snprintf(out, (size_t)n, "%d%% across, %d%% down", (clamp_permille(fx) + 5) / 10, (clamp_permille(fy) + 5) / 10);
}

int ovl_pos_above(int fy) { return fy > OVL_POS_MAX / 2; }

static int share(int room, int f)                                            // f permille of `room` (which may be negative: no room), rounded to the nearest, halves away from zero
{
    long long v = (long long)room * f;
    return (int)(v >= 0 ? (v + 500) / 1000 : -((-v + 500) / 1000));
}

int ovl_place(int fx, int fy, int above, int bw, int bh, int cw, int ch, int fixed_h, int* x, int* y)
{
    int margin = bh / 90 < 6 ? 6 : bh / 90, px, py, body;
    *x = 0; *y = 0;
    if (cw <= 0 || ch <= 0 || cw > bw || ch > bh) return 0;
    if (fixed_h < 1 || fixed_h > ch) fixed_h = ch;
    body = ch - fixed_h;
    px = margin + share(bw - cw - 2 * margin, clamp_permille(fx));
    py = margin + share(bh - fixed_h - 2 * margin, clamp_permille(fy)) - (above ? body : 0);
    if (px > bw - cw) px = bw - cw;
    if (px < 0) px = 0;
    if (py > bh - ch) py = bh - ch;
    if (py < 0) py = 0;
    *x = px; *y = py;
    return 1;
}

int ovl_card_origin(int pos, int bw, int bh, int cw, int ch, int* x, int* y)
{
    int fx, fy;
    ovl_pos_anchor(pos, &fx, &fy);
    return ovl_place(fx, fy, ovl_pos_above(fy), bw, bh, cw, ch, ch, x, y);
}

// ================================================================================================ back buffer layouts
int ovl_convert_card(unsigned* dst, const unsigned* src, int w, int h, int kind)
{
    size_t n = (w > 0 && h > 0) ? (size_t)w * (size_t)h : 0, i;
    if ((kind != OVL_PX_BGRA8 && kind != OVL_PX_RGBA8) || (n && (!dst || !src))) return 0;
    if (kind == OVL_PX_BGRA8) { if (n && dst != src) memcpy(dst, src, n * sizeof(unsigned)); return 1; }
    for (i = 0; i < n; ++i) { unsigned p = src[i]; dst[i] = (p & 0xFF00FF00u) | ((p & 0xFFu) << 16) | ((p >> 16) & 0xFFu); }          // A and G stay, R and B trade places
    return 1;
}

// ================================================================================================ pixels
typedef struct Img { unsigned* p; int w, h; } Img;

static void blend_px(Img* im, int x, int y, unsigned rgb, unsigned a)             // the image is opaque, a = coverage 0..255
{
    unsigned* d; unsigned dc, inv, r, g, b;
    if ((unsigned)x >= (unsigned)im->w || (unsigned)y >= (unsigned)im->h || a == 0) return;
    d = &im->p[(size_t)y * im->w + x]; dc = *d; inv = 255u - a;
    r = (((rgb >> 16) & 255u) * a + ((dc >> 16) & 255u) * inv + 127u) / 255u;
    g = (((rgb >> 8) & 255u) * a + ((dc >> 8) & 255u) * inv + 127u) / 255u;
    b = ((rgb & 255u) * a + (dc & 255u) * inv + 127u) / 255u;
    *d = 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void fill_rect(Img* im, int x, int y, int w, int h, unsigned rgb)
{
    int x1 = x + w, y1 = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > im->w) x1 = im->w;
    if (y1 > im->h) y1 = im->h;
    for (int yy = y; yy < y1; ++yy) for (int xx = x; xx < x1; ++xx) im->p[(size_t)yy * im->w + xx] = 0xFF000000u | rgb;
}

// ================================================================================================ glyph rasterizer
// Anti-aliased scanline fill by signed-area accumulation (the method of font-rs / stb_truetype's v2 rasterizer): every edge adds its signed
// coverage to a float row buffer, a running sum along the row then gives each pixel's exact coverage.  The row buffer has two spare columns.
static void acc_line(float* a, int stride, int h, float x0, float y0, float x1, float y1)
{
    float dir = 1.0f, dxdy, x; int ys = 0, ye;
    if (y0 == y1) return;
    if (y0 > y1) { float t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; dir = -1.0f; }
    dxdy = (x1 - x0) / (y1 - y0); x = x0;
    if (y0 < 0.0f) x -= y0 * dxdy; else ys = (int)y0;
    ye = (int)ceilf(y1); if (ye > h) ye = h;
    for (int y = ys; y < ye; ++y) {
        float* row = a + (size_t)y * stride;
        float dy = fminf((float)(y + 1), y1) - fmaxf((float)y, y0);
        float xn = x + dxdy * dy, d = dy * dir;
        float xa = x < xn ? x : xn, xb = x < xn ? xn : x;
        float xaf = floorf(xa), xbc = ceilf(xb);
        int xai = (int)xaf, xbi = (int)xbc;
        if (xbi <= xai + 1) {
            float xmf = 0.5f * (x + xn) - xaf;
            row[xai] += d - d * xmf;
            row[xai + 1] += d * xmf;
        } else {
            float s = 1.0f / (xb - xa), xf = xa - xaf;
            float a0 = 0.5f * s * (1.0f - xf) * (1.0f - xf);
            float xbf = xb - xbc + 1.0f, am = 0.5f * s * xbf * xbf;
            row[xai] += d * a0;
            if (xbi == xai + 2) {
                row[xai + 1] += d * (1.0f - a0 - am);
            } else {
                float a1 = s * (1.5f - xf), a2;
                row[xai + 1] += d * (a1 - a0);
                for (int xi = xai + 2; xi < xbi - 1; ++xi) row[xi] += d * s;
                a2 = a1 + (float)(xbi - xai - 3) * s;
                row[xbi - 1] += d * (1.0f - a2 - am);
            }
            row[xbi] += d * am;
        }
        x = xn;
    }
}

static void acc_quad(float* a, int stride, int h, float x0, float y0, float x1, float y1, float x2, float y2)
{
    float dx = x0 - 2.0f * x1 + x2, dy = y0 - 2.0f * y1 + y2;
    float dev = sqrtf(dx * dx + dy * dy) * 0.25f;                           // largest distance between the curve and its chord
    int n = (int)ceilf(sqrtf(dev / 0.1f)), i; float px = x0, py = y0;      // flattened to within 0.1 pixel
    if (n < 1) n = 1;
    if (n > 32) n = 32;
    for (i = 1; i <= n; ++i) {
        float t = (float)i / (float)n, u = 1.0f - t;
        float x = u * u * x0 + 2.0f * u * t * x1 + t * t * x2, y = u * u * y0 + 2.0f * u * t * y1 + t * t * y2;
        acc_line(a, stride, h, px, py, x, y); px = x; py = y;
    }
}

typedef struct OvlGlyph { int key; int x0, y0, w, h; unsigned char* a; } OvlGlyph;    // x0/y0: bitmap origin relative to the pen on the baseline (y down)
#define GCACHE 1024
static OvlGlyph g_cache[GCACHE];

static void rasterize(const short* ops, int n, float scale, OvlGlyph* g)
{
    int minx = 32767, miny = 32767, maxx = -32768, maxy = -32768, have = 0, i;
    int left, top, w, h, stride;
    float *acc, sx = 0, sy = 0, cx = 0, cy = 0;
    for (i = 0; i < n; ) {
        int op = ops[i], np = op == 2 ? 2 : (op == 3 ? 0 : 1);
        for (int j = 0; j < np; ++j) {
            int x = ops[i + 1 + 2 * j], y = ops[i + 2 + 2 * j];
            if (x < minx) minx = x;
            if (x > maxx) maxx = x;
            if (y < miny) miny = y;
            if (y > maxy) maxy = y;
            have = 1;
        }
        i += 1 + 2 * np;
    }
    if (!have) return;                                                      // a space: nothing to draw
    left = (int)floorf((float)minx * scale) - 1; top = (int)floorf((float)-maxy * scale) - 1;
    w = (int)ceilf((float)maxx * scale) + 1 - left; h = (int)ceilf((float)-miny * scale) + 1 - top;
    if (w <= 0 || h <= 0 || w > 4000 || h > 4000) return;
    stride = w + 2;
    acc = (float*)calloc((size_t)stride * h, sizeof(float));
    g->a = (unsigned char*)malloc((size_t)w * h);
    if (!acc || !g->a) { free(acc); free(g->a); g->a = NULL; return; }
#define PX(v) ((float)(v) * scale - (float)left)
#define PY(v) (-(float)(v) * scale - (float)top)
    for (i = 0; i < n; ) {
        int op = ops[i];
        if (op == 0) { sx = cx = PX(ops[i + 1]); sy = cy = PY(ops[i + 2]); i += 3; }
        else if (op == 1) { float nx = PX(ops[i + 1]), ny = PY(ops[i + 2]); acc_line(acc, stride, h, cx, cy, nx, ny); cx = nx; cy = ny; i += 3; }
        else if (op == 2) {
            float qx = PX(ops[i + 1]), qy = PY(ops[i + 2]), nx = PX(ops[i + 3]), ny = PY(ops[i + 4]);
            acc_quad(acc, stride, h, cx, cy, qx, qy, nx, ny); cx = nx; cy = ny; i += 5;
        }
        else { acc_line(acc, stride, h, cx, cy, sx, sy); cx = sx; cy = sy; i += 1; }
    }
#undef PX
#undef PY
    for (int y = 0; y < h; ++y) {
        float run = 0.0f;
        for (int x = 0; x < w; ++x) {
            float c; run += acc[(size_t)y * stride + x]; c = fabsf(run); if (c > 1.0f) c = 1.0f;
            g->a[(size_t)y * w + x] = (unsigned char)(255.0f * powf(c, 0.8f) + 0.5f);   // a little gamma: thin light strokes on a dark card stay readable
        }
    }
    free(acc);
    g->x0 = left; g->y0 = top; g->w = w; g->h = h;
}

static const OvlGlyph* glyph_get(int bold, int px, int ch)
{
    unsigned slot; int key; OvlGlyph *g = NULL;
    if (ch < OVLF_FIRST || ch >= OVLF_FIRST + OVLF_COUNT) ch = '?';
    if (px < 4) px = 4;
    if (px > 400) px = 400;
    key = (bold ? 0x1000000 : 0) | (px << 8) | ch;
    slot = ((unsigned)ch * 2654435761u ^ (unsigned)px * 40503u ^ (bold ? 0x9E37u : 0u)) % GCACHE;
    for (unsigned k = 0; k < 4; ++k) {                                      // a few neighbouring slots, so glyphs that hash alike do not evict each other
        OvlGlyph* c = &g_cache[(slot + k) % GCACHE];
        if (c->key == key) return c;
        if (c->key == 0 && !g) g = c;                                       // the first free one (a valid key is never 0)
    }
    if (!g) g = &g_cache[slot];                                             // all four taken: replace the first
    free(g->a); memset(g, 0, sizeof(*g));
    {
        const short* ops = bold ? ovlf_bold_ops : ovlf_regular_ops;
        const unsigned short* off = bold ? ovlf_bold_off : ovlf_regular_off;
        int k = ch - OVLF_FIRST;
        rasterize(ops + off[k], (int)(off[k + 1] - off[k]), (float)px / (float)OVLF_UPM, g);
    }
    g->key = key;
    return g;
}

void ovl_free(void)
{
    for (int i = 0; i < GCACHE; ++i) { free(g_cache[i].a); memset(&g_cache[i], 0, sizeof(g_cache[i])); }
}

static int adv_of(int px) { return (int)((float)px * (float)OVLF_ADVANCE / (float)OVLF_UPM + 0.5f); }
static int text_w(int px, const char* s) { return (int)strlen(s) * adv_of(px); }
static int cap_of(int px) { return (int)(0.729f * (float)px + 0.5f); }          // height of a capital letter above the baseline

static int draw_text(Img* im, int bold, int px, int x, int base, const char* s, unsigned rgb)    // returns the x after the last character
{
    int adv = adv_of(px);
    for (; *s; ++s, x += adv) {
        const OvlGlyph* g = glyph_get(bold, px, (unsigned char)*s);
        if (!g->a) continue;
        for (int yy = 0; yy < g->h; ++yy)
            for (int xx = 0; xx < g->w; ++xx) blend_px(im, x + g->x0 + xx, base + g->y0 + yy, rgb, g->a[(size_t)yy * g->w + xx]);
    }
    return x;
}

// ================================================================================================ the simple card
#define C_BG      0x181A1Eu          // the panel's colours (Theme in UnhobbleX.cs)
#define C_BORDER  0x3C4048u
#define C_TEXT    0x969CA6u
#define C_BRIGHT  0xEBEEF2u
#define C_ON      0x46C878u
#define C_OFF     0xEB5A50u
#define C_ENHANCED 0x7A54BEu
#define C_PROMAX  0xD66E1Eu
#define C_GPU     0x568C14u          // NVIDIA GPU PhysX (the panel's ModeSwitch colour)
#define C_AMBER   0xEBBE46u

#define CARD_W 272.0f                // designed size in pixels at scale 1.0
#define CARD_H 88.0f

static float clamp_scale(float s) { return s < 0.5f ? 0.5f : (s > 6.0f ? 6.0f : s); }

void ovl_simple_size(float scale, int* w, int* h)
{
    scale = clamp_scale(scale);
    *w = (int)(CARD_W * scale + 0.5f); *h = (int)(CARD_H * scale + 0.5f);
}

// "LABEL value" pair on one baseline: label in grey, value bright (or in the given colour); returns the x after it
static int pair(Img* im, int px, int x, int base, const char* label, const char* value, unsigned vcol)
{
    x = draw_text(im, 0, px, x, base, label, C_TEXT);
    return draw_text(im, 1, px, x, base, value, vcol);
}

static unsigned mix(unsigned a, unsigned b, unsigned wb);

int ovl_level(const OvlInfo* in) { return in->gpu ? 4 : !in->hook_ok ? -1 :!in->enabled ? 0 : in->promax ? 3 : in->enhanced ? 2 : 1; }

int ovl_render_simple(unsigned* px, int capacity_px, const OvlInfo* in, float scale, int* ow, int* oh)
{
    int W, H, thr; float sc = clamp_scale(scale);
    Img im; char buf[64]; const OvlStats* st = &in->st;
    int level = ovl_level(in);
    unsigned mode_col = ovl_mode_colour(level);
    const char* mode_label = ovl_mode_label(level);
#define U(v) ((int)((v) * sc + 0.5f))
    ovl_simple_size(scale, &W, &H);
    if (ow) *ow = W;
    if (oh) *oh = H;
    if (!px || capacity_px < W * H) return 0;
    im.p = px; im.w = W; im.h = H;
    fill_rect(&im, 0, 0, W, H, C_BORDER);
    fill_rect(&im, 1, 1, W - 2, H - 2, C_BG);

    {   // the headline: selected mode and in-game mode keys, edge to edge at the top; comparisons belong in the benchmarking tools
        int xl = U(14), pxT = U(10), base = U(13);
        unsigned tint = ((mode_col & 0xFEFEFEu) >> 1);
        fill_rect(&im, 1, 1, W - 2, U(18), tint);
        draw_text(&im, 1, pxT, xl, base, mode_label, C_BRIGHT);
        if ((in->hook_ok || in->gpu) && !in->keys_disabled) {        // the keys themselves where they fit beside the mode's name, else where to find them
            const char *pk = in->keys.name[OVL_KEY_PREV], *nk = in->keys.name[OVL_KEY_NEXT], *dk = in->keys.name[OVL_KEY_DETAILS]; char keys[64], alt[64]; int room = W - U(14) - (U(14) + text_w(pxT, mode_label) + U(12));
            keys[0] = alt[0] = 0;
            if (in->gpu) { if (*dk) snprintf(alt, sizeof(alt), "%s: INFO", dk); }                       // GPU PhysX: the game chose at launch, the mode keys switch nothing
            else if (*pk && *nk) { snprintf(alt, sizeof(alt), "%s/%s: MODE", pk, nk); if (*dk) snprintf(keys, sizeof(keys), "%s  %s: INFO", alt, dk); }
            else if (*nk || *pk) snprintf(alt, sizeof(alt), "%s: %s MODE", *nk ? nk : pk, *nk ? "NEXT" : "PREV");
            if (!keys[0] || text_w(pxT, keys) > room) snprintf(keys, sizeof(keys), "%s", alt);
            if (!in->gpu && (!keys[0] || text_w(pxT, keys) > room)) snprintf(keys, sizeof(keys), "KEYS: EXTRA SETTINGS");
            if (keys[0] && text_w(pxT, keys) <= room) draw_text(&im, 0, pxT, W - U(14) - text_w(pxT, keys), base, keys, C_BRIGHT);
        }
    }

    {   // row B: frame rate, 1 % low, frame time
        int xl = U(14), pxBig = U(38), pxVal = U(16), pxLab = U(11), baseB = U(54), col1 = xl + U(112), col2 = col1 + U(66), x;
        unsigned lowc = C_BRIGHT;
        if (st->valid) {
            int f = (int)(st->fps_now + 0.5); if (f > 9999) f = 9999;
            snprintf(buf, sizeof(buf), "%d", f);
        } else snprintf(buf, sizeof(buf), "--");
        x = draw_text(&im, 1, pxBig, xl, baseB, buf, C_BRIGHT);
        if (strlen(buf) <= 3) draw_text(&im, 0, U(12), x + U(3), baseB, "FPS", C_TEXT);
        if (st->valid && st->n > 0 && st->fps_low1 < 0.5 * st->fps_avg) lowc = C_AMBER;               // stutter: the worst frames are far below the average
        draw_text(&im, 0, pxLab, col1, baseB - cap_of(pxVal) - U(6), "1% LOW", C_TEXT);
        if (st->valid && st->n > 0) snprintf(buf, sizeof(buf), "%d", (int)(st->fps_low1 + 0.5)); else snprintf(buf, sizeof(buf), "--");
        draw_text(&im, 1, pxVal, col1, baseB, buf, lowc);
#ifdef OVL_PLAYGROUND_PHYSX_FPS
        draw_text(&im, 0, pxLab, col2, baseB - cap_of(pxVal) - U(6), OVL_ENGINE_NAME " FPS", C_TEXT);
        rate_text(buf, sizeof(buf), pg_overlay_step_ms);
#else
        draw_text(&im, 0, pxLab, col2, baseB - cap_of(pxVal) - U(6), "FRAME MS", C_TEXT);
        if (st->valid) snprintf(buf, sizeof(buf), "%.1f", st->frame_ms); else snprintf(buf, sizeof(buf), "--");
#endif
        draw_text(&im, 1, pxVal, col2, baseB, buf, C_BRIGHT);
    }
    fill_rect(&im, U(14), U(62), W - U(14) - U(10), 1, C_BORDER);

    if (in->gpu) {   // row C, GPU PhysX: the physics is on the graphics card (no CPU timing), the busiest logical processor, UnhobbleX's CPU hook off
        char ts[16]; int xl = U(14), px = U(12), base = U(77), gap, x;
        if (in->cpu_top >= 0.0) snprintf(ts, sizeof(ts), "%d%%", (int)((in->cpu_top > 1.0 ? 1.0 : in->cpu_top) * 100.0 + 0.5)); else snprintf(ts, sizeof(ts), "--");
        while (px > 7 && text_w(px, "PHYSX GPU  TOP CORE 100%  CPU HOOK OFF") > W - xl - U(10)) --px;
        gap = 2 * adv_of(px);
        x = pair(&im, px, xl, base, "PHYSX ", "GPU", mix(C_GPU, C_BRIGHT, 120));
        x = pair(&im, px, x + gap, base, "TOP CORE ", ts, in->cpu_top >= 0.9 ? C_AMBER : C_BRIGHT);
        pair(&im, px, x + gap, base, "CPU HOOK ", "OFF", C_BRIGHT);
    } else
    {   // row C: the share of every frame the physics takes, the busiest logical processor (one thread flat out shows there), the CPU threads physics runs on
        char ps[16], ts[16], gs[16]; int xl = U(14), px = U(12), base = U(77), gap, x;
        double share = in->hook_ok && in->physx_ms >= 0.0 && st->valid && st->frame_ms > 0.0 ? in->physx_ms / st->frame_ms : -1.0;
        if (share >= 0.0) snprintf(ps, sizeof(ps), "%d%%", (int)((share > 1.0 ? 1.0 : share) * 100.0 + 0.5)); else snprintf(ps, sizeof(ps), "--");
        if (in->cpu_top >= 0.0) snprintf(ts, sizeof(ts), "%d%%", (int)((in->cpu_top > 1.0 ? 1.0 : in->cpu_top) * 100.0 + 0.5)); else snprintf(ts, sizeof(ts), "--");
        if (in->hook_ok) { thr = in->enabled ? (in->threads > 2 ? in->threads : 2) : 1; snprintf(gs, sizeof(gs), "%d", thr); } else snprintf(gs, sizeof(gs), "--");
        while (px > 7 && text_w(px, OVL_ENGINE_NAME " 100%  TOP CORE 100%  THREADS 128") > W - xl - U(10)) --px;   // the widest the row can get decides its size, so it never jumps
        gap = 2 * adv_of(px);
        x = pair(&im, px, xl, base, OVL_ENGINE_NAME " ", ps, share >= 0.5 ? C_AMBER : C_BRIGHT);                       // amber: physics takes half of every frame or more
        x = pair(&im, px, x + gap, base, "TOP CORE ", ts, in->cpu_top >= 0.9 ? C_AMBER : C_BRIGHT);        // amber: a thread at its limit
        pair(&im, px, x + gap, base, "THREADS ", gs, C_BRIGHT);
    }

#undef U
    return 1;
}

#ifndef OVL_ORIGINAL_PHYSX_LABEL
#define OVL_ORIGINAL_PHYSX_LABEL "ORIGINAL PHYSX"
#endif
// ================================================================================================ the mode popup
const char* ovl_mode_label(int level)
{
    switch (level) { case 0: return OVL_ORIGINAL_PHYSX_LABEL; case 1: return "UNHOBBLEX"; case 2: return "UNHOBBLEX+"; case 3: return "UNHOBBLEX MAX"; case 4: return "NVIDIA GPU PHYSX"; default: return "NO HOOK"; }
}
unsigned ovl_mode_colour(int level)
{
    switch (level) { case 0: return C_OFF; case 1: return C_ON; case 2: return C_ENHANCED; case 3: return C_PROMAX; case 4: return C_GPU; default: return C_TEXT; }
}

typedef struct LineSink { OvlLine* out; int max, n; } LineSink;
static void add_line(LineSink* s, int kind, const char* fmt, ...)
{
    va_list ap;
    if (s->n >= s->max) return;
    va_start(ap, fmt); vsnprintf(s->out[s->n].text, sizeof(s->out[s->n].text), fmt, ap); va_end(ap);
    s->out[s->n++].kind = kind;
}

// The controls: "KEY: WHAT" parts packed into lines of at most OVL_POPUP_COLS characters (part by part, a part never split).
static void pack_key(LineSink* s, char* line, const char* part)
{
    size_t n = strlen(line), m = strlen(part);
    if (!m) return;
    if (n && n + 3 + m <= OVL_POPUP_COLS) { snprintf(line + n, OVL_POPUP_COLS + 1 - n, "   %s", part); return; }
    if (n) add_line(s, OVL_LINE_KEY, "%s", line);
    snprintf(line, OVL_POPUP_COLS + 1, "%s", part);
}
static void add_keys(LineSink* s, const OvlPopup* p)
{
    const OvlKeys* k = &p->keys; char line[OVL_POPUP_COLS + 1], part[OVL_POPUP_COLS + 1]; int before = s->n;
#define K(i) (k->name[i])
#define PART(cond, ...) do { if (cond) { snprintf(part, sizeof(part), __VA_ARGS__); pack_key(s, line, part); } } while (0)
    line[0] = 0;
    if (p->level != 4) {                                                         // GPU PhysX: the game chose at launch, the mode keys switch nothing
        if (*K(OVL_KEY_PREV) && *K(OVL_KEY_NEXT)) PART(1, "%s / %s: PREVIOUS / NEXT MODE", K(OVL_KEY_PREV), K(OVL_KEY_NEXT));
        else { PART(*K(OVL_KEY_PREV), "%s: PREVIOUS MODE", K(OVL_KEY_PREV)); PART(*K(OVL_KEY_NEXT), "%s: NEXT MODE", K(OVL_KEY_NEXT)); }
        PART(*K(OVL_KEY_TOGGLE), "%s: " OVL_ORIGINAL_NAME " / UNHOBBLEX", K(OVL_KEY_TOGGLE));
    }
    PART(*K(OVL_KEY_OVERLAY), "%s: OVERLAY", K(OVL_KEY_OVERLAY));
    PART(*K(OVL_KEY_DETAILS), "%s: DETAILS", K(OVL_KEY_DETAILS));
    PART(*K(OVL_KEY_MOVE), "%s: MOVE", K(OVL_KEY_MOVE));
    if (p->level == 3 && (p->game == OVL_GAME_BL2 || p->game == OVL_GAME_MIRRORS) && *K(OVL_KEY_RISE)) {   // UnhobbleX Max's flight, when its keys are on
        if (line[0]) { add_line(s, OVL_LINE_KEY, "%s", line); line[0] = 0; }
        PART(1, "HOLD %s: FLY / RISE", K(OVL_KEY_RISE));
        PART(*K(OVL_KEY_FORWARD) && *K(OVL_KEY_LEFT) && *K(OVL_KEY_BACK) && *K(OVL_KEY_RIGHT), "%s %s %s %s: MOVE", K(OVL_KEY_FORWARD), K(OVL_KEY_LEFT), K(OVL_KEY_BACK), K(OVL_KEY_RIGHT));
        PART(*K(OVL_KEY_DESCEND), "%s: DOWN", K(OVL_KEY_DESCEND));
        PART(*K(OVL_KEY_BOOST), "%s: FAST", K(OVL_KEY_BOOST));
        PART(*K(OVL_KEY_CANCEL), "%s: LAND", K(OVL_KEY_CANCEL));
    }
    if (line[0]) add_line(s, OVL_LINE_KEY, "%s", line);
    if (s->n == before) add_line(s, OVL_LINE_KEY, "SHORTCUTS: PANEL > EXTRA SETTINGS");          // every key switched off in the panel
#undef PART
#undef K
}

static void add_bl2_budget(LineSink* s, const OvlPopup* p, int fps)
{
    if (p->budget_bench) add_line(s, OVL_LINE_FEATURE, "MAXIMUM PARTICLES (BENCHMARK)");
    else if (p->adaptive == 1) add_line(s, OVL_LINE_FEATURE, "ADAPTIVE %d FPS TARGET", fps);
    else add_line(s, OVL_LINE_FEATURE, "MAXIMUM PARTICLES");
}

// What each mode does in each game, and its controls: short versions of the panel's notes (tools/UnhobbleX/Modes.cs), at most OVL_POPUP_COLS characters a line.
int ovl_popup_lines(const OvlPopup* p, OvlLine* out, int max)
{
    LineSink s;
    int fps = p->budget_fps > 0 ? p->budget_fps : 60;
    s.out = out; s.max = max < 0 ? 0 : max; s.n = 0;
    switch (p->level) {
    case -1:
        add_line(&s, OVL_LINE_NOTE, "PHYSX HOOK NOT ACTIVE (YET)");
        add_line(&s, OVL_LINE_NOTE, "SEE PHYSX_LOADER.LOG IN THE GAME FOLDER");
        break;
    case 0:
        add_line(&s, OVL_LINE_FEATURE, OVL_LEVEL0_LINE);
        add_line(&s, OVL_LINE_FEATURE, "NOTHING CHANGED BY UNHOBBLEX");
        break;
    case 1:
        add_line(&s, OVL_LINE_FEATURE, "THREADED CPU " OVL_ENGINE_NAME ": %d THREADS", p->threads);
        add_line(&s, OVL_LINE_FEATURE, OVL_EXACT_DETAIL);
        if (p->game == OVL_GAME_BL2) add_line(&s, OVL_LINE_FEATURE, "FLUID COLLISION + SPH PASSES THREADED");
        else if (p->game == OVL_GAME_CM2) add_line(&s, OVL_LINE_FEATURE, "FLUID COLLISION THREADED");
        else add_line(&s, OVL_LINE_FEATURE, "SUPPORTED WORKLOADS RUN IN PARALLEL");
        break;
    case 2:
        switch (p->game) {
        case OVL_GAME_BL2:
            add_line(&s, OVL_LINE_FEATURE, "ORIGINAL PARTICLE BUDGETS");
            add_line(&s, OVL_LINE_FEATURE, "OPTIMIZED GOO WITH COHESION");
            if (p->adaptive == 1 && !p->budget_bench) add_line(&s, OVL_LINE_FEATURE, "ADAPTIVE DETAIL, %d FPS TARGET", fps);
            else add_line(&s, OVL_LINE_FEATURE, "STANDARD SIMULATION DETAIL");
            break;
        case OVL_GAME_MIRRORS:
            add_line(&s, OVL_LINE_FEATURE, "THREADED PARTICLE COLLISIONS");
            add_line(&s, OVL_LINE_FEATURE, "STOCK EFFECTS AND PARTICLE BUDGETS");
            break;
        case OVL_GAME_MAFIA:
            if (p->budget_fixed > 0) add_line(&s, OVL_LINE_FEATURE, "FIXED CLOTH EFFORT %d%%%s", p->budget_fixed, p->budget_bench ? " (BENCHMARK)" : "");
            else add_line(&s, OVL_LINE_FEATURE, "ADAPTIVE CLOTH BUDGET, %d FPS TARGET", fps);
            add_line(&s, OVL_LINE_FEATURE, "RESTING DEBRIS SKIPS COLLISION WORK");
            add_line(&s, OVL_LINE_FEATURE, "NEW + DISTURBED DEBRIS STAYS NATIVE");
            break;
        case OVL_GAME_METRO:
            add_line(&s, OVL_LINE_FEATURE, "SETTLED FLUID SKIPS MESH COLLISIONS");
            add_line(&s, OVL_LINE_FEATURE, "MOVING + NEW PARTICLES STAY NATIVE");
            add_line(&s, OVL_LINE_FEATURE, "PERIODIC SUPPORT CHECKS");
            break;
        case OVL_GAME_ARKHAM:
            if (p->budget_fixed > 0) add_line(&s, OVL_LINE_FEATURE, "FIXED CLOTH EFFORT %d%%%s", p->budget_fixed, p->budget_bench ? " (BENCHMARK)" : "");
            else add_line(&s, OVL_LINE_FEATURE, "ADAPTIVE CLOTH ITERATIONS, %d FPS", fps);
            add_line(&s, OVL_LINE_FEATURE, "CONTACTS, PINS + TEARING KEPT");
            add_line(&s, OVL_LINE_NOTE, "CLOTH CAN LOOK A LITTLE SOFTER");
            break;
        case OVL_GAME_ARKHAM_CITY:
            add_line(&s, OVL_LINE_FEATURE, "EXPERIMENTAL DENSE SMOKE APPROXIMATION");
            if (p->budget_fixed > 0) add_line(&s, OVL_LINE_FEATURE, "FIXED CLOTH EFFORT %d%%%s", p->budget_fixed, p->budget_bench ? " (BENCHMARK)" : "");
            else add_line(&s, OVL_LINE_FEATURE, "REDUCED CLOTH SOLVER EFFORT");
            add_line(&s, OVL_LINE_FEATURE, "LOWER CLOTH UPDATE RATE WHEN POSSIBLE");
            add_line(&s, OVL_LINE_NOTE, "PHYSICS-DEPENDENT GAMEPLAY CAN CHANGE");
            break;
        default:
            add_line(&s, OVL_LINE_FEATURE, "EXPERIMENTAL EFFECTS AND OPTIMIZATIONS");
            break;
        }
        break;
    case 3:
        if (p->game == OVL_GAME_BL2) {
            add_line(&s, OVL_LINE_FEATURE, "ALL UNHOBBLEX+ EFFECTS");
            add_bl2_budget(&s, p, fps);
            add_line(&s, OVL_LINE_FEATURE, "UNLIMITED AMMO + GRENADES");
            add_line(&s, OVL_LINE_FEATURE, "%s", p->keys.name[OVL_KEY_RISE][0] ? "NO-CLIP FLIGHT" : "NO-CLIP FLIGHT: RISE KEY UNAVAILABLE");
        } else if (p->game == OVL_GAME_MIRRORS) {
            add_line(&s, OVL_LINE_FEATURE, "GLASS ON BARGES, PUNCHES + TAKEOFFS");
            add_line(&s, OVL_LINE_FEATURE, "HELD PUNCH: GLASS, CONCRETE + SPARKS");
            add_line(&s, OVL_LINE_FEATURE, "120 DEG SWEEP EVERY 11TH PUNCH");
            add_line(&s, OVL_LINE_FEATURE, "%s", p->keys.name[OVL_KEY_RISE][0] ? "NO-CLIP FLIGHT" : "NO-CLIP FLIGHT: RISE KEY UNAVAILABLE");
        } else add_line(&s, OVL_LINE_FEATURE, "MORE EFFECTS + GAMEPLAY TOOLS");
        break;
    case 4:
        add_line(&s, OVL_LINE_FEATURE, "PHYSX EFFECTS ON THE GRAPHICS CARD");
        add_line(&s, OVL_LINE_FEATURE, "SAME CARD ALSO RENDERS THE GAME");
        add_line(&s, OVL_LINE_FEATURE, "UNHOBBLEX CPU THREADS OFF");
        add_line(&s, OVL_LINE_NOTE, "CPU MODES: PANEL, THEN RESTART THE GAME");
        break;
    }
    if (p->level >= 0 && !p->keys_disabled) add_keys(&s, p);
    return s.n;
}

float ovl_popup_reveal(unsigned elapsed_ms, unsigned hold_ms)
{
    float t;
    if (elapsed_ms < OVL_POPUP_UNFOLD_MS) { t = 1.0f - (float)elapsed_ms / (float)OVL_POPUP_UNFOLD_MS; return 1.0f - t * t * t; }     // ease out: quick start, soft stop
    elapsed_ms -= OVL_POPUP_UNFOLD_MS;
    if (elapsed_ms < hold_ms) return 1.0f;
    elapsed_ms -= hold_ms;
    if (elapsed_ms < OVL_POPUP_FOLD_MS) { t = (float)elapsed_ms / (float)OVL_POPUP_FOLD_MS; return 1.0f - t * t * t; }              // ease in: soft start, quick end
    return 0.0f;
}

float ovl_detail_reveal(unsigned elapsed_ms, int open)
{
    if (open) return ovl_popup_reveal(elapsed_ms, 0xFFFFFFFFu);                                  // unfolds, then open for good
    return elapsed_ms >= OVL_POPUP_FOLD_MS ? 0.0f : ovl_popup_reveal(elapsed_ms + OVL_POPUP_UNFOLD_MS, 0);   // straight into the fold
}
unsigned ovl_detail_elapsed(float reveal, int open)
{
    double r = reveal < 0.0f ? 0.0 : (reveal > 1.0f ? 1.0 : reveal), c = cbrt(1.0 - r);                 // unfold: 1 - (1 - t)^3, fold: 1 - t^3
    return open ? (unsigned)((1.0 - c) * OVL_POPUP_UNFOLD_MS + 0.5) : (unsigned)(c * OVL_POPUP_FOLD_MS + 0.5);
}

#define POP_HDR_H   22.0f            // designed sizes at scale 1.0
#define POP_PAD_T   7.0f
#define POP_PAD_B   8.0f
#define POP_LINE_H  14.0f
#define POP_RULE_H  16.0f            // the "CONTROLS" rule above the first control line

static unsigned mix(unsigned a, unsigned b, unsigned wb)        // wb/256 of b into a
{
    unsigned r = (((a >> 16) & 255u) * (256u - wb) + ((b >> 16) & 255u) * wb) >> 8, g = (((a >> 8) & 255u) * (256u - wb) + ((b >> 8) & 255u) * wb) >> 8, bl = ((a & 255u) * (256u - wb) + (b & 255u) * wb) >> 8;
    return (r << 16) | (g << 8) | bl;
}

int ovl_render_popup(unsigned* px, int capacity_px, const OvlPopup* p, float scale, int header, int* ow, int* oh, int* header_h)
{
    OvlLine lines[OVL_POPUP_LINES]; int n = ovl_popup_lines(p, lines, OVL_POPUP_LINES), W, H, hh, body_h, rule = 0, y0, y, pxL; float sc = clamp_scale(scale);
    unsigned col = ovl_mode_colour(p->level), body_bg = mix(C_BG, col, 18), key_col = mix(col, C_BRIGHT, 110); Img im;
#define U(v) ((int)((v) * sc + 0.5f))
    pxL = U(10);
    for (int i = 0; i < n; ++i) if (lines[i].kind == OVL_LINE_KEY) { rule = 1; break; }
    W = (int)(CARD_W * sc + 0.5f);                                       // the card's width (ovl_simple_size), so the two stack
    hh = header ? U(POP_HDR_H) : 0;
    body_h = U(POP_PAD_T) + n * U(POP_LINE_H) + (rule ? U(POP_RULE_H) : 0) + U(POP_PAD_B);
    H = hh + body_h;
    if (ow) *ow = W;
    if (oh) *oh = H;
    if (header_h) *header_h = hh;
    if (!px || capacity_px < W * H) return 0;
    im.p = px; im.w = W; im.h = H;
    y0 = header == 1 ? hh : 0;                                           // top of the body
    if (header) {                                                        // the mode bar: like the card's bottom row, tinted with the mode's colour
        int top = header == 1 ? 0 : body_h, pxT = U(10);
        fill_rect(&im, 0, top, W, hh, C_BORDER);
        fill_rect(&im, 1, top + 1, W - 2, hh - 2, ((col & 0xFEFEFEu) >> 1));
        draw_text(&im, 1, pxT, U(14), top + (hh + cap_of(pxT)) / 2, ovl_mode_label(p->level), C_BRIGHT);
        if (p->level <= 0 || p->level == 4) draw_text(&im, 0, pxT, W - U(10) - text_w(pxT, "UNHOBBLEX"), top + (hh + cap_of(pxT)) / 2, "UNHOBBLEX", C_BRIGHT);
    }
    fill_rect(&im, 0, y0, W, body_h, C_BORDER);
    fill_rect(&im, 1, y0 + (header == 1 ? 0 : 1), W - 2, body_h - (header ? 1 : 2), body_bg);
    y = y0 + U(POP_PAD_T);
    while (pxL > 6 && U(22) + OVL_POPUP_COLS * adv_of(pxL) > W - U(6)) --pxL;      // the longest line fits at every scale (rounded advances grow at small sizes)
    for (int i = 0, ruled = 0; i < n; ++i) {
        int base;
        if (lines[i].kind == OVL_LINE_KEY && !ruled) {
            int ry = y + U(POP_RULE_H) / 2, pxS = U(9), lw = text_w(pxS, "CONTROLS");
            fill_rect(&im, U(14), ry, W - U(24), 1, mix(body_bg, col, 120));
            fill_rect(&im, U(18), ry - U(5), lw + U(8), U(10), body_bg);
            draw_text(&im, 0, pxS, U(22), ry + cap_of(pxS) / 2, "CONTROLS", C_TEXT);
            y += U(POP_RULE_H); ruled = 1;
        }
        base = y + (U(POP_LINE_H) + cap_of(pxL)) / 2;
        if (lines[i].kind == OVL_LINE_FEATURE) {
            fill_rect(&im, U(14), base - cap_of(pxL) / 2 - U(1.5f), U(3), U(3), col);
            draw_text(&im, 0, pxL, U(22), base, lines[i].text, C_BRIGHT);
        } else draw_text(&im, 0, pxL, U(14), base, lines[i].text, lines[i].kind == OVL_LINE_KEY ? key_col : C_TEXT);
        y += U(POP_LINE_H);
    }
#undef U
    return 1;
}

// ================================================================================================ the full card
// Anti-aliased round-capped line of radius r (a disc when both ends are the same point): every pixel's coverage from its distance to the segment.  The strip's figures are a few
// dozen of these, small enough that the plain per-pixel test is cheaper than building outlines for the glyph rasterizer.
static void capsule(Img* im, float x0, float y0, float x1, float y1, float r, unsigned rgb)
{
    float dx = x1 - x0, dy = y1 - y0, ll = dx * dx + dy * dy;
    int xa = (int)floorf(fminf(x0, x1) - r - 1.0f), xb = (int)ceilf(fmaxf(x0, x1) + r + 1.0f), ya = (int)floorf(fminf(y0, y1) - r - 1.0f), yb = (int)ceilf(fmaxf(y0, y1) + r + 1.0f);
    if (xa < 0) xa = 0;
    if (ya < 0) ya = 0;
    if (xb > im->w) xb = im->w;
    if (yb > im->h) yb = im->h;
    for (int y = ya; y < yb; ++y)
        for (int x = xa; x < xb; ++x) {
            float px = (float)x + 0.5f - x0, py = (float)y + 0.5f - y0, t = ll > 0.0f ? (px * dx + py * dy) / ll : 0.0f, ex, ey, c;
            if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
            ex = px - t * dx; ey = py - t * dy;
            c = r + 0.5f - sqrtf(ex * ex + ey * ey);
            if (c > 0.0f) blend_px(im, x, y, rgb, c >= 1.0f ? 255u : (unsigned)(c * 255.0f + 0.5f));
        }
}

// ---- the stickmen strip: the panel's hobble meter (HobblePanel in tools/UnhobbleX/UnhobbleX.cs) cut down to what reads at this size: the same inputs, cargo classes and smoothing
static const double k_class_ms[5] = { 0.5, 1.5, 3.0, 5.5, 9.2 };               // cargo classes by one-thread PhysX ms per frame
static const char* const k_cargo[6] = { "AN EMPTY CART", "A CRATE", "CRATE + BARREL", "AN X87 ANVIL", "A FULL CART", "EVERYTHING" };
static int class_of(double ms) { int c = 0; while (c < 5 && ms >= k_class_ms[c]) ++c; return c; }
static double effort_of(double fps)                                            // 0 relaxed from ~100 fps, a quarter at 60, half at 40, flat out at 15
{
    if (fps >= 100) return 0;
    if (fps >= 60) return 0.25 * (100 - fps) / 40;
    if (fps >= 40) return 0.25 + 0.25 * (60 - fps) / 20;
    if (fps >= 15) return 0.5 + 0.5 * (40 - fps) / 25;
    return 1;
}
static double pos_of(double fps)                                               // 20 fps and below: all the way left, 60 the middle, 144 and up all the way right
{
    if (fps <= 20) return 0;
    if (fps <= 40) return 0.15 * (fps - 20) / 20;
    if (fps <= 60) return 0.15 + 0.35 * (fps - 40) / 20;
    if (fps <= 144) return 0.5 + 0.5 * (fps - 60) / 84;
    return 1;
}
static int team_of(int threads) { return threads < 1 ? 1 : (threads > 12 ? 12 : threads); }

void ovl_haul_step(OvlHaul* h, double dt, double fps, double load_ms, double share, int threads)
{
    double tl = load_ms > 0.0 ? load_ms : 0.0, ts = share > 0.0 ? share : 0.0, a, s;
    if (dt < 0.0) dt = 0.0;
    if (dt > 0.5) dt = 0.5;                                                    // a long gap (a loading screen) eases in, it does not jump
    if (!(fps > 0.0)) { h->primed = 0; return; }
    if (!h->primed) { h->load = tl; h->share = ts; h->log_fps = log(fps > 1.0 ? fps : 1.0); h->cls = class_of(tl); h->team = team_of(threads); h->pos = pos_of(fps); h->primed = 1; }
    a = 1.0 - exp(-dt / 0.6);
    h->load += (tl - h->load) * a; h->share += (ts - h->share) * a;
    if (h->cls < 5 && h->load > k_class_ms[h->cls] * 1.10) h->cls = class_of(h->load);              // hysteresis: the cargo does not flicker between two classes
    else if (h->cls > 0 && h->load < k_class_ms[h->cls - 1] * 0.90) h->cls = class_of(h->load);
    h->log_fps += (log(fps > 1.0 ? fps : 1.0) - h->log_fps) * (1.0 - exp(-dt / 0.35));
    h->effort = effort_of(exp(h->log_fps));
    h->strain = fmin(1.0, h->share / 0.6);                                     // as the panel's FullStrain
    h->team += (team_of(threads) - h->team) * (1.0 - exp(-dt / 0.25));
    s = 1.25 - 1.1 * h->effort;                                                // 1.25 sprinting .. 0.15 crawling
    h->phase = fmod(h->phase + dt * (2.0 + 5.0 * s), 2.0 * 3.14159265358979 * 64.0);   // (slower than the panel's: the strip moves at 10 frames a second)
    h->scroll = fmod(h->scroll + dt * (12.0 + 100.0 * s), 18.0 * 64.0);
    h->pos += (pos_of(exp(h->log_fps)) - h->pos) * (1.0 - exp(-dt / 0.3));
}

static unsigned frac256(double v) { return v <= 0.0 ? 0u : (v >= 1.0 ? 256u : (unsigned)(v * 256.0)); }
static unsigned effort_tint(double t) { return t < 0.4 ? mix(C_ON, C_AMBER, frac256(t / 0.4)) : mix(C_AMBER, C_OFF, frac256((t - 0.4) / 0.6)); }    // green -> amber -> red, as the panel's Tint
static unsigned heat(float v) { return v < 0.5f ? mix(C_ON, C_AMBER, frac256(v / 0.5)) : mix(C_AMBER, C_OFF, frac256((v - 0.5) / 0.5)); }               // the panel's CPU bar colours

typedef struct Pt { float x, y; } Pt;
static Pt dir_pt(Pt p, double ang, float len) { Pt q; q.x = p.x + (float)sin(ang) * len; q.y = p.y + (float)cos(ang) * len; return q; }   // ang 0 = straight down, + = forward

// One stickman leaning into the rope (the panel's Puller): far limbs dimmer, then the body, then the near limbs.  Returns where the near hand holds the rope.
static Pt puller(Img* im, float x, float gy, float s, unsigned col, unsigned bg, double phase, double stride, double lean)
{
    Pt hip, neck, shoulder, head, hand = { 0, 0 }; double up = 3.14159265358979 - lean, amp = 0.45 + 0.30 * stride; float r = fmaxf(0.7f, 1.25f * s);
    hip.x = x; hip.y = gy - 23.5f * s - (float)(fabs(sin(phase)) * 2.4 * s * stride);
    neck = dir_pt(hip, up, 16 * s); shoulder = dir_pt(hip, up, 13 * s); head = dir_pt(neck, up, 6.5f * s);
    for (int pass = 0; pass < 2; ++pass) {
        int k = 1 - pass; unsigned c = pass == 0 ? mix(bg, col, 150) : col;
        double fi = phase + k * 3.14159265358979, th = sin(fi) * amp, flex = 0.12 + 0.95 * fmax(0.0, cos(fi)) * (0.5 + 0.5 * stride), tr = sin(phase * 2 + k) * 0.05;
        Pt knee = dir_pt(hip, th, 13 * s), foot = dir_pt(knee, th - flex, 13 * s), elbow, hd;
        if (pass == 1) capsule(im, hip.x, hip.y, neck.x, neck.y, r, col);
        if (foot.y > gy) foot.y = gy;
        capsule(im, hip.x, hip.y, knee.x, knee.y, r, c); capsule(im, knee.x, knee.y, foot.x, foot.y, r, c); capsule(im, foot.x, foot.y, foot.x + 3.5f * s, foot.y, r, c);
        elbow = dir_pt(shoulder, -0.75 + tr - (pass == 0 ? 0.12 : 0), 8 * s); hd = dir_pt(elbow, -0.95 + tr - (pass == 0 ? 0.12 : 0), 8 * s);
        capsule(im, shoulder.x, shoulder.y, elbow.x, elbow.y, r, c); capsule(im, elbow.x, elbow.y, hd.x, hd.y, r, c);
        if (pass == 1) hand = hd;
    }
    capsule(im, head.x, head.y, head.x, head.y, 5 * s, col);
    return hand;
}

// The cart with the first `cls` pieces of cargo (crate, barrel, anvil, graphics card, safe), its left edge at x, standing on the ground line gy.  u = one designed pixel.
static void box(Img* im, float x, float y, float w, float h, unsigned rgb) { fill_rect(im, (int)(x + 0.5f), (int)(y + 0.5f), (int)fmaxf(1.0f, w + 0.5f), (int)fmaxf(1.0f, h + 0.5f), rgb); }
static void cart(Img* im, int cls, float x, float gy, float u)
{
    float deck = gy - 9 * u;
    if (cls >= 1) { box(im, x + 2 * u, deck - 9 * u, 11 * u, 9 * u, 0xB0804Au); box(im, x + 2 * u, deck - 9 * u, 11 * u, u, 0x78502Au); }
    if (cls >= 2) box(im, x + 15 * u, deck - 12 * u, 8 * u, 12 * u, 0x6EB82Cu);
    if (cls >= 3) { box(im, x + 25 * u, deck - 8 * u, 10 * u, 8 * u, 0x686C78u); box(im, x + 25 * u, deck - 8 * u, 10 * u, 1.5f * u, 0x78C428u); }
    if (cls >= 4) {
        box(im, x + 37 * u, deck - 20 * u, 7 * u, 20 * u, 0x78C428u); box(im, x + 38 * u, deck - 19 * u, 5 * u, 18 * u, 0x2E323Au);
        capsule(im, x + 40.5f * u, deck - 13 * u, x + 40.5f * u, deck - 13 * u, 1.6f * u, 0x78C428u); capsule(im, x + 40.5f * u, deck - 6 * u, x + 40.5f * u, deck - 6 * u, 1.6f * u, 0x78C428u);
    }
    if (cls >= 5) { box(im, x + 3 * u, deck - 17 * u, 9 * u, 8 * u, 0x8CD640u); box(im, x + 8 * u, deck - 14 * u, 3 * u, 3 * u, C_AMBER); }
    box(im, x, deck, 46 * u, fmaxf(2.0f, 3 * u), 0x606876u);
    box(im, x, deck, 46 * u, u, 0x78C428u);
    capsule(im, x + 46 * u, deck + 1.5f * u, x + 50 * u, gy - 7 * u, fmaxf(0.7f, 1.1f * u), 0x606876u);       // tow bar
    for (int i = 0; i < 2; ++i) { float wx = x + (i ? 35 : 11) * u; capsule(im, wx, gy - 4 * u, wx, gy - 4 * u, 4 * u, 0x1E1E22u); capsule(im, wx, gy - 4 * u, wx, gy - 4 * u, 2 * u, 0x78C428u); }
}

static int fit_px(int px, int max_w, const char* s) { while (px > 6 && text_w(px, s) > max_w) --px; return px; }     // the largest size up to px in which s fits max_w

#define FULL_EXTRA_H 280.0f          // designed height of the readings' key, the strip, the CPU bars and the step chart (each with a line in plain words)
#define FULL_STRIP_TOP 42.0f
#define FULL_CPU_TOP 122.0f
#define FULL_STEP_TOP 188.0f
#define FULL_NOTE_PX 9              // the explanations' size; fit_px makes them smaller where needed
// GPU PhysX's strip (the panel's GPU hobble scene): one graphics card on legs hauls a cart stacked with the frame's GPU work, rendering, shading and the PhysX
// crate on top; the frame rate sets the pace and the strain.  Returns where its hand holds the rope.
static Pt gpu_hauler(Img* im, float x, float gy, float s, unsigned col, double phase, double stride, double lean, double hot)
{
    Pt hip, hand; double amp = 0.45 + 0.30 * stride; float r = fmaxf(0.7f, 1.25f * s), cw = 10 * s, chh = 22 * s, bx, by;
    unsigned edge = hot > 0.0 ? mix(C_GPU, C_OFF, frac256(hot)) : mix(C_GPU, C_BRIGHT, 60), legs = 0xC8CED8u;
    hip.x = x; hip.y = gy - 23.5f * s - (float)(fabs(sin(phase)) * 2.4 * s * stride);
    for (int k = 0; k < 2; ++k) {
        double fi = phase + k * 3.14159265358979, th = sin(fi) * amp, flex = 0.12 + 0.95 * fmax(0.0, cos(fi)) * (0.5 + 0.5 * stride);
        Pt knee = dir_pt(hip, th, 13 * s), foot = dir_pt(knee, th - flex, 13 * s);
        if (foot.y > gy) foot.y = gy;
        capsule(im, hip.x, hip.y, knee.x, knee.y, r, k ? legs : mix(C_BG, legs, 150)); capsule(im, knee.x, knee.y, foot.x, foot.y, r, k ? legs : mix(C_BG, legs, 150));
        capsule(im, foot.x, foot.y, foot.x + 3.5f * s, foot.y, r, k ? legs : mix(C_BG, legs, 150));
    }
    bx = hip.x - cw / 2 + (float)(lean * 6 * s); by = hip.y - chh;              // the card upright on the hips, pushed forward as it leans in
    box(im, bx - s, by - s, cw + 2 * s, chh + 2 * s, edge);
    box(im, bx, by, cw, chh, 0x2E323Au);
    box(im, bx, by, cw, 2 * s, edge);
    capsule(im, bx + cw / 2, by + 7 * s, bx + cw / 2, by + 7 * s, 3 * s, 0x16181Cu); capsule(im, bx + cw / 2, by + 7 * s, bx + cw / 2, by + 7 * s, 1.4f * s, col);
    capsule(im, bx + cw / 2, by + 15.5f * s, bx + cw / 2, by + 15.5f * s, 3 * s, 0x16181Cu); capsule(im, bx + cw / 2, by + 15.5f * s, bx + cw / 2, by + 15.5f * s, 1.4f * s, col);
    {   Pt sh, el; sh.x = bx + 2 * s; sh.y = by + 5 * s; el = dir_pt(sh, -0.75 + sin(phase * 2) * 0.05, 8 * s); hand = dir_pt(el, -0.95, 8 * s);
        capsule(im, sh.x, sh.y, el.x, el.y, r, legs); capsule(im, el.x, el.y, hand.x, hand.y, r, legs); }
    return hand;
}
static void gpu_cart(Img* im, float x, float gy, float u, double t)
{
    float deck = gy - 9 * u, ph = (float)(6 + 5 * t) * u;
    box(im, x + 2 * u, deck - 7 * u, 42 * u, 7 * u, 0x56769Au);                                  // rendering
    box(im, x + 4 * u, deck - 13 * u, 22 * u, 6 * u, 0x8862C8u);                                 // shading
    box(im, x + 27 * u, deck - 13 * u, 15 * u, 6 * u, 0x4696A0u);                                // post effects
    box(im, x + 8 * u, deck - 13 * u - ph, 30 * u, ph, 0x8CD640u); box(im, x + 8 * u, deck - 13 * u - ph, 30 * u, u, 0x3C6214u);   // PhysX, heavier with the strain
    cart(im, 0, x, gy, u);
}
static void render_strip_gpu(Img* im, const OvlFull* f, float sc, int top)
{
#define U(v) ((int)((v) * sc + 0.5f))
    const OvlHaul* h = f->haul; int xl = U(14), xr = im->w - U(10), pxC; float u = sc, gy = (float)(top + U(56)), s = 0.55f * sc, xmin, xmax, lead; Pt hand;
    int moving = h && h->primed; double t = moving ? h->effort : 0.0, sp = 1.25 - 1.1 * t, stride = fmin(1.2, 0.35 + 0.65 * sp), lean = 0.12 + 0.50 * t;
    unsigned col = moving ? effort_tint(t) : 0x96AACDu; const char* cap = !moving ? "WAITING FOR FRAMES" : t < 0.12 ? "THE GRAPHICS CARD HAULS IT ALL" : t < 0.5 ? "THE GRAPHICS CARD HAULS IT ALL" : "THE GRAPHICS CARD STRAINS";
    const char* fact = !moving ? "" : t < 0.12 ? "ROOM TO SPARE" : t < 0.5 ? "STEADY" : t < 0.8 ? "NEAR ITS LIMIT" : "AT ITS LIMIT";
    {
        char whole[96]; snprintf(whole, sizeof(whole), "%s  %s", cap, fact);
        pxC = fit_px(U(9), xr - xl, whole);
        draw_text(im, 1, pxC, xl, top + U(13), cap, col);
        if (fact[0]) draw_text(im, 1, pxC, xr - text_w(pxC, fact), top + U(13), fact, t >= 0.5 ? C_AMBER : C_BRIGHT);
    }
    fill_rect(im, xl, (int)gy + 1, xr - xl, 1, C_BORDER);
    {
        float step = 18 * u, off = moving ? (float)fmod(h->scroll * u, step) : 0.0f; unsigned mc = mix(C_BG, C_TEXT, 80);
        for (float x = (float)xl + step - off; x < (float)xr; x += step) capsule(im, x, gy + 4 * u, x - 3.5f * u, gy + 8 * u, fmaxf(0.5f, 0.6f * u), mc);
    }
    xmin = (float)xl + 70 * u; xmax = (float)xr - 16 * u;                     // room for the striding legs and feet at every scale
    lead = xmin + (xmax - xmin) * (float)(moving ? h->pos : 0.5);
    gpu_cart(im, lead - 66 * u, gy, u, t);
    hand = gpu_hauler(im, lead, gy, s, col, moving ? h->phase : 0.0, moving ? stride : 0.3, moving ? lean : 0.05, (t - 0.45) / 0.4);
    capsule(im, lead - 16 * u, gy - 7 * u, hand.x, hand.y, fmaxf(0.5f, 0.7f * u), 0xB9B9BEu);
    {
        const char* note = "HAULER = GPU, CARGO = RENDERING + PHYSX";   // short enough for the smallest scale's minimum text size
        draw_text(im, 0, fit_px(U(FULL_NOTE_PX), xr - xl, note), xl, (int)gy + U(21), note, C_TEXT);
    }
#undef U
}

static void render_strip(Img* im, const OvlFull* f, float sc, int top)
{
    if (f->in.gpu) { render_strip_gpu(im, f, sc, top); return; }
#define U(v) ((int)((v) * sc + 0.5f))
    const OvlHaul* h = f->haul; int xl = U(14), xr = im->w - U(10), pxC; float u = sc, gy = (float)(top + U(56)), s = 0.55f * sc; char cap[64];
    int moving = h && h->primed, phys = moving && f->load_ms > 0.0 && f->in.physx_ms >= 0.0;
    // the pace (stride, ground) is the frame rate; the strain (lean, colour) is the physics share of the frame, as in the panel
    double t = moving ? h->effort : 0.0, st = phys ? h->strain : 0.0, sp = 1.25 - 1.1 * t, stride = fmin(1.2, 0.35 + 0.65 * sp), lean = 0.12 + 0.50 * st;
    double anch = moving ? t * fmax(0.0, fmin(1.0, 1.0 - h->share / 0.35)) : 0.0;  // slowness the physics cannot explain (as the panel's game-logic load)
    unsigned col = moving && f->load_ms >= 0 && f->in.physx_ms >= 0 ? effort_tint(st) : 0x96AACDu;     // (still measuring: no colour says how hard it is yet)
    int n = moving ? (int)(h->team + 0.5) : 1, cls = phys ? h->cls : 0, threads = f->threads < 1 ? 1 : f->threads, pulling;
    int wk = f->workers <= 0 || f->workers > threads ? threads : f->workers;      // the threads that took part
    float gap = 13 * u, span, rear, lead, xmin, xmax; Pt hands[12], attach, prev;
    // caption: who carries what on the left, and a measured fact on the right: in Original PhysX the share of the frame the physics takes, with UnhobbleX nothing
    // (no speed-up figure), or that the steps are too small to split (the one-thread work over the time it takes now under 1.3).  (The picture's pace is the frame
    // rate; the words only say what the physics numbers say.)
    {
        char fact[32]; unsigned fcol = C_BRIGHT, capcol = col; double share = f->in.st.valid && f->in.st.frame_ms > 0.0 && f->in.physx_ms >= 0.0 ? f->in.physx_ms / f->in.st.frame_ms : -1.0;
        double speed = f->in.physx_ms > 0.0 && f->load_ms > 0.0 ? f->load_ms / f->in.physx_ms : 1.0; int pct = share < 0.0 ? 0 : (int)((share > 1.0 ? 1.0 : share) * 100.0 + 0.5);
        fact[0] = 0;
        if (!moving) snprintf(cap, sizeof(cap), "WAITING FOR FRAMES");
        else if (f->load_ms < 0 || f->in.physx_ms < 0) snprintf(cap, sizeof(cap), "MEASURING PHYSICS...");
        else if (!phys) snprintf(cap, sizeof(cap), "NO PHYSICS TO HAUL RIGHT NOW");
        else if (anch > 0.25) { snprintf(cap, sizeof(cap), "PHYSICS IS FINE"); snprintf(fact, sizeof(fact), "THE GAME IS THE SLOW PART"); capcol = effort_tint(t); }
        else if (threads == 1) {                                               // Original PhysX (or a hook that runs one thread): the share of every frame
            snprintf(cap, sizeof(cap), "1 THREAD %s %s", share >= 0.5 ? "DRAGS" : share >= 0.2 ? "HAULS" : "CARRIES", k_cargo[cls]);
            snprintf(fact, sizeof(fact), "%d%% OF FRAME", pct);
            if (share >= 0.5) fcol = C_AMBER;
        } else if (speed < 1.3) {                                              // the threads are there, but the steps are too small to be worth splitting
            snprintf(cap, sizeof(cap), "%d THREADS ON %s", threads, k_cargo[cls]);
            snprintf(fact, sizeof(fact), "TOO SMALL TO SPLIT");
        } else if (wk < threads) snprintf(cap, sizeof(cap), "%d OF %d THREADS SHARE %s", wk, threads, k_cargo[cls]);
        else snprintf(cap, sizeof(cap), "%d THREADS SHARE %s", threads, k_cargo[cls]);
        {
            char whole[96]; snprintf(whole, sizeof(whole), "%s  %s", cap, fact);
            pxC = fit_px(U(9), xr - xl, whole);
            draw_text(im, 1, pxC, xl, top + U(13), cap, capcol);
            if (fact[0]) draw_text(im, 1, pxC, xr - text_w(pxC, fact), top + U(13), fact, fcol);
        }
    }
    // the ground: a line, and marks that stream past faster the faster the team runs
    fill_rect(im, xl, (int)gy + 1, xr - xl, 1, C_BORDER);
    {
        float step = 18 * u, off = moving ? (float)fmod(h->scroll * u, step) : 0.0f; unsigned mc = mix(C_BG, C_TEXT, 80);
        for (float x = (float)xl + step - off; x < (float)xr; x += step) capsule(im, x, gy + 4 * u, x - 3.5f * u, gy + 8 * u, fmaxf(0.5f, 0.6f * u), mc);
    }
    // the team: as many as fit after the cart and the rope, the leader where the frame rate puts it
    if (n < 1) n = 1;
    if (n > 12) n = 12;
    span = (float)(xr - xl) - 78 * u;
    if (n > 1 && (n - 1) * gap > span) { gap = fmaxf(8 * u, span / (float)(n - 1)); while (n > 1 && (n - 1) * gap > span) --n; }
    xmin = (float)xl + 70 * u + (n - 1) * gap; xmax = (float)xr - 8 * u;
    if (xmax < xmin) xmax = xmin;
    lead = xmin + (xmax - xmin) * (float)(moving ? h->pos : 0.5);
    rear = lead - (n - 1) * gap;
    cart(im, cls, rear - 62 * u, gy, u);
    attach.x = rear - 12 * u; attach.y = gy - 7 * u; prev = attach;
    // the front `pulling` stickmen are the threads that took part (the same share of the drawn team as of the threads); the others walk upright, holding the rope
    pulling = (int)((double)n * wk / threads + 0.5); if (pulling < 1) pulling = 1;
    for (int i = 0; i < n; ++i) {
        int pulls = i >= n - pulling;
        hands[i] = puller(im, rear + i * gap, gy, s, pulls ? col : 0x96AACDu, C_BG, (moving ? h->phase : 0.0) + i * 0.7, moving ? stride : 0.3, moving && pulls ? lean : 0.05);
    }
    for (int i = 0; i < n; ++i) { capsule(im, prev.x, prev.y, hands[i].x, hands[i].y, fmaxf(0.5f, 0.7f * u), 0xB9B9BEu); prev = hands[i]; }
    {   // what the picture is
        const char* note = "PULLERS = CPU THREADS, CARGO = PHYSICS WORK";
        draw_text(im, 0, fit_px(U(FULL_NOTE_PX), xr - xl, note), xl, (int)gy + U(21), note, C_TEXT);
    }
#undef U
}

static void render_cpu(Img* im, const OvlFull* f, float sc, int top)
{
#define U(v) ((int)((v) * sc + 0.5f))
    int xl = U(14), xr = im->w - U(10), px9 = U(9), base = top + U(14), y0 = top + U(19), bh = U(29), aw = xr - xl, n = f->cpu_n, busy = 0, x, bars, per = 1; char buf[48];
    unsigned track = mix(C_BG, C_BORDER, 110);
    draw_text(im, 0, px9, xl, base, "CPU THREADS", C_TEXT);
    {   // in words: what a bar is, and the whole machine's load
        char note[64]; int pxN;
        if (f->in.cpu_total >= 0.0) snprintf(note, sizeof(note), "ONE BAR PER CPU THREAD. WHOLE PC: %d%% BUSY", (int)(f->in.cpu_total * 100.0 + 0.5));
        else snprintf(note, sizeof(note), "ONE BAR PER CPU THREAD");
        pxN = fit_px(U(FULL_NOTE_PX), aw, note);
        draw_text(im, 0, pxN, xl, y0 + bh + U(13), note, C_TEXT);
    }
    (void)x;
    if (n <= 0 || !f->cpu) { draw_text(im, 0, px9, xl, y0 + bh / 2 + cap_of(px9) / 2, "PER-THREAD LOAD UNAVAILABLE", C_TEXT); return; }
    for (int i = 0; i < n; ++i) if (f->cpu[i] >= 0.5f) ++busy;
    snprintf(buf, sizeof(buf), "%d/%d OVER 50%%", busy, n);
    draw_text(im, 0, px9, xr - text_w(px9, buf), base, buf, C_TEXT);
    bars = n;                                                                  // more logical processors than 2-pixel slots: neighbours share a bar (their average)
    while (bars > 1 && aw / bars < 2) { ++per; bars = (n + per - 1) / per; }
    for (int b = 0; b < bars; ++b) {
        int x0 = xl + (int)((long long)aw * b / bars), x1 = xl + (int)((long long)aw * (b + 1) / bars), w = x1 - x0, gapw = w >= 12 ? U(3) : (w >= 3 ? 1 : 0), hgt, k = 0; float v = 0.0f;
        for (int i = b * per; i < n && i < (b + 1) * per; ++i) { v += f->cpu[i]; ++k; }
        v = k ? v / (float)k : 0.0f;
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        hgt = (int)(v * (float)bh + 0.5f); if (hgt < 1) hgt = 1;
        fill_rect(im, x0, y0, w - gapw, bh, track);
        fill_rect(im, x0, y0 + bh - hgt, w - gapw, hgt, heat(v));
    }
#undef U
}

static void render_steps(Img* im, const OvlFull* f, float sc, int top)
{
#define U(v) ((int)((v) * sc + 0.5f))
    int xl = U(14), xr = im->w - U(10), px9 = U(9), base = top + U(14), y0 = top + U(19), ch = U(41), aw = xr - xl, n = f->step_n, k, over = 0; float mx = 20.0f, peak = 0.0f; double sum = 0; char buf[48];
    double hz = f->step_hz > 0.0 ? f->step_hz : 60.0; float budget = (float)(1000.0 / hz);   // one step's time at the current step rate
    draw_text(im, 0, px9, xl, base, "PHYSICS STEPS", C_TEXT);
    {   // in words, under the chart: what it shows and what the colours are
        char what[48]; snprintf(what, sizeof(what), "ONE BAR PER STEP. DASHES: %d FPS LIMIT", (int)(hz + 0.5));
        static const struct { unsigned c; const char* s; } key[3] = { { C_ON, "UNHOBBLEX" }, { C_OFF, OVL_ORIGINAL_NAME }, { 0x6E737Du, "TOO SMALL TO SPLIT" } };
        int pxN = fit_px(U(FULL_NOTE_PX), aw, what), kb = y0 + ch + U(25), kx = xl, sq = U(5);
        draw_text(im, 0, pxN, xl, y0 + ch + U(13), what, C_TEXT);
        for (int i = 0; i < 3; ++i) { fill_rect(im, kx, kb - cap_of(pxN) / 2 - sq / 2, sq, sq, key[i].c); kx = draw_text(im, 0, pxN, kx + sq + U(4), kb, key[i].s, C_TEXT) + U(10); }
    }
    fill_rect(im, xl, y0, aw, ch, mix(C_BG, C_BORDER, 70));
    if (f->in.gpu) { draw_text(im, 0, fit_px(px9, aw - U(12), "ON THE GPU: NO CPU PHYSICS STEPS TO TIME"), xl + U(6), y0 + ch / 2 + cap_of(px9) / 2, "ON THE GPU: NO CPU PHYSICS STEPS TO TIME", C_TEXT); return; }
    if (n <= 0 || !f->step_ms || !f->step_flags) { draw_text(im, 0, px9, xl + U(6), y0 + ch / 2 + cap_of(px9) / 2, "NO PHYSICS STEPS YET", C_TEXT); return; }
    k = n < aw ? n : aw;                                                       // the newest steps, one bar per pixel at most
    for (int i = n - k; i < n; ++i) { float m = f->step_ms[i] > 0.0f ? f->step_ms[i] : 0.0f; sum += m; if (m > peak) peak = m; if (m > 20.0f) ++over; }
    if (over >= (k / 50 > 3 ? k / 50 : 3)) { mx = ceilf(peak * 1.08f / 10.0f) * 10.0f; if (mx < 50.0f) mx = 50.0f; }   // 2 % of the steps (at least 3) above 20 ms: the scale opens up, as the panel's
    snprintf(buf, sizeof(buf), "AVG %.2f  MAX %.1f MS", sum / k, peak);
    draw_text(im, 1, px9, xr - text_w(px9, buf), base, buf, C_BRIGHT);
    if (budget < mx) {                                                         // the step budget, dashed (16.7 ms at 60 Hz)
        int ly = y0 + ch - (int)((float)ch * budget / mx + 0.5f);
        for (int x = xl; x < xr; x += U(6)) fill_rect(im, x, ly, x + U(3) > xr ? xr - x : U(3), 1, mix(C_BG, C_OFF, 150));
    }
    for (int j = 0; j < k; ++j) {
        int i = n - k + j, x0 = xl + (int)((long long)aw * j / k), x1 = xl + (int)((long long)aw * (j + 1) / k), w = x1 - x0, hgt; float m = f->step_ms[i];
        unsigned c = f->step_flags[i] == OVL_STEP_PAR ? C_ON : f->step_flags[i] == OVL_STEP_OFF ? C_OFF : 0x6E737Du;
        if (w < 1) continue;
        if (w >= 4) --w;                                                       // a hairline gap between wide bars
        hgt = (int)((float)ch * (m > mx ? mx : (m > 0.0f ? m : 0.0f)) / mx + 0.5f); if (hgt < 1) hgt = 1;
        fill_rect(im, x0, y0 + ch - hgt, w, hgt, c);
    }
    snprintf(buf, sizeof(buf), "%d MS", (int)mx);                              // the scale, in the top-left corner of the chart
    draw_text(im, 0, U(8), xl + U(3), y0 + U(3) + cap_of(U(8)), buf, C_TEXT);
#undef U
}

// designed height of the SCENE block: a rule's worth of title, then two readings per row
#define SCENE_ROW_H 12.0f
static float scene_block_h(const OvlFull* f)
{
    int n = f->scene && f->scene_n > 0 ? (f->scene_n > OVL_SCENE_MAX ? OVL_SCENE_MAX : f->scene_n) : 0;
    return n ? 20.0f + SCENE_ROW_H * (float)((n + 1) / 2) + 6.0f : 0.0f;
}

static void render_scene(Img* im, const OvlFull* f, float sc, int top)
{
#define U(v) ((int)((v) * sc + 0.5f))
    int n = f->scene_n > OVL_SCENE_MAX ? OVL_SCENE_MAX : f->scene_n, rows = (n + 1) / 2, xl = U(14), aw = im->w - U(24), colw = aw * 55 / 100, px9 = U(FULL_NOTE_PX);
    draw_text(im, 0, U(9), xl, top + U(14), "SCENE", C_TEXT);
    for (int i = 0; i < n; ++i) {
        int col = i / rows, row = i % rows, x = xl + col * colw, cw = col ? aw - colw : colw, base = top + U(20.0f + SCENE_ROW_H * (float)row + 10.0f), lw;
        const char* lab = f->scene[i].label; const char* val = f->scene[i].value;
        int pxN = fit_px(px9, cw - U(8), lab);
        lw = text_w(pxN, lab) + text_w(pxN, " ");
        draw_text(im, 0, pxN, x, base, lab, C_TEXT);
        draw_text(im, 1, fit_px(px9, cw - lw - U(8), val), x + lw, base, val, C_BRIGHT);
    }
#undef U
}

int ovl_render_full(unsigned* px, int capacity_px, const OvlFull* f, float scale, int* ow, int* oh)
{
    int W, ch, pw, ph, eh, H, level = ovl_level(&f->in); float sc = clamp_scale(scale); Img im;
    OvlPopup mode = f->mode;
    mode.level = level;                                                        // (the info always names the mode the card shows)
    ovl_simple_size(scale, &W, &ch);
    ovl_render_popup(NULL, 0, &mode, scale, 0, &pw, &ph, NULL);
    eh = (int)((FULL_EXTRA_H + scene_block_h(f)) * sc + 0.5f);
    H = ch + ph + eh;
    if (ow) *ow = W;
    if (oh) *oh = H;
    if (!px || capacity_px < W * H) return 0;
    if (!ovl_render_simple(px, W * ch, &f->in, scale, &W, &ch)) return 0;
    if (!ovl_render_popup(px + (size_t)ch * W, W * ph, &mode, scale, 0, &pw, &ph, NULL)) return 0;
    im.p = px + (size_t)(ch + ph) * W; im.w = W; im.h = eh;
#define U(v) ((int)((v) * sc + 0.5f))
    fill_rect(&im, 0, 0, W, eh, C_BORDER);
    fill_rect(&im, 1, 1, W - 2, eh - 2, C_BG);
    {   // the card's third row in plain words
        static const char* const k[3][2] = { { OVL_ENGINE_NAME, "PART OF EACH FRAME SPENT ON PHYSICS" }, { "TOP CORE", "BUSIEST CPU THREAD, 100% = MAXED OUT" },
                                            { "THREADS", "CPU THREADS PHYSICS RUNS ON" } };
        static const char* const g[3][2] = { { "PHYSX", "RUNS ON THE GRAPHICS CARD (NVIDIA)" }, { "TOP CORE", "BUSIEST CPU THREAD, 100% = MAXED OUT" },
                                            { "CPU HOOK", "OFF: NOTHING FOR CPU THREADS TO DO" } };
        const char* const (*rows)[2] = f->in.gpu ? g : k;
        int xl = U(14), aw = W - U(24), pxN = fit_px(U(FULL_NOTE_PX), aw, "CPU HOOK  OFF: NOTHING FOR CPU THREADS TO DO"), lw = text_w(pxN, "CPU HOOK  ");
        for (int i = 0; i < 3; ++i) { draw_text(&im, 1, pxN, xl, U(13 + 12 * i), rows[i][0], C_BRIGHT); draw_text(&im, 0, pxN, xl + lw, U(13 + 12 * i), rows[i][1], C_TEXT); }
    }
    fill_rect(&im, U(14), U(FULL_STRIP_TOP), W - U(24), 1, C_BORDER);
    render_strip(&im, f, sc, U(FULL_STRIP_TOP));
    fill_rect(&im, U(14), U(FULL_CPU_TOP), W - U(24), 1, C_BORDER);
    render_cpu(&im, f, sc, U(FULL_CPU_TOP));
    fill_rect(&im, U(14), U(FULL_STEP_TOP), W - U(24), 1, C_BORDER);
    render_steps(&im, f, sc, U(FULL_STEP_TOP));
    if (scene_block_h(f) > 0.0f) {
        fill_rect(&im, U(14), U(FULL_EXTRA_H), W - U(24), 1, C_BORDER);
        render_scene(&im, f, sc, U(FULL_EXTRA_H));
    }
#undef U
    return 1;
}
