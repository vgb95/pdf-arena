// dispositivo.c: la vtable de dibujo del intérprete de contenido.
//
// Convierte las órdenes del contenido (rellenar, trazar, recortar, texto,
// imagen, sombreado y grupos de transparencia) en trabajo del rasterizador y de
// los demás módulos.
//
// Monstruo que ataca: el fractal, con 12 M de grupos de transparencia y 48,8 M
// de rosetas. Por eso:
//   - el estado vive en una pila que crece una vez y se reutiliza;
//   - los lienzos de grupo se reciclan y solo se limpia la zona que se ensució;
//   - los guiones se copian a una arena, así q/Q son copias de valores;
//   - el rasterizado se reparte en bandas solo si la forma cubre muchas filas.
//
// Suposiciones sobre las cabeceras de los demás módulos, que se escriben en
// paralelo (si al integrar cambia un nombre, se toca solo aquí):
//
//   raster.h
//     Lienzo/Ruta/Pintor opacos;
//     lienzo_nuevo(ancho, alto), lienzo_libre, lienzo_limpiar,
//     lienzo_limpiar_zona(l, Rect), lienzo_ancho, lienzo_alto;
//     ruta_nueva, ruta_libre, ruta_mover, ruta_linea, ruta_cerrar, ruta_caja,
//     ruta_anexar_transformada(dst, src, Matriz),
//     ruta_recorrer(r, cb, ctx) con cb(ctx, Punto *puntos, int n) por subcamino
//     aplanado;
//     pintor_nuevo, pintor_libre, pintor_matriz, pintor_color, pintor_grosor,
//     pintor_guion, pintor_recorte;
//     raster_rellenar(l, ruta, regla, pintor), raster_trazar(l, ruta, pintor),
//     raster_recortar(l, ruta, regla, pintor), raster_recorte_guardar(l),
//     raster_recorte_restaurar(l);
//     REGLA_NO_CERO.
//
//   sombra.h
//     SombraDef; sombra_leer(PdfDoc *, const PdfObj *) -> SombraDef *;
//     sombra_libre; sombra_dibujar(Lienzo *, const SombraDef *, Matriz, Rect,
//     FuncEval, void *) (se le pasa FuncEval NULL: el módulo evalúa su función).
//
//   patron.h
//     PatronDef; patron_pintar(Lienzo *, const PatronDef *, Matriz,
//     const Ruta *recorte, int regla, Rect, Dispositivo *).
//
//   imagen.h
//     imagen_dibujar(PdfDoc *, const PdfObj *, Lienzo *, Matriz, Rect).
//
//   trans.h
//     ModoFusion (FUSION_NORMAL, ...);
//     trans_componer(Lienzo *destino, const Lienzo *origen, ModoFusion, const
//     Lienzo *mascara, Rect caja).
//
//   fuente.h
//     Fuente; fuente_glifo(Fuente *, unsigned) -> Ruta * (propiedad de la
//     fuente, no se libera); fuente_avance(Fuente *, unsigned) -> double.
//
//   contenido.h
//     Dispositivo y su vtable:
//       rellenar(d, ruta, regla, color, opacidad)
//       trazar(d, ruta, color, opacidad, grosor, guion, nguion, fase)
//       recortar(d, ruta, regla)
//       texto(d, fuente, glifos, n, matriz, color, opacidad, modo_render)
//       imagen(d, obj, matriz)
//       sombreado(d, obj, matriz)
//       grupo_inicio(d, modo_fusion, mascara, caja)
//       grupo_fin(d)

#include "dispositivo.h"

#include "fuente.h"
#include "patron.h"
#include "sombra.h"
#include "trans.h"

// ------------------------------------------------------------------ constantes

#define ESTADO_INICIAL 64
#define GRUPOS_INICIAL 16
#define GUIONES_INICIAL 64
#define LIENZOS_LIBRES_MAX 8
#define FILAS_POR_BANDA 128
#define BANDAS_MAX 16
#define LADO_MAX 1000000  // tope de píxeles por lado al convertir una caja

// ------------------------------------------------------------------ tipos internos

// Un estado de la pila de gráficos: lo que q guarda y Q restaura.
typedef struct {
    Matriz ctm;
    Rect clip;  // en espacio de dispositivo
    Color relleno;
    Color trazo;
    double grosor;
    const double *guion;  // apunta a la arena del dispositivo
    int nguion;
    double fase;
    double opacidad_relleno;
    double opacidad_trazo;
    Fuente *fuente;
    double tamano;
    int modo_render;
} Estado;

