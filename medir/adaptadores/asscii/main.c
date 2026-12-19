#define _POSIX_C_SOURCE 200809L
#include "ascii.h"
#include "../comun.h"
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <unistd.h>

typedef enum { LAYOUT, MIXED, TEXT } View;

typedef struct {
    int cols, rows, page, side, arena, interactive, more;
    View view, previous;
    int ansi;
    Palette palette;
    size_t skip;
    double zoom, x, y;
    const char *txt, *ppm;
} Options;

static const char *palettes[] = {"mono", "ansi16", "ansi256", "truecolor"};
static const char *names[] = {"potato", "standard", "hd", "ultra-hd", "cinematic"};

/* Single-threaded context. The header preserves alignment of the returned storage. */
typedef union {
    max_align_t align;
    size_t size;
} Header;
static size_t live;
/* Concurrent compressed streams (e.g. a shading plus its soft mask) can
   each reserve several times their file size inside MuPDF. */
static const size_t heap_limit = 512u * 1024 * 1024;
static int damaged;

static void warning(void *user, const char *message)
{
    fprintf(stderr, "warning: %s\n", message);
    if (strstr(message, "zlib error") || strstr(message, "premature end") || strstr(message, "truncated") ||
        strstr(message, "ignoring error"))
        damaged = 1;
}

static void reported(void *user, const char *message)
{
    damaged = 1;
    fprintf(stderr, "error: %s\n", message);
}
static void *resize(void *user, void *ptr, size_t n)
{
    Header *h = ptr ? (Header *)ptr - 1 : NULL;
    size_t rest = live - (h ? h->size : 0);
    if (!n) {
        free(h);
        live = rest;
        return NULL;
    }
    if (rest > heap_limit - sizeof(Header) || n > heap_limit - sizeof(Header) - rest)
        return NULL;
    h = realloc(h, n + sizeof(Header));
    if (!h)
        return NULL;
    h->size = n + sizeof(Header);
    live = rest + h->size;
    return h + 1;
}
static void *allocate(void *user, size_t n) { return resize(user, NULL, n); }
static void release(void *user, void *ptr) { resize(user, ptr, 0); }

static void usage(void)
{
    fprintf(stderr, "asscii FILE [--page N] [--preset potato|standard|hd|ultra-hd|cinematic]\n"
                    "  [--cols N] [--rows N] [--zoom Z] [--x X] [--y Y] [--output TXT] [--ppm PPM]\n"
                    "  [--interactive] [--mixed | --layout | --reflow] [--color | --mono]\n"
                    "  [--palette ansi256|ansi16|truecolor|mono]\nasscii FILE SIDE PREFIX PAGE [PAGE ...]\n");
    exit(2);
}

static double number(const char *arg, double min, double max, int integral)
{
    char *end;
    double n = strtod(arg, &end);
    if (end == arg || *end || !(n >= min && n <= max) || (integral && n != floor(n)))
        usage();
    return n;
}

static void preset(Options *o, int i)
{
    o->cols = 40 << i;
    o->rows = 20 << i;
}

static int same_file(const char *a, const char *b)
{
    struct stat x, y;
    return a && b &&
           (!strcmp(a, b) || (!stat(a, &x) && !stat(b, &y) && x.st_dev == y.st_dev && x.st_ino == y.st_ino));
}

