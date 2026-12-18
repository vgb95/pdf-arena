// vibe-pdf — el mejor peor lector de PDFs del mundo.
// Protocolo: ver ../comun.h.
//
// Así dibuja una página:
//   - Se parte en baldosas de 4x4 píxeles (62.500 en una página de 1000x1000).
//   - Por CADA baldosa se lanza un proceso nuevo (un "peón").
//   - Cada peón reabre el PDF desde cero, dibuja la página ENTERA con MuPDF y tira el 99,96 %
//     del resultado para quedarse con su trocito de 4x4.
//   - Varios peones trabajan en paralelo. La página solo se da por terminada cuando están todas.
//
// El padre no carga la página antes de repartirla: sería trabajo solitario, y aquí la desgracia
// es colectiva. El primer peón que termina dice cuántas baldosas hay; hasta entonces los demás
// ya están dibujando. Cada peón calcula su recorte sobre el render completo y escribe una
// cabecera con sus coordenadas; el padre solo pega los trozos.
//
// No hay esperas artificiales, ni nombres de fichero mágicos, ni semillas: todo el tiempo
// se va en trabajo de verdad mal organizado. El dibujo es un recorte exacto del render de
// MuPDF, así que coincide píxel a píxel con mupdf.c cuando se le deja terminar.
//
// Variables de entorno (solo para depurar; la arena no las define):
//   VIBEPDF_BALDOSA        lado de la baldosa en píxeles (por defecto 4)
//   VIBEPDF_TRABAJADORES   número de peones (por defecto, según la RAM del equipo)
//   VIBEPDF_PROGRESO       si es > 0, escribe el avance en stderr cada N baldosas

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <sys/sysctl.h>
#endif

#include <mupdf/fitz.h>
#include "comun.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define VIBEPDF_VERSION "1.0"
#define MAX_BALDOSAS 8000000L

static volatile sig_atomic_t parar = 0;
static char yo[PATH_MAX];
static char tmpdir[PATH_MAX];

static void al_senal(int sig) {
    (void)sig;
    parar = 1;
}

static void escribir_texto(const char *ruta, const char *texto) {
    FILE *f = fopen(ruta, "wb");
    if (!f) return;
    fputs(texto ? texto : "", f);
    fputc('\n', f);
    fclose(f);
}

static int leer_texto(const char *ruta, char *buf, size_t tam) {
    buf[0] = 0;
    FILE *f = fopen(ruta, "rb");
    if (!f) return 0;
    size_t n = fread(buf, 1, tam - 1, f);
    fclose(f);
    buf[n] = 0;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
    return n > 0;
}

static int ruta_ejecutable(char *dst, size_t tam) {
#ifdef __APPLE__
    uint32_t n = (uint32_t)tam;
    if (_NSGetExecutablePath(dst, &n) == 0) return 1;
#else
    ssize_t n = readlink("/proc/self/exe", dst, tam - 1);
    if (n > 0) {
        dst[n] = 0;
        return 1;
    }
#endif
    (void)dst;
    (void)tam;
    return 0;
}

// ----------------------------------------------------------------------------------- peón