// Un grupo de transparencia abierto.
typedef struct {
    Lienzo *lienzo;  // lienzo aislado del grupo, o NULL si no se aisló
    Lienzo *anterior;  // destino al que se vuelve al cerrar
    Punto origen_anterior;
    ModoFusion modo;
    const Lienzo *mascara;
    Rect area;            // zona del lienzo de grupo en espacio de dispositivo
    Rect sucio;           // zona pintada del lienzo de grupo, para limpiar solo eso
    Rect sucio_anterior;  // zona pintada del destino anterior
    size_t estado_n;      // altura de la pila de estado antes de abrir
} GrupoTrans;

// Un lienzo de grupo aparcado para reutilizar.
typedef struct {
    Lienzo *lienzo;
    Rect sucio;  // zona que quedó pintada la última vez
} LienzoLibre;

struct DispositivoAnacleto {
    Dispositivo base;  // primero: el cast desde Dispositivo * es válido
    Lienzo *lienzo;
    Lienzo *destino;
    Punto origen;  // esquina (0,0) del destino en espacio de dispositivo
    Pool *pool;
    PdfDoc *doc;
    Estado *estado;
    size_t n_estado, cap_estado;
    GrupoTrans *grupos;
    size_t n_grupos, cap_grupos;
    LienzoLibre *libres;
    int n_libres, cap_libres;
    double *guiones;
    size_t n_guiones, cap_guiones;
    Rect sucio;  // zona pintada del destino actual, en coordenadas del lienzo
    Pintor *pincel;
};

// ------------------------------------------------------------------ geometría

static Rect rect_lienzo(const Lienzo *l) {
    return (Rect){0, 0, (double)lienzo_ancho(l), (double)lienzo_alto(l)};
}

static Rect rect_trasladar(Rect r, double dx, double dy) {
    return (Rect){r.x0 + dx, r.y0 + dy, r.x1 + dx, r.y1 + dy};
}

static Matriz traslacion(double x, double y) {
    return (Matriz){1, 0, 0, 1, x, y};
}

// Caja que ocupa r tras aplicarle m (las cuatro esquinas).
static Rect caja_transformada(Rect r, Matriz m) {
    if (rect_vacio_p(r)) return r;
    Punto p[4] = {{r.x0, r.y0}, {r.x1, r.y0}, {r.x0, r.y1}, {r.x1, r.y1}};
    Rect s = rect_vacio();
    for (int i = 0; i < 4; i++) {
        Punto q = matriz_aplica(m, p[i]);
        s = rect_union(s, (Rect){q.x, q.y, q.x, q.y});
    }
    return s;
}

// Redondea hacia fuera a la rejilla de píxeles.
static Rect rect_pixeles(Rect r) {
    if (rect_vacio_p(r)) return r;
    return (Rect){floor(r.x0), floor(r.y0), ceil(r.x1), ceil(r.y1)};
}

// Longitud en píxeles, acotada para que la conversión a int no desborde.
static int pixeles_de(double v) {
    if (!(v > 0)) return 0;
    if (v >= LADO_MAX) return LADO_MAX;
    return (int)ceil(v);
}

// Escala máxima que aplica m a una dirección (para engordar cajas de trazo).
static double matriz_escala(Matriz m) {
    double sx = hypot(m.a, m.b);
    double sy = hypot(m.c, m.d);
    return sx > sy ? sx : sy;
}

// Color premultiplicado por un alfa adicional en [0,1].
static Color color_con_alfa(Color c, double alfa) {
    if (!(alfa > 0)) return (Color){0, 0, 0, 0};
    if (alfa > 1) alfa = 1;
    float f = (float)alfa;
    float a = c.a * f;
    if (a > 1) a = 1;
    return (Color){c.r * f, c.g * f, c.b * f, a};
}

// ------------------------------------------------------------------ pila de estado

static Estado *estado_actual(DispositivoAnacleto *d) {
    return &d->estado[d->n_estado - 1];
}