static Options parse(int argc, char **argv)
{
    Options o = {.cols = 80, .rows = 40, .page = 1, .side = 1000, .zoom = 1, .palette = PAL_256};
    if (argc < 2)
        usage();
    if (argc >= 5 && argv[2][0] != '-') {
        o.arena = 1;
        o.side = number(argv[2], 1, 4096, 1);
        for (int i = 4; i < argc; i++)
            number(argv[i], 1, 2147483647, 1);
        return o;
    }
    o.ansi = isatty(STDOUT_FILENO);
    int explicit_view = 0;
    for (int i = 2; i < argc; i++) {
        const char *key = argv[i];
        if (!strcmp(key, "--reflow") || !strcmp(key, "--mixed") || !strcmp(key, "--layout")) {
            if (explicit_view)
                usage();
            explicit_view = 1;
            o.view = !strcmp(key, "--mixed") ? MIXED : !strcmp(key, "--reflow") ? TEXT : LAYOUT;
            continue;
        }
        if (!strcmp(key, "--color")) {
            o.ansi = 1;
            continue;
        }
        if (!strcmp(key, "--palette")) {
            if (++i == argc)
                usage();
            int p = 0;
            while (p <= PAL_RGB && strcmp(argv[i], palettes[p]))
                p++;
            if (p > PAL_RGB)
                usage();
            o.palette = (Palette)p;
            continue;
        }
        if (!strcmp(key, "--mono")) {
            o.palette = PAL_MONO;
            continue;
        }
        if (!strcmp(key, "--interactive")) {
            o.interactive = 1;
            continue;
        }
        if (++i == argc)
            usage();
        const char *v = argv[i];
        if (!strcmp(key, "--page"))
            o.page = number(v, 1, 2147483647, 1);
        else if (!strcmp(key, "--cols"))
            o.cols = number(v, 1, 4096, 1);
        else if (!strcmp(key, "--rows"))
            o.rows = number(v, 1, 4096, 1);
        else if (!strcmp(key, "--zoom"))
            o.zoom = number(v, .01, 1000000, 0);
        else if (!strcmp(key, "--x"))
            o.x = number(v, -1e10, 1e10, 0);
        else if (!strcmp(key, "--y"))
            o.y = number(v, -1e10, 1e10, 0);
        else if (!strcmp(key, "--output"))
            o.txt = v;
        else if (!strcmp(key, "--ppm"))
            o.ppm = v;
        else if (!strcmp(key, "--preset")) {
            int k = 0;
            while (k < 5 && strcmp(v, names[k]))
                k++;
            if (k == 5)
                usage();
            preset(&o, k);
        } else
            usage();
    }
    int needs_layout = o.ppm || o.zoom != 1 || o.x || o.y;
    if (!explicit_view && !needs_layout && (o.interactive || (!o.txt && isatty(STDOUT_FILENO))))
        o.view = MIXED;
    if ((o.interactive && (o.txt || o.ppm)) || (o.view != LAYOUT && needs_layout))
        usage();
    if (same_file(o.txt, argv[1]) || same_file(o.ppm, argv[1]) || same_file(o.txt, o.ppm))
        usage();
    if (o.txt || o.palette == PAL_MONO)
        o.ansi = 0;
    return o;
}

static void write_text(fz_context *ctx, Frame *f, const char *path, int ansi)
{
    if (ansi) {
        fz_buffer *line = fz_new_buffer(ctx, 4096);
        fz_try(ctx)
        {
            for (int y = 0; y < f->h; y++) {
                fz_clear_buffer(ctx, line);
                append_row(ctx, line, f->cells + (size_t)y * f->w, f->w, f->palette, 0);
                unsigned char *data;
                size_t len = fz_buffer_storage(ctx, line, &data);
                if (fwrite(data, 1, len, stdout) != len)
                    fz_throw(ctx, FZ_ERROR_SYSTEM, "cannot write terminal output");
            }
            if (fflush(stdout))
                fz_throw(ctx, FZ_ERROR_SYSTEM, "cannot flush terminal output");
        }
        fz_always(ctx) fz_drop_buffer(ctx, line);
        fz_catch(ctx) fz_rethrow(ctx);
        return;
    }
    FILE *out = path ? fopen(path, "wb") : stdout;
    if (!out)
        fz_throw(ctx, FZ_ERROR_SYSTEM, "cannot open text output");
    for (int y = 0; y < f->h; y++) {
        for (int x = 0; x < f->w; x++)
            fputc(f->cells[(size_t)y * f->w + x].ch, out);
        fputc('\n', out);
    }
    int error = ferror(out);
    if ((path ? fclose(out) : fflush(out)) || error)
        fz_throw(ctx, FZ_ERROR_SYSTEM, "cannot write text");
}

static int screen_size(const Options *o, int *cols)
{
    struct winsize ws;
    int rows = o->rows;
    *cols = o->cols;
    if (o->interactive && !ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws)) {
        if (ws.ws_col && ws.ws_col < *cols)
            *cols = ws.ws_col;
        if (ws.ws_row > 2 && ws.ws_row - 2 < rows)
            rows = ws.ws_row - 2;
    }
    return rows;
}