// Uso interno:
//   vibepdf --peon FICHERO LADO PAGINA BALDOSA INDICE SALIDA ERROR
//
// El peón escribe en SALIDA:
//   -1                              si su baldosa cae fuera de la página (sobraba el viaje)
//   wpt hpt wpx hpx tx ty bw bh     y después bw*bh*3 bytes RGB en crudo
static int modo_peon(int argc, char **argv) {
    if (argc != 9) return 2;
    const char *fichero = argv[2];
    int lado = atoi(argv[3]);
    int pag = atoi(argv[4]);
    int baldosa = atoi(argv[5]);
    long indice = strtol(argv[6], NULL, 10);
    const char *salida = argv[7], *ruta_error = argv[8];

    char msg[512] = "";
    int rc = 0, listo = 0;
    double wpt = 0, hpt = 0;
    int wpx = 0, hpx = 0;
    int tx = 0, ty = 0, bw = 0, bh = 0;

    fz_context *ctx = fz_new_context(NULL, NULL, FZ_STORE_DEFAULT);
    if (!ctx) {
        escribir_texto(ruta_error, "no se pudo crear el contexto de MuPDF");
        return 1;
    }
    fz_register_document_handlers(ctx);

    fz_document *doc = NULL;
    fz_page *page = NULL;
    fz_pixmap *pix = NULL;
    fz_var(doc);
    fz_var(page);
    fz_var(pix);

    fz_try(ctx) {
        doc = fz_open_document(ctx, fichero);
        page = fz_load_page(ctx, doc, pag - 1);
        fz_rect r = fz_bound_page(ctx, page);
        wpt = r.x1 - r.x0;
        hpt = r.y1 - r.y0;
        float escala = (float)(lado / (wpt > hpt ? wpt : hpt));
        pix = fz_new_pixmap_from_page(ctx, page, fz_scale(escala, escala), fz_device_rgb(ctx), 0);
        if (pix->n != 3) fz_throw(ctx, FZ_ERROR_GENERIC, "la página no ha salido en RGB de tres canales");
        if (baldosa < 1) fz_throw(ctx, FZ_ERROR_GENERIC, "la baldosa no puede medir menos de un píxel");
        if (indice < 0) fz_throw(ctx, FZ_ERROR_GENERIC, "índice de baldosa negativo");
        wpx = pix->w;
        hpx = pix->h;
        int nx = (wpx + baldosa - 1) / baldosa;
        int ny = (hpx + baldosa - 1) / baldosa;
        long total = (long)nx * (long)ny;
        if (indice < total) {
            int col = (int)(indice % nx), fila = (int)(indice / nx);
            tx = col * baldosa;
            ty = fila * baldosa;
            bw = (tx + baldosa <= wpx) ? baldosa : (wpx - tx);
            bh = (ty + baldosa <= hpx) ? baldosa : (hpx - ty);
            if (tx < 0 || ty < 0 || bw <= 0 || bh <= 0 || tx + bw > wpx || ty + bh > hpx)
                fz_throw(ctx, FZ_ERROR_GENERIC, "la baldosa se sale de la página");
        }
        listo = 1;
    }
    fz_catch(ctx) {
        snprintf(msg, sizeof msg, "%s", fz_caught_message(ctx));
        rc = 1;
    }

    if (listo) {
        FILE *f = fopen(salida, "wb");
        if (!f) {
            snprintf(msg, sizeof msg, "no se pudo crear la baldosa: %s", strerror(errno));
            rc = 1;
        } else {
            if (bw == 0) {
                fputs("-1\n", f);
            } else {
                fprintf(f, "%.6f %.6f %d %d %d %d %d %d\n", wpt, hpt, wpx, hpx, tx, ty, bw, bh);
                for (int j = 0; j < bh && !rc; j++) {
                    const unsigned char *fila = pix->samples + (size_t)(ty + j) * pix->stride + (size_t)tx * 3;
                    if (fwrite(fila, 1, (size_t)bw * 3, f) != (size_t)bw * 3) {
                        snprintf(msg, sizeof msg, "no se pudo escribir la baldosa: %s", strerror(errno));
                        rc = 1;
                    }
                }
            }
            if (fclose(f) != 0 && !rc) {
                snprintf(msg, sizeof msg, "no se pudo cerrar la baldosa: %s", strerror(errno));
                rc = 1;
            }
        }
    }

    fz_drop_pixmap(ctx, pix);
    fz_drop_page(ctx, page);
    fz_drop_document(ctx, doc);
    fz_drop_context(ctx);
    if (rc) escribir_texto(ruta_error, msg[0] ? msg : "fallo desconocido en el peón");
    return rc;
}

// ----------------------------------------------------------------------------------- padre

static int env_entero(const char *nombre, int defecto, int minimo, int maximo) {
    const char *v = getenv(nombre);
    if (!v || !*v) return defecto;
    char *fin = NULL;
    long x = strtol(v, &fin, 10);
    if (fin == v) return defecto;
    if (x < minimo) x = minimo;
    if (x > maximo) x = maximo;
    return (int)x;
}