static int estado_empujar(DispositivoAnacleto *d) {
    if (d->n_estado == d->cap_estado) {
        size_t nc = d->cap_estado ? d->cap_estado * 2 : ESTADO_INICIAL;
        Estado *p = a_realloc(d->estado, nc * sizeof *p);
        if (!p) return 0;
        d->estado = p;
        d->cap_estado = nc;
    }
    if (d->n_estado > 0) {
        d->estado[d->n_estado] = d->estado[d->n_estado - 1];
    } else {
        Estado *e = &d->estado[0];
        memset(e, 0, sizeof *e);
        e->ctm = matriz_identidad();
        e->clip = d->lienzo ? rect_lienzo(d->lienzo) : rect_vacio();
        e->relleno = (Color){0, 0, 0, 1};
        e->trazo = (Color){0, 0, 0, 1};
        e->grosor = 1;
        e->opacidad_relleno = 1;
        e->opacidad_trazo = 1;
    }
    d->n_estado++;
    return 1;
}

void dispositivo_guardar(Dispositivo *base) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    if (!estado_empujar(d)) return;
    if (d->destino) pintor_clip_guardar(d->pincel);
}

void dispositivo_restaurar(Dispositivo *base) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d || d->n_estado <= 1) return;
    if (d->destino) pintor_clip_restaurar(d->pincel);
    d->n_estado--;
}

// ------------------------------------------------------------------ arena de guiones

// Copia el guion a la arena y devuelve su sitio. Los estados apuntan ahí, así
// que no se libera hasta destruir el dispositivo. NULL si no hay memoria.
static const double *guion_guardar(DispositivoAnacleto *d, const double *valores, int n) {
    if (!valores || n <= 0) return NULL;
    if (d->n_guiones + (size_t)n > d->cap_guiones) {
        size_t nc = d->cap_guiones ? d->cap_guiones : GUIONES_INICIAL;
        while (nc < d->n_guiones + (size_t)n) nc *= 2;
        double *p = a_realloc(d->guiones, nc * sizeof *p);
        if (!p) return NULL;
        d->guiones = p;
        d->cap_guiones = nc;
    }
    memcpy(d->guiones + d->n_guiones, valores, (size_t)n * sizeof *valores);
    const double *sitio = d->guiones + d->n_guiones;
    d->n_guiones += (size_t)n;
    return sitio;
}

// ------------------------------------------------------------------ lienzos de grupo

// Toma un lienzo de la reserva que quepa (el más justo) o crea uno. La zona
// sucia de su último uso se limpia antes de entregarlo.
static Lienzo *lienzo_tomar(DispositivoAnacleto *d, int ancho, int alto) {
    int mejor = -1;
    for (int i = 0; i < d->n_libres; i++) {
        Lienzo *l = d->libres[i].lienzo;
        if (lienzo_ancho(l) < ancho || lienzo_alto(l) < alto) continue;
        if (mejor < 0 ||
            (int64_t)lienzo_ancho(l) * lienzo_alto(l) <
                (int64_t)lienzo_ancho(d->libres[mejor].lienzo) * lienzo_alto(d->libres[mejor].lienzo)) {
            mejor = i;
        }
    }
    if (mejor >= 0) {
        LienzoLibre elegido = d->libres[mejor];
        d->libres[mejor] = d->libres[--d->n_libres];
        if (!rect_vacio_p(elegido.sucio)) lienzo_limpiar_zona(elegido.lienzo, elegido.sucio);
        return elegido.lienzo;
    }
    Lienzo *l = lienzo_nuevo(ancho, alto);
    if (l) lienzo_borrar(l);
    return l;
}

// Aparca un lienzo de grupo con su zona sucia. Si la reserva está llena, se libera.
static void lienzo_devolver(DispositivoAnacleto *d, Lienzo *l, Rect sucio) {
    if (!l) return;
    if (d->n_libres >= LIENZOS_LIBRES_MAX) {
        lienzo_libre(l);
        return;
    }
    if (d->n_libres == d->cap_libres) {
        int nc = d->cap_libres ? d->cap_libres * 2 : 4;
        LienzoLibre *p = a_realloc(d->libres, (size_t)nc * sizeof *p);
        if (!p) {
            lienzo_libre(l);
            return;
        }
        d->libres = p;
        d->cap_libres = nc;
    }
    d->libres[d->n_libres].lienzo = l;
    d->libres[d->n_libres].sucio = sucio;
    d->n_libres++;
}

