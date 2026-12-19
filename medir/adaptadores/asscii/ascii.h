#pragma once
#include <mupdf/fitz.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

typedef enum { PAL_MONO, PAL_16, PAL_256, PAL_RGB } Palette;
typedef struct { float v[3]; } RGB;

static inline RGB weighted(RGB a, float x, RGB b, float y)
{
    RGB r;
    for (int k = 0; k < 3; k++)
        r.v[k] = x * a.v[k] + y * b.v[k];
    return r;
}

static inline RGB scaled(RGB a, float x) { return weighted(a, x, (RGB){{0}}, 0); }
static inline float luminance(RGB c) { return .299f * c.v[0] + .587f * c.v[1] + .114f * c.v[2]; }
static inline unsigned char channel(float x) { return (unsigned char)(255 * fminf(1, fmaxf(0, x)) + .5f); }

typedef struct {
    char ch;
    unsigned char text; /* 0 graphic, 1 glyph, 2 overlapping glyphs */
    unsigned char stroke, fg[3], bg[3], fg_index, bg_index;
    RGB rgb;
    float opacity;
} Cell;

typedef struct {
    int w, h;
    Palette palette;
    Cell *cells;
    double width, height;
} Frame;

typedef struct {
    fz_rect clip;
    Cell *cells, *layer;
    float *mask, *owned_mask;
    float alpha;
    int blend, luminosity;
    fz_matrix map, inverse;
    fz_rect area, view;
    float step_x, step_y;
    int tw, th, pattern, document;
} State;

typedef struct {
    int id, doc, w, h;
    fz_rect view;
    float xstep, ystep;
    Cell *cells;
} Tile;

typedef struct {
    fz_device base;
    Frame *frame;
    State stack[128], state;
    int depth;
    uint64_t work;
    int saw_text;
    fz_document *doc;
    Tile tiles[128];
    int cached;
    size_t cached_cells;
    const char *failure;
} Device;

void fail(fz_context *, Device *, const char *);
void charge(fz_context *, Device *, uint64_t);
void push(fz_context *, Device *, fz_rect);
void paint(Device *, int, int, RGB, float, char, int);
RGB pigment(fz_context *, fz_colorspace *, const float *, fz_color_params);
fz_device *new_ascii(fz_context *, Frame *);
void geometry(Device *);
void images(Device *);
int place_form(fz_context *, Device *, fz_image *, fz_matrix, float);
void run_page(fz_context *, fz_page *, fz_device *, fz_matrix, fz_cookie *);
void prepare_images(fz_context *, fz_page *);
void layers(Device *);
void shading(Device *);
float *clip_mask(fz_context *, Device *);
fz_page *load_page(fz_context *, fz_document *, int);
char transliterate(int);
fz_buffer *reflow_page(fz_context *, fz_document *, int, int, int, Palette);
void finish_colors(Frame *);
void append_row(fz_context *, fz_buffer *, const Cell *, int, Palette, int);
void render(fz_context *, fz_document *, Frame *, int, int, int, double, double, double);
double ppm(fz_context *, Frame *, int, int, const char *, double);