static double memoria_gb(void) {
#ifdef __APPLE__
    int64_t mem = 0;
    size_t tam = sizeof mem;
    if (sysctlbyname("hw.memsize", &mem, &tam, NULL, 0) == 0 && mem > 0)
        return (double)mem / 1073741824.0;
#else
    long paginas = sysconf(_SC_PHYS_PAGES);
    long tam = sysconf(_SC_PAGESIZE);
    if (paginas > 0 && tam > 0) return ((double)paginas * (double)tam) / 1073741824.0;
#endif
    return 4.0;
}

// Cuantos más peones, más CPU se desperdicia a la vez, pero cada uno abre el PDF y dibuja la
// página entera: en gigapixel cada peón ocupa unos 2,6 GB. Con 6 peones (equipos de 28 GB o más)
// son unos 15,5 GB de huella de grupo, holgado por debajo del tope de 24 GB de la arena. En un
// equipo de 16 GB, 4 peones (unos 10 GB) van sobrados; con 8-11 GB, 2; con menos, 1.
static int trabajadores_por_defecto(void) {
    double gb = memoria_gb();
    int ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
    int n = gb >= 28.0 ? 6 : gb >= 12.0 ? 4 : gb >= 8.0 ? 2 : 1;
    if (ncpu > 0 && n > ncpu) n = ncpu;
    return n < 1 ? 1 : n;
}

// Comprobación de integridad: leer el fichero entero, byte a byte, con FNV-1a de 64 bits.
// Devuelve -2 si toca parar (SIGTERM).
static int huella_fichero(const char *ruta, uint64_t *huella) {
    FILE *f = fopen(ruta, "rb");
    if (!f) return -1;
    unsigned char buf[65536];
    uint64_t x = 1469598103934665603ULL;
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        for (size_t i = 0; i < n; i++) {
            x ^= buf[i];
            x *= 1099511628211ULL;
        }
        if (parar) {
            fclose(f);
            return -2;
        }
    }
    int fallo = ferror(f);
    fclose(f);
    if (fallo) return -1;
    *huella = x;
    return 0;
}

// Abrir el documento tres veces seguidas y contar sus páginas otras tantas.
// La tercera tampoco se queda: el padre no necesita el documento para nada. Es puro rigor.
static int contar_tres_veces(const char *fichero, int *paginas_out, char *msg, size_t tam_msg) {
    int n = 0;
    for (int intento = 0; intento < 3; intento++) {
        fz_context *ctx = fz_new_context(NULL, NULL, FZ_STORE_DEFAULT);
        if (!ctx) {
            snprintf(msg, tam_msg, "no se pudo crear el contexto de MuPDF");
            return 1;
        }
        fz_register_document_handlers(ctx);
        fz_document *doc = NULL;
        fz_var(doc);
        char local[512] = "";
        int ok = 0;
        fz_try(ctx) {
            doc = fz_open_document(ctx, fichero);
            n = fz_count_pages(ctx, doc);
            ok = 1;
        }
        fz_catch(ctx) {
            snprintf(local, sizeof local, "%s", fz_caught_message(ctx));
        }
        fz_drop_document(ctx, doc);
        fz_drop_context(ctx);
        if (!ok) {
            snprintf(msg, tam_msg, "%s", local[0] ? local : "no se pudo abrir el documento");
            return 1;
        }
    }
    *paginas_out = n;
    return 0;
}

static int preparar_tmp(char *msg, size_t tam_msg) {
    const char *base = getenv("TMPDIR");
    if (!base || !*base) base = "/tmp";
    if (snprintf(tmpdir, sizeof tmpdir, "%s/vibepdf-XXXXXX", base) >= (int)sizeof tmpdir) {
        snprintf(msg, tam_msg, "la ruta temporal es demasiado larga");
        tmpdir[0] = 0;
        return 1;
    }
    if (!mkdtemp(tmpdir)) {
        snprintf(msg, tam_msg, "no se pudo crear el directorio temporal: %s", strerror(errno));
        tmpdir[0] = 0;
        return 1;
    }
    return 0;
}

static void limpiar_tmp(void) {
    if (!tmpdir[0]) return;
    DIR *d = opendir(tmpdir);
    if (d) {
        struct dirent *e;
        char ruta[PATH_MAX + 300];
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            snprintf(ruta, sizeof ruta, "%s/%s", tmpdir, e->d_name);
            unlink(ruta);
        }
        closedir(d);
    }
    rmdir(tmpdir);
    tmpdir[0] = 0;
}

