#!/bin/sh
# Dibujo de Anacleto contra MuPDF en variantes pequeñas de los monstruos.
#
# Pensado para el runner de GitHub Actions (macOS y Linux), nunca para la
# máquina del usuario: compila MuPDF, compila los adaptadores, genera PDFs y los
# dibuja. Compila lo que falte, prepara out/ y ejecuta
# medir/test_anacleto.py --generar, que genera cada monstruo en pequeño y
# compara los PPM de Anacleto con los de MuPDF.
#
# Cada corrida estrena semilla: al arnés no se le pasa --semilla, así que
# generar.py elige una nueva al azar por monstruo. Las variantes anteriores se
# borran para que se regeneren (el arnés solo genera las que faltan) y la
# semilla de cada una se apunta en el resumen. Si existe $GITHUB_STEP_SUMMARY
# (GitHub Actions), el resumen también se publica ahí.
#
#   sh medir/adaptadores/anacleto/pruebas/dibujo.sh            # todo
#   sh medir/adaptadores/anacleto/pruebas/dibujo.sh mupdf      # MuPDF y lectores/bin/mupdf
#   sh medir/adaptadores/anacleto/pruebas/dibujo.sh anacleto   # lectores/bin/anacleto
#   sh medir/adaptadores/anacleto/pruebas/dibujo.sh probar     # out/ y el arnés
#
# Necesita cc, make, curl y tar (MuPDF 1.28.7 se descarga si falta) y numpy
# para generar.py. En Linux, cc y make son los del sistema (build-essential);
# en macOS, los de las Command Line Tools de Xcode.
set -eu

raiz=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
adaptadores="$raiz/medir/adaptadores"
anacleto="$adaptadores/anacleto"
bin="$raiz/lectores/bin"
mupdf_version=1.28.7
mupdf_fuente="$raiz/lectores/mupdf/mupdf-$mupdf_version-source"
mupdf_url="https://mupdf.com/downloads/archive/mupdf-$mupdf_version-source.tar.gz"
cc=${CC:-cc}          # puede traer banderas: "$cc" se parte a propósito
python=${PYTHON:-python3}
# Núcleos: getconf está en macOS y en Linux; si no da un número, dos.
trabajos=$(getconf _NPROCESSORS_ONLN 2>/dev/null || true)
case $trabajos in
    '' | *[!0-9]*) trabajos=2 ;;
esac

# Bibliotecas y estándar al compilar: en Linux, pthread se pide aparte (en
# macOS va dentro de libSystem) y -std=c11 esconde las funciones POSIX y BSD
# (sigaction, clock_gettime, pthread_barrier, MAP_ANON...) salvo que se pidan
# con _DEFAULT_SOURCE; en macOS los headers ya las exponen y no hace falta.
enlace_extra=""
posix_extra=""
if [ "$(uname -s)" = Linux ]; then
    enlace_extra="-pthread"
    posix_extra="-D_DEFAULT_SOURCE"
fi

echo "Anacleto: dibujo contra MuPDF en variantes pequeñas de los monstruos"
echo "  raíz: $raiz"
echo "  sistema: $(uname -s) $(uname -m), $trabajos trabajo(s)"

# MuPDF 1.28.7 (tarball oficial, versión fija) y lectores/bin/mupdf, si faltan.
compilar_mupdf() {
    if [ ! -f "$mupdf_fuente/build/release/libmupdf.a" ] ||
       [ ! -f "$mupdf_fuente/build/release/libmupdf-third.a" ]; then
        if [ ! -f "$mupdf_fuente/Makefile" ]; then
            echo "MuPDF $mupdf_version: descargando $mupdf_url"
            mkdir -p "$(dirname "$mupdf_fuente")"
            if command -v curl >/dev/null 2>&1; then
                curl -fL --retry 3 --retry-delay 2 -o "$mupdf_fuente.tar.gz" "$mupdf_url"
            else
                wget -O "$mupdf_fuente.tar.gz" "$mupdf_url"
            fi
            tar -xzf "$mupdf_fuente.tar.gz" -C "$(dirname "$mupdf_fuente")"
            rm -f "$mupdf_fuente.tar.gz"
        fi
        echo "MuPDF $mupdf_version: compilando bibliotecas con $trabajos trabajos (tarda unos minutos)"
        make -C "$mupdf_fuente" -j"$trabajos" build=release HAVE_X11=no HAVE_GLUT=no libs
    fi
    if [ ! -x "$bin/mupdf" ]; then
        echo "Adaptador de referencia: compilando lectores/bin/mupdf"
        mkdir -p "$bin"
        # shellcheck disable=SC2086
        $cc -O2 -Wall -I "$adaptadores" -I "$mupdf_fuente/include" \
            "$adaptadores/mupdf.c" \
            "$mupdf_fuente/build/release/libmupdf.a" \
            "$mupdf_fuente/build/release/libmupdf-third.a" \
            -lm $enlace_extra -o "$bin/mupdf"
    fi
    echo "MuPDF y lectores/bin/mupdf listos."
}