// Anota en la zona sucia del destino actual lo que se acaba de pintar.
static void marcar_sucio(DispositivoAnacleto *d, Rect area) {
    if (!d->destino) return;
    Rect r = rect_interseca(area, rect_trasladar(rect_lienzo(d->destino), d->origen.x, d->origen.y));
    if (rect_vacio_p(r)) return;
    d->sucio = rect_union(d->sucio, rect_trasladar(r, -d->origen.x, -d->origen.y));
}

// ------------------------------------------------------------------ pila de grupos

static int grupo_empujar(DispositivoAnacleto *d, const GrupoTrans *g) {
    if (d->n_grupos == d->cap_grupos) {
        size_t nc = d->cap_grupos ? d->cap_grupos * 2 : GRUPOS_INICIAL;
        GrupoTrans *p = a_realloc(d->grupos, nc * sizeof *p);
        if (!p) return 0;
        d->grupos = p;
        d->cap_grupos = nc;
    }
    d->grupos[d->n_grupos++] = *g;
    return 1;
}

// ------------------------------------------------------------------ pintado

// Extensión del lienzo actual en espacio de dispositivo.
static Rect rect_destino(const DispositivoAnacleto *d) {
    return rect_trasladar(rect_lienzo(d->destino), d->origen.x, d->origen.y);
}

// Matriz que lleva del espacio de usuario al del lienzo de destino.
static Matriz matriz_lienzo(const DispositivoAnacleto *d, const Estado *e) {
    return matriz_mul(traslacion(-d->origen.x, -d->origen.y), e->ctm);
}

// Recorte por camino: el rasterizador expone recorte rectangular y máscaras,
// pero no recorte por camino; se usa la caja del camino (exacta para los
// rectángulos y las BBox, que es lo que usan los PDFs de la arena).
static void clip_ruta(Pintor *p, const Ruta *r, int regla) {
    (void)regla;
    pintor_clip_rect(p, ruta_caja(r));
}

// Prepara el pintor reutilizable del hilo que llama. El recorte va en
// coordenadas del lienzo.
static Pintor *pincel_preparar(DispositivoAnacleto *d, const Estado *e, Color color, double grosor,
                               const double *guion, int nguion, double fase, Rect recorte) {
    Pintor *p = d->pincel;
    if (!p) return NULL;
    pintor_matriz(p, matriz_lienzo(d, e));
    pintor_color_relleno(p, color); pintor_color_trazo(p, color);
    pintor_grosor(p, grosor);
    pintor_guion(p, guion, nguion, fase);
    pintor_clip_rect(p, recorte);
    return p;
}

// Clase de tarea por bandas: cada banda pinta su franja de filas con su propio
// pintor, porque el rasterizador se reparte entre hilos.
typedef struct {
    Lienzo *lienzo;
    const Ruta *ruta;
    int regla;
    Color color;
    Matriz m;
    Rect recorte;  // en coordenadas del lienzo
    double alto_banda;
    double grosor;
    const double *guion;
    int nguion;
    double fase;
} TareaBanda;

static Rect banda_de(const TareaBanda *t, int i) {
    double y0 = t->recorte.y0 + (double)i * t->alto_banda;
    double y1 = y0 + t->alto_banda;
    if (y1 > t->recorte.y1) y1 = t->recorte.y1;
    return (Rect){t->recorte.x0, y0, t->recorte.x1, y1};
}

static void banda_rellenar(void *ctx, int i, int n) {
    (void)n;
    const TareaBanda *t = (const TareaBanda *)ctx;
    Pintor *p = pintor_nuevo(t->lienzo);
    if (!p) return;
    pintor_matriz(p, t->m);
    pintor_color_relleno(p, t->color); pintor_color_trazo(p, t->color);
    pintor_clip_rect(p, banda_de(t, i));
    pintor_rellenar(p, t->ruta, t->regla);
    pintor_libre(p);
}

static void banda_trazar(void *ctx, int i, int n) {
    (void)n;
    const TareaBanda *t = (const TareaBanda *)ctx;
    Pintor *p = pintor_nuevo(t->lienzo);
    if (!p) return;
    pintor_matriz(p, t->m);
    pintor_color_relleno(p, t->color); pintor_color_trazo(p, t->color);
    pintor_grosor(p, t->grosor);
    pintor_guion(p, t->guion, t->nguion, t->fase);
    pintor_clip_rect(p, banda_de(t, i));
    pintor_trazar(p, t->ruta);
    pintor_libre(p);
}

