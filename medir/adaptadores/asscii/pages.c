#include "ascii.h"
#include <mupdf/pdf.h>

/* MuPDF decodes an entire ObjStm on first access. Keep only the routing
   data of its page dictionaries before evicting the decoded objects. */
typedef struct {
    int head, next; /* reverse xref links grouped by object stream */
    int count, first, len, fields;
} Node;

typedef struct {
    pdf_document *doc;
    Node *nodes;
    int *kids, n, used, loaded;
} Tree;

static pdf_obj *const keys[] = {PDF_NAME(MediaBox), PDF_NAME(CropBox), PDF_NAME(Rotate), PDF_NAME(Resources)};

static void remember(fz_context *ctx, Tree *t, int id)
{
    Node *node = &t->nodes[id];
    pdf_xref_entry *entry = pdf_get_xref_entry(ctx, t->doc, id);
    pdf_obj *obj = entry ? entry->obj : NULL;
    if (node->count || !obj || !pdf_is_dict(ctx, obj))
        return;
    pdf_obj *type = pdf_dict_get(ctx, obj, PDF_NAME(Type));
    if (pdf_name_eq(ctx, type, PDF_NAME(Page))) {
        node->count = -1;
        return;
    }
    if (!pdf_name_eq(ctx, type, PDF_NAME(Pages)))
        return;
    pdf_obj *kids = pdf_dict_get(ctx, obj, PDF_NAME(Kids));
    int len = pdf_array_len(ctx, kids);
    int count = pdf_dict_get_int(ctx, obj, PDF_NAME(Count));
    if (len <= 0 || count <= 0 || len > t->n - t->used)
        fz_throw(ctx, FZ_ERROR_FORMAT, "invalid page tree size");
    node->count = count;
    node->first = t->used;
    node->len = len;
    for (int i = 0; i < len; i++)
        t->kids[t->used++] = pdf_to_num(ctx, pdf_array_get(ctx, kids, i));
    for (int i = 0; i < 4; i++)
        if (pdf_dict_get(ctx, obj, keys[i]))
            node->fields |= 1 << i;
}

static Node *lookup(fz_context *ctx, Tree *t, int id)
{
    if (id <= 0 || id >= t->n)
        fz_throw(ctx, FZ_ERROR_FORMAT, "bad page reference");
    Node *node = &t->nodes[id];
    if (!node->count) {
        pdf_xref_entry *entry = pdf_cache_object(ctx, t->doc, id);
        if (!entry || !entry->obj)
            fz_throw(ctx, FZ_ERROR_FORMAT, "missing page object");
        int first =
            entry->type == 'o' && entry->ofs > 0 && entry->ofs < t->n ? t->nodes[entry->ofs].head : id;
        for (int k = first; k; k = t->nodes[k].next) {
            remember(ctx, t, k);
            t->loaded++;
        }
        if (!node->count)
            fz_throw(ctx, FZ_ERROR_FORMAT, "invalid page tree node");
        if (t->loaded >= 65536) {
            pdf_clear_xref(ctx, t->doc);
            t->loaded = 0;
        }
    }
    return node;
}

static int find_leaf(fz_context *ctx, Tree *t, int skip, int owner[4])
{
    pdf_document *doc = t->doc;
    t->nodes = fz_calloc(ctx, t->n, sizeof(Node));
    t->kids = fz_calloc(ctx, t->n, sizeof(int));
    for (int i = 1; i < t->n; i++) {
        pdf_xref_entry *e = pdf_get_xref_entry(ctx, doc, i);
        if (e && e->type == 'o' && e->ofs > 0 && e->ofs < t->n) {
            Node *stream = &t->nodes[e->ofs];
            t->nodes[i].next = stream->head;
            stream->head = i;
        }
    }
    int id = pdf_to_num(ctx, pdf_dict_getp(ctx, pdf_trailer(ctx, doc), "Root/Pages"));
    for (;;) {
        Node *node = lookup(ctx, t, id);
        if (node->count == -1)
            return id;
        if (node->fields & 16)
            fz_throw(ctx, FZ_ERROR_FORMAT, "cycle in page tree");
        node->fields |= 16;
        for (int i = 0; i < 4; i++)
            if (node->fields & (1 << i))
                owner[i] = id;
        int i;
        for (i = 0; i < node->len; i++) {
            id = t->kids[node->first + i];
            int count = lookup(ctx, t, id)->count;
            if (count < 0)
                count = 1;
            if (skip < count)
                break;
            skip -= count;
        }
        if (i == node->len)
            fz_throw(ctx, FZ_ERROR_FORMAT, "inconsistent page count");
    }
}

fz_page *load_page(fz_context *ctx, fz_document *doc, int number)
{
    pdf_document *pdf = pdf_specifics(ctx, doc);
    if (!pdf || pdf_count_pages(ctx, pdf) <= 8192)
        return fz_load_page(ctx, doc, number);
    pdf_set_page_tree_cache(ctx, pdf, 0);
    if (!number)
        return fz_load_page(ctx, doc, number);

    Tree t = {.doc = pdf, .n = pdf_xref_len(ctx, pdf)};
    int owner[4] = {0};
    pdf_obj *leaf = NULL;
    fz_page *page = NULL;
    fz_var(t);
    fz_var(leaf);
    fz_var(page);
    fz_try(ctx)
    {
        int id = find_leaf(ctx, &t, number, owner);
        pdf_clear_xref(ctx, pdf);
        leaf = pdf_copy_dict(ctx, pdf_cache_object(ctx, pdf, id)->obj);
        pdf_dict_del(ctx, leaf, PDF_NAME(Parent));
        for (int i = 0; i < 4; i++)
            if (owner[i] && !pdf_dict_get(ctx, leaf, keys[i])) {
                pdf_obj *parent = pdf_cache_object(ctx, pdf, owner[i])->obj;
                pdf_dict_put(ctx, leaf, keys[i], pdf_dict_get(ctx, parent, keys[i]));
            }
        /* Supply just the resolved leaf to MuPDF 1.28's ordinary page loader.
           The document is private to this process. No file objects are edited. */
        pdf->fwd_page_map = fz_calloc(ctx, (size_t)number + 1, sizeof(pdf_obj *));
        pdf->map_page_count = number + 1;
        pdf->fwd_page_map[number] = pdf_keep_obj(ctx, leaf);
        page = fz_load_page(ctx, doc, number);
    }
    fz_always(ctx)
    {
        pdf_set_page_tree_cache(ctx, pdf, 0);
        pdf_drop_obj(ctx, leaf);
        fz_free(ctx, t.nodes);
        fz_free(ctx, t.kids);
    }
    fz_catch(ctx) fz_rethrow(ctx);
    return page;
}
