// Pruebas del adaptador de Anacleto (anacleto.c), sin frameworks: main
// devuelve 0 si todo pasa y distinto de 0 si algo falla.
//
// El adaptador se incluye como fuente (su main se renombra a adaptador_main) y
// cada ejecución se lanza en un proceso hijo que reexecuta este mismo binario
// con --adaptador. Así la prueba no necesita compilar ni localizar otro
// ejecutable y comprueba el adaptador de verdad: las líneas JSON de la salida
// estándar, el PPM y su tamaño, una página inexistente y SIGTERM.
//
// El PDF mínimo se escribe a mano en un fichero temporal: xref clásica, dos
// páginas con cajas distintas, /Rotate 90 y /UserUnit 2 en la segunda.

// En macOS, _POSIX_C_SOURCE deja sin declarar las extensiones BSD como
// mkdtemp(); _DARWIN_C_SOURCE expone todo lo de Darwin (POSIX incluido). En el
// resto de sistemas basta con POSIX 2008, que es donde vive mkdtemp().
#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

// Se incluye el adaptador entero para poder lanzarlo como un proceso hijo.
#define main adaptador_main
#include "../anacleto.c"
#undef main

// ------------------------------------------------------------------ utilidades

static int fallos;

static void comprobar(int condicion, const char *formato, ...) {
    if (condicion) return;
    fallos++;
    va_list ap;
    va_start(ap, formato);
    fputs("FALLO: ", stderr);
    vfprintf(stderr, formato, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static double diferencia(double a, double b) { return a > b ? a - b : b - a; }

// Cadena que crece; para construir el PDF y las rutas en memoria.
typedef struct {
    char *datos;
    size_t n, cap;
} Buf;

static void buf_printf(Buf *b, const char *formato, ...) {
    va_list ap, copia;
    va_start(ap, formato);
    va_copy(copia, ap);
    int n = vsnprintf(NULL, 0, formato, copia);
    va_end(copia);
    if (n < 0) {
        va_end(ap);
        return;
    }
    size_t necesario = b->n + (size_t)n + 1;
    if (necesario > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < necesario) cap *= 2;
        char *nuevos = realloc(b->datos, cap);
        if (!nuevos) {
            fprintf(stderr, "prueba: sin memoria\n");
            exit(2);
        }
        b->datos = nuevos;
        b->cap = cap;
    }
    vsnprintf(b->datos + b->n, b->cap - b->n, formato, ap);
    va_end(ap);
    b->n += (size_t)n;
}

// ------------------------------------------------------------------ PDF mínimo

// PDF de dos páginas con xref clásica, escrito a mano:
//   página 1: MediaBox 200×100.
//   página 2: MediaBox 100×400, /Rotate 90 y /UserUnit 2 -> 800×200 en pantalla.
static int escribir_pdf_minimo(const char *ruta) {
    Buf b = {0};
    long desplazamiento[5] = {0};  // por número de objeto; el 0 no se usa
    buf_printf(&b, "%%PDF-1.4\n%%\xE2\xE3\xCF\xD3\n");
    desplazamiento[1] = (long)b.n;
    buf_printf(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    desplazamiento[2] = (long)b.n;
    buf_printf(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>\nendobj\n");
    desplazamiento[3] = (long)b.n;
    buf_printf(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 100] >>\nendobj\n");
    desplazamiento[4] = (long)b.n;
    buf_printf(&b, "4 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 400]"
                  " /Rotate 90 /UserUnit 2 >>\nendobj\n");
    long xref = (long)b.n;
    buf_printf(&b, "xref\n0 5\n0000000000 65535 f \n");
    for (int i = 1; i <= 4; i++) buf_printf(&b, "%010ld 00000 n \n", desplazamiento[i]);
    buf_printf(&b, "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n%ld\n%%%%EOF\n", xref);

    FILE *f = fopen(ruta, "wb");
    if (!f) {
        free(b.datos);
        return 0;
    }
    int bien = fwrite(b.datos, 1, b.n, f) == b.n;
    if (fclose(f) != 0) bien = 0;
    free(b.datos);
    return bien;
}

// ------------------------------------------------------------------ PPM

static int es_blanco(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

// Siguiente token de la cabecera, saltando blancos y comentarios (# hasta fin de
// línea). Devuelve 0 si no queda ninguno.
static int siguiente_token(const unsigned char *datos, long tam, long *pos,
                           char *token, size_t cap) {
    while (*pos < tam) {
        unsigned char c = datos[*pos];
        if (c == '#') {
            while (*pos < tam && datos[*pos] != '\n') (*pos)++;
        } else if (es_blanco(c)) {
            (*pos)++;
        } else {
            break;
        }
    }
    size_t n = 0;
    while (*pos < tam && !es_blanco(datos[*pos]) && datos[*pos] != '#') {
        if (n + 1 < cap) token[n++] = (char)datos[*pos];
        (*pos)++;
    }
    token[n] = 0;
    return n > 0;
}

// Lee un PPM P6 y comprueba que los datos ocupan justo ancho*alto*3. No mira los
// píxeles: cuando el dispositivo de dibujo esté conectado dejarán de ser blancos.
static int leer_ppm(const char *ruta, int *ancho, int *alto) {
    FILE *f = fopen(ruta, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long tam = ftell(f);
    if (tam < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return 0; }
    unsigned char *datos = malloc((size_t)tam);
    if (!datos) { fclose(f); return 0; }
    int bien = fread(datos, 1, (size_t)tam, f) == (size_t)tam;
    fclose(f);
    if (!bien) {
        free(datos);
        return 0;
    }
    long pos = 0;
    char token[64];
    int valores[3] = {0, 0, 0};
    bien = siguiente_token(datos, tam, &pos, token, sizeof token) && strcmp(token, "P6") == 0;
    for (int i = 0; bien && i < 3; i++) {
        bien = siguiente_token(datos, tam, &pos, token, sizeof token);
        if (!bien) break;
        char *fin = NULL;
        long v = strtol(token, &fin, 10);
        bien = fin && *fin == 0 && v >= 0 && v <= 1000000;
        if (bien) valores[i] = (int)v;
    }
    if (bien && valores[2] == 255) {
        long inicio = pos + 1;  // el blanco que cierra el token de maxval
        bien = (inicio + (long)valores[0] * valores[1] * 3) == tam;
    } else {
        bien = 0;
    }
    free(datos);
    if (!bien) return 0;
    *ancho = valores[0];
    *alto = valores[1];
    return 1;
}

// ------------------------------------------------------------------ JSON

static int entero_tras(const char *texto, const char *clave, int *valor) {
    const char *p = strstr(texto, clave);
    if (!p) return 0;
    return sscanf(p + strlen(clave), "%d", valor) == 1;
}

static int par_tras(const char *texto, const char *clave, int *a, int *b) {
    const char *p = strstr(texto, clave);
    if (!p) return 0;
    return sscanf(p + strlen(clave), "%d,%d", a, b) == 2;
}

static int par_doble_tras(const char *texto, const char *clave, double *a, double *b) {
    const char *p = strstr(texto, clave);
    if (!p) return 0;
    return sscanf(p + strlen(clave), "%lf,%lf", a, b) == 2;
}

// Principio del evento de la página n, o NULL si no se emitió.
static const char *evento_de_pagina(const char *salida, int n) {
    char aguja[64];
    snprintf(aguja, sizeof aguja, "\"paso\":\"pagina\",\"n\":%d,", n);
    return strstr(salida, aguja);
}

// ------------------------------------------------------------------ proceso hijo

static int codigo_estado(int estado) {
    if (WIFEXITED(estado)) return WEXITSTATUS(estado);
    if (WIFSIGNALED(estado)) return 128 + WTERMSIG(estado);
    return -1;
}

// Ejecuta el adaptador (este binario con --adaptador) y recoge su stdout. Si
// matar_tras_motor, manda SIGTERM en cuanto llega la línea del motor: los
// manejadores ya están instalados y la salida es la misma que la de la arena.
static int ejecutar_adaptador(const char *bin, char *const argumentos[],
                              char *salida, size_t tam, int matar_tras_motor,
                              int *estado) {
    if (tam == 0) return 0;
    int tubo[2];
    if (pipe(tubo) != 0) return 0;
    pid_t pid = fork();
    if (pid < 0) {
        close(tubo[0]);
        close(tubo[1]);
        return 0;
    }
    if (pid == 0) {
        close(tubo[0]);
        if (dup2(tubo[1], STDOUT_FILENO) < 0) _exit(127);
        close(tubo[1]);
        execvp(bin, argumentos);
        _exit(127);
    }
    close(tubo[1]);
    size_t n = 0;
    salida[0] = 0;
    int matado = 0;
    for (;;) {
        char trozo[512];
        ssize_t leido = read(tubo[0], trozo, sizeof trozo);
        if (leido < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (leido == 0) break;
        size_t hueco = tam > n + 1 ? tam - 1 - n : 0;
        size_t copia = (size_t)leido < hueco ? (size_t)leido : hueco;
        if (copia) memcpy(salida + n, trozo, copia);
        n += copia;
        salida[n] = 0;
        if (matar_tras_motor && !matado) {
            const char *motor = strstr(salida, "\"paso\":\"motor\"");
            if (motor && strchr(motor, '\n')) {
                kill(pid, SIGTERM);
                matado = 1;
            }
        }
    }
    close(tubo[0]);
    if (matar_tras_motor && !matado) kill(pid, SIGTERM);
    pid_t esperado;
    do {
        esperado = waitpid(pid, estado, 0);
    } while (esperado < 0 && errno == EINTR);
    return esperado == pid;
}

// ------------------------------------------------------------------ directorio temporal

static char directorio[4400];

static int crear_directorio(void) {
    const char *base = getenv("TMPDIR");
    if (!base || !*base) base = "/tmp";
    size_t largo = strlen(base);
    snprintf(directorio, sizeof directorio, "%s%sanacleto_adapter.XXXXXX", base,
             largo > 0 && base[largo - 1] == '/' ? "" : "/");
    return mkdtemp(directorio) != NULL;
}

static const char *const RESTOS[] = {
    "minimo.pdf", "normal_p1.ppm", "normal_p2.ppm", "normal_p1.ppm.tmp",
    "normal_p2.ppm.tmp", "mal_p3.ppm", "senal_p1.ppm", "senal_p1.ppm.tmp",
};

static void limpiar(void) {
    char ruta[4500];
    for (size_t i = 0; i < sizeof RESTOS / sizeof RESTOS[0]; i++) {
        snprintf(ruta, sizeof ruta, "%s/%s", directorio, RESTOS[i]);
        unlink(ruta);
    }
    rmdir(directorio);
}

// ------------------------------------------------------------------ main

int main(int argc, char **argv) {
    // Modo adaptador: la prueba se reexecuta a sí misma para medir el adaptador
    // en un proceso limpio. main no es una función normal: argv se desplaza.
    if (argc > 1 && strcmp(argv[1], "--adaptador") == 0)
        return adaptador_main(argc - 1, argv + 1);

    const char *bin = argv[0];
    if (!crear_directorio()) {
        fprintf(stderr, "prueba: no se pudo crear el directorio temporal\n");
        return 2;
    }

    char pdf[4400], normal[4400], mala[4400], senal[4400];
    snprintf(pdf, sizeof pdf, "%s/minimo.pdf", directorio);
    snprintf(normal, sizeof normal, "%s/normal", directorio);
    snprintf(mala, sizeof mala, "%s/mal", directorio);
    snprintf(senal, sizeof senal, "%s/senal", directorio);

    comprobar(escribir_pdf_minimo(pdf), "no se pudo escribir el PDF de prueba en %s", pdf);

    char lado[] = "100";
    char lado_grande[] = "4000";
    char pagina1[] = "1";
    char pagina2[] = "2";
    char pagina3[] = "3";

    // --- dos páginas normales: eventos, tamaños y PPM
    {
        char *argumentos[] = {(char *)bin, "--adaptador", pdf, lado, normal, pagina1, pagina2, NULL};
        char salida[8192] = {0};
        int estado = -1;
        comprobar(ejecutar_adaptador(bin, argumentos, salida, sizeof salida, 0, &estado),
                  "no se pudo lanzar el adaptador");
        comprobar(WIFEXITED(estado) && WEXITSTATUS(estado) == 0,
                  "el adaptador salió con %d (se esperaba 0)", codigo_estado(estado));
        comprobar(strstr(salida, "\"paso\":\"motor\"") != NULL,
                  "falta el evento motor:\n%s", salida);
        comprobar(strstr(salida, "\"nombre\":\"Anacleto\"") != NULL,
                  "el motor no se llama Anacleto:\n%s", salida);
        int paginas = -1;
        comprobar(entero_tras(salida, "\"paginas\":", &paginas) && paginas == 2,
                  "abrir no informó de 2 páginas:\n%s", salida);

        const char *e1 = evento_de_pagina(salida, 1);
        comprobar(e1 != NULL, "falta el evento de la página 1:\n%s", salida);
        int wpx = 0, hpx = 0;
        comprobar(e1 && par_tras(e1, "\"px\":[", &wpx, &hpx) && wpx == 100 && hpx == 50,
                  "página 1: px %d×%d (se esperaba 100×50)", wpx, hpx);
        double wpt = 0, hpt = 0;
        comprobar(e1 && par_doble_tras(e1, "\"pt\":[", &wpt, &hpt) &&
                      diferencia(wpt, 200) < 1e-3 && diferencia(hpt, 100) < 1e-3,
                  "página 1: pt %.3f×%.3f (se esperaba 200×100)", wpt, hpt);

        const char *e2 = evento_de_pagina(salida, 2);
        comprobar(e2 != NULL, "falta el evento de la página 2:\n%s", salida);
        wpx = hpx = 0;
        comprobar(e2 && par_tras(e2, "\"px\":[", &wpx, &hpx) && wpx == 100 && hpx == 25,
                  "página 2: px %d×%d (se esperaba 100×25 con /Rotate 90 y /UserUnit 2)",
                  wpx, hpx);
        wpt = hpt = 0;
        comprobar(e2 && par_doble_tras(e2, "\"pt\":[", &wpt, &hpt) &&
                      diferencia(wpt, 800) < 1e-3 && diferencia(hpt, 200) < 1e-3,
                  "página 2: pt %.3f×%.3f (se esperaba 800×200)", wpt, hpt);

        char ppm[4400];
        int ancho = 0, alto = 0;
        snprintf(ppm, sizeof ppm, "%s_p1.ppm", normal);
        comprobar(leer_ppm(ppm, &ancho, &alto) && ancho == 100 && alto == 50,
                  "PPM de la página 1: %d×%d (se esperaba 100×50)", ancho, alto);
        ancho = alto = 0;
        snprintf(ppm, sizeof ppm, "%s_p2.ppm", normal);
        comprobar(leer_ppm(ppm, &ancho, &alto) && ancho == 100 && alto == 25,
                  "PPM de la página 2: %d×%d (se esperaba 100×25)", ancho, alto);

        char temporal[4400];
        snprintf(temporal, sizeof temporal, "%s_p1.ppm.tmp", normal);
        comprobar(access(temporal, F_OK) != 0, "quedó el temporal %s", temporal);
    }

    // --- página inexistente: error y sin PPM
    {
        char *argumentos[] = {(char *)bin, "--adaptador", pdf, lado, mala, pagina3, NULL};
        char salida[4096] = {0};
        int estado = -1;
        comprobar(ejecutar_adaptador(bin, argumentos, salida, sizeof salida, 0, &estado),
                  "no se pudo lanzar el adaptador para la página inexistente");
        comprobar(WIFEXITED(estado) && WEXITSTATUS(estado) == 1,
                  "la página inexistente salió con %d (se esperaba 1)", codigo_estado(estado));
        const char *e3 = evento_de_pagina(salida, 3);
        comprobar(e3 != NULL && strstr(e3, "\"error\"") != NULL,
                  "la página 3 no dio error:\n%s", salida);
        char ppm[4400];
        snprintf(ppm, sizeof ppm, "%s_p3.ppm", mala);
        comprobar(access(ppm, F_OK) != 0, "la página inexistente escribió %s", ppm);
    }

    // --- SIGTERM: sale con 143 y no deja el temporal del PPM
    {
        char *argumentos[] = {(char *)bin, "--adaptador", pdf, lado_grande, senal, pagina1, NULL};
        char salida[4096] = {0};
        int estado = -1;
        comprobar(ejecutar_adaptador(bin, argumentos, salida, sizeof salida, 1, &estado),
                  "no se pudo lanzar el adaptador para la prueba de SIGTERM");
        comprobar(strstr(salida, "\"paso\":\"motor\"") != NULL,
                  "la prueba de SIGTERM no llegó a arrancar el motor");
        comprobar(WIFEXITED(estado) && WEXITSTATUS(estado) == 143,
                  "SIGTERM: salió con %d (se esperaba 143)", codigo_estado(estado));
        char temporal[4400];
        snprintf(temporal, sizeof temporal, "%s_p1.ppm.tmp", senal);
        comprobar(access(temporal, F_OK) != 0, "SIGTERM dejó el temporal %s", temporal);
    }

    limpiar();
    if (fallos) {
        fprintf(stderr, "test_adapter: %d fallo(s)\n", fallos);
        return 1;
    }
    printf("test_adapter: todo correcto\n");
    return 0;
}
