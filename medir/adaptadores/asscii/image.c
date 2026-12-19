#include "ascii.h"
#include <mupdf/pdf.h>
#include <stdlib.h>

/* pdf_load_image consults the document store before buffering a stream.
   Supply the metadata here, then open a fresh decoder at each Do operator.
   MuPDF still interprets the graphics state and calls fill_image normally. */
typedef struct {
    fz_image base;
    int number;
} StreamImage;

static void drop_stream_image(fz_context *ctx, fz_image *im) {}
static size_t stream_size(fz_context *ctx, fz_image *im) { return sizeof(StreamImage); }
static fz_pixmap *no_pixmap(fz_context *ctx, fz_image *im, fz_irect *area, int w, int h, int *factor)
{
    fz_throw(ctx, FZ_ERROR_UNSUPPORTED, "streaming image requires the ASCII device");
}

static void prepare_image(fz_context *ctx, pdf_obj *obj)
{
    int num = pdf_to_num(ctx, obj);
    if (!num || !pdf_name_eq(ctx, pdf_dict_get(ctx, obj, PDF_NAME(Subtype)), PDF_NAME(Image)) ||
        pdf_dict_get_int(ctx, obj, PDF_NAME(BitsPerComponent)) != 8 ||
        pdf_dict_geta(ctx, obj, PDF_NAME(ImageMask), PDF_NAME(IM)) ||
        pdf_dict_get(ctx, obj, PDF_NAME(Mask)) || pdf_dict_get(ctx, obj, PDF_NAME(SMask)) ||
        pdf_dict_geta(ctx, obj, PDF_NAME(DecodeParms), PDF_NAME(DP)))
        return;
    pdf_obj *filter = pdf_dict_geta(ctx, obj, PDF_NAME(Filter), PDF_NAME(F));
    if (pdf_is_array(ctx, filter)) {
        if (pdf_array_len(ctx, filter) != 1)
            return;
        filter = pdf_array_get(ctx, filter, 0);
    }
    if (filter && !pdf_name_eq(ctx, filter, PDF_NAME(FlateDecode)))
        return;
    pdf_obj *cs = pdf_dict_get(ctx, obj, PDF_NAME(ColorSpace));
    int rgb = pdf_name_eq(ctx, cs, PDF_NAME(DeviceRGB));
    if (!rgb && !pdf_name_eq(ctx, cs, PDF_NAME(DeviceGray)))
        return;
    pdf_obj *decode = pdf_dict_geta(ctx, obj, PDF_NAME(Decode), PDF_NAME(D));
    if (decode) {
        if (pdf_array_len(ctx, decode) != (rgb ? 6 : 2))
            return;
        for (int i = 0; i < (rgb ? 6 : 2); i++)
            if (pdf_array_get_real(ctx, decode, i) != (i & 1))
                return;
    }
    int w = pdf_dict_get_int(ctx, obj, PDF_NAME(Width)), h = pdf_dict_get_int(ctx, obj, PDF_NAME(Height));
    if (w <= 0 || h <= 0)
        return;
    fz_image *existing = pdf_find_item(ctx, fz_drop_image_imp, obj);
    if (existing) {
        fz_drop_image(ctx, existing);
        return;
    }
    fz_colorspace *space = rgb ? fz_device_rgb(ctx) : fz_device_gray(ctx);
    StreamImage *im = fz_new_derived_image(ctx, w, h, 8, space, 96, 96, 0, 0, NULL, NULL, NULL,
                                         StreamImage, no_pixmap, stream_size, NULL, drop_stream_image);
    im->number = num;
    fz_try(ctx)
        pdf_store_item(ctx, obj, &im->base, sizeof(*im));
    fz_always(ctx)
        fz_drop_image(ctx, &im->base);
    fz_catch(ctx)
        fz_rethrow(ctx);
}

void prepare_images(fz_context *ctx, fz_page *page)
{
    pdf_page *p = pdf_page_from_fz_page(ctx, page);
    if (!p)
        return;
    pdf_obj *objects = pdf_dict_get(ctx, pdf_page_resources(ctx, p), PDF_NAME(XObject));
    int n = pdf_dict_len(ctx, objects);
    for (int i = 0; i < n; i++)
        prepare_image(ctx, pdf_dict_get_val(ctx, objects, i));
}