# lectores/bin/anacleto. Todavía puede fallar mientras falten módulos o el
# dispositivo de dibujo: el llamador decide si sigue.
compilar_anacleto() {
    # ANACLETO_SANEAR=1 compila con ASan+UBSan para cazar corrupciones de
    # montículo en el dibujo: el informe sale en el log del arnés.
    sanear=${ANACLETO_SANEAR:-0}
    if [ "$sanear" != 1 ] && [ -x "$bin/anacleto" ]; then
        echo "lectores/bin/anacleto ya existe; no se recompila."
        return 0
    fi
    echo "Anacleto: compilando lectores/bin/anacleto con $cc"
    mkdir -p "$bin"
    enlace="-lm $enlace_extra"
    banderas_san=
    if [ "$sanear" = 1 ]; then
        banderas_san="-fsanitize=address,undefined -fno-omit-frame-pointer -g"
        enlace="$enlace $banderas_san"
        echo "  con ASan y UBSan (ANACLETO_SANEAR=1)"
    fi
    # El adaptador y todos los módulos de src/ se enlazan juntos.
    # shellcheck disable=SC2086
    $cc -std=c11 -O2 -Wall -Wextra $posix_extra $banderas_san \
        -I "$adaptadores" -I "$anacleto/include" -I "$anacleto/src" \
        "$anacleto/anacleto.c" "$anacleto"/src/*.c \
        -o "$bin/anacleto" $enlace
    echo "lectores/bin/anacleto listo."
}

# PPM de la página 1 de cada variante que haya, con los dos lectores, para
# revisarlos cuando el arnés falla (el arnés dibuja en directorios temporales).
volcar_ppm() {
    destino="$raiz/out/ppm"
    mkdir -p "$destino"
    for pdf in "$raiz"/out/singularidad_*.peq.pdf; do
        [ -e "$pdf" ] || continue
        nombre=$(basename "$pdf" .peq.pdf)
        for lector in mupdf anacleto; do
            [ -x "$bin/$lector" ] || continue
            "$bin/$lector" "$pdf" 300 "$destino/${nombre}_${lector}" 1 \
                > "$destino/${nombre}_${lector}.log" 2>&1 || true
        done
    done
    echo "PPM en $destino"
}

# Semilla de cada variante, una por línea. generar.py la escribe como
# comentario '%semilla N' al principio del PDF (LC_ALL=C: el PDF no es texto).
anotar_semillas() {
    for pdf in "$raiz"/out/singularidad_*.peq.pdf; do
        [ -e "$pdf" ] || continue
        nombre=$(basename "$pdf" .peq.pdf)
        # Solo las primeras líneas: la cabecera del PDF.
        semilla=$(head -n 5 "$pdf" | LC_ALL=C sed -n 's/^%semilla //p' | head -n 1)
        echo "semilla ${nombre#singularidad_}: ${semilla:-desconocida}"
    done
}

# El resumen del job, en Markdown, cuando corre en GitHub Actions.
publicar_resumen() {
    [ -n "${GITHUB_STEP_SUMMARY:-}" ] || return 0
    {
        echo "## Anacleto · dibujo ($(uname -s) $(uname -m))"
        echo
        echo '```text'
        cat "$raiz/out/resumen.txt"
        echo '```'
    } >> "$GITHUB_STEP_SUMMARY"
}

# out/ y el arnés. El resumen (con la semilla de cada variante) queda en
# out/resumen.txt y en $GITHUB_STEP_SUMMARY; si algo falla, se guardan además
# PPM de la página 1 en out/ppm/.
probar() {
    mkdir -p "$raiz/out"
    resumen="$raiz/out/resumen.txt"
    # El arnés solo genera las variantes que faltan: se borran las de la
    # corrida anterior para que generar.py elija una semilla nueva.
    rm -f "$raiz"/out/singularidad_*.peq.pdf
    {
        echo "Arnés de dibujo ($(date -u '+%Y-%m-%d %H:%M UTC'))"
        echo "  sistema: $(uname -s) $(uname -m), $trabajos trabajo(s)"
    } > "$resumen"
    estado=0
    ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0} \
    UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1} \
    "$python" "$raiz/medir/test_anacleto.py" --generar >> "$resumen" 2>&1 || estado=$?
    echo "Semillas de esta corrida (nuevas al azar en cada ejecución):" >> "$resumen"
    anotar_semillas >> "$resumen"
    if [ "$estado" -ne 0 ]; then
        echo "El arnés falló: se guardan PPM de la página 1 en out/ppm/." >> "$resumen"
        volcar_ppm >> "$resumen" 2>&1
    fi
    cat "$resumen"
    publicar_resumen
    return "$estado"
}

modo=${1:-todo}
case "$modo" in
    mupdf)
        compilar_mupdf
        ;;
    anacleto)
        compilar_anacleto
        ;;
    probar)
        probar
        ;;
    todo)
        compilar_mupdf
        pendiente=0
        if ! compilar_anacleto; then
            pendiente=1
            echo "AVISO: Anacleto aún no compila; el arnés lo saltará."
        fi
        estado=0
        probar || estado=$?
        # Si Anacleto no se pudo compilar, el arnés no comprobó nada: que no
        # parezca un éxito.
        if [ "$pendiente" -ne 0 ] && [ "$estado" -eq 0 ]; then
            estado=1
        fi
        exit "$estado"
        ;;
    *)
        echo "uso: $0 [mupdf|anacleto|probar]" >&2
        exit 2
        ;;
esac
