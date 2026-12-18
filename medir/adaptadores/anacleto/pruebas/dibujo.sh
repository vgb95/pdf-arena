#!/bin/sh
# Dibujo de Anacleto contra MuPDF en variantes pequeñas de los monstruos.
#
# Pensado para el runner de GitHub Actions (macOS), nunca para la máquina del
# usuario: compila MuPDF, compila los adaptadores, genera PDFs y los dibuja.
# Compila lo que falte, prepara out/ y ejecuta medir/test_anacleto.py --generar,
# que genera cada monstruo en pequeño y compara los PPM de Anacleto con los de
# MuPDF.
#
#   sh medir/adaptadores/anacleto/pruebas/dibujo.sh            # todo
#   sh medir/adaptadores/anacleto/pruebas/dibujo.sh mupdf      # MuPDF y lectores/bin/mupdf
#   sh medir/adaptadores/anacleto/pruebas/dibujo.sh anacleto   # lectores/bin/anacleto
#   sh medir/adaptadores/anacleto/pruebas/dibujo.sh probar     # out/ y el arnés
#
# Necesita cc, make, curl y tar (MuPDF 1.28.7 se descarga si falta) y numpy
# para generar.py.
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
trabajos=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)

echo "Anacleto: dibujo contra MuPDF en variantes pequeñas de los monstruos"
echo "  raíz: $raiz"

# MuPDF 1.28.7 (tarball oficial, versión fija) y lectores/bin/mupdf, si faltan.
compilar_mupdf() {
    if [ ! -f "$mupdf_fuente/build/release/libmupdf.a" ] ||
       [ ! -f "$mupdf_fuente/build/release/libmupdf-third.a" ]; then
        if [ ! -f "$mupdf_fuente/Makefile" ]; then
            echo "MuPDF $mupdf_version: descargando $mupdf_url"
            mkdir -p "$(dirname "$mupdf_fuente")"
            curl -fL --retry 3 --retry-delay 2 -o "$mupdf_fuente.tar.gz" "$mupdf_url"
            tar -xzf "$mupdf_fuente.tar.gz" -C "$(dirname "$mupdf_fuente")"
            rm -f "$mupdf_fuente.tar.gz"
        fi
        echo "MuPDF $mupdf_version: compilando bibliotecas con $trabajos trabajos (tarda unos minutos)"
        make -C "$mupdf_fuente" -j"$trabajos" build=release HAVE_X11=no HAVE_GLUT=no libs
    fi
    if [ ! -x "$bin/mupdf" ]; then
        echo "Adaptador de referencia: compilando lectores/bin/mupdf"
        mkdir -p "$bin"
        $cc -O2 -Wall -I "$adaptadores" -I "$mupdf_fuente/include" \
            "$adaptadores/mupdf.c" \
            "$mupdf_fuente/build/release/libmupdf.a" \
            "$mupdf_fuente/build/release/libmupdf-third.a" \
            -lm -o "$bin/mupdf"
    fi
    echo "MuPDF y lectores/bin/mupdf listos."
}

# lectores/bin/anacleto. Todavía puede fallar mientras falten módulos (por
# ejemplo src/pdf.c y el dispositivo de dibujo): el llamador decide si sigue.
compilar_anacleto() {
    if [ -x "$bin/anacleto" ]; then
        echo "lectores/bin/anacleto ya existe; no se recompila."
        return 0
    fi
    echo "Anacleto: compilando lectores/bin/anacleto con $cc"
    mkdir -p "$bin"
    enlace="-lm"
    if [ "$(uname -s)" = Linux ]; then
        enlace="$enlace -pthread"
    fi
    # El adaptador y todos los módulos de src/ se enlazan juntos.
    # shellcheck disable=SC2086
    $cc -std=c11 -O2 -Wall -Wextra \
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

# out/ y el arnés. El resumen queda en out/resumen.txt y, si algo falla, se
# guardan PPM de la página 1 en out/ppm/.
probar() {
    mkdir -p "$raiz/out"
    resumen="$raiz/out/resumen.txt"
    echo "Arnés de dibujo ($(date -u '+%Y-%m-%d %H:%M UTC'))" > "$resumen"
    estado=0
    "$python" "$raiz/medir/test_anacleto.py" --generar >> "$resumen" 2>&1 || estado=$?
    cat "$resumen"
    if [ "$estado" -ne 0 ]; then
        echo "El arnés falló: se guardan PPM de la página 1 en out/ppm/."
        volcar_ppm
    fi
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