static void read_text(fz_context *ctx, fz_document *doc, Options *o)
{
    int cols;
    int rows = screen_size(o, &cols);
    fz_buffer *buf = reflow_page(ctx, doc, o->page, cols, o->view == MIXED ? rows : 0,
                                 o->ansi ? o->palette : PAL_MONO);
    fz_try(ctx)
    {
        fz_flush_warnings(ctx);
        if (damaged)
            fz_throw(ctx, FZ_ERROR_FORMAT, "text extraction reported damage");
        unsigned char *data;
        size_t size = fz_buffer_storage(ctx, buf, &data);
        if (!size && o->view == TEXT)
            fprintf(stderr, "No extractable text on page %d. Try layout mode.\n", o->page);
        size_t start = 0, end = size;
        if (o->interactive) {
            size_t skip = o->skip;
            while (skip && start < size)
                if (data[start++] == '\n')
                    skip--;
            end = start;
            while (rows && end < size)
                if (data[end++] == '\n')
                    rows--;
            o->more = end < size;
        }
        FILE *out = o->txt ? fopen(o->txt, "wb") : stdout;
        if (!out)
            fz_throw(ctx, FZ_ERROR_SYSTEM, "cannot open text output");
        int error = end > start && fwrite(data + start, 1, end - start, out) != end - start;
        if ((o->txt ? fclose(out) : fflush(out)) || error)
            fz_throw(ctx, FZ_ERROR_SYSTEM, "cannot write text");
    }
    fz_always(ctx) fz_drop_buffer(ctx, buf);
    fz_catch(ctx) fz_rethrow(ctx);
}

static int draw(fz_context *ctx, fz_document *doc, Options *o, int count, const char *prefix)
{
    Frame f = {.palette = o->palette};
    int failed = 0, n = o->page;
    fz_var(f);
    fz_var(failed);
    fz_try(ctx)
    {
        if (n > count)
            fz_throw(ctx, FZ_ERROR_ARGUMENT, "page out of range");
        damaged = 0;
        if (o->view != LAYOUT) {
            o->more = 0;
            read_text(ctx, doc, o);
            break;
        }
        double t = ahora();
        render(ctx, doc, &f, n, o->cols, o->rows, o->zoom, o->x, o->y);
        fz_flush_warnings(ctx);
        if (damaged)
            fz_throw(ctx, FZ_ERROR_FORMAT, "decoder or interpreter reported damage");
        int w, h;
        encajar(f.width, f.height, o->side, &w, &h);
        if (o->arena) {
            char path[4096];
            if (strlen(prefix) > sizeof(path) - 32)
                fz_throw(ctx, FZ_ERROR_LIMIT, "prefix too long");
            ruta_ppm(path, sizeof(path), prefix, n);
            double elapsed = ppm(ctx, &f, w, h, path, t);
            evento_pagina(n, elapsed, f.width, f.height, w, h);
        } else {
            if (o->ppm)
                ppm(ctx, &f, w, h, o->ppm, t);
            if (!o->ppm || o->txt)
                write_text(ctx, &f, o->txt, o->ansi);
        }
    }
    fz_always(ctx) fz_free(ctx, f.cells);
    fz_catch(ctx)
    {
        failed = 1;
        if (o->arena)
            evento_error("pagina", n, fz_caught_message(ctx));
        else
            fprintf(stderr, "page %d: %s\n", n, fz_caught_message(ctx));
    }
    return failed;
}

