// The window: small, in the middle of the screen, above everything, holding the keyboard while it
// is open (a Wayland layer-shell surface, so the active window stays active and gets the keyboard
// back when it closes). A grey or green dot and a status line at the top, the text below, × at
// the top right, and while listening Παύση at the bottom left and Αντιγραφή, Αποστολή and
// Αποστολή+Enter at the bottom right. The status line is also what the window is dragged by.
//
// While listening the text can be edited (edit.c): a click puts the caret where the voice goes
// next, a selection (drag, double click for words, triple for all) is replaced by what is said
// next, and the keyboard types, deletes and moves as in any text field. Enter sends and presses
// Enter, Ctrl+Enter sends the text alone, Esc cancels, Ctrl+C copies the selection, Ctrl+X cuts it.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <wayland-client.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>

#include "dictate.h"
#include "cursor-shape-v1.h"
#include "fractional-scale-v1.h"
#include "viewporter.h"
#include "wlr-layer-shell-unstable-v1.h"
#include "xdg-shell.h"

enum { W = 640, H = 240, PAD = 18, RADIUS = 12, STATUS_PX = 14, TEXT_PX = 20 };

// the buttons, in logical pixels: × at the top right, the pause at the bottom left, the others at the bottom right
// (only while listening)
enum { X_SIZE = 26, X_TOP = 10, X_RIGHT = 10, SEND_H = 30, SEND_PAD = 14, SEND_PX = 14, SEND_GAP = 8 };
static const uint32_t BTN = 0xff2e3035, BTN_HOVER = 0xff3d4046, BTN_TEXT = 0xffffffff;
#define SEND_ENTER T("Send+Enter", "Αποστολή+Enter") // what Enter does
#define SEND_ONLY T("Send", "Αποστολή")
#define COPY T("Copy", "Αντιγραφή")
#define PAUSE T("Pause", "Παύση")
#define RESUME T("Resume", "Συνέχεια")
static int send_w, sendo_w, copy_w, pause_w; // their widths, measured when drawn
enum { NONE, CLOSE, SENDB, SENDO, COPYB, PAUSEB, TEXT, TITLE }; // from the right: SENDB Αποστολή+Enter, SENDO Αποστολή, COPYB Αντιγραφή
static int hover;
static double px, py; // the pointer, logical

static const uint32_t GREEN = 0xff3ecf5e, BG = 0xff1f2023, BORDER = 0xff3c3f44, FG = 0xffffffff, DIM = 0xff9a9da3,
                      ERR = 0xffff7070, LIVE = 0xffc2c6cd, SELECTION = 0xff2f4a73;

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_keyboard *keyboard;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct wp_viewporter *viewporter;
static struct wp_fractional_scale_manager_v1 *fscale_mgr;
static struct wl_pointer *pointer;
static struct wp_cursor_shape_manager_v1 *cursor_mgr;
static struct wp_cursor_shape_device_v1 *cursor_dev;
static uint32_t pointer_serial;
static struct wl_surface *surface;
static struct zwlr_layer_surface_v1 *layer;
static struct wp_viewport *viewport;

static int configured;
static struct wl_display *dpy;
static double scale = 1;
static FT_Library ft;
static FT_Face face, colour; // colour: of the emoji, NULL when there is no such font
static char status[1024], errtext[4096];
static int text_error, listening, paused;

// ---- text ----

static uint32_t next_cp(const char **p) {
    const unsigned char *s = (const unsigned char *)*p;
    uint32_t c = s[0];
    int n = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    if (n > 1) {
        c &= 0x3f >> (n - 1);
        for (int i = 1; i < n; i++) {
            if ((s[i] & 0xc0) != 0x80) { n = 1; c = 0xfffd; break; }
            c = c << 6 | (s[i] & 0x3f);
        }
    }
    *p += n;
    return c;
}

// picture loads an emoji, in colour, and tells how much it is to be scaled to stand by the text (0: cp is none).
static double picture(uint32_t cp) {
    if (!colour || !ed_emoji(cp)) return 0;
    FT_UInt i = FT_Get_Char_Index(colour, cp);
    int text = face->size->metrics.y_ppem;
    if (!i || (FT_HAS_FIXED_SIZES(colour) ? FT_Select_Size(colour, 0) : FT_Set_Pixel_Sizes(colour, 0, text))) return 0;
    if (FT_Load_Glyph(colour, i, FT_LOAD_COLOR | FT_LOAD_RENDER) || colour->glyph->bitmap.pixel_mode != FT_PIXEL_MODE_BGRA) return 0;
    return (double)text / colour->size->metrics.y_ppem;
}

static int advance(uint32_t cp) {
    if (cp == 0xfe0f || cp == 0x200d) return 0; // they have no shape
    double k = picture(cp);
    if (k > 0) return (int)round((colour->glyph->advance.x >> 6) * k);
    if (FT_Load_Char(face, cp, FT_LOAD_DEFAULT)) return 0;
    return face->glyph->advance.x >> 6;
}

static int width_of(const char *s, const char *end) {
    int w = 0;
    while (s < end) w += advance(next_cp(&s));
    return w;
}

static void blend(uint32_t *px, uint32_t color, unsigned a) {
    uint32_t d = *px;
    unsigned r = ((color >> 16 & 255) * a + (d >> 16 & 255) * (255 - a)) / 255;
    unsigned g = ((color >> 8 & 255) * a + (d >> 8 & 255) * (255 - a)) / 255;
    unsigned b = ((color & 255) * a + (d & 255) * (255 - a)) / 255;
    *px = 0xff000000 | r << 16 | g << 8 | b;
}

