// cifrado.h: descifrado estándar de PDF (ISO 32000-1 §7.6 / ISO 32000-2 §7.6).
//
// Implementación propia y portable en C11, sin dependencias externas (sin
// OpenSSL ni CommonCrypto). Soporta /V 1 /R 2 (RC4-40), /V 2 /R 3 (RC4 40-128),
// /V 4 /R 4 (/CF con /V2, /AESV2 o /Identity) y /V 5 /R 5|6 (/AESV3 AES-256).
#ifndef ANACLETO_CIFRADO_H
#define ANACLETO_CIFRADO_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    CIF_NINGUNO = 0,
    CIF_RC4 = 1,
    CIF_AES128 = 2,
    CIF_AES256 = 3,
} CifAlg;

#define CIF_FILTROS_MAX 8
#define CIF_NOMBRE_MAX 32

typedef struct {
    char nombre[CIF_NOMBRE_MAX];
    CifAlg alg;
    size_t clave_len;  // bytes: 5..16 (RC4), 16 (AES-128), 32 (AES-256)
} CifFiltro;

typedef struct {
    int v;
    int r;
    int cifrar_metadata;
    uint8_t clave[32];
    size_t clave_len;  // bytes
    CifAlg stm_alg;
    size_t stm_clave_len;
    CifAlg str_alg;
    size_t str_clave_len;
    CifFiltro filtros[CIF_FILTROS_MAX];
    int n_filtros;
} CifCtx;

typedef struct {
    int v;                // /V (1, 2, 4 o 5)
    int r;                // /R (2, 3, 4, 5 o 6)
    int length_bits;      // /Length en bits (0 => defecto según V)
    int32_t p;            // /P (permisos con signo de 32 bits)
    int cifrar_metadata;  // /EncryptMetadata (defecto 1)
    const uint8_t *o;
    size_t o_len;
    const uint8_t *u;
    size_t u_len;
    const uint8_t *oe;
    size_t oe_len;
    const uint8_t *ue;
    size_t ue_len;
    const uint8_t *id0;
    size_t id0_len;
    const char *stmf;  // /StmF (NULL => defecto según V)
    const char *strf;  // /StrF (NULL => defecto según V)
    CifFiltro filtros[CIF_FILTROS_MAX];
    int n_filtros;
} CifParams;

// Inicializa `ctx` probando `clave_usr` (normalmente ""). Devuelve 1 si la
// contraseña abre el documento y los algoritmos están soportados; 0 si no.
int cif_iniciar(CifCtx *ctx, const CifParams *params, const uint8_t *clave_usr, size_t clave_usr_len);

// Resuelve el filtro criptográfico `nombre` ("Identity" -> CIF_NINGUNO).
// Devuelve 1 si existe (o es "Identity"); 0 si es desconocido.
int cif_buscar_filtro(const CifCtx *ctx, const char *nombre, CifAlg *alg, size_t *clave_len);

// Descifra `datos` (`n` bytes) del objeto `(obj_num, obj_gen)` con (alg, clave_len).
// Reserva *out con malloc() (el llamante libera con free()). Devuelve 1 en éxito.
int cif_descifrar(const CifCtx *ctx, CifAlg alg, size_t clave_len,
                  uint32_t obj_num, uint16_t obj_gen,
                  const uint8_t *datos, size_t n,
                  uint8_t **out, size_t *out_n);

// Primitivas criptográficas (expuestas para pruebas unitarias).
void cif_md5(const uint8_t *datos, size_t n, uint8_t out[16]);
void cif_sha256(const uint8_t *datos, size_t n, uint8_t out[32]);
void cif_sha384(const uint8_t *datos, size_t n, uint8_t out[48]);
void cif_sha512(const uint8_t *datos, size_t n, uint8_t out[64]);
void cif_rc4(const uint8_t *clave, size_t clave_len, const uint8_t *in, uint8_t *out, size_t n);
void cif_aes128_cbc_cifrar(const uint8_t clave[16], const uint8_t iv[16],
                           const uint8_t *in, uint8_t *out, size_t n);
int cif_aes_cbc_descifrar(const uint8_t *clave, size_t clave_len, const uint8_t iv[16],
                          const uint8_t *in, size_t n, int quitar_pad,
                          uint8_t *out, size_t *out_n);
void cif_hash_r6(const uint8_t *pw, size_t pw_len, const uint8_t salt[8],
                 const uint8_t *ukey, size_t ukey_len, uint8_t out[32]);

#endif  // ANACLETO_CIFRADO_H
