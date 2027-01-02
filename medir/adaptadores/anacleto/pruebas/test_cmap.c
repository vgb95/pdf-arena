// Pruebas unitarias del parser de CMaps PDF.

#include "cmap.h"

#include <stdio.h>
#include <string.h>

static int fallos;

static void comprueba(int cond, const char *que) {
    if (!cond) {
        fprintf(stderr, "FALLO: %s\n", que);
        fallos++;
    }
}

static CMap *parse_str(const char *s) {
    return cmap_parse((const uint8_t *)s, strlen(s));
}

static void prueba_type0_cmap(void) {
    static const char *src =
        "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> def\n"
        "/CMapName /Arena-Caja def\n/CMapType 1 def\n"
        "2 begincodespacerange\n<00> <7F>\n<8000> <FFFF>\nendcodespacerange\n"
        "1 begincidrange\n<8123> <8123> 1\nendcidrange\n"
        "1 begincidchar\n<41> 42\nendcidchar\n"
        "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";
    CMap *cm = parse_str(src);
    comprueba(cm != NULL, "type0_cmap parse");
    if (!cm) return;
    comprueba(cmap_wmode(cm) == 0, "type0_cmap wmode 0");

    uint32_t cid = 999;
    size_t cons = 0;
    const uint8_t s1[] = {0x81, 0x23};
    comprueba(cmap_decodificar(cm, s1, sizeof s1, &cid, &cons) == 1, "<8123> mapea");
    comprueba(cid == 1 && cons == 2, "<8123> -> CID 1 (2 bytes)");

    const uint8_t s2[] = {0x41, 0x81, 0x23};
    comprueba(cmap_decodificar(cm, s2, sizeof s2, &cid, &cons) == 1, "<41> mapea");
    comprueba(cid == 42 && cons == 1, "<41> -> CID 42 (1 byte)");

    const uint8_t s3[] = {0x81, 0x24};
    comprueba(cmap_decodificar(cm, s3, sizeof s3, &cid, &cons) == 0, "<8124> no mapea");
    comprueba(cons == 2, "<8124> consume 2 bytes");

    const uint8_t s4[] = {0x81};
    comprueba(cmap_decodificar(cm, s4, sizeof s4, &cid, &cons) == 0, "<81> truncado");
    comprueba(cons == 1, "<81> truncado consume 1 byte");

    cmap_libre(cm);
}

static void prueba_espacios_mixtos_y_bytes(void) {
    // Rango byte a byte: <8140> <9FFC> no debe casar con <8120>.
    static const char *src =
        "begincmap\n"
        "3 begincodespacerange\n<00> <7F>\n<8140> <9FFC>\n<E00000> <E000FF>\n"
        "endcodespacerange\n"
        "1 begincidrange\n<E00010> <E00015> 100\nendcidrange\n"
        "1 begincodespacerange\n<F0000000> <F00000FF>\nendcodespacerange\n"
        "1 begincidchar\n<F000000A> 500\nendcidchar\n"
        "1 begincidrange\n<8140> <8145> 10\nendcidrange\n"
        "endcmap\n";
    CMap *cm = parse_str(src);
    comprueba(cm != NULL, "mixto 1/2/3/4 parse");
    if (!cm) return;

    uint32_t cid = 0;
    size_t cons = 0;
    const uint8_t bad[] = {0x81, 0x20};
    comprueba(cmap_decodificar(cm, bad, sizeof bad, &cid, &cons) == 0 && cons == 1,
              "byte 1 fuera de rango no casa");
    const uint8_t ok2[] = {0x81, 0x42};
    comprueba(cmap_decodificar(cm, ok2, sizeof ok2, &cid, &cons) == 1 && cid == 12 && cons == 2,
              "2 bytes <8142> -> CID 12");
    const uint8_t ok3[] = {0xE0, 0x00, 0x13};
    comprueba(cmap_decodificar(cm, ok3, sizeof ok3, &cid, &cons) == 1 && cid == 103 && cons == 3,
              "3 bytes <E00013> -> CID 103");
    const uint8_t ok4[] = {0xF0, 0x00, 0x00, 0x0A};
    comprueba(cmap_decodificar(cm, ok4, sizeof ok4, &cid, &cons) == 1 && cid == 500 && cons == 4,
              "4 bytes <F000000A> -> CID 500");
    cmap_libre(cm);
}