// draw_picture draws the emoji that picture loaded: each pixel is the mean of those that fall in it.
static void draw_picture(uint32_t *buf, int bw, int bh, int x, int baseline, double k) {
    FT_GlyphSlot g = colour->glyph;
    int w = (int)ceil(g->bitmap.width * k), h = (int)ceil(g->bitmap.rows * k);
    int x0 = x + (int)round(g->bitmap_left * k), y0 = baseline - (int)round(g->bitmap_top * k);
    for (int y = 0; y < h; y++)
        for (int xx = 0; xx < w; xx++) {
            if (x0 + xx < 0 || x0 + xx >= bw || y0 + y < 0 || y0 + y >= bh) continue;
            unsigned sum[4] = {0}, n = 0;
            for (unsigned r = (unsigned)(y / k); r < g->bitmap.rows && (r < (y + 1) / k || !n); r++)
                for (unsigned c = (unsigned)(xx / k), c0 = c; c < g->bitmap.width && (c < (xx + 1) / k || c == c0); c++, n++)
                    for (int i = 0; i < 4; i++) sum[i] += g->bitmap.buffer[(int)r * g->bitmap.pitch + (int)c * 4 + i];
            if (!n) continue;
            uint32_t *px = &buf[(y0 + y) * bw + x0 + xx], d = *px, out = 0xff000000;
            for (int i = 0; i < 3; i++) { // its colours have their alpha in them already
                unsigned v = sum[i] / n + (d >> 8 * i & 255) * (255 - sum[3] / n) / 255;
                out |= (v > 255 ? 255 : v) << 8 * i;
            }
            *px = out;
        }
}

static void draw_run(uint32_t *buf, int bw, int bh, int x, int baseline, const char *s,
                     const char *end, uint32_t color) {
    while (s < end) {
        uint32_t cp = next_cp(&s);
        if (cp == 0xfe0f || cp == 0x200d) continue;
        double k = picture(cp);
        if (k > 0) {
            draw_picture(buf, bw, bh, x, baseline, k);
            x += (int)round((colour->glyph->advance.x >> 6) * k);
            continue;
        }
        if (FT_Load_Char(face, cp, FT_LOAD_RENDER)) continue;
        FT_GlyphSlot g = face->glyph;
        for (unsigned row = 0; row < g->bitmap.rows; row++) {
            int y = baseline - g->bitmap_top + (int)row;
            if (y < 0 || y >= bh) continue;
            for (unsigned col = 0; col < g->bitmap.width; col++) {
                int xx = x + g->bitmap_left + (int)col;
                unsigned a = g->bitmap.buffer[row * g->bitmap.pitch + col];
                if (xx >= 0 && xx < bw && a) blend(&buf[y * bw + xx], color, a);
            }
        }
        x += g->advance.x >> 6;
    }
}

static void fill(uint32_t *buf, int bw, int bh, int x0, int y0, int x1, int y1, uint32_t color) {
    for (int y = y0 < 0 ? 0 : y0; y < y1 && y < bh; y++)
        for (int x = x0 < 0 ? 0 : x0; x < x1 && x < bw; x++) buf[y * bw + x] = color;
}

// ---- the text's lines ----

// The text wrapped at spaces (or anywhere in a word too long for a line), in device pixels.
// Line i is ls[i]..le[i] (byte offsets in ed_text()); the spaces between lines belong to none.
enum { MAX_LINES = 4096 };
static struct {
    size_t ls[MAX_LINES], le[MAX_LINES];
    int n, first, fit, pad, top, lh, asc, bottom;
} L;
static int follow = 1; // keep the caret in view (off after the wheel, until the next change)

static void layout(void) {
    FT_Set_Pixel_Sizes(face, 0, (int)round(TEXT_PX * scale));
    const char *t = ed_text(), *s = t;
    int maxw = (int)ceil(W * scale) - 2 * L.pad;
    L.lh = (int)(face->size->metrics.height >> 6);
    L.asc = (int)(face->size->metrics.ascender >> 6);
    L.n = 0;
    while (*s && L.n < MAX_LINES) {
        while (*s == ' ') s++;
        if (!*s) break;
        const char *line = s, *last_space = NULL, *p = s;
        int w = 0;
        while (*p) {
            const char *q = p;
            uint32_t cp = next_cp(&q);
            int a = advance(cp);
            if (cp == ' ') last_space = p;
            if (w + a > maxw && p > line) {
                if (last_space && last_space > line) p = last_space;
                break;
            }
            w += a;
            p = q;
        }
        L.ls[L.n] = line - t;
        L.le[L.n] = p - t;
        L.n++;
        s = p;
    }
    L.fit = L.lh ? (L.bottom - L.top) / L.lh : 1;
    if (L.fit < 1) L.fit = 1;
}

// the line that shows offset o (the line before, for spaces between lines)
static int line_of(size_t o) {
    int i;
    for (i = 0; i < L.n; i++) {
        if (o < L.ls[i]) return i ? i - 1 : 0;
        if (o < L.le[i] || (o == L.le[i] && (i == L.n - 1 || L.ls[i + 1] != L.le[i]))) return i;
    }
    return L.n ? L.n - 1 : 0;
}

static int x_of(size_t o) {
    if (!L.n) return L.pad;
    int i = line_of(o);
    size_t e = o < L.le[i] ? o : L.le[i];
    const char *t = ed_text();
    return L.pad + (e > L.ls[i] ? width_of(t + L.ls[i], t + e) : 0);
}

// offset_in(i, x) is the place in line i nearest to x (device pixels)
static size_t offset_in(int i, double x) {
    if (!L.n) return 0;
    const char *t = ed_text(), *p = t + L.ls[i], *end = t + L.le[i];
    double cur = L.pad;
    while (p < end) {
        const char *q = t + ed_next(p - t);
        int a = width_of(p, q);
        if (x < cur + a / 2.0) break;
        cur += a;
        p = q;
    }
    return p - t;
}

// offset_at gives the place for a point (device pixels): below the text is its end
static size_t offset_at(double x, double y) {
    layout();
    if (!L.n) return 0;
    int i = L.first + (int)floor((y - L.top) / L.lh);
    if (i < 0) return 0;
    if (i >= L.n) return ed_len();
    return offset_in(i, x);
}

// ---- drawing ----