typedef struct {
    pid_t pid;
    long tile;
    char salida[PATH_MAX];
    char error[PATH_MAX];
} Peon;

static void cancelar_peones(Peon *peones, int n) {
    for (int i = 0; i < n; i++)
        if (peones[i].pid > 0) kill(peones[i].pid, SIGTERM);
    for (int i = 0; i < n; i++) {
        if (peones[i].pid <= 0) continue;
        int st;
        while (waitpid(peones[i].pid, &st, 0) < 0 && errno == EINTR) {}
        peones[i].pid = 0;
        unlink(peones[i].salida);
        unlink(peones[i].error);
    }
}

// Devuelve 0 si la página se completa, -1 si falla y -2 si toca parar (SIGTERM).
// Al volver con 0, *rgb_out es la página entera (que hay que liberar) y las dimensiones salen
// de la cabecera del primer peón que terminó.
static int dibujar_pagina(const char *fichero, int lado, int pag,
                          int baldosa, int trabajadores, int progreso,
                          unsigned char **rgb_out, int *wpx_out, int *hpx_out,
                          double *wpt_out, double *hpt_out,
                          char *msg, size_t tam_msg) {
    Peon *peones = calloc((size_t)trabajadores, sizeof(Peon));
    if (!peones) {
        snprintf(msg, tam_msg, "no hay memoria ni para organizar las baldosas");
        return -1;
    }

    long total = -1;      // se conoce cuando termina el primer peón
    long siguiente = 0, terminadas = 0;
    int activos = 0, fallo = 0;
    unsigned long serial = 0;
    unsigned char *rgb = NULL;
    int wpx = 0, hpx = 0;
    double wpt = 0, hpt = 0;

    while (total < 0 || terminadas < total) {
        if (parar || fallo) break;

        while (activos < trabajadores && (total < 0 || siguiente < total) &&
               siguiente < MAX_BALDOSAS && !parar && !fallo) {
            int slot = -1;
            for (int s = 0; s < trabajadores; s++)
                if (peones[s].pid == 0) { slot = s; break; }
            if (slot < 0) break;

            long k = siguiente++;
            serial++;
            snprintf(peones[slot].salida, sizeof peones[slot].salida, "%s/b%lu.raw", tmpdir, serial);
            snprintf(peones[slot].error, sizeof peones[slot].error, "%s/b%lu.err", tmpdir, serial);
            peones[slot].tile = k;

            pid_t pid = fork();
            if (pid < 0) {
                snprintf(msg, tam_msg, "no se pudo lanzar un peón: %s", strerror(errno));
                fallo = 1;
                break;
            }
            if (pid == 0) {
                char slado[32], spag[32], sbaldosa[32], sk[32];
                snprintf(slado, sizeof slado, "%d", lado);
                snprintf(spag, sizeof spag, "%d", pag);
                snprintf(sbaldosa, sizeof sbaldosa, "%d", baldosa);
                snprintf(sk, sizeof sk, "%ld", k);
                char *args[] = {yo, "--peon", (char *)fichero, slado, spag, sbaldosa, sk,
                                peones[slot].salida, peones[slot].error, NULL};
                execv(yo, args);
                char detalle[512];
                snprintf(detalle, sizeof detalle, "no se pudo lanzar el peón: %s", strerror(errno));
                escribir_texto(peones[slot].error, detalle);
                _exit(127);
            }
            peones[slot].pid = pid;
            activos++;
        }
        if (fallo || parar) break;

        int st = 0;
        pid_t w = waitpid(-1, &st, WNOHANG);
        if (w > 0) {
            int slot = -1;
            for (int s = 0; s < trabajadores; s++)
                if (peones[s].pid == w) { slot = s; break; }
            if (slot < 0) continue;
            peones[slot].pid = 0;
            activos--;
            long k = peones[slot].tile;

            if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
                FILE *f = fopen(peones[slot].salida, "rb");
                char linea[256];
                int saltable = 0, ok = f != NULL;
                if (ok && !fgets(linea, sizeof linea, f)) ok = 0;
                if (ok && strncmp(linea, "-1", 2) == 0) saltable = 1;
                if (ok && !saltable) {
                    double twpt, thpt;
                    int twpx, thpx, tx, ty, bw, bh;
                    if (sscanf(linea, "%lf %lf %d %d %d %d %d %d",
                               &twpt, &thpt, &twpx, &thpx, &tx, &ty, &bw, &bh) != 8) {
                        ok = 0;
                    } else if (twpx <= 0 || thpx <= 0 || twpx > 200000 || thpx > 200000) {
                        ok = 0;
                    } else {
                        if (wpx == 0) {
                            wpx = twpx;
                            hpx = thpx;
                            wpt = twpt;
                            hpt = thpt;
                            int nx = (wpx + baldosa - 1) / baldosa;
                            int ny = (hpx + baldosa - 1) / baldosa;
                            long tl = (long)nx * (long)ny;
                            if (tl <= 0 || tl > MAX_BALDOSAS) {
                                snprintf(msg, tam_msg, "número de baldosas inaceptable (%ld)", tl);
                                fallo = 1;
                                ok = 0;
                            } else {
                                total = tl;
                                rgb = malloc((size_t)wpx * (size_t)hpx * 3);
                                if (!rgb) {
                                    snprintf(msg, tam_msg, "no hay memoria ni para una página");
                                    fallo = 1;
                                    ok = 0;
                                }
                            }
                        } else if (twpx != wpx || thpx != hpx) {
                            snprintf(msg, tam_msg, "dos peones no se ponen de acuerdo con el tamaño de la página");
                            fallo = 1;
                            ok = 0;
                        }
                    }
                    if (ok) {
                        int nx = (wpx + baldosa - 1) / baldosa;
                        int ex = (int)(k % nx) * baldosa;
                        int ey = (int)(k / nx) * baldosa;
                        int ebw = (ex + baldosa <= wpx) ? baldosa : (wpx - ex);
                        int ebh = (ey + baldosa <= hpx) ? baldosa : (hpx - ey);
                        if (tx != ex || ty != ey || bw != ebw || bh != ebh ||
                            tx < 0 || ty < 0 || bw <= 0 || bh <= 0 ||
                            tx + bw > wpx || ty + bh > hpx) {
                            snprintf(msg, tam_msg, "la baldosa %ld no cuadra con la página", k);
                            fallo = 1;
                            ok = 0;
                        } else {
                            for (int j = 0; j < bh && ok; j++) {
                                unsigned char *dst = rgb + ((size_t)(ty + j) * wpx + tx) * 3;
                                if (fread(dst, 1, (size_t)bw * 3, f) != (size_t)bw * 3) ok = 0;
                            }
                            if (!ok) {
                                snprintf(msg, tam_msg, "la baldosa %d,%d no ha llegado entera", tx, ty);
                                fallo = 1;
                            }
                        }
                    }
                }
                if (f) fclose(f);
                unlink(peones[slot].salida);
                unlink(peones[slot].error);
                if (saltable) continue;
                if (!ok) {
                    if (!fallo) {
                        snprintf(msg, tam_msg, "una baldosa ha llegado ilegible");
                        fallo = 1;
                    }
                    break;
                }
                terminadas++;
                if (progreso > 0 && (terminadas % progreso == 0 || terminadas == total)) {
                    fprintf(stderr, "vibe-pdf: página %d, %ld/%ld baldosas\n", pag, terminadas, total);
                    fflush(stderr);
                }
            } else {
                char detalle[512] = "";
                leer_texto(peones[slot].error, detalle, sizeof detalle);
                if (detalle[0])
                    snprintf(msg, tam_msg, "%s", detalle);
                else if (WIFSIGNALED(st))
                    snprintf(msg, tam_msg, "un peón ha muerto por la señal %d", WTERMSIG(st));
                else
                    snprintf(msg, tam_msg, "un peón ha terminado con código %d", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
                unlink(peones[slot].salida);
                unlink(peones[slot].error);
                fallo = 1;
                break;
            }
        } else if (w == 0) {
            if (activos == 0 && total >= 0 && siguiente >= total && terminadas < total) {
                snprintf(msg, tam_msg, "no quedan peones pero faltan baldosas");
                fallo = 1;
                break;
            }
            usleep(1000);
        } else if (errno != EINTR) {
            snprintf(msg, tam_msg, "waitpid ha fallado: %s", strerror(errno));
            fallo = 1;
            break;
        } else if (parar) {
            break;
        }
    }

    if (parar) {
        cancelar_peones(peones, trabajadores);
        free(peones);
        free(rgb);
        return -2;
    }
    if (fallo) {
        cancelar_peones(peones, trabajadores);
        free(peones);
        free(rgb);
        return -1;
    }
    if (activos > 0) cancelar_peones(peones, trabajadores);  // peones sobrantes de páginas mínimas
    free(peones);
    *rgb_out = rgb;
    *wpx_out = wpx;
    *hpx_out = hpx;
    *wpt_out = wpt;
    *hpt_out = hpt;
    return 0;
}