static void prueba_identity_v(void) {
    CMap *cm = cmap_identidad(1);
    comprueba(cm != NULL && cmap_wmode(cm) == 1, "cmap_identidad(1)");
    uint32_t cid = 0;
    size_t cons = 0;
    const uint8_t s[] = {0x00, 0x01, 0x02};
    comprueba(cmap_decodificar(cm, s, sizeof s, &cid, &cons) == 1 && cid == 1 && cons == 2,
              "identity_v 2 bytes");
    comprueba(cmap_decodificar(cm, s + 2, 1, &cid, &cons) == 0 && cons == 1,
              "identity_v 1 byte sobrante");
    cmap_libre(cm);

    CMap *cm2 = parse_str("/Identity-V");
    comprueba(cm2 != NULL && cmap_wmode(cm2) == 1, "parse /Identity-V");
    cmap_libre(cm2);

    CMap *cm3 = parse_str("Identity-H");
    comprueba(cm3 != NULL && cmap_wmode(cm3) == 0, "parse Identity-H");
    cmap_libre(cm3);

    CMap *cm4 = parse_str("begincmap\n/WMode 1 def\nendcmap\n");
    comprueba(cm4 != NULL && cmap_wmode(cm4) == 1, "WMode 1 en flujo");
    cmap_libre(cm4);
}

static void prueba_tounicode_largo(void) {
    static const char *src =
        "/CIDInit /ProcSet findresource begin 12 dict begin begincmap "
        "/CMapName /X def /CMapType 2 def\n"
        "1 begincodespacerange <0000> <FFFF> endcodespacerange\n"
        "2 beginbfrange\n"
        "<FFFFFFFFFFFFFFFFFFFFFFFF> <FFFFFFFFFFFFFFFFFFFFFFFF> <0041>\n"
        "<0000> <FFFFFFFFFFFFFFFFFFFFFFFF> <0041>\n"
        "endbfrange\n"
        "1 beginbfchar <0042> <0043> endbfchar\n"
        "endcmap end end";
    CMap *cm = parse_str(src);
    comprueba(cm != NULL, "tounicode_largo no cuelga");
    if (!cm) return;
    uint32_t u[4] = {0};
    comprueba(cmap_unicode(cm, 0x0041, u, 4) == 0, "entradas largas descartadas");
    comprueba(cmap_unicode(cm, 0x0042, u, 4) == 1 && u[0] == 0x0043,
              "entrada válida tras largas funciona");
    cmap_libre(cm);
}

static void prueba_tounicode_rango(void) {
    static const char *src =
        "begincmap\n"
        "1 begincodespacerange <0000> <FFFF> endcodespacerange\n"
        "2 beginbfrange\n"
        "<00000000> <FFFFFFFF> <0041>\n"
        "<0000> <FFFFFFFF> <0041>\n"
        "endbfrange\n"
        "endcmap\n";
    CMap *cm = parse_str(src);
    comprueba(cm != NULL, "tounicode_rango instantáneo");
    if (!cm) return;
    uint32_t u[4] = {0};
    comprueba(cmap_unicode(cm, 0x00000000u, u, 4) == 1 && u[0] == 0x0041u, "rango inicio");
    comprueba(cmap_unicode(cm, 0x00000001u, u, 4) == 1 && u[0] == 0x0042u, "rango +1");
    comprueba(cmap_unicode(cm, 0x00FFFFFFu, u, 4) == 0, "rango fuera de Unicode");
    comprueba(cmap_unicode(cm, 0xFFFFFFFFu, u, 4) == 0, "rango extremo seguro");
    cmap_libre(cm);
}

static void prueba_bf_array_y_subrogados(void) {
    static const char *src =
        "begincmap\n"
        "% comentario con <0000> y beginbfrange\n"
        "1 begincodespacerange <0000> <FFFF> endcodespacerange\n"
        "2 beginbfchar\n"
        "<0001> <00660069>\n"
        "<0002> <D835DC00>\n"
        "endbfchar\n"
        "2 beginbfrange\n"
        "<0010> <0012> [<0041> <0066006C> <D83DDE00>]\n"
        "<0020> <0021> <D835DC01>\n"
        "endbfrange\n"
        "endcmap\n";
    CMap *cm = parse_str(src);
    comprueba(cm != NULL, "bf array y subrogados parse");
    if (!cm) return;
    uint32_t u[4] = {0};
    comprueba(cmap_unicode(cm, 0x0001, u, 4) == 2 && u[0] == 'f' && u[1] == 'i', "ligadura fi");
    comprueba(cmap_unicode(cm, 0x0001, u, 1) == 1 && u[0] == 'f', "max_uni 1");
    comprueba(cmap_unicode(cm, 0x0002, u, 4) == 1 && u[0] == 0x1D400u, "subrogado U+1D400");
    comprueba(cmap_unicode(cm, 0x0010, u, 4) == 1 && u[0] == 'A', "array elem 0");
    comprueba(cmap_unicode(cm, 0x0011, u, 4) == 2 && u[0] == 'f' && u[1] == 'l', "array elem 1");
    comprueba(cmap_unicode(cm, 0x0012, u, 4) == 1 && u[0] == 0x1F600u, "array elem 2 subrogado");
    comprueba(cmap_unicode(cm, 0x0021, u, 4) == 1 && u[0] == 0x1D402u, "bfrange subrogado +1");
    cmap_libre(cm);
}

