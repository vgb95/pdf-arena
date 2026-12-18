#!/bin/sh
# Laboratorio de Anacleto: una ronda de la arena con los monstruos reales, en
# un runner de GitHub Actions (nunca en la máquina del usuario).
#
#   sh medir/adaptadores/anacleto/pruebas/laboratorio.sh           # ronda completa
#   sh medir/adaptadores/anacleto/pruebas/laboratorio.sh --rapido  # para probar el script
#
# La ronda completa:
#   1. Compila MuPDF 1.28.7 y lectores/bin/mupdf si faltan (dibujo.sh mupdf).
#   2. Compila lectores/bin/anacleto (dibujo.sh anacleto).
#   3. Genera los nueve monstruos completos con generar.py todos, con una
#      semilla nueva al azar (o la de SEMILLA) que queda apuntada en el resumen.
#   4. Mide solo a Anacleto: medir/arena.py medir --lectores anacleto --limite
#      300. Los resultados se añaden a medir/resultados.jsonl (no se sube al
#      repositorio: se deja como artefacto) y los PPM van a out/medidas/.
#   5. Escribe out/resumen-lab.txt con los tiempos por sesión, el estado y los
#      PPM.
#
# Nada nuevo se versiona: los logs y una copia de resultados.jsonl quedan en
# out/laboratorio/. En CI, sube out/ como artefacto.
#
# Coste: la ronda completa son horas. Compilar MuPDF son minutos; generar los
# nueve monstruos, unos 3 min y unos 3 GB; y medir 12 sesiones con --limite 300,
# hasta una hora solo en la medición. Da al job un timeout generoso (6 h).
# --rapido salta MuPDF (la medición solo usa a Anacleto), genera variantes
# pequeñas de los nueve y mide solo la portada con --limite 60: minutos.
# Ojo: --rapido sobrescribe out/singularidad_*.pdf con las variantes pequeñas.
#
# Se compila sin sanitizadores (ANACLETO_SANEAR=0): distorsionan los tiempos.
# Necesita cc, make, curl y tar (MuPDF) y python3 con numpy (generar.py y
# arena.py). Variables: PYTHON (intérprete) y SEMILLA (por defecto, al azar).
set -u

raiz=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd) || exit 1
pruebas="$raiz/medir/adaptadores/anacleto/pruebas"
dibujo="$pruebas/dibujo.sh"
generar="$raiz/generar.py"
arena="$raiz/medir/arena.py"
resultados="$raiz/medir/resultados.jsonl"
salida="$raiz/out"
medidas="$salida/medidas"
trabajo="$salida/laboratorio"
resumen="$salida/resumen-lab.txt"
python=${PYTHON:-python3}
rapido=0

uso() {
    cat <<'FIN'
uso: laboratorio.sh [--rapido] [-h|--ayuda]

Ronda de laboratorio de Anacleto contra los PDFs reales de la arena: compila,
genera los nueve monstruos y mide solo a Anacleto con medir/arena.py.

  --rapido     variantes pequeñas, sin MuPDF y solo la portada (minutos, para
               probar este script); sobrescribe out/singularidad_*.pdf
  -h, --ayuda  esta ayuda

El resumen queda en out/resumen-lab.txt; los resultados, en
medir/resultados.jsonl (artefacto de CI, no se sube al repositorio).
Variables: PYTHON (intérprete, python3 por defecto) y SEMILLA (por defecto,
una nueva al azar).
Pensado para el runner de GitHub Actions, nunca para la máquina del usuario.
FIN
}

while [ $# -gt 0 ]; do
    case "$1" in
        --rapido) rapido=1 ;;
        -h | --ayuda)
            uso
            exit 0
            ;;
        *)
            echo "Opción desconocida: $1" >&2
            uso >&2
            exit 2
            ;;
    esac
    shift
done

for fichero in "$dibujo" "$generar" "$arena"; do
    [ -f "$fichero" ] || {
        echo "Falta $fichero." >&2
        exit 1
    }
done
command -v "$python" >/dev/null 2>&1 || {
    echo "No hay $python (PYTHON para elegir el intérprete)." >&2
    exit 1
}
"$python" -c 'import numpy' >/dev/null 2>&1 || {
    echo "Falta numpy: $python -m pip install numpy" >&2
    exit 1
}

if [ "$rapido" -eq 1 ]; then
    modo=rapido
    limite=60
    sesiones=portada
    # Variantes pequeñas: generar.py solo aplica cada bandera a su monstruo.
    generar_extra="--profundidad 4 --curvas 40 --niveles 4 --profundo 6 --lado 1500 --paginas 1000 --fractal-pagina 3 --objstm 100 --rejilla 150 --pisos 8 --iteraciones 200 --lineas 100 --agujas 5000"
else
    modo=completo
    limite=300
    sesiones=
    generar_extra=
fi

# Semilla de la ronda: SEMILLA o una nueva al azar, como la de generar.py.
semilla=${SEMILLA:-}
if [ -z "$semilla" ]; then
    semilla=$("$python" -c 'import secrets; print(secrets.randbelow(10 ** 9))' 2>/dev/null)
fi
case $semilla in
    '' | *[!0-9]*)
        echo "Semilla inválida: '$semilla' (SEMILLA debe ser un entero)." >&2
        exit 1
        ;;
esac

