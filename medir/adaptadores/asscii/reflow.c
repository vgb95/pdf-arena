#include "ascii.h"

/* Leave a readable page intact, including its whitespace and annotations. */
static int copy_layout(fz_context *ctx, fz_buffer *out, const Frame *f)
{
    for (size_t i = 0; i < (size_t)f->w * f->h; i++)
        if (f->cells[i].text == 2)
            return 0;
    for (int y = 0; y < f->h; y++)
        append_row(ctx, out, f->cells + (size_t)y * f->w, f->w, f->palette, 0);
    return 1;
}

/* Insert each continuous band once. Never cut a chart in two for a caption. */
static int graphics(fz_context *ctx, fz_buffer *out, const Frame *f, int y, float before)
{
    int active = 0;
    for (; y < f->h && (active || y < before); y++) {
        const Cell *row = f->cells + (size_t)y * f->w;
        int n = f->w;
        while (n && (row[n-1].text || row[n-1].ch == ' '))
            n--;
        if (n) {
            append_row(ctx, out, row, n, f->palette, 1);
        } else if (active)
            fz_append_byte(ctx, out, '\n');
        active = n > 0;
    }
    return y;
}

/* Reject lines with no surviving glyphs, e.g. covered by a later rectangle. */
static int visible(const Frame *f, fz_matrix map, const fz_stext_line *l)
{
    for (const fz_stext_char *c = l->first_char; c; c = c->next) {
        fz_point p = fz_transform_point_xy(c->origin.x + .35f * c->size * l->dir.y,
                                           c->origin.y - .35f * c->size * l->dir.x, map);
        if (p.x >= 0 && p.x < f->w && p.y >= 0 && p.y < f->h &&
            f->cells[(size_t)p.y * f->w + (int)p.x].text)
            return 1;
    }
    return 0;
}

/* Preserve MuPDF block order. Each block starts a new paragraph. */
static void wrap(fz_context *ctx, fz_buffer *out, fz_stext_page *text, int width,
                 const Frame *f, fz_matrix map)
{
    char word[4096];
    if (width < 1 || width > (int)sizeof word)
        fz_throw(ctx, FZ_ERROR_ARGUMENT, "invalid reading width");
    int started = 0, row = 0;
    for (fz_stext_block *b = text->first_block; b; b = b->next) {
        if (b->type != FZ_STEXT_BLOCK_TEXT)
            continue;
        if (f)
            row = graphics(ctx, out, f, row, b->bbox.y0 * map.d + map.f);
        int col = 0, len = 0;
        for (fz_stext_line *l = b->u.t.first_line; l; l = l->next) {
            if (f && !visible(f, map, l))
                continue;
            /* A synthetic space flushes the last word of each source line. */
            for (fz_stext_char *c = l->first_char;; c = c->next) {
                if (c && !c->next && l->next && (l->flags & FZ_STEXT_LINE_FLAGS_JOINED)
                    && fz_is_unicode_hyphen(c->c) && (!f || visible(f, map, l->next)))
                    break;
                char ch = !c || c->c == '\t' ? ' ' : transliterate(c->c);
                if (c && (c->c == 0xab || c->c == 0xbb))
                    ch = '"';
                if (len && (ch == ' ' || len == width)) {
                    if (!col) {
                        if (started)
                            fz_append_byte(ctx, out, '\n');
                        started = 1;
                    } else if (col + 1 + len > width) {
                        fz_append_byte(ctx, out, '\n');
                        col = 0;
                    } else {
                        fz_append_byte(ctx, out, ' ');
                        col++;
                    }
                    fz_append_data(ctx, out, word, len);
                    col += len;
                    len = 0;
                }
                if (!c)
                    break;
                if (ch != ' ')
                    word[len++] = ch;
            }
        }
        if (col)
            fz_append_byte(ctx, out, '\n');
    }
    if (f)
        graphics(ctx, out, f, row, f->h);
}

fz_buffer *reflow_page(fz_context *ctx, fz_document *doc, int number, int width, int mixed_rows, Palette palette)
{
    fz_stext_options opts = {.flags = FZ_STEXT_DEHYPHENATE | FZ_STEXT_CLIP};
    fz_cookie cookie = {0};
    fz_page *page = NULL;
    fz_stext_page *text = NULL;
    Frame f = {.palette = palette};
    fz_buffer *out = fz_new_buffer(ctx, 4096);
    fz_var(f);
    fz_var(page);
    fz_var(text);
    fz_try(ctx)
    {
        if (mixed_rows) {
            render(ctx, doc, &f, number, width, mixed_rows, 1, 0, 0);
            if (copy_layout(ctx, out, &f))
                break;
        }
        page = load_page(ctx, doc, number - 1);
        prepare_images(ctx, page);
        text = fz_new_stext_page_from_page_with_cookie(ctx, page, &opts, &cookie);
        if (!text || cookie.errors || cookie.incomplete || cookie.abort)
            fz_throw(ctx, FZ_ERROR_FORMAT, "incomplete text extraction");
        fz_matrix map = fz_identity;
        if (mixed_rows) {
            fz_rect r = fz_bound_page(ctx, page);
            double s = fmin(width / f.width, 2. * mixed_rows / f.height);
            map = (fz_matrix){s, 0, 0, s / 2, -r.x0 * s, -r.y0 * s / 2};
        }
        wrap(ctx, out, text, width, mixed_rows ? &f : NULL, map);
    }
    fz_always(ctx)
    {
        fz_free(ctx, f.cells);
        fz_drop_stext_page(ctx, text);
        fz_drop_page(ctx, page);
    }
    fz_catch(ctx)
    {
        fz_drop_buffer(ctx, out);
        fz_rethrow(ctx);
    }
    return out;
}