// box fills a rounded rectangle (device pixels) over what is there.
static void box(uint32_t *buf, int bw, int bh, double x0, double y0, double w, double h, double r,
                uint32_t color) {
    double hw = w / 2, hh = h / 2, cx = x0 + hw, cy = y0 + hh;
    for (int y = (int)y0; y < (int)ceil(y0 + h) && y < bh; y++)
        for (int x = (int)x0; x < (int)ceil(x0 + w) && x < bw; x++) {
            if (x < 0 || y < 0) continue;
            double qx = fmax(fabs(x + 0.5 - cx) - (hw - r), 0), qy = fmax(fabs(y + 0.5 - cy) - (hh - r), 0);
            double d = sqrt(qx * qx + qy * qy) - r;
            double cov = fmin(fmax(0.5 - d, 0), 1);
            if (cov > 0) blend(&buf[y * bw + x], color, (unsigned)(cov * 255));
        }
}

static int button_w(const char *label) {
    FT_Set_Pixel_Sizes(face, 0, (int)round(SEND_PX * scale));
    return (int)ceil(width_of(label, label + strlen(label)) / scale) + 2 * SEND_PAD;
}

// button draws a button of the bottom ending at right (logical) and tells its width
static void button(uint32_t *buf, int bw, int bh, double right, const char *label, int *w_out, int hot) {
    int w = button_w(label), tw = width_of(label, label + strlen(label));
    *w_out = w;
    double x0 = (right - w) * scale, y0 = (H - 12 - SEND_H) * scale;
    box(buf, bw, bh, x0, y0, w * scale, SEND_H * scale, 7 * scale, hot ? BTN_HOVER : BTN);
    int asc = (int)(face->size->metrics.ascender >> 6), desc = (int)(-face->size->metrics.descender >> 6);
    draw_run(buf, bw, bh, (int)(x0 + (w * scale - tw) / 2), (int)(y0 + (SEND_H * scale + asc - desc) / 2), label,
             label + strlen(label), BTN_TEXT);
}

static void buffer_release(void *data, struct wl_buffer *b) {
    (void)data;
    wl_buffer_destroy(b);
}
static const struct wl_buffer_listener buffer_listener = {buffer_release};

// the error message, wrapped on its own (it is not the text being dictated)
static void draw_error(uint32_t *buf, int bw, int bh) {
    const char *s = errtext;
    int y = L.top + L.asc, maxw = bw - 2 * L.pad;
    while (*s && y < bh) {
        const char *p = s, *cut = NULL;
        int w = 0;
        while (*p) {
            const char *q = p;
            uint32_t cp = next_cp(&q);
            int a = advance(cp);
            if (cp == ' ') cut = p;
            if (w + a > maxw && p > s) {
                if (cut && cut > s) p = cut;
                break;
            }
            w += a;
            p = q;
        }
        draw_run(buf, bw, bh, L.pad, y, s, p, ERR);
        y += L.lh;
        s = p;
        while (*s == ' ') s++;
    }
}

// the text: the slot's voice in another colour when there is other text around it, the
// selection behind it, the caret
static void draw_text(uint32_t *buf, int bw, int bh) {
    const char *t = ed_text();
    size_t a, c, ss, se;
    ed_sel(&a, &c);
    ed_slot(&ss, &se);
    if (ed_hearing()) ss = ed_over(); // from here on it may still change
    size_t sa = a < c ? a : c, sb = a < c ? c : a;
    int ci = line_of(c);
    if (follow) {
        if (ci < L.first) L.first = ci;
        if (ci >= L.first + L.fit) L.first = ci - L.fit + 1;
    }
    if (L.first > L.n - L.fit) L.first = L.n - L.fit;
    if (L.first < 0) L.first = 0;
    for (int i = L.first; i < L.n && i < L.first + L.fit; i++) {
        int base = L.top + (i - L.first) * L.lh;
        size_t ls = L.ls[i], le = L.le[i];
        size_t s0 = sa > ls ? sa : ls, s1 = sb < le ? sb : le;
        int more = sb > le && i + 1 < L.n; // the selection goes on to the next line
        if (listening && sa != sb && sa <= le && sb >= ls && (s0 < s1 || more)) {
            int x0 = L.pad + width_of(t + ls, t + s0), x1 = L.pad + width_of(t + ls, t + s1);
            if (more) x1 += advance(' ');
            fill(buf, bw, bh, x0, base, x1, base + L.lh, SELECTION);
        }
        size_t cuts[4] = {ls, ss < ls ? ls : ss > le ? le : ss, se < ls ? ls : se > le ? le : se, le};
        if (cuts[2] < cuts[1]) cuts[2] = cuts[1];
        for (int k = 0; k < 3; k++) {
            if (cuts[k] >= cuts[k + 1]) continue;
            int x = L.pad + width_of(t + ls, t + cuts[k]);
            draw_run(buf, bw, bh, x, base + L.asc, t + cuts[k], t + cuts[k + 1], k == 1 && ed_hearing() && listening ? LIVE : FG);
        }
    }
    if (listening && a == c && ci >= L.first && ci < L.first + L.fit) {
        int x = x_of(c), y = L.top + (ci - L.first) * L.lh, w = scale >= 1.5 ? 2 : 1;
        fill(buf, bw, bh, x, y + (int)(2 * scale), x + w, y + L.lh - (int)(2 * scale), FG);
    }
}

