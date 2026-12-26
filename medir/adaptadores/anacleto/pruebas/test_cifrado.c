// Pruebas unitarias y de integración del cifrado estándar de PDF (cifrado.c + pdf.c).
//
// Compilar y ejecutar:
//   cc -std=c11 -O2 -Wall -Wextra -Werror -DANACLETO_PRUEBAS -I include -I src \
//      pruebas/test_cifrado.c src/cifrado.c src/pdf.c src/inflar.c -lm -o test_cifrado
//   ./test_cifrado

#define _POSIX_C_SOURCE 200809L

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "anacleto.h"
#include "cifrado.h"
#include "pdf.h"

static int fallos;

#define COMPROBAR(cond, ...)                                      \
    do {                                                          \
        if (!(cond)) {                                            \
            fprintf(stderr, "FALLO %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                         \
            fputc('\n', stderr);                                  \
            fallos++;                                             \
        }                                                         \
    } while (0)

// ------------------------------------------------------------------ utilidades hex y PDF

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t de_hex(const char *s, uint8_t *out, size_t max) {
    size_t n = 0;
    while (s[0] && s[1] && n < max) {
        out[n++] = (uint8_t)((hex_val(s[0]) << 4) | hex_val(s[1]));
        s += 2;
    }
    return n;
}

static void a_hex(const uint8_t *in, size_t n, char *out) {
    static const char H[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = H[in[i] >> 4];
        out[i * 2 + 1] = H[in[i] & 0x0f];
    }
    out[n * 2] = '\0';
}

static int es_hex(const uint8_t *in, size_t n, const char *esperado) {
    char tmp[256];
    if (n * 2 >= sizeof tmp) return 0;
    a_hex(in, n, tmp);
    return strcmp(tmp, esperado) == 0;
}

typedef struct {
    uint8_t *p;
    size_t n, cap;
} Buf;

static void b_datos(Buf *b, const void *d, size_t n) {
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap : 512;
        while (cap < b->n + n) cap *= 2;
        b->p = realloc(b->p, cap);
        if (!b->p) exit(2);
        b->cap = cap;
    }
    if (n) memcpy(b->p + b->n, d, n);
    b->n += n;
}

static void b_texto(Buf *b, const char *s) {
    b_datos(b, s, strlen(s));
}

static void b_printf(Buf *b, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (r < 0 || (size_t)r >= sizeof tmp) exit(2);
    b_datos(b, tmp, (size_t)r);
}

static int escribir_tmp(const Buf *b, char ruta[128]) {
    const char *base = getenv("TMPDIR");
    if (!base || !base[0]) base = "/tmp";
    int n = snprintf(ruta, 128, "%s/anacleto_cif_XXXXXX", base);
    if (n < 0 || n >= 128) return 0;
    int fd = mkstemp(ruta);
    if (fd < 0) return 0;
    size_t esc = 0;
    while (esc < b->n) {
        ssize_t w = write(fd, b->p + esc, b->n - esc);
        if (w <= 0) {
            close(fd);
            unlink(ruta);
            return 0;
        }
        esc += (size_t)w;
    }
    close(fd);
    return 1;
}

typedef struct {
    const uint8_t *datos;
    size_t n;
} ObjDef;

static void armar_pdf(Buf *b, const ObjDef *objs, int count, int root, const char *trailer_extra) {
    size_t offs[32];
    b_texto(b, "%PDF-1.7\n%\xE2\xE3\xCF\xD3\n");
    for (int i = 1; i <= count; i++) {
        offs[i] = b->n;
        b_printf(b, "%d 0 obj\n", i);
        b_datos(b, objs[i].datos, objs[i].n);
        b_texto(b, "\nendobj\n");
    }
    size_t xref = b->n;
    b_printf(b, "xref\n0 %d\n0000000000 65535 f \n", count + 1);
    for (int i = 1; i <= count; i++)
        b_printf(b, "%010zu 00000 n \n", offs[i]);
    b_printf(b, "trailer\n<< /Size %d /Root %d 0 R %s >>\nstartxref\n%zu\n%%%%EOF\n",
             count + 1, root, trailer_extra ? trailer_extra : "", xref);
}

// ------------------------------------------------------------------ primitivas

static void test_md5(void) {
    uint8_t d[16];
    cif_md5((const uint8_t *)"", 0, d);
    COMPROBAR(es_hex(d, 16, "d41d8cd98f00b204e9800998ecf8427e"), "md5('')");
    cif_md5((const uint8_t *)"a", 1, d);
    COMPROBAR(es_hex(d, 16, "0cc175b9c0f1b6a831c399e269772661"), "md5('a')");
    cif_md5((const uint8_t *)"abc", 3, d);
    COMPROBAR(es_hex(d, 16, "900150983cd24fb0d6963f7d28e17f72"), "md5('abc')");
    const char *s = "message digest";
    cif_md5((const uint8_t *)s, strlen(s), d);
    COMPROBAR(es_hex(d, 16, "f96b697d7cb7938d525a2f31aaf161d0"), "md5('message digest')");
    const char *az = "abcdefghijklmnopqrstuvwxyz";
    cif_md5((const uint8_t *)az, strlen(az), d);
    COMPROBAR(es_hex(d, 16, "c3fcd3d76192e4007dfb496cca67e13b"), "md5('a..z')");
}

static void test_sha(void) {
    uint8_t d256[32], d384[48], d512[64];
    cif_sha256((const uint8_t *)"", 0, d256);
    COMPROBAR(es_hex(d256, 32, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"),
              "sha256('')");
    cif_sha256((const uint8_t *)"abc", 3, d256);
    COMPROBAR(es_hex(d256, 32, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"),
              "sha256('abc')");
    const char *m = "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
    cif_sha256((const uint8_t *)m, strlen(m), d256);
    COMPROBAR(es_hex(d256, 32, "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1"),
              "sha256(112)");

    cif_sha384((const uint8_t *)"abc", 3, d384);
    COMPROBAR(es_hex(d384, 48,
                     "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed"
                     "8086072ba1e7cc2358baeca134c825a7"),
              "sha384('abc')");
    cif_sha512((const uint8_t *)"abc", 3, d512);
    COMPROBAR(es_hex(d512, 64,
                     "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
                     "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"),
              "sha512('abc')");
}

static void test_rc4(void) {
    uint8_t out[16];
    cif_rc4((const uint8_t *)"Key", 3, (const uint8_t *)"Plaintext", out, 9);
    COMPROBAR(es_hex(out, 9, "bbf316e8d940af0ad3"), "rc4 Key/Plaintext");
    cif_rc4((const uint8_t *)"Key", 3, out, out, 9);
    COMPROBAR(memcmp(out, "Plaintext", 9) == 0, "rc4 in-place roundtrip");
}

static void test_aes(void) {
    // AES-128-CBC roundtrip con padding PKCS#7 de 1..16 bytes
    uint8_t k128[16], iv[16], in[48], ct[48], pt[48];
    for (int i = 0; i < 16; i++) {
        k128[i] = (uint8_t)i;
        iv[i] = (uint8_t)(0xA0 + i);
    }
    for (size_t len = 0; len <= 32; len++) {
        for (size_t i = 0; i < len; i++) in[i] = (uint8_t)(i * 7 + 3);
        size_t pad = 16 - (len % 16);
        size_t padded_n = len + pad;
        memset(in + len, (int)pad, pad);
        cif_aes128_cbc_cifrar(k128, iv, in, ct, padded_n);
        size_t out_n = 999;
        COMPROBAR(cif_aes_cbc_descifrar(k128, 16, iv, ct, padded_n, 1, pt, &out_n),
                  "aes128 decrypt len=%zu", len);
        COMPROBAR(out_n == len && (len == 0 || memcmp(pt, in, len) == 0),
                  "aes128 roundtrip len=%zu", len);
    }
    // Padding inválido y longitud no múltiplo de 16
    size_t out_n = 0;
    COMPROBAR(!cif_aes_cbc_descifrar(k128, 16, iv, ct, 15, 1, pt, &out_n), "aes128 non-mult-16");
    uint8_t bad_iv[16];
    memcpy(bad_iv, iv, 16);
    bad_iv[15] ^= 0xff;
    COMPROBAR(!cif_aes_cbc_descifrar(k128, 16, bad_iv, ct, 16, 1, pt, &out_n), "aes128 bad pad");

    // FIPS 197 Appendix C.3 AES-256 vector
    uint8_t k256[32], ct256[16], zero_iv[16] = {0}, dec256[16];
    for (int i = 0; i < 32; i++) k256[i] = (uint8_t)i;
    de_hex("8ea2b7ca516745bfeafc49904b496089", ct256, 16);
    COMPROBAR(cif_aes_cbc_descifrar(k256, 32, zero_iv, ct256, 16, 0, dec256, &out_n),
              "aes256 fips197 decrypt");
    COMPROBAR(out_n == 16 && es_hex(dec256, 16, "00112233445566778899aabbccddeeff"),
              "aes256 fips197 vector");
}

static void test_hash_r6(void) {
    uint8_t out[32], u_r6[48];
    const uint8_t salt[8] = {'1', '2', '3', '4', '5', '6', '7', '8'};
    cif_hash_r6((const uint8_t *)"", 0, salt, NULL, 0, out);
    COMPROBAR(es_hex(out, 32, "eace262798d0f7325982b486540ff1c118871e1515e59ad3ae35f093a26a54a6"),
              "hash_r6 empty");

    cif_hash_r6((const uint8_t *)"abc", 3, salt, NULL, 0, out);
    COMPROBAR(es_hex(out, 32, "52aa1c71d82d9b7b9bb625194fb8e61a5b53de09b7780d7a3bdcf52a465fcf3e"),
              "hash_r6 abc");

    de_hex("eace262798d0f7325982b486540ff1c118871e1515e59ad3ae35f093a26a54a6"
           "31323334353637383837363534333231", u_r6, 48);
    cif_hash_r6((const uint8_t *)"abc", 3, salt, u_r6, 48, out);
    COMPROBAR(es_hex(out, 32, "fa108280b8aa01859279cf9fb4d692a8d33d4c3e8fe2992b5992cb826ec8c75b"),
              "hash_r6 abc+ukey");
}

// ------------------------------------------------------------------ ayudante de cifrado estándar R2-R4

static const uint8_t PAD[32] = {
    0x28, 0xBF, 0x4E, 0x5E, 0x4E, 0x75, 0x8A, 0x41,
    0x64, 0x00, 0x4E, 0x56, 0xFF, 0xFA, 0x01, 0x08,
    0x2E, 0x2E, 0x00, 0xB6, 0xD0, 0x68, 0x3E, 0x80,
    0x2F, 0x0C, 0xA9, 0xFE, 0x64, 0x53, 0x69, 0x7A,
};

static void preparar_r2_r4(int r, size_t klen, int32_t perm, int enc_meta,
                           const uint8_t *id0, size_t id0_len,
                           const uint8_t *upw, size_t upw_len,
                           uint8_t key_out[16], uint8_t o_out[32], uint8_t u_out[32]) {
    // /O
    uint8_t tmp[32];
    memcpy(tmp, PAD, 32);
    uint8_t ok[16];
    cif_md5(tmp, 32, ok);
    if (r >= 3) {
        for (int i = 0; i < 50; i++) cif_md5(ok, klen, ok);
    }
    cif_rc4(ok, klen, PAD, o_out, 32);
    if (r >= 3) {
        for (int i = 1; i <= 19; i++) {
            uint8_t tk[16];
            for (size_t j = 0; j < klen; j++) tk[j] = (uint8_t)(ok[j] ^ (uint8_t)i);
            cif_rc4(tk, klen, o_out, o_out, 32);
        }
    }
    // Clave del documento (Algoritmo 2)
    uint8_t msg[32 + 32 + 4 + 32 + 4];
    size_t n = 0;
    size_t cp = upw_len < 32 ? upw_len : 32;
    if (cp) memcpy(msg, upw, cp);
    if (cp < 32) memcpy(msg + cp, PAD, 32 - cp);
    n += 32;
    memcpy(msg + n, o_out, 32);
    n += 32;
    uint32_t pu = (uint32_t)perm;
    msg[n++] = (uint8_t)pu;
    msg[n++] = (uint8_t)(pu >> 8);
    msg[n++] = (uint8_t)(pu >> 16);
    msg[n++] = (uint8_t)(pu >> 24);
    if (id0_len) { memcpy(msg + n, id0, id0_len); n += id0_len; }
    if (r >= 4 && !enc_meta) { memset(msg + n, 0xff, 4); n += 4; }
    uint8_t dig[16];
    cif_md5(msg, n, dig);
    if (r >= 3) {
        for (int i = 0; i < 50; i++) cif_md5(dig, klen, dig);
    }
    memcpy(key_out, dig, klen);
    // /U
    memset(u_out, 0, 32);
    if (r == 2) {
        cif_rc4(key_out, klen, PAD, u_out, 32);
    } else {
        uint8_t buf[48];
        memcpy(buf, PAD, 32);
        if (id0_len) memcpy(buf + 32, id0, id0_len);
        uint8_t h[16];
        cif_md5(buf, 32 + id0_len, h);
        cif_rc4(key_out, klen, h, u_out, 16);
        for (int i = 1; i <= 19; i++) {
            uint8_t tk[16];
            for (size_t j = 0; j < klen; j++) tk[j] = (uint8_t)(key_out[j] ^ (uint8_t)i);
            cif_rc4(tk, klen, u_out, u_out, 16);
        }
    }
}

static size_t cifrar_obj(const uint8_t *fkey, size_t klen, uint32_t num, uint16_t gen,
                         int aes, const uint8_t *in, size_t n, uint8_t *out) {
    uint8_t ent[16 + 5 + 4];
    size_t en = klen;
    memcpy(ent, fkey, klen);
    ent[en++] = (uint8_t)num;
    ent[en++] = (uint8_t)(num >> 8);
    ent[en++] = (uint8_t)(num >> 16);
    ent[en++] = (uint8_t)gen;
    ent[en++] = (uint8_t)(gen >> 8);
    if (aes) {
        ent[en++] = 's'; ent[en++] = 'A'; ent[en++] = 'l'; ent[en++] = 'T';
    }
    uint8_t ok[16];
    cif_md5(ent, en, ok);
    size_t ok_len = klen + 5;
    if (ok_len > 16) ok_len = 16;
    if (!aes) {
        cif_rc4(ok, ok_len, in, out, n);
        return n;
    }
    uint8_t iv[16];
    for (int i = 0; i < 16; i++) iv[i] = (uint8_t)(num * 13 + i);
    size_t pad = 16 - (n % 16);
    uint8_t tmp[256];
    memcpy(tmp, in, n);
    memset(tmp + n, (int)pad, pad);
    memcpy(out, iv, 16);
    cif_aes128_cbc_cifrar(ok, iv, tmp, out + 16, n + pad);
    return 16 + n + pad;
}

static void probar_pdf_r2_r4(int v, int r, int bits, int aes, int enc_meta, int indirectos, const char *etq) {
    uint8_t id0[16];
    for (int i = 0; i < 16; i++) id0[i] = (uint8_t)(0x11 + i);
    size_t klen = (size_t)(bits / 8);
    uint8_t fkey[16], o[32], u[32];
    preparar_r2_r4(r, klen, -4, enc_meta, id0, 16, (const uint8_t *)"", 0, fkey, o, u);

    const char *plain_stm = "q 0 0 1 rg 0 0 10 10 re f Q";
    const char *plain_str = "SecretoPDF";
    uint8_t c_stm[128], c_str[128];
    size_t c_stm_n = cifrar_obj(fkey, klen, 4, 0, aes, (const uint8_t *)plain_stm, strlen(plain_stm), c_stm);
    size_t c_str_n = cifrar_obj(fkey, klen, 5, 0, aes, (const uint8_t *)plain_str, strlen(plain_str), c_str);

    char o_hex[65], u_hex[65], id_hex[33], str_hex[257];
    a_hex(o, 32, o_hex);
    a_hex(u, 32, u_hex);
    a_hex(id0, 16, id_hex);
    a_hex(c_str, c_str_n, str_hex);

    Buf b4 = {0}, b6 = {0}, b7 = {0}, b8 = {0}, b9 = {0}, pdf = {0};
    b_printf(&b4, "<< /Length %zu >>\nstream\n", c_stm_n);
    b_datos(&b4, c_stm, c_stm_n);
    b_texto(&b4, "\nendstream");

    char o5[320];
    snprintf(o5, sizeof o5, "<%s>", str_hex);

    char enc_extra[256] = "";
    if (v == 4) {
        snprintf(enc_extra, sizeof enc_extra,
                 " /EncryptMetadata %s /CF << /StdCF << /CFM %s /Length %d >> >> /StmF /StdCF /StrF /StdCF",
                 enc_meta ? "true" : "false", aes ? "/AESV2" : "/V2", bits / 8);
    }

    ObjDef objs[10];
    memset(objs, 0, sizeof objs);
    const char *o1 = "<< /Type /Catalog /Pages 2 0 R /MarkInfo << /Tag 5 0 R >> >>";
    const char *o2 = "<< /Type /Pages /Kids [3 0 R] /Count 1 >>";
    const char *o3 = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R >>";
    objs[1] = (ObjDef){(const uint8_t *)o1, strlen(o1)};
    objs[2] = (ObjDef){(const uint8_t *)o2, strlen(o2)};
    objs[3] = (ObjDef){(const uint8_t *)o3, strlen(o3)};
    objs[4] = (ObjDef){b4.p, b4.n};
    objs[5] = (ObjDef){(const uint8_t *)o5, strlen(o5)};

    int n_objs = 6;
    char trailer[256];
    if (indirectos) {
        b_printf(&b7, "<%s>", o_hex);
        b_printf(&b8, "<%s>", u_hex);
        b_printf(&b9, "[<%s> <%s>]", id_hex, id_hex);
        b_printf(&b6, "<< /Filter /Standard /V %d /R %d /Length %d /P -4 /O 7 0 R /U 8 0 R%s >>",
                 v, r, bits, enc_extra);
        objs[6] = (ObjDef){b6.p, b6.n};
        objs[7] = (ObjDef){b7.p, b7.n};
        objs[8] = (ObjDef){b8.p, b8.n};
        objs[9] = (ObjDef){b9.p, b9.n};
        n_objs = 9;
        snprintf(trailer, sizeof trailer, "/Encrypt 6 0 R /ID 9 0 R");
    } else {
        b_printf(&b6, "<< /Filter /Standard /V %d /R %d /Length %d /P -4 /O <%s> /U <%s>%s >>",
                 v, r, bits, o_hex, u_hex, enc_extra);
        objs[6] = (ObjDef){b6.p, b6.n};
        snprintf(trailer, sizeof trailer, "/Encrypt 6 0 R /ID [<%s> <%s>]", id_hex, id_hex);
    }

    armar_pdf(&pdf, objs, n_objs, 1, trailer);
    char ruta[128];
    COMPROBAR(escribir_tmp(&pdf, ruta), "%s: escribir_tmp", etq);
    PdfDoc *doc = NULL;
    AEstado st = pdf_abrir(ruta, &doc);
    unlink(ruta);
    COMPROBAR(st == A_OK && doc != NULL, "%s: pdf_abrir st=%d", etq, st);
    if (doc) {
        PdfPagina *pg = pdf_pagina(doc, 1);
        size_t cn = 0;
        uint8_t *cont = pdf_pagina_contenido(pg, &cn);
        COMPROBAR(cont && cn == strlen(plain_stm) && memcmp(cont, plain_stm, cn) == 0,
                  "%s: stream mismatch (%zu)", etq, cn);
        free(cont);
        pdf_pagina_libre(pg);

        const PdfObj *mi = pdf_dict_get(pdf_catalogo(doc), "MarkInfo");
        size_t sn = 0;
        const uint8_t *sp = pdf_cadena(pdf_dict_get(mi, "Tag"), &sn);
        COMPROBAR(sp && sn == strlen(plain_str) && memcmp(sp, plain_str, sn) == 0,
                  "%s: string mismatch (%zu)", etq, sn);
        pdf_cerrar(doc);
    }
    free(b4.p); free(b6.p); free(b7.p); free(b8.p); free(b9.p); free(pdf.p);
}

static void probar_pdf_v5(int r, const char *u_hex, const char *ue_hex, const char *etq) {
    const char *plain_stm = "q 1 0 0 rg 0 0 10 10 re f Q";
    const char *plain_str = "hola mundo";
    uint8_t stm_ct[48], str_ct[32];
    size_t stm_n = de_hex("a0a1a2a3a4a5a6a7a8a9aaabacadaeaf07abe2a052920a25d881744ee737cb4751a20218311c4eeeb5ca2b41242e25f5",
                          stm_ct, sizeof stm_ct);
    size_t str_n = de_hex("b0b1b2b3b4b5b6b7b8b9babbbcbdbebf0e27b3fd4de8e5f34c050c24498af584",
                          str_ct, sizeof str_ct);
    char str_hex[65];
    a_hex(str_ct, str_n, str_hex);

    Buf b4 = {0}, b6 = {0}, pdf = {0};
    b_printf(&b4, "<< /Length %zu >>\nstream\n", stm_n);
    b_datos(&b4, stm_ct, stm_n);
    b_texto(&b4, "\nendstream");

    char o5[128];
    snprintf(o5, sizeof o5, "<%s>", str_hex);
    b_printf(&b6,
             "<< /Filter /Standard /V 5 /R %d /Length 256 /P -4 /O <%s> /U <%s> /OE <%s> /UE <%s> "
             "/CF << /StdCF << /CFM /AESV3 /Length 32 >> >> /StmF /StdCF /StrF /StdCF >>",
             r, u_hex, u_hex, ue_hex, ue_hex);

    const char *o1 = "<< /Type /Catalog /Pages 2 0 R /MarkInfo << /Tag 5 0 R >> >>";
    const char *o2 = "<< /Type /Pages /Kids [3 0 R] /Count 1 >>";
    const char *o3 = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R >>";
    ObjDef objs[7] = {
        {0},
        {(const uint8_t *)o1, strlen(o1)},
        {(const uint8_t *)o2, strlen(o2)},
        {(const uint8_t *)o3, strlen(o3)},
        {b4.p, b4.n},
        {(const uint8_t *)o5, strlen(o5)},
        {b6.p, b6.n},
    };
    armar_pdf(&pdf, objs, 6, 1, "/Encrypt 6 0 R /ID [<00112233445566778899aabbccddeeff> <00112233445566778899aabbccddeeff>]");
    char ruta[128];
    COMPROBAR(escribir_tmp(&pdf, ruta), "%s: escribir_tmp", etq);
    PdfDoc *doc = NULL;
    AEstado st = pdf_abrir(ruta, &doc);
    unlink(ruta);
    COMPROBAR(st == A_OK && doc != NULL, "%s: pdf_abrir st=%d", etq, st);
    if (doc) {
        PdfPagina *pg = pdf_pagina(doc, 1);
        size_t cn = 0;
        uint8_t *cont = pdf_pagina_contenido(pg, &cn);
        COMPROBAR(cont && cn == strlen(plain_stm) && memcmp(cont, plain_stm, cn) == 0,
                  "%s: stream mismatch (%zu)", etq, cn);
        free(cont);
        pdf_pagina_libre(pg);

        const PdfObj *mi = pdf_dict_get(pdf_catalogo(doc), "MarkInfo");
        size_t sn = 0;
        const uint8_t *sp = pdf_cadena(pdf_dict_get(mi, "Tag"), &sn);
        COMPROBAR(sp && sn == strlen(plain_str) && memcmp(sp, plain_str, sn) == 0,
                  "%s: string mismatch (%zu)", etq, sn);
        pdf_cerrar(doc);
    }
    free(b4.p); free(b6.p); free(pdf.p);
}

static void test_crypt_y_objstm(void) {
    uint8_t id0[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    uint8_t fkey[16], o[32], u[32];
    preparar_r2_r4(4, 16, -4, 1, id0, 16, (const uint8_t *)"", 0, fkey, o, u);

    // /StmF /Identity, /StrF /StdCF + stream 4 con /Filter /Crypt /DecodeParms << /Name /StdCF >>
    const char *plain_stm = "q 0 1 0 rg 0 0 10 10 re f Q";
    const char *plain_id = "q 0 0 1 rg 0 0 10 10 re f Q";
    uint8_t c_stm[128];
    size_t c_stm_n = cifrar_obj(fkey, 16, 4, 0, 1, (const uint8_t *)plain_stm, strlen(plain_stm), c_stm);

    char o_hex[65], u_hex[65], id_hex[33];
    a_hex(o, 32, o_hex); a_hex(u, 32, u_hex); a_hex(id0, 16, id_hex);

    Buf b4 = {0}, b5 = {0}, b6 = {0}, pdf = {0};
    b_printf(&b4, "<< /Length %zu /Filter /Crypt /DecodeParms << /Name /StdCF >> >>\nstream\n", c_stm_n);
    b_datos(&b4, c_stm, c_stm_n);
    b_texto(&b4, "\nendstream");
    b_printf(&b5, "<< /Length %zu >>\nstream\n%s\nendstream", strlen(plain_id), plain_id);
    b_printf(&b6, "<< /Filter /Standard /V 4 /R 4 /Length 128 /P -4 /O <%s> /U <%s> "
                  "/CF << /StdCF << /CFM /AESV2 /Length 16 >> >> /StmF /Identity /StrF /StdCF >>",
             o_hex, u_hex);

    const char *o1 = "<< /Type /Catalog /Pages 2 0 R >>";
    const char *o2 = "<< /Type /Pages /Kids [3 0 R] /Count 1 >>";
    const char *o3 = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents [4 0 R 5 0 R] >>";
    ObjDef objs[7] = {
        {0},
        {(const uint8_t *)o1, strlen(o1)},
        {(const uint8_t *)o2, strlen(o2)},
        {(const uint8_t *)o3, strlen(o3)},
        {b4.p, b4.n},
        {b5.p, b5.n},
        {b6.p, b6.n},
    };
    char trailer[128];
    snprintf(trailer, sizeof trailer, "/Encrypt 6 0 R /ID [<%s> <%s>]", id_hex, id_hex);
    armar_pdf(&pdf, objs, 6, 1, trailer);
    char ruta[128];
    COMPROBAR(escribir_tmp(&pdf, ruta), "crypt: escribir_tmp");
    PdfDoc *doc = NULL;
    AEstado st = pdf_abrir(ruta, &doc);
    unlink(ruta);
    COMPROBAR(st == A_OK && doc != NULL, "crypt: pdf_abrir st=%d", st);
    if (doc) {
        PdfPagina *pg = pdf_pagina(doc, 1);
        size_t cn = 0;
        uint8_t *cont = pdf_pagina_contenido(pg, &cn);
        char esp[128];
        snprintf(esp, sizeof esp, "%s\n%s", plain_stm, plain_id);
        COMPROBAR(cont && cn == strlen(esp) && memcmp(cont, esp, cn) == 0,
                  "crypt: Identity + Crypt override mismatch");
        free(cont);
        pdf_pagina_libre(pg);
        pdf_cerrar(doc);
    }
    free(b4.p); free(b5.p); free(b6.p); free(pdf.p);

    // /ObjStm cifrado: el objeto dentro del ObjStm NO se vuelve a descifrar.
    preparar_r2_r4(4, 16, -4, 1, id0, 16, (const uint8_t *)"", 0, fkey, o, u);
    a_hex(o, 32, o_hex); a_hex(u, 32, u_hex);
    const char *objstm_plain = "5 0 (NoDobleDescifrar)";
    const size_t first = 4;
    uint8_t c_ostm[128];
    size_t c_ostm_n = cifrar_obj(fkey, 16, 4, 0, 1, (const uint8_t *)objstm_plain, strlen(objstm_plain), c_ostm);

    Buf bos = {0}, benc = {0}, bxr = {0}, opdf = {0};
    b_printf(&bos, "<< /Type /ObjStm /N 1 /First %zu /Length %zu >>\nstream\n", first, c_ostm_n);
    b_datos(&bos, c_ostm, c_ostm_n);
    b_texto(&bos, "\nendstream");
    b_printf(&benc, "<< /Filter /Standard /V 4 /R 4 /Length 128 /P -4 /O <%s> /U <%s> "
                    "/CF << /StdCF << /CFM /AESV2 /Length 16 >> >> /StmF /StdCF /StrF /StdCF >>",
             o_hex, u_hex);
    const char *oo1 = "<< /Type /Catalog /Pages 2 0 R /Tag 5 0 R >>";
    const char *oo2 = "<< /Type /Pages /Kids [3 0 R] /Count 1 >>";
    const char *oo3 = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>";
    b_texto(&opdf, "%PDF-1.7\n%\xE2\xE3\xCF\xD3\n");
    size_t offs[8] = {0};
    const ObjDef odefs[7] = {
        {0},
        {(const uint8_t *)oo1, strlen(oo1)},
        {(const uint8_t *)oo2, strlen(oo2)},
        {(const uint8_t *)oo3, strlen(oo3)},
        {bos.p, bos.n},
        {0},
        {benc.p, benc.n},
    };
    for (int i = 1; i <= 6; i++) {
        if (i == 5) continue;
        offs[i] = opdf.n;
        b_printf(&opdf, "%d 0 obj\n", i);
        b_datos(&opdf, odefs[i].datos, odefs[i].n);
        b_texto(&opdf, "\nendobj\n");
    }
    offs[7] = opdf.n;
    // XRef stream de 8 entradas (0..7), /W [1 4 2] = 7 bytes/fila
    uint8_t xraw[8 * 7];
    memset(xraw, 0, sizeof xraw);
    for (int i = 1; i <= 7; i++) {
        uint8_t *row = xraw + i * 7;
        if (i == 5) {
            row[0] = 2; row[4] = 4; row[6] = 0;
        } else {
            row[0] = 1;
            row[1] = (uint8_t)(offs[i] >> 24);
            row[2] = (uint8_t)(offs[i] >> 16);
            row[3] = (uint8_t)(offs[i] >> 8);
            row[4] = (uint8_t)(offs[i]);
        }
    }
    b_printf(&bxr, "7 0 obj\n<< /Type /XRef /Size 8 /W [1 4 2] /Root 1 0 R /Encrypt 6 0 R "
                   "/ID [<%s> <%s>] /Length %zu >>\nstream\n", id_hex, id_hex, sizeof xraw);
    b_datos(&bxr, xraw, sizeof xraw);
    b_texto(&bxr, "\nendstream\nendobj\n");
    b_datos(&opdf, bxr.p, bxr.n);
    b_printf(&opdf, "startxref\n%zu\n%%%%EOF\n", offs[7]);

    COMPROBAR(escribir_tmp(&opdf, ruta), "objstm: escribir_tmp");
    doc = NULL;
    st = pdf_abrir(ruta, &doc);
    unlink(ruta);
    COMPROBAR(st == A_OK && doc != NULL, "objstm: pdf_abrir st=%d", st);
    if (doc) {
        size_t sn = 0;
        const uint8_t *sp = pdf_cadena(pdf_dict_get(pdf_catalogo(doc), "Tag"), &sn);
        COMPROBAR(sp && sn == strlen("NoDobleDescifrar") &&
                  memcmp(sp, "NoDobleDescifrar", sn) == 0,
                  "objstm: string inside ObjStm mismatch");
        pdf_cerrar(doc);
    }
    free(bos.p); free(benc.p); free(bxr.p); free(opdf.p);
}

static void test_rechazos(void) {
    // 1. Contraseña de usuario no vacía ("clave") -> A_ERR_FORMATO
    uint8_t id0[16] = {9,8,7,6,5,4,3,2,1,0,1,2,3,4,5,6};
    uint8_t fkey[16], o[32], u[32];
    preparar_r2_r4(3, 16, -4, 1, id0, 16, (const uint8_t *)"clave", 5, fkey, o, u);
    char o_hex[65], u_hex[65], id_hex[33];
    a_hex(o, 32, o_hex); a_hex(u, 32, u_hex); a_hex(id0, 16, id_hex);
    Buf b4 = {0}, pdf = {0};
    b_printf(&b4, "<< /Filter /Standard /V 2 /R 3 /Length 128 /P -4 /O <%s> /U <%s> >>", o_hex, u_hex);
    const char *o1 = "<< /Type /Catalog /Pages 2 0 R >>";
    const char *o2 = "<< /Type /Pages /Kids [3 0 R] /Count 1 >>";
    const char *o3 = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>";
    ObjDef objs[5] = {
        {0}, {(const uint8_t *)o1, strlen(o1)}, {(const uint8_t *)o2, strlen(o2)},
        {(const uint8_t *)o3, strlen(o3)}, {b4.p, b4.n},
    };
    char trailer[128];
    snprintf(trailer, sizeof trailer, "/Encrypt 4 0 R /ID [<%s> <%s>]", id_hex, id_hex);
    armar_pdf(&pdf, objs, 4, 1, trailer);
    char ruta[128];
    COMPROBAR(escribir_tmp(&pdf, ruta), "rechazo_pw: escribir_tmp");
    PdfDoc *doc = NULL;
    AEstado st = pdf_abrir(ruta, &doc);
    unlink(ruta);
    COMPROBAR(st == A_ERR_FORMATO && doc == NULL, "rechazo_pw: st=%d", st);
    free(b4.p); free(pdf.p);

    // 2. /Filter no estándar -> A_ERR_FORMATO
    pdf = (Buf){0};
    const char *o4 = "<< /Filter /Adobe.PubSec /V 4 /R 4 >>";
    objs[4] = (ObjDef){(const uint8_t *)o4, strlen(o4)};
    armar_pdf(&pdf, objs, 4, 1, trailer);
    COMPROBAR(escribir_tmp(&pdf, ruta), "rechazo_filtro: escribir_tmp");
    doc = NULL;
    st = pdf_abrir(ruta, &doc);
    unlink(ruta);
    COMPROBAR(st == A_ERR_FORMATO && doc == NULL, "rechazo_filtro: st=%d", st);
    free(pdf.p);
    // 3. V5/R6 con /StmF /Identity /StrF /Identity (p. ej. solo /EFF cifrado):
    // debe abrir el cuerpo sin contraseña y rechazar flujos /Crypt /Name /StdCF.
    uint8_t u_bad[48], o_bad[48], ue_bad[32], oe_bad[32];
    memset(u_bad, 0x11, sizeof u_bad);
    memset(o_bad, 0x22, sizeof o_bad);
    memset(ue_bad, 0x33, sizeof ue_bad);
    memset(oe_bad, 0x44, sizeof oe_bad);
    CifParams pid = {0};
    pid.v = 5; pid.r = 6; pid.length_bits = 256; pid.p = -4;
    pid.o = o_bad; pid.o_len = sizeof o_bad;
    pid.u = u_bad; pid.u_len = sizeof u_bad;
    pid.oe = oe_bad; pid.oe_len = sizeof oe_bad;
    pid.ue = ue_bad; pid.ue_len = sizeof ue_bad;
    pid.stmf = "Identity"; pid.strf = "Identity";
    pid.n_filtros = 1;
    strcpy(pid.filtros[0].nombre, "StdCF");
    pid.filtros[0].alg = CIF_AES256;
    pid.filtros[0].clave_len = 32;
    CifCtx ctx_id;
    COMPROBAR(cif_iniciar(&ctx_id, &pid, (const uint8_t *)"", 0) == 1 &&
                  ctx_id.stm_alg == CIF_NINGUNO && ctx_id.str_alg == CIF_NINGUNO &&
                  ctx_id.clave_len == 0,
              "identity_r6: debe abrir con cuerpo sin cifrar");
    uint8_t *dec_ef = NULL;
    size_t dec_ef_n = 0;
    static const uint8_t ct_ef[32] = {0};
    COMPROBAR(cif_descifrar(&ctx_id, CIF_AES256, 32, 8, 0, ct_ef, sizeof ct_ef, &dec_ef, &dec_ef_n) == 0,
              "identity_r6: adjunto /StdCF debe seguir rechazándose");
    free(dec_ef);

    // 4. V5/R6 con contraseña de propietario vacía (como pr6531_2.pdf).
    uint8_t u_own[48], o_own[48], ue_own[32], oe_own[32];
    de_hex("86270432ecb25433a37e461bfc3721bed1d73810583503f1be6afb42ad523da8"
           "6adfe4b76358edf0738fbc8e053fb121", u_own, 48);
    de_hex("384415c370731d581955244d1e475204d084d4b5be9a943e55f0a21d0a354d86"
           "002175233d6899ac4a244104ea74aaaa", o_own, 48);
    de_hex("556ca676e248a3198b38f63302d3ff73c316b0e5b60010714ba511ae91687686", ue_own, 32);
    de_hex("f7f37b88c6dd4b324fab3d67ba09f6293b2cd9d2b6433a06a93bd81d9dd9e5ea", oe_own, 32);
    pid.u = u_own; pid.o = o_own; pid.ue = ue_own; pid.oe = oe_own;
    pid.stmf = "StdCF"; pid.strf = "StdCF";
    COMPROBAR(cif_iniciar(&ctx_id, &pid, (const uint8_t *)"", 0) == 1 &&
                  ctx_id.clave_len == 32 && ctx_id.stm_alg == CIF_AES256,
              "owner_r6: contraseña de propietario vacía debe abrir");
}

int main(void) {
    test_md5();
    test_sha();
    test_rc4();
    test_aes();
    test_hash_r6();
    probar_pdf_r2_r4(1, 2, 40,  0, 1, 0, "V1_R2_RC4_40");
    probar_pdf_r2_r4(2, 3, 128, 0, 1, 0, "V2_R3_RC4_128");
    probar_pdf_r2_r4(4, 4, 128, 0, 1, 0, "V4_R4_RC4_128");
    probar_pdf_r2_r4(4, 4, 128, 1, 1, 0, "V4_R4_AES128");
    probar_pdf_r2_r4(4, 4, 128, 1, 0, 1, "V4_R4_AES128_NoMeta_Indirect");
    probar_pdf_v5(5,
                  "ef797c8118f02dfb649607dd5d3f8c7623048c9c063d532cc95c5ed7a898a64f"
                  "31323334353637383837363534333231",
                  "af286ebbe77c44026234c63262cd9c3b44fadb674971d9b1b3cbe74f8548e508",
                  "V5_R5_AES256");
    probar_pdf_v5(6,
                  "eace262798d0f7325982b486540ff1c118871e1515e59ad3ae35f093a26a54a6"
                  "31323334353637383837363534333231",
                  "6d289568f5228e5e7abc32490bbdd8568a911feafa5c1e72e2379f41a835e933",
                  "V5_R6_AES256");
    test_crypt_y_objstm();
    test_rechazos();

    if (fallos == 0) {
        puts("test_cifrado: todo correcto");
        return 0;
    }
    fprintf(stderr, "test_cifrado: %d fallo(s)\n", fallos);
    return 1;
}