// Bandas en que se parte una forma: solo si cubre muchas filas y hay pool.
static int bandas_para(const DispositivoAnacleto *d, Rect area) {
    if (!d->pool) return 1;
    double alto = area.y1 - area.y0;
    if (alto < FILAS_POR_BANDA) return 1;
    int nucleos = pool_nucleos(d->pool);
    if (nucleos < 2) return 1;
    int n = (int)(alto / FILAS_POR_BANDA);
    if (n > nucleos) n = nucleos;
    if (n > BANDAS_MAX) n = BANDAS_MAX;
    return n < 1 ? 1 : n;
}

static void rellenar(Dispositivo *base, const Ruta *r, int regla, Color color, double opacidad) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    Estado *e = estado_actual(d);
    if (!d->destino || !r) return;
    Rect area = rect_interseca(rect_interseca(caja_transformada(ruta_caja(r), e->ctm), e->clip),
                               rect_destino(d));
    if (rect_vacio_p(area)) return;
    marcar_sucio(d, area);
    Color c = color_con_alfa(color, opacidad);
    int n = bandas_para(d, area);
    if (n <= 1) {
        Pintor *p = pincel_preparar(d, e, c, e->grosor, e->guion, e->nguion, e->fase,
                                   rect_trasladar(area, -d->origen.x, -d->origen.y));
        if (p) pintor_rellenar(p, r, regla);
        return;
    }
    TareaBanda t;
    t.lienzo = d->destino;
    t.ruta = r;
    t.regla = regla;
    t.color = c;
    t.m = matriz_lienzo(d, e);
    t.recorte = rect_trasladar(area, -d->origen.x, -d->origen.y);
    t.alto_banda = (area.y1 - area.y0) / (double)n;
    t.grosor = e->grosor;
    t.guion = e->guion;
    t.nguion = e->nguion;
    t.fase = e->fase;
    pool_paralelo(d->pool, banda_rellenar, &t, n);
}

static void trazar(Dispositivo *base, const Ruta *r, Color color, double opacidad,
                   double grosor, const double *guion, int nguion, double fase) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    Estado *e = estado_actual(d);
    if (!d->destino || !r) return;
    double margen = grosor * matriz_escala(e->ctm) * 0.5 + 1;
    Rect caja = caja_transformada(ruta_caja(r), e->ctm);
    if (rect_vacio_p(caja)) return;
    caja = (Rect){caja.x0 - margen, caja.y0 - margen, caja.x1 + margen, caja.y1 + margen};
    Rect area = rect_interseca(rect_interseca(caja, e->clip), rect_destino(d));
    if (rect_vacio_p(area)) return;
    marcar_sucio(d, area);
    Color c = color_con_alfa(color, opacidad);
    int n = bandas_para(d, area);
    if (n <= 1) {
        Pintor *p = pincel_preparar(d, e, c, grosor, guion, nguion, fase,
                                   rect_trasladar(area, -d->origen.x, -d->origen.y));
        if (p) pintor_trazar(p, r);
        return;
    }
    TareaBanda t;
    t.lienzo = d->destino;
    t.ruta = r;
    t.regla = REGLA_NO_CERO;
    t.color = c;
    t.m = matriz_lienzo(d, e);
    t.recorte = rect_trasladar(area, -d->origen.x, -d->origen.y);
    t.alto_banda = (area.y1 - area.y0) / (double)n;
    t.grosor = grosor;
    t.guion = guion;
    t.nguion = nguion;
    t.fase = fase;
    pool_paralelo(d->pool, banda_trazar, &t, n);
}

// Recorta con la ruta `r` interpretada con la matriz `m` (usuario -> dispositivo).
static void recortar_con(DispositivoAnacleto *d, Estado *e, const Ruta *r, int regla, Matriz m) {
    if (!d->destino || !r) return;
    e->clip = rect_interseca(e->clip, caja_transformada(ruta_caja(r), m));
    if (rect_vacio_p(e->clip)) return;
    Pintor *p = d->pincel;
    if (!p) return;
    pintor_matriz(p, matriz_mul(traslacion(-d->origen.x, -d->origen.y), m));
    pintor_clip_rect(p, rect_trasladar(rect_interseca(e->clip, rect_destino(d)),
                                    -d->origen.x, -d->origen.y));
    clip_ruta(p, r, regla);
}

static void recortar(Dispositivo *base, const Ruta *r, int regla) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    Estado *e = estado_actual(d);
    recortar_con(d, e, r, regla, e->ctm);
}