typedef struct {
    uint64_t sum[3], count;
} Average;

typedef struct {
    int x, y;
    size_t cell;
} Sample;

static int by_row(const void *a, const void *b) { return ((const Sample *)a)->y - ((const Sample *)b)->y; }

static inline void accumulate(Average *a, const unsigned char *row, int x, int n, int stencil)
{
    if (stencil) {
        int bit = (row[x >> 3] >> (7 - (x & 7))) & 1;
        a->sum[0] += (bit ^ (stencil < 0)) * 255u;
    } else if (n == 1)
        a->sum[0] += row[x];
    else {
        const unsigned char *p = row + (size_t)x * 3;
        for (int k = 0; k < 3; k++)
            a->sum[k] += p[k];
    }
    a->count++;
}

static void validate(fz_context *ctx, Device *d, fz_image *im, fz_compressed_buffer *buf, int stencil)
{
    if (im->w < 1 || im->h < 1 || im->w > 1000000 || im->h > 1000000 ||
        (uint64_t)im->w * im->h > UINT64_C(4294967296))
        fail(ctx, d, "image dimensions exceed limits");
    if (stencil) {
        if (!im->imagemask || im->bpc != 1 || im->mask || !buf ||
            (im->use_decode && (im->decode[0] != (stencil < 0) || im->decode[1] != (stencil > 0))))
            fail(ctx, d, "unsupported image mask");
        fz_compression_params p = buf->params;
        if (p.type == FZ_IMAGE_RAW || p.type == FZ_IMAGE_RLD ||
            (p.type == FZ_IMAGE_FLATE && p.u.flate.predictor <= 1) ||
            (p.type == FZ_IMAGE_FAX && p.u.fax.columns == im->w))
            return;
        fail(ctx, d, "unsupported image mask filter or dimensions");
    }
    if (im->mask || im->imagemask || im->use_colorkey || im->bpc != 8 || !im->colorspace ||
        !((im->n == 1 && fz_colorspace_is_gray(ctx, im->colorspace)) ||
          (im->n == 3 && fz_colorspace_is_rgb(ctx, im->colorspace))))
        fail(ctx, d, "expected unmasked compressed Gray/RGB 8-bit image");
    for (int i = 0; im->use_decode && i < im->n; i++)
        if (im->decode[2 * i] != 0 || im->decode[2 * i + 1] != 1)
            fail(ctx, d, "unsupported image Decode array");
    if (im->get_pixmap == no_pixmap)
        return;
    if (!buf)
        fail(ctx, d, "missing compressed image stream");
    fz_compression_params p = buf->params;
    if (p.type == FZ_IMAGE_FLATE) {
        int pred = p.u.flate.predictor;
        if (pred > 1 && ((pred != 2 && (pred < 10 || pred > 15)) || p.u.flate.bpc != 8 ||
                         p.u.flate.colors != im->n || p.u.flate.columns != im->w))
            fail(ctx, d, "unsupported Flate predictor");
    } else if (p.type != FZ_IMAGE_RAW && p.type != FZ_IMAGE_RLD &&
               !(p.type == FZ_IMAGE_JPEG && (uint64_t)im->w * im->h <= 16000000))
        fail(ctx, d, "unsupported image filter or JPEG size");
}