static void prueba_borde(void) {
    comprueba(cmap_parse(NULL, 0) == NULL, "NULL");
    comprueba(parse_str("basura sin cmap") == NULL, "basura");
    comprueba(cmap_wmode(NULL) == 0, "wmode NULL");
    uint32_t cid = 123, u[2];
    size_t cons = 99;
    comprueba(cmap_decodificar(NULL, (const uint8_t *)"A", 1, &cid, &cons) == 0 && cons == 0,
              "decodificar NULL");
    comprueba(cmap_unicode(NULL, 1, u, 2) == 0, "unicode NULL");
    CMap *cm = cmap_identidad(0);
    comprueba(cmap_decodificar(cm, (const uint8_t *)"", 0, &cid, &cons) == 0 && cons == 0,
              "decodificar n=0");
    cmap_libre(cm);
}

static void prueba_predef_cjk_y_1byte(void) {
    // 1. Flujo OneByteIdentityH (issue10519_reduced): 1-byte <00> <FF> -> CID = byte.
    static const char *src_1b =
        "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
        "/CMapName /OneByteIdentityH def\n/WMode 0 def\n"
        "1 begincodespacerange\n<00> <FF>\nendcodespacerange\n"
        "1 begincidrange\n<00> <FF> 0\nendcidrange\nendcmap\n";
    CMap *cm = parse_str(src_1b);
    comprueba(cm != NULL && cmap_wmode(cm) == 0, "OneByteIdentityH flujo parse");
    if (cm) {
        uint32_t cid = 999;
        size_t cons = 0;
        const uint8_t s[] = {0x01, 0x02, 0xFF};
        comprueba(cmap_decodificar(cm, s, sizeof s, &cid, &cons) == 1 && cid == 1 && cons == 1,
                  "OneByteIdentityH flujo <01>");
        comprueba(cmap_decodificar(cm, s + 2, 1, &cid, &cons) == 1 && cid == 255 && cons == 1,
                  "OneByteIdentityH flujo <FF>");
        cmap_libre(cm);
    }

    // 2. UniJIS-UTF16-V: 2 bytes BMP -> CID real de Adobe, y par subrogado.
    cm = parse_str("UniJIS-UTF16-V");
    comprueba(cm != NULL && cmap_wmode(cm) == 1, "UniJIS-UTF16-V wmode 1");
    if (cm) {
        uint32_t cid = 0;
        size_t cons = 0;
        const uint8_t bmp[] = {0x30, 0x42};
        const uint8_t sur_jp[] = {0xD8, 0x42, 0xDF, 0x9F};  // U+20B9F -> CID 13803
        const uint8_t sur_unmap[] = {0xD8, 0x3D, 0xDE, 0x00};  // U+1F600 sin CID
        comprueba(cmap_decodificar(cm, bmp, sizeof bmp, &cid, &cons) == 1 &&
                      cid == 843u && cons == 2,
                  "UniJIS-UTF16-V BMP あ -> CID 843");
        comprueba(cmap_decodificar(cm, sur_jp, sizeof sur_jp, &cid, &cons) == 1 &&
                      cid == 13803u && cons == 4,
                  "UniJIS-UTF16-V plano 2 U+20B9F -> CID 13803");
        comprueba(cmap_decodificar(cm, sur_unmap, sizeof sur_unmap, &cid, &cons) == 0 &&
                      cons == 4,
                  "UniJIS-UTF16-V emoji sin CID consume 4 bytes");
        cmap_libre(cm);
    }

    // 3. UniKS-UCS2-H / UniGB-UTF16-H / UniCNS-UTF16-H: CIDs reales de Adobe.
    cm = parse_str("/UniKS-UCS2-H");
    comprueba(cm != NULL && cmap_wmode(cm) == 0, "UniKS-UCS2-H parse");
    if (cm) {
        uint32_t cid = 0;
        size_t cons = 0;
        const uint8_t kr[] = {0xAC, 0x00};
        comprueba(cmap_decodificar(cm, kr, sizeof kr, &cid, &cons) == 1 &&
                      cid == 1086u && cons == 2,
                  "UniKS-UCS2-H Hangul 가 -> CID 1086");
        cmap_libre(cm);
    }
    cm = parse_str("/UniCNS-UTF16-H");
    comprueba(cm != NULL && cmap_wmode(cm) == 0, "UniCNS-UTF16-H parse");
    if (cm) {
        uint32_t cid = 0;
        size_t cons = 0;
        const uint8_t sur_cns[] = {0xD8, 0x42, 0xDF, 0x9F};  // U+20B9F -> CID 19057
        comprueba(cmap_decodificar(cm, sur_cns, sizeof sur_cns, &cid, &cons) == 1 &&
                      cid == 19057u && cons == 4,
                  "UniCNS-UTF16-H plano 2 U+20B9F -> CID 19057");
        cmap_libre(cm);
    }
    cm = parse_str("/UniGB-UTF16-H");
    comprueba(cm != NULL && cmap_wmode(cm) == 0, "UniGB-UTF16-H parse");
    if (cm) {
        uint32_t cid = 0;
        size_t cons = 0;
        const uint8_t zhong[] = {0x4E, 0x2D};  // 中 -> CID 4559
        comprueba(cmap_decodificar(cm, zhong, sizeof zhong, &cid, &cons) == 1 &&
                      cid == 4559u && cons == 2,
                  "UniGB-UTF16-H 中 -> CID 4559");
        cmap_libre(cm);
    }

    // 4. EUC-H: mezcla 1 byte ASCII y 2 bytes EUC-JP con CIDs reales.
    cm = parse_str("EUC-H");
    comprueba(cm != NULL && cmap_wmode(cm) == 0, "EUC-H parse");
    if (cm) {
        uint32_t cid = 0;
        size_t cons = 0;
        const uint8_t mix[] = {'A', 0xA4, 0xA2, 0x8E, 0xB1};
        comprueba(cmap_decodificar(cm, mix, sizeof mix, &cid, &cons) == 1 &&
                      cid == 264u && cons == 1,
                  "EUC-H ASCII 'A' -> CID 264");
        comprueba(cmap_decodificar(cm, mix + 1, sizeof mix - 1, &cid, &cons) == 1 &&
                      cid == 843u && cons == 2,
                  "EUC-H あ 2 bytes -> CID 843");
        comprueba(cmap_decodificar(cm, mix + 3, sizeof mix - 3, &cid, &cons) == 1 &&
                      cid == 343u && cons == 2,
                  "EUC-H ｱ 0x8E 2 bytes -> CID 343");
        cmap_libre(cm);
    }

    // 5. 90ms-RKSJ-H (Shift-JIS): CIDs reales.
    cm = parse_str("90ms-RKSJ-H");
    comprueba(cm != NULL && cmap_wmode(cm) == 0, "90ms-RKSJ-H parse");
    if (cm) {
        uint32_t cid = 0;
        size_t cons = 0;
        const uint8_t sj[] = {'Z', 0xB1, 0x82, 0xA0, 0x93, 0xFA};
        comprueba(cmap_decodificar(cm, sj, sizeof sj, &cid, &cons) == 1 &&
                      cid == 289u && cons == 1,
                  "90ms-RKSJ-H 'Z' -> CID 289");
        comprueba(cmap_decodificar(cm, sj + 1, sizeof sj - 1, &cid, &cons) == 1 &&
                      cid == 343u && cons == 1,
                  "90ms-RKSJ-H ｱ -> CID 343");
        comprueba(cmap_decodificar(cm, sj + 2, sizeof sj - 2, &cid, &cons) == 1 &&
                      cid == 843u && cons == 2,
                  "90ms-RKSJ-H あ -> CID 843");
        comprueba(cmap_decodificar(cm, sj + 4, sizeof sj - 4, &cid, &cons) == 1 &&
                      cid == 3284u && cons == 2,
                  "90ms-RKSJ-H 日 -> CID 3284");
        cmap_libre(cm);
    }

    // 6. Tablas exactas GBK-EUC-H, ETen-B5-H, KSC-EUC-H, CNS-EUC-H (4 bytes), H y GBK2K-H.
    {
        uint32_t cid = 0;
        size_t cons = 0;
        const uint8_t gbk[] = {0xD6, 0xD0};
        const uint8_t b5[] = {0xA4, 0xA4};
        const uint8_t ksc[] = {0xB0, 0xA1};
        const uint8_t cns4[] = {0x8E, 0xA2, 0xA1, 0xA1};
        const uint8_t jish[] = {0x24, 0x22};

        cm = parse_str("GBK-EUC-H");
        comprueba(cm != NULL && cmap_decodificar(cm, gbk, 2, &cid, &cons) == 1 &&
                      cid == 4559u && cons == 2,
                  "GBK-EUC-H D6D0 -> CID 4559");
        cmap_libre(cm);

        cm = parse_str("GBK2K-H");
        comprueba(cm != NULL && cmap_decodificar(cm, gbk, 2, &cid, &cons) == 1 &&
                      cid == 4559u && cons == 2,
                  "GBK2K-H D6D0 -> CID 4559");
        cmap_libre(cm);

        cm = parse_str("ETen-B5-H");
        comprueba(cm != NULL && cmap_decodificar(cm, b5, 2, &cid, &cons) == 1 &&
                      cid == 661u && cons == 2,
                  "ETen-B5-H A4A4 -> CID 661");
        cmap_libre(cm);

        cm = parse_str("KSC-EUC-H");
        comprueba(cm != NULL && cmap_decodificar(cm, ksc, 2, &cid, &cons) == 1 &&
                      cid == 1086u && cons == 2,
                  "KSC-EUC-H B0A1 -> CID 1086");
        cmap_libre(cm);

        cm = parse_str("CNS-EUC-H");
        comprueba(cm != NULL && cmap_decodificar(cm, cns4, 4, &cid, &cons) == 1 &&
                      cid == 5996u && cons == 4,
                  "CNS-EUC-H 4 bytes 8EA2A1A1 -> CID 5996");
        cmap_libre(cm);

        cm = parse_str("H");
        comprueba(cm != NULL && cmap_wmode(cm) == 0 &&
                      cmap_decodificar(cm, jish, 2, &cid, &cons) == 1 &&
                      cid == 843u && cons == 2,
                  "H 2422 -> CID 843");
        cmap_libre(cm);
    }

    // 7. Todos los nombres Adobe requeridos se reconocen con su WMode correcto.
    const char *nombres_h[] = {
        "GB-EUC-H", "GBpc-EUC-H", "GBK-EUC-H", "GBKp-EUC-H", "GBK2K-H",
        "UniGB-UCS2-H", "UniGB-UTF16-H", "Adobe-GB1-UCS2",
        "B5pc-H", "HKscs-B5-H", "ETen-B5-H", "ETenms-B5-H", "CNS-EUC-H",
        "UniCNS-UCS2-H", "UniCNS-UTF16-H", "Adobe-CNS1-UCS2",
        "83pv-RKSJ-H", "90ms-RKSJ-H", "90msp-RKSJ-H", "90pv-RKSJ-H",
        "Add-RKSJ-H", "EUC-H", "Ext-RKSJ-H", "78-EUC-H", "78-H",
        "78ms-RKSJ-H", "78-RKSJ-H", "H", "UniJIS-UCS2-H", "UniJIS-UCS2-HW-H",
        "UniJIS-UTF16-H", "UniJIS2004-UTF16-H", "Adobe-Japan1-UCS2",
        "KSC-EUC-H", "KSCms-UHC-H", "KSCms-UHC-HW-H", "KSCpc-EUC-H",
        "UniKS-UCS2-H", "UniKS-UTF16-H", "Adobe-Korea1-UCS2",
    };
    for (size_t i = 0; i < sizeof nombres_h / sizeof nombres_h[0]; i++) {
        cm = parse_str(nombres_h[i]);
        comprueba(cm != NULL && cmap_wmode(cm) == 0, "predef CJK H reconocido");
        cmap_libre(cm);
    }
    const char *nombres_v[] = {
        "GB-EUC-V", "GBpc-EUC-V", "GBK-EUC-V", "GBKp-EUC-V", "GBK2K-V",
        "UniGB-UCS2-V", "UniGB-UTF16-V", "B5pc-V", "HKscs-B5-V", "ETen-B5-V",
        "ETenms-B5-V", "CNS-EUC-V", "UniCNS-UCS2-V", "UniCNS-UTF16-V",
        "90ms-RKSJ-V", "90msp-RKSJ-V", "Add-RKSJ-V", "EUC-V", "Ext-RKSJ-V",
        "78-EUC-V", "78-V", "78ms-RKSJ-V", "78-RKSJ-V", "V", "UniJIS-UCS2-V",
        "UniJIS-UCS2-HW-V", "UniJIS-UTF16-V", "UniJIS2004-UTF16-V",
        "KSC-EUC-V", "KSCms-UHC-V", "KSCms-UHC-HW-V", "UniKS-UCS2-V",
        "UniKS-UTF16-V",
    };
    for (size_t i = 0; i < sizeof nombres_v / sizeof nombres_v[0]; i++) {
        cm = parse_str(nombres_v[i]);
        comprueba(cm != NULL && cmap_wmode(cm) == 1, "predef CJK V reconocido");
        cmap_libre(cm);
    }

    cm = parse_str("begincmap\n/OneByteIdentityH usecmap\nendcmap\n");
    comprueba(cm != NULL, "usecmap OneByteIdentityH");
    if (cm) {
        uint32_t cid = 0;
        size_t cons = 0;
        const uint8_t b[] = {0x42};
        comprueba(cmap_decodificar(cm, b, 1, &cid, &cons) == 1 && cid == 0x42u && cons == 1,
                  "usecmap OneByteIdentityH decodifica");
        cmap_libre(cm);
    }
}