// ------------------------------------------------------------------ texto

// Área de tinta de un glifo: suma de las áreas con signo de sus contornos. Los
// agujeros van al revés, así que restan solos.
typedef struct {
    double area;
} AreaTinta;

static void area_subcamino(void *ctx, const Punto *puntos, int n) {
    AreaTinta *a = (AreaTinta *)ctx;
    if (n < 3) return;
    double s = 0;
    for (int i = 0; i + 1 < n; i++) s += puntos[i].x * puntos[i + 1].y - puntos[i + 1].x * puntos[i].y;
    s += puntos[n - 1].x * puntos[0].y - puntos[0].x * puntos[n - 1].y;
    a->area += s * 0.5;
}

static double area_firmada(const Ruta *r) {
    AreaTinta a = {0};
    ruta_recorrer(r, area_subcamino, &a);
    return a.area;
}

// Glifo menor que un píxel: se pinta su caja con alfa igual a la cobertura de
// tinta. El propio suavizado del rasterizador escala por lo que ocupa la caja
// dentro del píxel, así que el resultado es el área de tinta.
static void glifo_tinta(DispositivoAnacleto *d, const Ruta *g, Matriz gm, Rect caja,
                        Color c, const Estado *e) {
    double caja_area = (caja.x1 - caja.x0) * (caja.y1 - caja.y0);
    if (!(caja_area > 0)) return;
    double cobertura = fabs(area_firmada(g)) / caja_area;
    if (cobertura > 1) cobertura = 1;
    if (!(cobertura > 0)) return;
    Rect recorte = rect_interseca(caja_transformada(caja, gm), e->clip);
    if (rect_vacio_p(recorte)) return;
    Ruta *rect = ruta_nueva();
    if (!rect) return;
    ruta_mover(rect, caja.x0, caja.y0);
    ruta_linea(rect, caja.x1, caja.y0);
    ruta_linea(rect, caja.x1, caja.y1);
    ruta_linea(rect, caja.x0, caja.y1);
    ruta_cerrar(rect);
    Pintor *p = d->pincel;
    if (p) {
        pintor_matriz(p, matriz_mul(traslacion(-d->origen.x, -d->origen.y), gm));
        pintor_color_relleno(p, color_con_alfa(c, cobertura)); pintor_color_trazo(p, color_con_alfa(c, cobertura));
        pintor_clip_rect(p, rect_trasladar(recorte, -d->origen.x, -d->origen.y));
        pintor_rellenar(p, rect, REGLA_NO_CERO);
        marcar_sucio(d, recorte);
    }
    ruta_libre(rect);
}

// Glifo de tamaño normal: relleno y/o trazo con el estado actual.
static void glifo_pintar(DispositivoAnacleto *d, const Ruta *g, Matriz gm, Rect dev,
                         Color c, const Estado *e, int rellena, int traza) {
    Rect recorte = rect_interseca(rect_interseca(dev, e->clip), rect_destino(d));
    if (rect_vacio_p(recorte)) return;
    Pintor *p = d->pincel;
    if (!p) return;
    pintor_matriz(p, matriz_mul(traslacion(-d->origen.x, -d->origen.y), gm));
    pintor_clip_rect(p, rect_trasladar(recorte, -d->origen.x, -d->origen.y));
    if (rellena) {
        pintor_color_relleno(p, c); pintor_color_trazo(p, c);
        pintor_rellenar(p, g, REGLA_NO_CERO);
    }
    if (traza) {
        pintor_color_relleno(p, c); pintor_color_trazo(p, c);
        pintor_grosor(p, e->grosor);
        pintor_guion(p, e->guion, e->nguion, e->fase);
        pintor_trazar(p, g);
    }
    marcar_sucio(d, recorte);
}

