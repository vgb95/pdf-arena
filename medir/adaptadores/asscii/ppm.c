#define _POSIX_C_SOURCE 200809L
#include "ascii.h"
#include "font.h"
#include <string.h>
#include <time.h>

/* The first 16 terminal colours are theme-dependent. Use VGA as the
   reference for ANSI 16, and only the fixed xterm entries in ANSI 256. */
static const unsigned char basic[16][3] = {
    {0,0,0}, {170,0,0}, {0,170,0}, {170,85,0},
    {0,0,170}, {170,0,170}, {0,170,170}, {170,170,170},
    {85,85,85}, {255,85,85}, {85,255,85}, {255,255,85},
    {85,85,255}, {255,85,255}, {85,255,255}, {255,255,255}
};

static void decode(int index, unsigned char rgb[3])
{
    static const unsigned char levels[] = {0, 95, 135, 175, 215, 255};
    if (index < 16)
        memcpy(rgb, basic[index], 3);
    else if (index >= 232)
        memset(rgb, 8 + 10 * (index - 232), 3);
    else {
        index -= 16;
        for (int k = 2; k >= 0; k--, index /= 6)
            rgb[k] = levels[index % 6];
    }
}

static int distance(const unsigned char a[3], const unsigned char b[3])
{
    int r = a[0] - b[0], g = a[1] - b[1], blue = a[2] - b[2];
    return r*r + g*g + blue*blue;
}

static int nearest(const unsigned char rgb[3], Palette palette, int avoid)
{
    if (palette == PAL_16) {
        int best = 0, error = 3 * 255 * 255 + 1;
        for (int i = 0; i < 16; i++) {
            int e = distance(rgb, basic[i]);
            if (i != avoid && e < error) {
                best = i;
                error = e;
            }
        }
        return best;
    }
    /* The closest point in the cube and on the grey ramp are separable. */
    int cube = 0;
    for (int k = 0; k < 3; k++)
        cube = cube * 6 + (rgb[k] < 48 ? 0 : rgb[k] < 115 ? 1 : (rgb[k] - 35) / 40);
    cube += 16;
    int grey = (rgb[0] + rgb[1] + rgb[2] - 9) / 30;
    grey = 232 + (grey > 23 ? 23 : grey);
    unsigned char a[3], b[3];
    decode(cube, a);
    decode(grey, b);
    int best = distance(rgb, a) <= distance(rgb, b) ? cube : grey;
    if (best != avoid)
        return best;
    /* Keep a visible character when both colours quantize to one entry. */
    unsigned char background[3];
    decode(avoid, background);
    int error = 3 * 255 * 255 + 1;
    for (int i = 16; i < 256; i++) {
        decode(i, a);
        int e = distance(rgb, a);
        if (e < error && distance(a, background) >= 32 * 32) {
            error = e;
            best = i;
        }
    }
    return best;
}

/* Pick the two colours once, before choosing a terminal or PPM output size.
   For continuous tones, compensate for how much of the 8x8 glyph is ink.
   Keep contrast even near black and near white, at some cost in fidelity. */
void finish_colors(Frame *f)
{
    float density[127] = {0};
    for (int ch = 32; ch <= 126; ch++)
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++)
                density[ch] += ((font8x8_basic[ch][y] >> x) & 1) / 64.f;
    for (size_t i = 0; i < (size_t)f->w * f->h; i++) {
        Cell *c = &f->cells[i];
        float ratio = density[(unsigned char)c->ch];
        for (int k = 0; k < 3; k++) {
            float v = c->rgb.v[k];
            if (f->palette == PAL_MONO) {
                c->fg[k] = 0;
                c->bg[k] = 255;
            } else if (c->text || c->stroke)
                c->fg[k] = channel(v);
            else if (c->ch == ' ') {
                c->fg[k] = 0;
                c->bg[k] = channel(v);
            } else {
                c->fg[k] = channel(fminf(.82f, v - .28f * (1 - ratio)));
                c->bg[k] = channel(fmaxf(.14f, v + .28f * ratio));
            }
        }
        if (f->palette == PAL_16 || f->palette == PAL_256) {
            c->bg_index = nearest(c->bg, f->palette, -1);
            c->fg_index = nearest(c->fg, f->palette, c->ch == ' ' ? -1 : c->bg_index);
            decode(c->bg_index, c->bg);
            decode(c->fg_index, c->fg);
        }
    }
}

/* SGR is generated here only, never taken from the PDF. */
void append_row(fz_context *ctx, fz_buffer *out, const Cell *row, int n, Palette palette, int graphics_only)
{
    const Cell *last = NULL;
    const Cell blank = {.ch = ' ', .bg = {255,255,255},
                        .fg_index = palette == PAL_256 ? 16 : 0, .bg_index = palette == PAL_256 ? 231 : 15};
    for (int x = 0; x < n; x++) {
        const Cell *c = graphics_only && row[x].text ? &blank : row + x;
        if (palette != PAL_MONO && (!last || memcmp(last->fg, c->fg, 3) || memcmp(last->bg, c->bg, 3))) {
            int fg = c->fg_index, bg = c->bg_index;
            if (palette == PAL_16)
                fz_append_printf(ctx, out, "\033[%d;%dm", (fg < 8 ? 30 : 90) + fg % 8,
                                 (bg < 8 ? 40 : 100) + bg % 8);
            else if (palette == PAL_256)
                fz_append_printf(ctx, out, "\033[38;5;%d;48;5;%dm", fg, bg);
            else
                fz_append_printf(ctx, out, "\033[38;2;%d;%d;%d;48;2;%d;%d;%dm",
                                 c->fg[0], c->fg[1], c->fg[2], c->bg[0], c->bg[1], c->bg[2]);
            last = c;
        }
        fz_append_byte(ctx, out, c->ch);
    }
    if (palette != PAL_MONO)
        fz_append_string(ctx, out, "\033[0m");
    fz_append_byte(ctx, out, '\n');
}

/* This is the only page-sized raster. Its sole input is the character grid. */
double ppm(fz_context *ctx, Frame *f, int w, int h, const char *path, double start)
{
    size_t bytes = (size_t)w * h * 3;
    unsigned char *rgb = fz_malloc(ctx, bytes);
    for (int y = 0; y < h; y++) {
        size_t v = (2u * y + 1) * (size_t)f->h * 8 / (2u * h);
        for (int x = 0; x < w; x++) {
            size_t u = (2u * x + 1) * (size_t)f->w * 8 / (2u * w);
            const Cell *c = &f->cells[(v / 8) * f->w + u / 8];
            unsigned char ch = c->ch;
            int bit = (font8x8_basic[ch][v % 8] >> (u % 8)) & 1;
            memcpy(rgb + 3 * ((size_t)y * w + x), bit ? c->fg : c->bg, 3);
        }
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double elapsed = ts.tv_sec + ts.tv_nsec / 1e9 - start;
    FILE *out = fopen(path, "wb");
    int error = !out || fprintf(out, "P6\n%d %d\n255\n", w, h) < 0 || fwrite(rgb, 1, bytes, out) != bytes;
    if (out && fclose(out))
        error = 1;
    fz_free(ctx, rgb);
    if (error)
        fz_throw(ctx, FZ_ERROR_SYSTEM, "cannot write PPM");
    return elapsed;
}