static void redraw(void) {
    if (!configured) return;
    int bw = (int)ceil(W * scale), bh = (int)ceil(H * scale), stride = bw * 4, size = stride * bh;
    int fd = memfd_create("dictate-popup", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) < 0) { perror("memfd"); exit(1); }
    uint32_t *buf = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (buf == MAP_FAILED) { perror("mmap"); exit(1); }

    // rounded box with a thin border, clear outside the corners (premultiplied ARGB)
    double r = RADIUS * scale, hw = bw / 2.0, hh = bh / 2.0;
    for (int y = 0; y < bh; y++)
        for (int x = 0; x < bw; x++) {
            double qx = fmax(fabs(x + 0.5 - hw) - (hw - r), 0), qy = fmax(fabs(y + 0.5 - hh) - (hh - r), 0);
            double d = sqrt(qx * qx + qy * qy) - r; // < 0 inside
            double inner = fmin(hw - fabs(x + 0.5 - hw), hh - fabs(y + 0.5 - hh));
            uint32_t c = (d > -scale || inner < scale) ? BORDER : BG;
            double cov = fmin(fmax(0.5 - d, 0), 1);
            unsigned a = (unsigned)(cov * 255);
            buf[y * bw + x] = a << 24 | ((c >> 16 & 255) * a / 255) << 16 |
                              ((c >> 8 & 255) * a / 255) << 8 | (c & 255) * a / 255;
        }

    int pad = (int)(PAD * scale);
    FT_Set_Pixel_Sizes(face, 0, (int)round(STATUS_PX * scale));
    int sh = (int)(face->size->metrics.height >> 6), sasc = (int)(face->size->metrics.ascender >> 6);
    // the dot, centred on the status line
    double dr = 5 * scale, dcx = pad + dr, dcy = pad + sh / 2.0;
    for (int y = (int)(dcy - dr - 1); y <= (int)(dcy + dr + 1); y++)
        for (int x = (int)(dcx - dr - 1); x <= (int)(dcx + dr + 1); x++) {
            double d = hypot(x + 0.5 - dcx, y + 0.5 - dcy) - dr;
            double cov = fmin(fmax(0.5 - d, 0), 1);
            if (cov > 0 && x >= 0 && y >= 0 && x < bw && y < bh)
                blend(&buf[y * bw + x], listening && !paused ? GREEN : DIM, (unsigned)(cov * 255));
        }
    int sx = pad + (int)(2 * dr + 8 * scale), smax = bw - (int)((X_SIZE + X_RIGHT + 8) * scale) - sx;
    const char *se = status;
    while (*se && width_of(status, se + 1) <= smax) se++; // one line, cut at the edge
    draw_run(buf, bw, bh, sx, pad + sasc, status, se, DIM);

    // × : a soft square under it when the pointer is on it
    {
        double x0 = (W - X_RIGHT - X_SIZE) * scale, y0 = X_TOP * scale, sz = X_SIZE * scale;
        if (hover == CLOSE) box(buf, bw, bh, x0, y0, sz, sz, 6 * scale, BTN_HOVER);
        double c = sz * 0.32, cx = x0 + sz / 2, cy = y0 + sz / 2, t = 1.6 * scale / 2;
        for (int y = (int)y0; y < (int)(y0 + sz); y++)
            for (int x = (int)x0; x < (int)(x0 + sz); x++) {
                double ux = x + 0.5 - cx, uy = y + 0.5 - cy;
                if (fabs(ux) > c + t || fabs(uy) > c + t) continue;
                double d = fmin(fabs(ux - uy), fabs(ux + uy)) / sqrt(2) - t;
                double cov = fmin(fmax(0.5 - d, 0), 1);
                if (cov > 0 && x < bw && y < bh) blend(&buf[y * bw + x], hover == CLOSE ? FG : DIM, (unsigned)(cov * 255));
            }
    }

    // Αποστολή+Enter and, left of it, Αποστολή and Αντιγραφή, while listening
    L.pad = pad;
    L.top = pad + sh + (int)(10 * scale);
    L.bottom = bh - pad;
    if (listening) {
        button(buf, bw, bh, W - PAD, SEND_ENTER, &send_w, hover == SENDB);
        button(buf, bw, bh, W - PAD - send_w - SEND_GAP, SEND_ONLY, &sendo_w, hover == SENDO);
        button(buf, bw, bh, W - PAD - send_w - sendo_w - 2 * SEND_GAP, COPY, &copy_w, hover == COPYB);
        const char *label = paused ? RESUME : PAUSE;
        button(buf, bw, bh, PAD + button_w(label), label, &pause_w, hover == PAUSEB);
        L.bottom = (int)((H - 12 - SEND_H - 6) * scale);
    }

    layout();
    if (text_error) draw_error(buf, bw, bh);
    else draw_text(buf, bw, bh);

    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *b = wl_shm_pool_create_buffer(pool, 0, bw, bh, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    munmap(buf, size);
    close(fd);
    wl_buffer_add_listener(b, &buffer_listener, NULL);
    wl_surface_attach(surface, b, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, bw, bh);
    wl_surface_commit(surface);
}

// ---- what the user did, waiting for the slot to freeze ----

// Edits are not applied at once: the voice's slot freezes first (dictate.c finishes its piece of
// audio), then p_commit applies them. A press or a drag keeps the place it pointed at.
enum { EV_PRESS, EV_DRAG, EV_KEY, EV_TEXT, EV_ALL, EV_COPY, EV_CUT };
typedef struct {
    int type, shift, ctrl;
    size_t off;
    uint32_t time, sym;
    double x, y;
    char utf8[16];
} event;
static event queue[512];
static int qn;

static void push(event e) {
    if (e.type == EV_DRAG && qn && queue[qn - 1].type == EV_DRAG) queue[qn - 1] = e;
    else if (qn < (int)(sizeof queue / sizeof *queue)) queue[qn++] = e;
}

// copy_selection gives 0 when nothing is selected.
static int copy_selection(void) {
    size_t a, c;
    ed_sel(&a, &c);
    if (a == c) return 0;
    size_t s = a < c ? a : c, e = a < c ? c : a;
    char *t = strndup(ed_text() + s, e - s);
    copy_clipboard(t);
    free(t);
    return 1;
}

// ---- the keyboard ----

static struct xkb_context *xkb;
static struct xkb_keymap *keymap;
static struct xkb_state *xstate;
static struct xkb_compose_state *compose;
static int repeat_rate = 25, repeat_delay = 600, tfd = -1, epfd = -1;
static uint32_t repeat_key;

static int mod(const char *name) {
    return xstate && xkb_state_mod_name_is_active(xstate, name, XKB_STATE_MODS_EFFECTIVE) > 0;
}

static int key; // a KEY_* for after_poll

static void say(int k) {
    if (!key) key = k;
}

static void repeat(int on) {
    struct itimerspec its = {0};
    if (on && repeat_rate > 0) {
        its.it_value.tv_sec = repeat_delay / 1000, its.it_value.tv_nsec = repeat_delay % 1000 * 1000000L;
        its.it_interval.tv_nsec = 1000000000L / repeat_rate;
    }
    if (tfd >= 0) timerfd_settime(tfd, 0, &its, NULL);
    if (!on) repeat_key = 0;
}