static void prueba_usecmap_herencia_y_notdef(void) {
    // Cadena de 3 niveles (/UseCMap): abuelo -> padre -> hijo (solo abuelo trae codespace).
    static const char *s_abuelo =
        "begincmap\n"
        "1 begincodespacerange <0000> <FFFF> endcodespacerange\n"
        "1 begincidchar <3000> 10 endcidchar\n"
        "1 begincidchar <4000> 20 endcidchar\n"
        "endcmap\n";
    static const char *s_padre =
        "begincmap\n"
        "1 begincidchar <4000> 22 endcidchar\n"
        "1 begincidchar <5000> 30 endcidchar\n"
        "endcmap\n";
    static const char *s_hijo =
        "begincmap\n"
        "/WMode 0 def\n"
        "1 begincidchar <6000> 40 endcidchar\n"
        "1 beginnotdefrange <8000> <8FFF> 77 endnotdefrange\n"
        "endcmap\n";
    CMap *abuelo = parse_str(s_abuelo);
    CMap *padre = parse_str(s_padre);
    CMap *hijo = parse_str(s_hijo);
    comprueba(abuelo && padre && hijo, "herencia parse 3 niveles");
    if (abuelo && padre && hijo) {
        cmap_establecer_padre(padre, abuelo);
        cmap_establecer_padre(hijo, padre);
        // Intento de ciclo debe ignorarse.
        cmap_establecer_padre(abuelo, hijo);

        uint32_t cid = 0;
        size_t cons = 0;
        const uint8_t c3[] = {0x30, 0x00};
        const uint8_t c4[] = {0x40, 0x00};
        const uint8_t c5[] = {0x50, 0x00};
        const uint8_t c6[] = {0x60, 0x00};
        const uint8_t nd1[] = {0x80, 0x00};
        const uint8_t nd2[] = {0x85, 0x42};
        comprueba(cmap_decodificar(hijo, c3, 2, &cid, &cons) == 1 && cid == 10u && cons == 2,
                  "herencia abuelo <3000>");
        comprueba(cmap_decodificar(hijo, c4, 2, &cid, &cons) == 1 && cid == 22u && cons == 2,
                  "herencia padre pisa abuelo <4000>");
        comprueba(cmap_decodificar(hijo, c5, 2, &cid, &cons) == 1 && cid == 30u && cons == 2,
                  "herencia padre <5000>");
        comprueba(cmap_decodificar(hijo, c6, 2, &cid, &cons) == 1 && cid == 40u && cons == 2,
                  "herencia hijo <6000>");
        // notdefrange devuelve CID constante (77), sin sumar offset.
        comprueba(cmap_decodificar(hijo, nd1, 2, &cid, &cons) == 1 && cid == 77u && cons == 2,
                  "notdefrange inicio -> CID 77");
        comprueba(cmap_decodificar(hijo, nd2, 2, &cid, &cons) == 1 && cid == 77u && cons == 2,
                  "notdefrange interior -> CID constante 77");
    }
    cmap_libre(hijo);
    cmap_libre(padre);
    cmap_libre(abuelo);

    // /WMode 0 explícito en hijo no debe ser pisado por usecmap de un CMap -V.
    CMap *w0 = parse_str("begincmap\n/WMode 0 def\n/90ms-RKSJ-V usecmap\nendcmap\n");
    comprueba(w0 != NULL && cmap_wmode(w0) == 0, "WMode 0 explícito sobrevive a usecmap -V");
    cmap_libre(w0);

    // /WMode ausente hereda el WMode del usecmap -V.
    CMap *w1 = parse_str("begincmap\n/90ms-RKSJ-V usecmap\nendcmap\n");
    comprueba(w1 != NULL && cmap_wmode(w1) == 1, "WMode ausente hereda 1 de usecmap -V");
    cmap_libre(w1);

    // UTF-8 mixto 1..4 bytes (códigos Unicode de los planos altos).
    static const char *s_utf8 =
        "begincmap\n"
        "4 begincodespacerange\n"
        "<00> <7F>\n<C280> <DFBF>\n<E08080> <EFBFBF>\n<F0808080> <F4BFBFBF>\n"
        "endcodespacerange\n"
        "7 begincidchar\n"
        "<20> 10\n<41> 1\n<C3A1> 2\n<D090> 11\n<E4B8AD> 12\n<F09F9880> 3\n<F09EA480> 13\n"
        "endcidchar\n"
        "endcmap\n";
    CMap *u8 = parse_str(s_utf8);
    comprueba(u8 != NULL, "UTF-8 parse");
    if (u8) {
        uint32_t cid = 0;
        size_t cons = 0;
        const uint8_t sp[] = {0x20, 0x41};
        const uint8_t b1[] = {0x41};
        const uint8_t b2[] = {0xC3, 0xA1};
        const uint8_t b2_cyr[] = {0xD0, 0x90};
        const uint8_t b3_cjk[] = {0xE4, 0xB8, 0xAD};
        const uint8_t b3_unmap[] = {0xE4, 0xB8, 0xAE};
        const uint8_t b4[] = {0xF0, 0x9F, 0x98, 0x80};
        const uint8_t b4_adlam[] = {0xF0, 0x9E, 0xA4, 0x80};
        comprueba(cmap_decodificar(u8, sp, sizeof sp, &cid, &cons) == 1 && cid == 10u && cons == 1,
                  "UTF-8 1 byte 0x20");
        comprueba(cmap_decodificar(u8, b1, 1, &cid, &cons) == 1 && cid == 1u && cons == 1,
                  "UTF-8 1 byte 0x41");
        comprueba(cmap_decodificar(u8, b2, 2, &cid, &cons) == 1 && cid == 2u && cons == 2,
                  "UTF-8 2 bytes Latin");
        comprueba(cmap_decodificar(u8, b2_cyr, 2, &cid, &cons) == 1 && cid == 11u && cons == 2,
                  "UTF-8 2 bytes Cyrillic");
        comprueba(cmap_decodificar(u8, b3_cjk, 3, &cid, &cons) == 1 && cid == 12u && cons == 3,
                  "UTF-8 3 bytes CJK");
        comprueba(cmap_decodificar(u8, b3_unmap, 3, &cid, &cons) == 0 && cons == 3,
                  "UTF-8 3 bytes sin mapeo consume 3");
        comprueba(cmap_decodificar(u8, b4, 4, &cid, &cons) == 1 && cid == 3u && cons == 4,
                  "UTF-8 4 bytes emoji");
        comprueba(cmap_decodificar(u8, b4_adlam, 4, &cid, &cons) == 1 && cid == 13u && cons == 4,
                  "UTF-8 4 bytes Adlam");
        cmap_libre(u8);
    }
}