static int navigate(Options *o, int count)
{
    char buf[64];
    const char *mode = palettes[o->ansi ? o->palette : PAL_MONO];
    if (o->view != LAYOUT)
        fprintf(stderr, "[%d/%d %s %s] Enter: %s | j k n p g N r c a m t d q > ",
                o->page, count, o->view == MIXED ? "mixed" : "text", mode, o->more ? "more" : "next page");
    else
        fprintf(stderr, "[%d/%d %.3gx %s] n p g N + - h j k l r c a m t q > ", o->page, count, o->zoom, mode);
    if (!fgets(buf, sizeof buf, stdin))
        return 0;
    if (*buf == 'c') {
        o->ansi = !o->ansi;
        if (o->palette == PAL_MONO)
            o->palette = PAL_256;
        return 1;
    }
    if (*buf == 'a') {
        o->palette = o->palette == PAL_256 ? PAL_16 : o->palette == PAL_16 ? PAL_RGB : PAL_256;
        o->ansi = 1;
        return 1;
    }
    if (o->view != LAYOUT && (*buf == 'j' || *buf == 'k' || *buf == '\n' || *buf == '\r')) {
        int cols;
        size_t step = screen_size(o, &cols);
        if (*buf == 'k')
            o->skip = o->skip > step ? o->skip - step : 0;
        else if (o->more)
            o->skip += step;
        else if (*buf != 'j' && o->page < count) {
            o->page++;
            o->skip = 0;
        }
        return 1;
    }
    if (o->view != LAYOUT && !strchr("tmdnpgrq+-", *buf))
        return 1;
    o->skip = 0;
    switch (*buf) {
    case 'm':
        o->view = MIXED;
        break;
    case 'd':
        o->view = LAYOUT;
        break;
    case 't':
        if (o->view == TEXT)
            o->view = o->previous;
        else {
            o->previous = o->view;
            o->view = TEXT;
        }
        break;
    case 'q':
        return 0;
    case 'n':
        if (o->page < count)
            o->page++;
        break;
    case 'p':
        if (o->page > 1)
            o->page--;
        break;
    case 'g': {
        long page = strtol(buf + 1, NULL, 10);
        if (page >= 1 && page <= count)
            o->page = (int)page;
        break;
    }
    case '+':
        o->view = LAYOUT;
        o->zoom = fmin(1e6, o->zoom * 2);
        break;
    case '-':
        o->view = LAYOUT;
        o->zoom = fmax(.01, o->zoom / 2);
        break;
    case 'h':
        o->x -= 8;
        break;
    case 'l':
        o->x += 8;
        break;
    case 'j':
        o->y += 4;
        break;
    case 'k':
        o->y -= 4;
        break;
    case 'r': {
        int i = 0;
        while (i < 5 && (40 << i) <= o->cols)
            i++;
        preset(o, i % 5);
        break;
    }
    }
    return 1;
}

int main(int argc, char **argv)
{
    Options o = parse(argc, argv);
    if (o.arena)
        evento_motor("ASSCII", "0.9 / MuPDF " FZ_VERSION);
    fz_alloc_context allocator = {NULL, allocate, resize, release};
    fz_context *ctx = fz_new_context(&allocator, NULL, 32u << 20);
    if (!ctx) {
        if (o.arena)
            evento_error("abrir", 0, "context creation failed");
        else
            fprintf(stderr, "context creation failed\n");
        return 1;
    }
    fz_set_warning_callback(ctx, warning, NULL);
    fz_set_error_callback(ctx, reported, NULL);
    fz_document *doc = NULL;
    int failed = 0;
    fz_var(doc);
    fz_var(failed);
    fz_var(o);
    fz_try(ctx)
    {
        fz_register_document_handlers(ctx);
        double t = ahora();
        doc = fz_open_document(ctx, argv[1]);
        if (fz_needs_password(ctx, doc))
            fz_throw(ctx, FZ_ERROR_ARGUMENT, "password required");
        int count = fz_count_pages(ctx, doc);
        if (damaged)
            fz_throw(ctx, FZ_ERROR_FORMAT, "damaged document");
        if (o.arena) {
            evento_abrir(ahora() - t, count);
            for (int i = 4; i < argc; i++) {
                o.page = number(argv[i], 1, 2147483647, 1);
                failed |= draw(ctx, doc, &o, count, argv[3]);
            }
        } else {
            do {
                failed |= draw(ctx, doc, &o, count, NULL);
            } while (o.interactive && navigate(&o, count));
        }
    }
    fz_always(ctx) fz_drop_document(ctx, doc);
    fz_catch(ctx)
    {
        if (o.arena)
            evento_error("abrir", 0, fz_caught_message(ctx));
        else
            fprintf(stderr, "%s\n", fz_caught_message(ctx));
        failed = 1;
    }
    fz_drop_context(ctx);
    return failed;
}