// press handles a key; 1 if it is one that repeats while held
static int press(uint32_t code) {
    if (!xstate) return 0;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(xstate, code + 8);
    int ctrl = mod(XKB_MOD_NAME_CTRL), shift = mod(XKB_MOD_NAME_SHIFT), alt = mod(XKB_MOD_NAME_ALT);
    if (sym == XKB_KEY_Escape) {
        say(KEY_ESC);
        return 0;
    }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        say(ctrl ? KEY_SEND_ONLY : KEY_ENTER);
        return 0;
    }
    if (!listening || text_error) return 0;
    event e = {.type = EV_KEY, .sym = sym, .ctrl = ctrl, .shift = shift};
    switch (sym) {
    case XKB_KEY_BackSpace: case XKB_KEY_Delete: case XKB_KEY_KP_Delete:
    case XKB_KEY_Left: case XKB_KEY_Right: case XKB_KEY_Up: case XKB_KEY_Down:
    case XKB_KEY_KP_Left: case XKB_KEY_KP_Right: case XKB_KEY_KP_Up: case XKB_KEY_KP_Down:
    case XKB_KEY_Home: case XKB_KEY_End: case XKB_KEY_KP_Home: case XKB_KEY_KP_End:
        push(e);
        return 1;
    }
    if (ctrl && code == 30) { // Ctrl+A, on the A key whatever the layout
        push((event){.type = EV_ALL});
        return 0;
    }
    if (ctrl && code == 46) { // Ctrl+C, the same way; it changes nothing, so the voice's slot need not freeze for it
        if (qn) push((event){.type = EV_COPY});
        else copy_selection();
        return 0;
    }
    if (ctrl && code == 45) { // Ctrl+X
        size_t a, c;
        ed_sel(&a, &c);
        if (qn || a != c) push((event){.type = EV_CUT});
        return 0;
    }
    if (ctrl || alt) return 0;
    char utf8[16] = "";
    if (compose && xkb_compose_state_feed(compose, sym) == XKB_COMPOSE_FEED_ACCEPTED) {
        switch (xkb_compose_state_get_status(compose)) {
        case XKB_COMPOSE_COMPOSING: return 0; // a dead key, waiting for the letter
        case XKB_COMPOSE_CANCELLED: xkb_compose_state_reset(compose); return 0;
        case XKB_COMPOSE_COMPOSED:
            xkb_compose_state_get_utf8(compose, utf8, sizeof utf8);
            xkb_compose_state_reset(compose);
            break;
        case XKB_COMPOSE_NOTHING:
            xkb_state_key_get_utf8(xstate, code + 8, utf8, sizeof utf8);
            break;
        }
    } else xkb_state_key_get_utf8(xstate, code + 8, utf8, sizeof utf8);
    if ((unsigned char)utf8[0] < 0x20 || utf8[0] == 0x7f) return 0;
    e.type = EV_TEXT;
    memcpy(e.utf8, utf8, sizeof utf8);
    push(e);
    return 1;
}

static void kb_keymap(void *d, struct wl_keyboard *k, uint32_t f, int fd, uint32_t size) {
    (void)d; (void)k;
    if (f != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || !xkb) {
        close(fd);
        return;
    }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    struct xkb_keymap *km = xkb_keymap_new_from_buffer(xkb, map, strnlen(map, size), XKB_KEYMAP_FORMAT_TEXT_V1,
                                                       XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!km) return;
    if (xstate) xkb_state_unref(xstate);
    if (keymap) xkb_keymap_unref(keymap);
    keymap = km;
    xstate = xkb_state_new(km);
}
static void kb_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *a) {
    (void)d; (void)k; (void)s; (void)sf; (void)a;
}
static void kb_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) {
    (void)d; (void)k; (void)s; (void)sf;
    repeat(0);
}
static void kb_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t, uint32_t code, uint32_t state) {
    (void)d; (void)k; (void)s; (void)t;
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED) {
        if (code == repeat_key) repeat(0);
        return;
    }
    if (press(code) && keymap && xkb_keymap_key_repeats(keymap, code + 8)) {
        repeat_key = code;
        repeat(1);
    } else repeat(0);
}
static void kb_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
    (void)d; (void)k; (void)s;
    if (xstate) xkb_state_update_mask(xstate, dep, lat, lock, 0, 0, group);
}
static void kb_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {
    (void)d; (void)k;
    repeat_rate = rate, repeat_delay = delay;
}
static const struct wl_keyboard_listener kb_listener = {kb_keymap, kb_enter, kb_leave, kb_key, kb_mods, kb_repeat};

// ---- the window dragged by its status line ----

// The compositor puts it in the middle, and does not say where that is. A second surface, never shown, that
// asks for all the room of the same screen learns how much there is; from then on the place is ours, as margins.
static struct wl_output *output; // where the window is
static struct wl_surface *room;
static struct zwlr_layer_surface_v1 *room_layer;
static int room_w, room_h, at_x, at_y;
static int moving;
static double grab_x, grab_y;       // where in the window it was taken
static struct wl_callback *on_way;  // a move that is not on the screen yet

static void room_gone(void) {
    if (!room) return;
    zwlr_layer_surface_v1_destroy(room_layer);
    wl_surface_destroy(room);
    room = NULL;
}
static void room_configure(void *d, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t w, uint32_t h) {
    (void)d;
    zwlr_layer_surface_v1_ack_configure(l, serial);
    room_w = (int)w, room_h = (int)h;
    at_x = (room_w - W) / 2, at_y = (room_h - H) / 2;
    room_gone();
}
static void room_closed(void *d, struct zwlr_layer_surface_v1 *l) {
    (void)d; (void)l;
    room_gone();
}
static const struct zwlr_layer_surface_v1_listener room_listener = {room_configure, room_closed};