static void prueba_cid_a_unicode(void) {
    // Japan1 (UniJIS-UTF16-H): BMP y planos suplementarios desde cmap_datos.c.
    comprueba(cmap_cid_a_unicode("Japan1", 1u) == 0x20u, "Japan1 CID 1 -> U+0020");
    comprueba(cmap_cid_a_unicode("Japan1", 34u) == 0x41u, "Japan1 CID 34 -> U+0041");
    comprueba(cmap_cid_a_unicode("Japan1", 10004u) == 0x1F110u, "Japan1 CID 10004 -> U+1F110");
    comprueba(cmap_cid_a_unicode("Japan1", 17671u) == 0x22B4Fu, "Japan1 CID 17671 -> U+22B4F");

    // GB1 (UniGB-UTF16-H): BMP y planos suplementarios desde cmap_datos.c.
    comprueba(cmap_cid_a_unicode("GB1", 1u) == 0x20u, "GB1 CID 1 -> U+0020");
    comprueba(cmap_cid_a_unicode("GB1", 34u) == 0x41u, "GB1 CID 34 -> U+0041");
    comprueba(cmap_cid_a_unicode("GB1", 30382u) == 0x23C97u, "GB1 CID 30382 -> U+23C97");
    comprueba(cmap_cid_a_unicode("GB1", 30561u) == 0x2CDADu, "GB1 CID 30561 -> U+2CDAD");

    // CNS1 (UniCNS-UTF16-H): prefiere entradas BMP sobre planos suplementarios.
    comprueba(cmap_cid_a_unicode("CNS1", 1u) == 0x20u, "CNS1 CID 1 -> U+0020");
    comprueba(cmap_cid_a_unicode("CNS1", 34u) == 0x41u, "CNS1 CID 34 -> U+0041");
    comprueba(cmap_cid_a_unicode("CNS1", 17884u) == 0xF4DDu, "CNS1 CID 17884 -> U+F4DD");
    comprueba(cmap_cid_a_unicode("CNS1", 18594u) == 0xEC54u, "CNS1 CID 18594 -> U+EC54");

    // Korea1 (UniKS-UTF16-H): solo BMP en Adobe UniKS-UTF16-H.
    comprueba(cmap_cid_a_unicode("Korea1", 1u) == 0x20u, "Korea1 CID 1 -> U+0020");
    comprueba(cmap_cid_a_unicode("Korea1", 34u) == 0x41u, "Korea1 CID 34 -> U+0041");
    comprueba(cmap_cid_a_unicode("Korea1", 1026u) == 0x0401u, "Korea1 CID 1026 -> U+0401");
    comprueba(cmap_cid_a_unicode("Korea1", 264u) == 0xFF01u, "Korea1 CID 264 -> U+FF01");

    // Casos borde / desconocidos.
    comprueba(cmap_cid_a_unicode("Identity", 1u) == 0u, "Identity -> 0");
    comprueba(cmap_cid_a_unicode(NULL, 1u) == 0u, "NULL ordering -> 0");
    comprueba(cmap_cid_a_unicode("Unknown1", 1u) == 0u, "Unknown1 -> 0");
    comprueba(cmap_cid_a_unicode("Japan1", 0u) == 0u, "CID 0 -> 0");
    comprueba(cmap_cid_a_unicode("Japan1", 999999u) == 0u, "CID fuera de rango -> 0");
}