// `m` lleva del espacio de texto al de dispositivo (el intérprete ya la compuso
// con la CTM). `glifos` ya vienen decodificados.
static void texto(Dispositivo *base, Fuente *f, const unsigned *glifos, size_t n,
                  Matriz m, Color color, double opacidad, int modo_render) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    Estado *e = estado_actual(d);
    if (!d->destino || !f || !glifos || n == 0) return;
    int rellena = (modo_render & 1) != 0;
    int traza = (modo_render & 2) != 0;
    int recorta = (modo_render & 4) != 0;
    if (!rellena && !traza && !recorta) return;  // modo 3: invisible
    Color c = color_con_alfa(color, opacidad);
    Ruta *clip = recorta ? ruta_nueva() : NULL;
    double avance = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned glifo = glifos[i];
        double av = fuente_avance(f, glifo);
        Ruta *contorno = fuente_glifo(f, glifo);
        if (contorno) {
            Matriz gm = matriz_mul(m, traslacion(avance, 0));
            Rect caja = ruta_caja(contorno);
            Rect dev = caja_transformada(caja, gm);
            if (!rect_vacio_p(dev)) {
                if (rellena || traza) {
                    if ((dev.x1 - dev.x0) < 1 && (dev.y1 - dev.y0) < 1)
                        glifo_tinta(d, contorno, gm, caja, c, e);
                    else
                        glifo_pintar(d, contorno, gm, dev, c, e, rellena, traza);
                }
                if (clip) ruta_anexar_transformada(clip, contorno, gm);
            }
        }
        avance += av;
    }
    if (clip) {
        recortar_con(d, e, clip, REGLA_NO_CERO, matriz_identidad());
        ruta_libre(clip);
    }
}

// ------------------------------------------------------------------ imagen, sombreado y patrón

static void imagen(Dispositivo *base, const PdfObj *obj, Matriz m) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    Estado *e = estado_actual(d);
    if (!d->destino || !d->doc || !obj) return;
    Rect unidad = {0, 0, 1, 1};
    Rect area = rect_interseca(rect_interseca(caja_transformada(unidad, matriz_mul(e->ctm, m)), e->clip),
                               rect_destino(d));
    if (rect_vacio_p(area)) return;
    marcar_sucio(d, area);
    imagen_dibujar(d->doc, obj, d->destino, matriz_mul(matriz_lienzo(d, e), m),
                   rect_trasladar(area, -d->origen.x, -d->origen.y));
}

static void sombreado(Dispositivo *base, const PdfObj *obj, Matriz m) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    Estado *e = estado_actual(d);
    if (!d->destino || !d->doc || !obj) return;
    Rect area = rect_interseca(e->clip, rect_destino(d));
    if (rect_vacio_p(area)) return;
    SombraDef *s = sombra_leer(d->doc, obj);
    if (!s) return;
    marcar_sucio(d, area);
    sombra_dibujar(d->destino, s, matriz_mul(matriz_lienzo(d, e), m),
                   rect_trasladar(area, -d->origen.x, -d->origen.y), NULL, NULL);
    sombra_libre(s);
}

void dispositivo_rellenar_patron(Dispositivo *base, const Ruta *r, int regla,
                                const PatronDef *p, Matriz m) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    Estado *e = estado_actual(d);
    if (!d->destino || !r || !p) return;
    Rect area = rect_interseca(rect_interseca(caja_transformada(ruta_caja(r), e->ctm), e->clip),
                               rect_destino(d));
    if (rect_vacio_p(area)) return;
    marcar_sucio(d, area);
    patron_pintar(d->destino, p, matriz_mul(matriz_lienzo(d, e), m), r, regla,
                  rect_trasladar(area, -d->origen.x, -d->origen.y), base);
}

// ------------------------------------------------------------------ grupos

static void grupo_inicio(Dispositivo *base, ModoFusion modo, const Lienzo *mascara, Rect caja) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    size_t estado_n = d->n_estado;
    dispositivo_guardar(base);
    Estado *e = estado_actual(d);
    e->clip = rect_interseca(e->clip, caja);

    Grupo g;
    memset(&g, 0, sizeof g);
    g.anterior = d->destino;
    g.origen_anterior = d->origen;
    g.modo = modo;
    g.mascara = mascara;
    g.sucio = rect_vacio();
    g.sucio_anterior = d->sucio;
    g.estado_n = estado_n;

    // Sin modo de fusión ni máscara el grupo no aísla: se pinta sobre el
    // destino y sus pintadas ya ensucian la zona del padre.
    int aislar = modo != FUSION_NORMAL || mascara != NULL;
    if (aislar && d->destino && !rect_vacio_p(e->clip)) {
        Rect area = rect_pixeles(rect_interseca(e->clip, rect_destino(d)));
        int ancho = pixeles_de(area.x1 - area.x0);
        int alto = pixeles_de(area.y1 - area.y0);
        if (!rect_vacio_p(area) && ancho > 0 && alto > 0) {
            Lienzo *l = lienzo_tomar(d, ancho, alto);
            if (l) {
                g.lienzo = l;
                g.area = area;
                d->destino = l;
                d->origen = (Punto){area.x0, area.y0};
                d->sucio = rect_vacio();
            }
        }
    }

    if (!grupo_empujar(d, &g)) {
        if (g.lienzo) {
            d->destino = g.anterior;
            d->origen = g.origen_anterior;
            d->sucio = g.sucio_anterior;
            lienzo_devolver(d, g.lienzo, g.sucio);
        }
        dispositivo_restaurar(base);
    }
}