static void move_begin(void) {
    moving = 1, grab_x = px, grab_y = py;
    if (room_w || room) return;
    room = wl_compositor_create_surface(compositor);
    room_layer = zwlr_layer_shell_v1_get_layer_surface(layer_shell, room, output, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "dictate");
    zwlr_layer_surface_v1_add_listener(room_layer, &room_listener, NULL);
    zwlr_layer_surface_v1_set_anchor(room_layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    wl_surface_commit(room);
}

static void move_shown(void *d, struct wl_callback *c, uint32_t t) {
    (void)d; (void)t;
    wl_callback_destroy(c);
    on_way = NULL;
}
static const struct wl_callback_listener move_listener = {move_shown};

static int within(int v, int most) { return v > most ? (most > 0 ? most : 0) : v < 0 ? 0 : v; }

// move_on follows the pointer. Its place is told from the window's corner, so while a move is on its way it says nothing.
static void move_on(void) {
    if (!room_w || on_way) return;
    int x = within(at_x + (int)round(px - grab_x), room_w - W), y = within(at_y + (int)round(py - grab_y), room_h - H);
    if (x == at_x && y == at_y) return;
    at_x = x, at_y = y;
    zwlr_layer_surface_v1_set_anchor(layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
    zwlr_layer_surface_v1_set_margin(layer, y, 0, 0, x);
    on_way = wl_surface_frame(surface);
    wl_callback_add_listener(on_way, &move_listener, NULL);
    wl_surface_commit(surface);
}

static void surface_enter(void *d, struct wl_surface *s, struct wl_output *o) {
    (void)d; (void)s;
    output = o;
}
static void surface_leave(void *d, struct wl_surface *s, struct wl_output *o) { (void)d; (void)s; (void)o; }
static const struct wl_surface_listener surface_listener = {.enter = surface_enter, .leave = surface_leave};

// ---- the pointer ----

static int dragging;

static int hit(double x, double y) {
    if (x >= W - X_RIGHT - X_SIZE && x < W - X_RIGHT && y >= X_TOP && y < X_TOP + X_SIZE) return CLOSE;
    if (y < PAD + STATUS_PX) return TITLE;
    if (!listening) return NONE;
    int top = H - 12 - SEND_H, bottom = H - 12;
    if (send_w && y >= top && y < bottom) {
        if (x >= W - PAD - send_w && x < W - PAD) return SENDB;
        double r = W - PAD - send_w - SEND_GAP;
        if (sendo_w && x >= r - sendo_w && x < r) return SENDO;
        r -= sendo_w + SEND_GAP;
        if (copy_w && x >= r - copy_w && x < r) return COPYB;
        if (x >= PAD && x < PAD + pause_w) return PAUSEB;
    }
    if (!text_error && y >= PAD + STATUS_PX && y < top) return TEXT;
    return NONE;
}

static void set_hover(int h) {
    if (cursor_dev && pointer_serial)
        wp_cursor_shape_device_v1_set_shape(cursor_dev, pointer_serial,
                                            h == TEXT ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT
                                            : h == TITLE ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE
                                            : h       ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER
                                                      : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
    if (h == TEXT || h == TITLE) h = NONE; // only the buttons light up
    if (h != hover) {
        hover = h;
        redraw();
    }
}

static void ptr_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)p; (void)sf;
    pointer_serial = serial;
    px = wl_fixed_to_double(x);
    py = wl_fixed_to_double(y);
    hover = -1; // so that the cursor is set
    set_hover(hit(px, py));
}
static void ptr_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *sf) {
    (void)d; (void)p; (void)serial; (void)sf;
    pointer_serial = 0;
    dragging = moving = 0;
    set_hover(NONE);
}
static void ptr_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)p;
    px = wl_fixed_to_double(x);
    py = wl_fixed_to_double(y);
    if (moving) {
        move_on();
        return;
    }
    if (dragging && listening && !text_error)
        push((event){.type = EV_DRAG, .off = offset_at(px * scale, py * scale), .time = t});
    set_hover(hit(px, py));
}
static void ptr_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t t, uint32_t button, uint32_t state) {
    (void)d; (void)p; (void)serial;
    if (button != 0x110) return; // BTN_LEFT
    int h = hit(px, py);
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        if (h == TITLE) move_begin();
        if (h == TEXT) {
            dragging = 1;
            push((event){.type = EV_PRESS, .off = offset_at(px * scale, py * scale), .time = t, .x = px, .y = py,
                         .shift = mod(XKB_MOD_NAME_SHIFT)});
        }
        return;
    }
    dragging = 0;
    if (moving) {
        moving = 0;
        return;
    }
    switch (h) {
    case CLOSE: say(KEY_ESC); break;
    case SENDB: say(KEY_ENTER); break;
    case SENDO: say(KEY_SEND_ONLY); break;
    case COPYB: say(KEY_COPY); break;
    case PAUSEB: say(KEY_PAUSE); break;
    }
}
static void ptr_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) {
    (void)d; (void)p; (void)t;
    if (a != WL_POINTER_AXIS_VERTICAL_SCROLL || text_error) return;
    L.first += v > 0 ? 1 : -1;
    follow = 0;
    redraw();
}
static void ptr_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void ptr_axis_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void ptr_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void ptr_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static const struct wl_pointer_listener ptr_listener = {ptr_enter, ptr_leave, ptr_motion, ptr_button, ptr_axis,
                                                        ptr_frame, ptr_axis_source, ptr_axis_stop, ptr_axis_discrete,
                                                        NULL, NULL, NULL};

// ---- applying the edits ----

static struct {
    uint32_t time;
    double x, y;
    int count;             // 1 a click, 2 a double click (words), 3 a triple (all)
    size_t base_s, base_e; // the word a double click started on
} clicks;