mkdir -p "$salida" "$trabajo" "$medidas" || exit 1
marca="$trabajo/inicio"
: > "$marca" || exit 1
log_generar="$trabajo/generar.log"
log_arena="$trabajo/arena.log"
nuevas="$trabajo/nuevas.jsonl"
resultados_lab="$trabajo/resultados.jsonl"

{
    echo "Laboratorio de Anacleto · ronda $modo"
    echo "  inicio:  $(date -u '+%Y-%m-%d %H:%M UTC')"
    echo "  sistema: $(uname -s) $(uname -m)"
    echo "  semilla: $semilla"
    echo "  generar: $python generar.py todos --semilla $semilla $generar_extra"
    echo "  límite:  $limite s por sesión"
} > "$resumen"

# ------------------------------------------------------------------ compilación
inicio=$(date +%s)
if [ "$rapido" -eq 0 ]; then
    echo "== MuPDF 1.28.7 y lectores/bin/mupdf =="
    if ! sh "$dibujo" mupdf; then
        echo "Fallo con MuPDF (dibujo.sh mupdf)." >&2
        echo "Fallo con MuPDF: ronda abortada." >> "$resumen"
        exit 1
    fi
fi
echo "== lectores/bin/anacleto =="
if ! ANACLETO_SANEAR=0 sh "$dibujo" anacleto; then
    echo "Fallo compilando Anacleto (dibujo.sh anacleto)." >&2
    echo "Fallo compilando Anacleto: ronda abortada." >> "$resumen"
    exit 1
fi
compilacion=$(( $(date +%s) - inicio ))

# ------------------------------------------------------------------ generación
inicio=$(date +%s)
echo "== Los nueve monstruos (semilla $semilla) =="
# $generar_extra se parte a propósito: son banderas sueltas de generar.py.
# shellcheck disable=SC2086
if ! "$python" "$generar" todos --semilla "$semilla" $generar_extra > "$log_generar" 2>&1; then
    cat "$log_generar"
    echo "Fallo generando los monstruos (log: $log_generar)." >&2
    echo "Fallo generando los monstruos: ronda abortada." >> "$resumen"
    exit 1
fi
cat "$log_generar"
generacion=$(( $(date +%s) - inicio ))

# ------------------------------------------------------------------ medición
# arena.py escribe los PPM y los logs de cada sesión en out/medidas y añade una
# línea por sesión a medir/resultados.jsonl.
inicio=$(date +%s)
lineas_antes=
if [ -f "$resultados" ]; then
    lineas_antes=$(wc -l < "$resultados" | tr -d ' ')
fi
case ${lineas_antes:-} in
    '' | *[!0-9]*) lineas_antes=0 ;;
esac

echo "== Arena: Anacleto, límite $limite s =="
if [ "$rapido" -eq 1 ]; then
    set -- medir --lectores anacleto --limite "$limite" --sesiones "$sesiones"
else
    set -- medir --lectores anacleto --limite "$limite"
fi
if "$python" "$arena" "$@" > "$log_arena" 2>&1; then
    estado_arena=0
else
    estado_arena=$?
fi
cat "$log_arena"
medicion=$(( $(date +%s) - inicio ))

# Resultados de esta ronda (lo anterior del fichero es de otras rondas) y una
# copia del JSONL completo para el artefacto.
if [ -f "$resultados" ]; then
    if ! tail -n "+$((lineas_antes + 1))" "$resultados" > "$nuevas"; then
        : > "$nuevas"
    fi
    cp "$resultados" "$resultados_lab" 2>/dev/null || true
else
    : > "$nuevas"
fi

# ------------------------------------------------------------------ resumen
find "$medidas" -name 'anacleto_*.ppm' -newer "$marca" | sort > "$trabajo/ppm.txt"
{
    echo
    echo "Fases"
    echo "  compilación: $compilacion s"
    echo "  generación:  $generacion s"
    echo "  medición:    $medicion s"
    echo
    echo "Generación (generar.py)"
    sed 's/^/  /' "$log_generar"
    echo
    echo "Medición (medir/arena.py)"
    sed 's/^/  /' "$log_arena"
    echo
    echo "Estados de esta ronda"
    for estado in ok limite error memoria; do
        n=$(grep -c "\"estado\": \"$estado\"" "$nuevas" 2>/dev/null || true)
        echo "  $estado: ${n:-0}"
    done
    echo
    echo "PPM de esta ronda (out/medidas)"
    if [ -s "$trabajo/ppm.txt" ]; then
        while IFS= read -r ppm; do
            echo "  $(basename "$ppm") ($(wc -c < "$ppm" | tr -d ' ') bytes)"
        done < "$trabajo/ppm.txt"
    else
        echo "  (ninguno)"
    fi
    echo
    echo "Fin: $(date -u '+%Y-%m-%d %H:%M UTC')"
    echo "Resultados: medir/resultados.jsonl (artefacto; copia en $resultados_lab)"
} >> "$resumen"

if [ "$estado_arena" -ne 0 ]; then
    echo "La arena terminó con código $estado_arena (log: $log_arena)." >&2
    exit "$estado_arena"
fi
if grep -q '"estado": "ok"' "$nuevas" 2>/dev/null; then
    echo "Laboratorio terminado: $resumen"
    exit 0
fi
echo "Ninguna sesión terminó bien: ver $resumen" >&2
exit 1