static void prueba_veinte_padres(void) {
    CMap *nodos[21] = {0};
    nodos[0] = parse_str(
        "begincmap\n"
        "1 begincodespacerange <0000> <FFFF> endcodespacerange\n"
        "1 begincidchar <1234> 777 endcidchar\n"
        "endcmap\n");
    comprueba(nodos[0] != NULL, "veinte_padres raiz parse");
    int ok = nodos[0] != NULL;
    for (int i = 1; i <= 20; i++) {
        nodos[i] = parse_str("begincmap\nendcmap\n");
        if (!nodos[i]) {
            ok = 0;
            break;
        }
        cmap_establecer_padre(nodos[i], nodos[i - 1]);
    }
    comprueba(ok, "veinte_padres cadena de 20 padres construida");
    if (ok) {
        uint32_t cid = 0;
        size_t cons = 0;
        const uint8_t cod[] = {0x12, 0x34};
        comprueba(cmap_decodificar(nodos[20], cod, sizeof cod, &cid, &cons) == 1 &&
                      cid == 777u && cons == 2,
                  "veinte_padres resuelve en el ancestro 20");
    }
    for (int i = 20; i >= 0; i--) cmap_libre(nodos[i]);
}

int main(void) {
    prueba_type0_cmap();
    prueba_espacios_mixtos_y_bytes();
    prueba_identity_v();
    prueba_tounicode_largo();
    prueba_tounicode_rango();
    prueba_bf_array_y_subrogados();
    prueba_borde();
    prueba_predef_cjk_y_1byte();
    prueba_usecmap_herencia_y_notdef();
    prueba_cid_a_unicode();
    prueba_veinte_padres();
    if (fallos) {
        fprintf(stderr, "%d fallo(s)\n", fallos);
        return 1;
    }
    printf("todo bien\n");
    return 0;
}