static void apply(const event *e) {
    size_t a, c, len = ed_len();
    ed_sel(&a, &c);
    size_t lo = a < c ? a : c, hi = a < c ? c : a, n;
    switch (e->type) {
    case EV_PRESS:
        if (clicks.count && e->time - clicks.time < 400 && fabs(e->x - clicks.x) < 4 && fabs(e->y - clicks.y) < 4)
            clicks.count = clicks.count % 3 + 1;
        else clicks.count = 1;
        clicks.time = e->time, clicks.x = e->x, clicks.y = e->y;
        if (clicks.count == 1) ed_set_sel(e->shift ? a : e->off, e->off);
        else if (clicks.count == 2) {
            ed_word_at(e->off, &clicks.base_s, &clicks.base_e);
            ed_set_sel(clicks.base_s, clicks.base_e);
        } else ed_set_sel(0, len);
        break;
    case EV_DRAG:
        if (clicks.count == 1) ed_set_sel(a, e->off);
        else if (clicks.count == 2) {
            size_t s, en;
            ed_word_at(e->off, &s, &en);
            if (s < clicks.base_s) ed_set_sel(clicks.base_e, s);
            else ed_set_sel(clicks.base_s, en > clicks.base_e ? en : clicks.base_e);
        }
        break;
    case EV_ALL:
        ed_set_sel(0, len);
        break;
    case EV_COPY:
        copy_selection();
        break;
    case EV_CUT:
        if (copy_selection()) ed_replace("");
        break;
    case EV_TEXT:
        ed_replace(e->utf8);
        break;
    case EV_KEY:
        switch (e->sym) {
        case XKB_KEY_BackSpace:
            ed_delete(e->ctrl ? ed_word_left(c) : ed_prev(c));
            break;
        case XKB_KEY_Delete: case XKB_KEY_KP_Delete:
            ed_delete(e->ctrl ? ed_word_right(c) : ed_next(c));
            break;
        case XKB_KEY_Left: case XKB_KEY_KP_Left:
            n = !e->shift && a != c ? lo : e->ctrl ? ed_word_left(c) : ed_prev(c);
            ed_set_sel(e->shift ? a : n, n);
            break;
        case XKB_KEY_Right: case XKB_KEY_KP_Right:
            n = !e->shift && a != c ? hi : e->ctrl ? ed_word_right(c) : ed_next(c);
            ed_set_sel(e->shift ? a : n, n);
            break;
        case XKB_KEY_Home: case XKB_KEY_KP_Home:
        case XKB_KEY_End: case XKB_KEY_KP_End: {
            int end = e->sym == XKB_KEY_End || e->sym == XKB_KEY_KP_End;
            layout();
            int i = line_of(c);
            n = e->ctrl || !L.n ? (end ? len : 0) : end ? L.le[i] : L.ls[i];
            ed_set_sel(e->shift ? a : n, n);
            break;
        }
        case XKB_KEY_Up: case XKB_KEY_KP_Up:
        case XKB_KEY_Down: case XKB_KEY_KP_Down: {
            int up = e->sym == XKB_KEY_Up || e->sym == XKB_KEY_KP_Up;
            layout();
            int i = line_of(c) + (up ? -1 : 1);
            n = i < 0 ? 0 : i >= L.n ? len : offset_in(i, x_of(c));
            ed_set_sel(e->shift ? a : n, n);
            break;
        }
        }
        break;
    }
}

// ---- wayland ----

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps) {
    (void)d;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) {
        pointer = wl_seat_get_pointer(s);
        wl_pointer_add_listener(pointer, &ptr_listener, NULL);
        if (cursor_mgr) cursor_dev = wp_cursor_shape_manager_v1_get_pointer(cursor_mgr, pointer);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) {
        keyboard = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(keyboard, &kb_listener, NULL);
    }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_listener = {seat_caps, seat_name};

static void global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t v) {
    (void)d;
    if (!strcmp(iface, wl_compositor_interface.name))
        compositor = wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, wl_seat_interface.name) && !seat) {
        seat = wl_registry_bind(r, name, &wl_seat_interface, v < 5 ? v : 5);
        wl_seat_add_listener(seat, &seat_listener, NULL);
    } else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name))
        layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, v < 4 ? v : 4);
    else if (!strcmp(iface, wl_output_interface.name))
        wl_registry_bind(r, name, &wl_output_interface, 1); // surface_enter tells which
    else if (!strcmp(iface, wp_viewporter_interface.name))
        viewporter = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
    else if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name))
        cursor_mgr = wl_registry_bind(r, name, &wp_cursor_shape_manager_v1_interface, 1);
    else if (!strcmp(iface, wp_fractional_scale_manager_v1_interface.name))
        fscale_mgr = wl_registry_bind(r, name, &wp_fractional_scale_manager_v1_interface, 1);
}
static void global_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener registry_listener = {global, global_remove};

static void layer_configure(void *d, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t w, uint32_t h) {
    (void)d; (void)w; (void)h;
    zwlr_layer_surface_v1_ack_configure(l, serial);
    configured = 1;
    redraw();
}
static void layer_closed(void *d, struct zwlr_layer_surface_v1 *l) {
    (void)d; (void)l;
    say(KEY_GONE);
}
static const struct zwlr_layer_surface_v1_listener layer_listener = {layer_configure, layer_closed};

static void preferred_scale(void *d, struct wp_fractional_scale_v1 *f, uint32_t s) {
    (void)d; (void)f;
    if (s / 120.0 != scale) {
        scale = s / 120.0;
        redraw();
    }
}
static const struct wp_fractional_scale_v1_listener fscale_listener = {preferred_scale};

static char *font_file(const char *name) {
    FcInit();
    FcPattern *p = FcNameParse((const FcChar8 *)name);
    FcConfigSubstitute(NULL, p, FcMatchPattern);
    FcDefaultSubstitute(p);
    FcResult res;
    FcPattern *m = FcFontMatch(NULL, p, &res);
    FcChar8 *file = NULL;
    char *out = NULL;
    if (m && FcPatternGetString(m, FC_FILE, 0, &file) == FcResultMatch) out = strdup((char *)file);
    if (m) FcPatternDestroy(m);
    FcPatternDestroy(p);
    return out;
}

static char *was_in; // the window you were in