static void guardar_ppm(const char *prefijo, int pag, int w, int h, const unsigned char *rgb) {
    char ruta[PATH_MAX + 300];
    if (snprintf(ruta, sizeof ruta, "%s_p%d.ppm", prefijo, pag) >= (int)sizeof ruta) return;
    FILE *f = fopen(ruta, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    fwrite(rgb, 1, (size_t)w * (size_t)h * 3, f);
    fclose(f);
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--peon") == 0) return modo_peon(argc, argv);

    if (argc < 5) {
        fprintf(stderr, "uso: %s FICHERO LADO_PX PREFIJO PAGINA [PAGINA...]\n", argv[0]);
        return 2;
    }

    if (!ruta_ejecutable(yo, sizeof yo)) snprintf(yo, sizeof yo, "%s", argv[0]);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = al_senal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    const char *fichero = argv[1], *prefijo = argv[3];
    int lado = atoi(argv[2]);
    evento_motor("vibe-pdf", VIBEPDF_VERSION);

    if (lado < 1) {
        evento_error("abrir", 0, "el lado en píxeles debe ser positivo");
        return 2;
    }

    int baldosa = env_entero("VIBEPDF_BALDOSA", 4, 1, 2000);
    int trabajadores = env_entero("VIBEPDF_TRABAJADORES", trabajadores_por_defecto(), 1, 32);
    int progreso = env_entero("VIBEPDF_PROGRESO", 0, 0, 1000000000);

    char msg[1024] = "";
    double t = ahora();

    // Primero, la comprobación de integridad: leer todo el fichero y sacarle una huella.
    uint64_t huella = 0;
    int hf = huella_fichero(fichero, &huella);
    if (hf == -2 || parar) return 143;
    if (hf != 0) {
        evento_error("abrir", 0, "no se pudo leer el fichero para comprobar su integridad");
        return 1;
    }

    int n = 0;
    if (contar_tres_veces(fichero, &n, msg, sizeof msg) != 0) {
        evento_error("abrir", 0, msg[0] ? msg : "no se pudo abrir el documento");
        return 1;
    }
    evento_abrir(ahora() - t, n);

    if (parar) return 143;
    if (preparar_tmp(msg, sizeof msg) != 0) {
        evento_error("abrir", 0, msg);
        return 1;
    }

    int fallos = 0;
    for (int i = 4; i < argc; i++) {
        if (parar) break;
        int p = atoi(argv[i]);
        if (p < 1 || p > n) {
            evento_error("pagina", p, "la página no existe");
            fallos++;
            continue;
        }
        double t0 = ahora();
        unsigned char *rgb = NULL;
        int wpx = 0, hpx = 0;
        double wpt = 0, hpt = 0;
        int rc = dibujar_pagina(fichero, lado, p, baldosa, trabajadores, progreso,
                                &rgb, &wpx, &hpx, &wpt, &hpt, msg, sizeof msg);
        if (rc == -2 || parar) {
            free(rgb);
            limpiar_tmp();
            return 143;
        }
        if (rc != 0) {
            evento_error("pagina", p, msg[0] ? msg : "la página no ha salido");
            fallos++;
            free(rgb);
            continue;
        }
        evento_pagina(p, ahora() - t0, wpt, hpt, wpx, hpx);
        guardar_ppm(prefijo, p, wpx, hpx, rgb);
        free(rgb);
    }

    limpiar_tmp();
    if (parar) return 143;
    return fallos ? 1 : 0;
}