static void grupo_fin(Dispositivo *base) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d->n_grupos == 0) return;
    Grupo g = d->grupos[--d->n_grupos];
    if (g.lienzo) {
        Rect sucio_grupo = d->sucio;
        d->destino = g.anterior;
        d->origen = g.origen_anterior;
        Rect en_padre = rect_vacio();
        if (d->destino) {
            en_padre = rect_interseca(rect_trasladar(g.area, -g.origen_anterior.x, -g.origen_anterior.y),
                                     rect_lienzo(d->destino));
            if (!rect_vacio_p(en_padre))
                trans_componer(d->destino, g.lienzo, g.modo, g.mascara, en_padre);
        }
        // La zona compuesta también ensucia el lienzo del padre.
        d->sucio = rect_union(g.sucio_anterior, en_padre);
        lienzo_devolver(d, g.lienzo, sucio_grupo);
    }
    while (d->n_estado > g.estado_n) dispositivo_restaurar(base);
}

// ------------------------------------------------------------------ vtable y creación

static const Dispositivo VTABLE = {
    .rellenar = rellenar,
    .trazar = trazar,
    .recortar = recortar,
    .texto = texto,
    .imagen = imagen,
    .sombreado = sombreado,
    .grupo_inicio = grupo_inicio,
    .grupo_fin = grupo_fin,
};

Dispositivo *dispositivo_nuevo(Lienzo *lienzo, Pool *pool) {
    DispositivoAnacleto *d = a_calloc(1, sizeof *d);
    if (!d) return NULL;
    d->base = VTABLE;
    d->lienzo = lienzo;
    d->destino = lienzo;
    d->origen = (Punto){0, 0};
    d->pool = pool;
    d->sucio = rect_vacio();
    d->pincel = pintor_nuevo(d->destino);
    if (!d->pincel || !estado_empujar(d)) {
        dispositivo_libre(&d->base);
        return NULL;
    }
    return &d->base;
}

void dispositivo_libre(Dispositivo *base) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    for (int i = 0; i < d->n_libres; i++) lienzo_libre(d->libres[i].lienzo);
    free(d->libres);
    free(d->estado);
    free(d->grupos);
    free(d->guiones);
    if (d->pincel) pintor_libre(d->pincel);
    free(d);
}

// ------------------------------------------------------------------ estado

void dispositivo_documento(Dispositivo *base, PdfDoc *doc) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d) d->doc = doc;
}

void dispositivo_matriz(Dispositivo *base, Matriz m) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    Estado *e = estado_actual(d);
    e->ctm = matriz_mul(e->ctm, m);
}

void dispositivo_color_relleno(Dispositivo *base, Color c) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d) estado_actual(d)->relleno = c;
}

void dispositivo_color_trazo(Dispositivo *base, Color c) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d) estado_actual(d)->trazo = c;
}

void dispositivo_grosor(Dispositivo *base, double grosor) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d) estado_actual(d)->grosor = grosor;
}

void dispositivo_guion(Dispositivo *base, const double *guion, int n, double fase) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    Estado *e = estado_actual(d);
    e->guion = guion_guardar(d, guion, n);
    e->nguion = e->guion ? n : 0;
    e->fase = fase;
}

void dispositivo_opacidad(Dispositivo *base, double relleno, double trazo) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    Estado *e = estado_actual(d);
    e->opacidad_relleno = relleno;
    e->opacidad_trazo = trazo;
}

void dispositivo_fuente(Dispositivo *base, Fuente *f, double tamano) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    Estado *e = estado_actual(d);
    e->fuente = f;
    e->tamano = tamano;
}

void dispositivo_modo_render(Dispositivo *base, int modo) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d) estado_actual(d)->modo_render = modo;
}