static int p_open(char **err) {
    char *ff = font_file("sans-serif:lang=el");
    if (!ff || FT_Init_FreeType(&ft) || FT_New_Face(ft, ff, 0, &face)) {
        *err = fmt(T("no font was found", "δεν βρέθηκε γραμματοσειρά"));
        return -1;
    }
    free(ff);
    ff = font_file("emoji:color=true");
    if (ff && FT_New_Face(ft, ff, 0, &colour)) colour = NULL;
    free(ff);
    ed_reset();
    xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (xkb) { // dead keys (the Greek accents) and other compositions, as the locale has them
        const char *loc = getenv("LC_ALL");
        if (!loc || !*loc) loc = getenv("LC_CTYPE");
        if (!loc || !*loc) loc = getenv("LANG");
        if (!loc || !*loc) loc = "C";
        struct xkb_compose_table *ct = xkb_compose_table_new_from_locale(xkb, loc, XKB_COMPOSE_COMPILE_NO_FLAGS);
        if (ct) {
            compose = xkb_compose_state_new(ct, XKB_COMPOSE_STATE_NO_FLAGS);
            xkb_compose_table_unref(ct);
        }
    }
    was_in = window_now(); // before there is one of ours
    dpy = wl_display_connect(NULL);
    if (!dpy) {
        *err = fmt(T("there is no Wayland (dictate -t for the terminal)", "δεν υπάρχει Wayland (dictate -t για το τερματικό)"));
        return -1;
    }
    struct wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &registry_listener, NULL);
    wl_display_roundtrip(dpy);
    if (!compositor || !shm || !layer_shell) {
        *err = fmt(T("the compositor has no wlr-layer-shell (dictate -t for the terminal)", "ο compositor δεν έχει wlr-layer-shell (dictate -t για το τερματικό)"));
        return -1;
    }
    surface = wl_compositor_create_surface(compositor);
    wl_surface_add_listener(surface, &surface_listener, NULL);
    if (viewporter && fscale_mgr) {
        viewport = wp_viewporter_get_viewport(viewporter, surface);
        wp_viewport_set_destination(viewport, W, H);
        struct wp_fractional_scale_v1 *fs = wp_fractional_scale_manager_v1_get_fractional_scale(fscale_mgr, surface);
        wp_fractional_scale_v1_add_listener(fs, &fscale_listener, NULL);
    }
    layer = zwlr_layer_shell_v1_get_layer_surface(layer_shell, surface, NULL,
                                                  ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "dictate");
    zwlr_layer_surface_v1_add_listener(layer, &layer_listener, NULL);
    zwlr_layer_surface_v1_set_size(layer, W, H);
    zwlr_layer_surface_v1_set_keyboard_interactivity(layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
    wl_surface_commit(surface);
    wl_display_flush(dpy);

    // one fd to poll: the display and the key repeat's timer
    tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    epfd = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev = {.events = EPOLLIN, .data.u32 = 0};
    epoll_ctl(epfd, EPOLL_CTL_ADD, wl_display_get_fd(dpy), &ev);
    ev.data.u32 = 1;
    epoll_ctl(epfd, EPOLL_CTL_ADD, tfd, &ev);
    return 0;
}

static void show(void) {
    redraw();
    wl_display_flush(dpy);
}
static void p_status(const char *s) {
    snprintf(status, sizeof status, "%s", s);
    show();
}
static void p_paused(int on) {
    paused = on;
    show();
}
static void p_listening(int on) {
    listening = on; // edits already waiting still apply (p_commit), no new ones come
    if (!on) {
        dragging = 0;
        repeat(0);
    }
    show();
}

// p_text sets the slot's text, or shows an error. A waiting press or drag keeps pointing at the
// same text when the slot grows or shrinks before it.
static void p_text(const char *s, size_t over, int error) {
    if (error) {
        snprintf(errtext, sizeof errtext, "%s", s);
        text_error = 1;
        show();
        return;
    }
    size_t s0, e0, s1, e1;
    ed_slot(&s0, &e0);
    ed_live(s, over);
    ed_slot(&s1, &e1);
    for (int i = 0; i < qn; i++) {
        if (queue[i].type != EV_PRESS && queue[i].type != EV_DRAG) continue;
        size_t *o = &queue[i].off;
        if (*o >= e0) *o = *o - e0 + e1;
        else if (*o > e1) *o = e1;
    }
    text_error = 0;
    follow = 1;
    show();
}

static void p_commit(void) {
    ed_freeze();
    for (int i = 0; i < qn; i++) apply(&queue[i]);
    qn = 0;
    ed_open_slot();
    follow = 1;
    show();
}

static char *p_result(void) { return strdup(ed_text()); }

static int p_fd(void) { return epfd; }

static void p_before_poll(void) {
    while (wl_display_prepare_read(dpy) != 0) wl_display_dispatch_pending(dpy);
    wl_display_flush(dpy);
}

static int p_after_poll(short revents) {
    int display = 0, timer = 0;
    if (revents & POLLIN) {
        struct epoll_event evs[2];
        int n = epoll_wait(epfd, evs, 2, 0);
        for (int i = 0; i < n; i++) {
            if (evs[i].data.u32 == 0) display = 1;
            else timer = 1;
        }
    }
    if (display) wl_display_read_events(dpy);
    else wl_display_cancel_read(dpy);
    if (wl_display_dispatch_pending(dpy) < 0) return KEY_GONE;
    if (timer) {
        uint64_t ticks;
        if (read(tfd, &ticks, sizeof ticks) == sizeof ticks && repeat_key)
            for (uint64_t i = 0; i < ticks && i < 8; i++) press(repeat_key);
    }
    int k = key;
    key = KEY_NONE;
    if (!k && qn && listening) k = KEY_FREEZE;
    return k;
}

static void p_close(void) {
    if (!dpy) return;
    configured = 0;     // the pointer's leave, sent as the surface goes, must not draw on it
    pointer_serial = 0;
    repeat(0);
    zwlr_layer_surface_v1_destroy(layer);
    wl_surface_destroy(surface);
    wl_display_roundtrip(dpy);
    wl_display_disconnect(dpy);
    dpy = NULL;
}

static int p_done(const char *t, int enter) {
    if (was_in && !window_back(was_in)) { // and to no other
        copy_clipboard(t);
        notice(T("The text is in the clipboard", "Το κείμενο είναι στο πρόχειρο"), T("The window you were in is gone, or did not come to the front", "Το παράθυρο όπου ήσουν δεν υπάρχει πια, ή δεν ήρθε μπροστά"));
        return -1;
    }
    usleep(150000); // it takes the keyboard again
    return paste(t, enter);
}

const view popup_view = {p_open, p_status, p_listening, p_text, p_fd, p_before_poll, p_after_poll,
                         p_commit, p_result, p_close, p_done, p_paused};