static void draw_image(fz_context *ctx, fz_device *dev, fz_image *im, fz_matrix m, float alpha,
                       int stencil, RGB ink)
{
    Device *d = (Device *)dev;
    m = fz_concat(m, d->state.map);
    Frame *f = d->frame;
    fz_matrix inv;
    charge(ctx, d, 1);
    if (!isfinite(m.a) || !isfinite(m.b) || !isfinite(m.c) || !isfinite(m.d) || !isfinite(m.e) ||
        !isfinite(m.f))
        fail(ctx, d, "non-finite image matrix");
    if (fz_is_empty_rect(fz_intersect_rect(d->state.clip, fz_transform_rect(fz_unit_rect, m))))
        return;
    if (fz_try_invert_matrix(&inv, m))
        fail(ctx, d, "singular image matrix");
    if (!stencil && place_form(ctx, d, im, m, alpha))
        return;
    fz_compressed_buffer *buf = fz_compressed_image_buffer(ctx, im);
    validate(ctx, d, im, buf, stencil);
    size_t cells = (size_t)f->w * f->h;
    size_t stride = stencil ? ((size_t)im->w + 7) / 8 : (size_t)im->w * im->n;
    charge(ctx, d, cells);
    Average *avg = NULL;
    Sample *samples = NULL;
    unsigned char *row = NULL;
    fz_stream *stream = NULL;
    fz_var(avg);
    fz_var(samples);
    fz_var(row);
    fz_var(stream);
    fz_try(ctx)
    {
        avg = fz_calloc(ctx, cells, sizeof(Average));
        samples = fz_malloc_array(ctx, cells, Sample);
        row = fz_malloc(ctx, stride);
        if (im->get_pixmap == no_pixmap)
            stream = pdf_open_stream_number(ctx, pdf_specifics(ctx, d->doc), ((StreamImage *)im)->number);
        else
            stream = fz_open_compressed_buffer(ctx, buf);
        /* Inverse mapping supplies a centre sample for cells with no source centres
           (magnification). Sorting avoids ever seeking backwards in the stream. */
        size_t used = 0, next = 0;
        for (int y = 0; y < f->h; y++)
            for (int x = 0; x < f->w; x++) {
                fz_point q = fz_transform_point_xy(x + .5f, y + .5f, inv);
                if (q.x >= 0 && q.y >= 0 && q.x < 1 && q.y < 1)
                    samples[used++] =
                        (Sample){(double)q.x * im->w, (double)q.y * im->h, (size_t)y * f->w + x};
            }
        if (used)
            qsort(samples, used, sizeof(Sample), by_row);
        for (int y = 0; y < im->h; y++) {
            if (fz_read(ctx, stream, row, stride) != stride || stream->error)
                fail(ctx, d, "truncated image scanline");
            while (next < used && samples[next].y == y) {
                Sample s = samples[next++];
                if (!avg[s.cell].count) {
                    accumulate(&avg[s.cell], row, s.x, im->n, stencil);
                    avg[s.cell].count = 0; /* Replace fallback when a centre lands here. */
                }
            }
            double v = (y + .5) / im->h;
            double ox = m.c * v + m.e, oy = m.d * v + m.f;
            for (int x = 0; x < im->w; x++) {
                double u = (x + .5) / im->w;
                double a = m.a * u + ox, b = m.b * u + oy;
                if (a < 0 || b < 0 || a >= f->w || b >= f->h)
                    continue;
                Average *acc = avg + (size_t)b * f->w + (size_t)a;
                if (!acc->count)
                    *acc = (Average){0};
                accumulate(acc, row, x, im->n, stencil);
            }
        }
        if (fz_read(ctx, stream, row, 1) || stream->error)
            fail(ctx, d, "invalid image length");
        for (size_t i = 0; i < used; i++) {
            size_t k = samples[i].cell;
            if (!avg[k].count)
                avg[k].count = 1;
        }
        for (size_t k = 0; k < cells; k++) {
            Average a = avg[k];
            if (a.count) {
                RGB rgb = ink;
                float opacity = alpha;
                if (stencil)
                    opacity *= 1 - a.sum[0] / (255. * a.count);
                else
                    for (int i = 0; i < 3; i++)
                        rgb.v[i] = a.sum[im->n == 1 ? 0 : i] / (255. * a.count);
                paint(d, k % f->w, k / f->w, rgb, opacity, 0, 0);
            }
        }
    }
    fz_always(ctx)
    {
        fz_drop_stream(ctx, stream);
        fz_free(ctx, row);
        fz_free(ctx, samples);
        fz_free(ctx, avg);
    }
    fz_catch(ctx) fz_rethrow(ctx);
}

static void image(fz_context *ctx, fz_device *dev, fz_image *im, fz_matrix m, float alpha,
                  fz_color_params params)
{
    draw_image(ctx, dev, im, m, alpha, 0, (RGB){{0}});
}

static void stencil_image(fz_context *ctx, fz_device *dev, fz_image *im, fz_matrix m, fz_colorspace *cs,
                          const float *color, float alpha, fz_color_params params)
{
    int polarity = im->use_decode && im->decode[0] == 1 ? -1 : 1;
    draw_image(ctx, dev, im, m, alpha, polarity, pigment(ctx, cs, color, params));
}

void images(Device *d)
{
    d->base.fill_image = image;
    d->base.fill_image_mask = stencil_image;
}
