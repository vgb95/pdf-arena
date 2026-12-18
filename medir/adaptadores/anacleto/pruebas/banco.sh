#!/bin/sh
# Banco de tiempos de las pruebas de Anacleto, para el runner de CI.
#
# Nunca en la máquina del usuario: compila todos los módulos y ejecuta cada
# prueba N veces. No abre PDFs grandes ni toca la arena.
#
#   sh medir/adaptadores/anacleto/pruebas/banco.sh
#   sh .../banco.sh --repeticiones 10 --base out/banco/banco.tsv
#
# Deja en --salida (out/banco por defecto):
#   banco.tsv      tabla reutilizable como --base
#   resumen.md     resumen en markdown
#   construccion/  objetos, binarios, muestras y registros de cada prueba
#
# Sale 1 si algún módulo no compila, alguna prueba no enlaza o algún binario
# falla al ejecutarse, y sigue con los demás. Avisa, sin fallar, si una prueba
# empeora más de un 15 % frente a la base.
#
# Variables: CC (compilador), REPETICIONES (N), SALIDA (directorio) y RELOJ
# (auto, date o time).
#
# ejecutar.sh no expone funciones: se repite aquí su bucle mínimo, con -O3 en
# vez de -O2 -g porque aquí se miden tiempos. $cc y $banderas se parten a
# propósito (CC puede traer banderas).
set -u

raiz=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd) || exit 1
repo=$(CDPATH= cd -- "$raiz/../../.." && pwd) || exit 1
cc=${CC:-cc}
banderas="-std=c11 -O3 -DANACLETO_PRUEBAS -Wall -Wextra"
repeticiones=${REPETICIONES:-5}
reloj=${RELOJ:-auto}
base=
salida=${SALIDA:-$repo/out/banco}

uso() {
    cat <<'FIN'
uso: banco.sh [--repeticiones N] [--base fichero.tsv] [--salida DIR]

Mide N veces (5 por defecto) cada prueba de pruebas/test_*.c, compilada con
-O3 y -DANACLETO_PRUEBAS, y escribe banco.tsv y resumen.md en DIR (out/banco
por defecto). Con --base compara las medianas con otra ejecución y avisa si
una prueba empeora más de un 15 %.

Variables: CC (compilador), REPETICIONES (N), SALIDA (DIR) y RELOJ (auto,
date o time). Pensado para el runner de CI, nunca para la máquina del usuario.
FIN
}

while [ $# -gt 0 ]; do
    case "$1" in
        --repeticiones)
            [ $# -ge 2 ] || { echo "Falta el valor de --repeticiones." >&2; exit 2; }
            repeticiones=$2
            shift 2
            ;;
        --base)
            [ $# -ge 2 ] || { echo "Falta el valor de --base." >&2; exit 2; }
            base=$2
            shift 2
            ;;
        --salida)
            [ $# -ge 2 ] || { echo "Falta el valor de --salida." >&2; exit 2; }
            salida=$2
            shift 2
            ;;
        -h|--ayuda)
            uso
            exit 0
            ;;
        *)
            echo "Opción desconocida: $1" >&2
            uso >&2
            exit 2
            ;;
    esac
done

case "$repeticiones" in
    ''|*[!0-9]*|0)
        echo "Las repeticiones deben ser un entero mayor que 0." >&2
        exit 2
        ;;
esac

case "$reloj" in
    auto|date|time) ;;
    *)
        echo "RELOJ debe ser auto, date o time." >&2
        exit 2
        ;;
esac

# Reloj: /usr/bin/time -p si existe (precisión de centésimas), o date +%s%N
# (nanosegundos, solo si la plataforma los da). RELOJ fuerza uno de los dos.
con_time=
usar_date=0
if [ "$reloj" = time ] || { [ "$reloj" = auto ] && [ -x /usr/bin/time ]; }; then
    if [ ! -x /usr/bin/time ]; then
        echo "No existe /usr/bin/time." >&2
        exit 1
    fi
    con_time=/usr/bin/time
else
    usar_date=1
    ahora=$(date +%s%N 2>/dev/null) || ahora=
    case "$ahora" in
        ''|*[!0-9]*) ahora= ;;
    esac
    if [ -z "$ahora" ] || [ "${#ahora}" -lt 13 ]; then
        echo "date +%s%N no da nanosegundos en este sistema; use RELOJ=time." >&2
        exit 1
    fi
fi

if [ "$usar_date" -eq 1 ]; then
    descripcion_reloj="date +%s%N (nanosegundos)"
else
    descripcion_reloj="/usr/bin/time -p (centésimas de segundo)"
fi

mkdir -p "$salida" || exit 1
salida=$(CDPATH= cd -- "$salida" && pwd) || exit 1

if [ -n "$base" ]; then
    [ -f "$base" ] || { echo "No existe la base: $base" >&2; exit 2; }
    base=$(CDPATH= cd -- "$(dirname -- "$base")" && pwd)/$(basename "$base")
fi

objetos=$salida/construccion
rm -rf "$objetos"
mkdir -p "$objetos/ejecucion" || exit 1
ejecucion=$objetos/ejecucion
tabla_cruda=$objetos/tabla.tsv
fallidas=$objetos/fallidas.txt
tab=$(printf '\t')
: > "$tabla_cruda"
: > "$fallidas"

compilador=$($cc --version 2>&1 | sed -n '1p')
[ -n "$compilador" ] || compilador=$cc

# Ejecuta $1 y deja en medida_us los microsegundos y en estado su código de
# salida. $2 es el fichero donde se guarda lo que escribe la prueba.
medir_una() {
    medida_us=
    if [ "$usar_date" -eq 1 ]; then
        antes=$(date +%s%N)
        "$1" >"$2" 2>&1
        estado=$?
        despues=$(date +%s%N)
        medida_us=$(( (despues - antes) / 1000 ))
    else
        "$con_time" -p -o "$2.tiempo" "$1" >"$2" 2>&1
        estado=$?
        medida_us=$(awk '
            /^real / {
                v = $2
                gsub(/,/, ".", v)
                ultimo = v
            }
            END { if (ultimo != "") printf "%.0f", ultimo * 1000000 }
        ' "$2.tiempo")
    fi
    return "$estado"
}

pruebas=0
medidas=0
fallos=0
compilados=0

echo "Anacleto: banco de tiempos en $raiz"
echo "  salida: $salida ($repeticiones repeticiones por prueba)"

# 1. Cada módulo de src/ se compila por separado, con optimización.
for fuente in "$raiz"/src/*.c; do
    [ -e "$fuente" ] || continue
    modulo=$(basename "$fuente" .c)
    if $cc $banderas -I "$raiz/include" -I "$raiz/src" -c "$fuente" \
            -o "$objetos/$modulo.o" 2> "$objetos/$modulo.log"; then
        compilados=$((compilados + 1))
    else
        echo "FALLO compilando src/$modulo.c (ver $objetos/$modulo.log)" >&2
        fallos=$((fallos + 1))
        echo "compilación: src/$modulo.c" >> "$fallidas"
    fi
done

if [ "$compilados" -eq 0 ]; then
    echo "No se compiló ningún módulo de src/." >&2
    exit 1
fi

enlace="-lm"
if [ "$(uname -s)" = Linux ]; then
    enlace="$enlace -pthread"
fi

cd "$ejecucion" || exit 1

# 2. Cada prueba se enlaza con todos los objetos; si eso falla, con el de su
#    módulo. Se mide N veces y se anota mediana, mínimo, máximo y variación.
for fuente in "$raiz"/pruebas/test_*.c; do
    [ -e "$fuente" ] || continue
    nombre=$(basename "$fuente" .c)
    modulo=${nombre#test_}
    binario=$objetos/$nombre
    pruebas=$((pruebas + 1))
    if $cc $banderas -I "$raiz/include" -I "$raiz/src" "$fuente" \
            "$objetos"/*.o -o "$binario" $enlace \
            2> "$objetos/$nombre.enlace.log"; then
        :
    elif [ -f "$objetos/$modulo.o" ] &&
         $cc $banderas -I "$raiz/include" -I "$raiz/src" "$fuente" \
             "$objetos/$modulo.o" -o "$binario" $enlace \
             2> "$objetos/$nombre.enlace.log"; then
        :
    else
        echo "FALLO enlazando pruebas/$nombre.c (ver $objetos/$nombre.enlace.log)" >&2
        fallos=$((fallos + 1))
        echo "enlace: $nombre" >> "$fallidas"
        continue
    fi

    muestras=$objetos/$nombre.muestras
    : > "$muestras"
    fallo_prueba=0
    intento=1
    while [ "$intento" -le "$repeticiones" ]; do
        if medir_una "$binario" "$objetos/$nombre.salida"; then
            case "$medida_us" in
                ''|*[!0-9]*)
                    echo "FALLO $nombre: tiempo ilegible en el intento $intento" >&2
                    fallo_prueba=1
                    break
                    ;;
                *)
                    echo "$medida_us" >> "$muestras"
                    ;;
            esac
        else
            echo "FALLO $nombre en el intento $intento/$repeticiones (código $estado)" >&2
            awk 'NR <= 40 { print "  " $0 }' "$objetos/$nombre.salida" >&2
            fallo_prueba=1
            break
        fi
        intento=$((intento + 1))
    done

    if [ "$fallo_prueba" -eq 0 ] && [ -s "$muestras" ]; then
        fila=$(sort -n "$muestras" | awk '
            { v[NR] = $1 + 0 }
            END {
                if (NR == 0) exit 1
                n = NR
                minimo = v[1]
                maximo = v[n]
                if (n % 2 == 1) mediana = v[(n + 1) / 2]
                else mediana = (v[n / 2] + v[n / 2 + 1]) / 2
                mediana = int(mediana + 0.5)
                if (mediana > 0) variacion = (maximo - minimo) / mediana * 100
                else variacion = 0
                printf "%.0f\t%.0f\t%.0f\t%.1f\t%d\n", mediana, minimo, maximo, variacion, n
            }')
        if [ -n "$fila" ]; then
            printf '%s\t%s\n' "$nombre" "$fila" >> "$tabla_cruda"
            medidas=$((medidas + 1))
        else
            fallos=$((fallos + 1))
            echo "medición: $nombre" >> "$fallidas"
        fi
    else
        fallos=$((fallos + 1))
        echo "ejecución: $nombre" >> "$fallidas"
    fi
done

# 3. Tabla ordenada por mediana y ficheros de salida.
tabla_ordenada=$objetos/tabla_ordenada.tsv
if [ -s "$tabla_cruda" ]; then
    sort -t "$tab" -k2,2n "$tabla_cruda" > "$tabla_ordenada"
else
    : > "$tabla_ordenada"
fi

{
    printf 'prueba\tmediana_us\tminimo_us\tmaximo_us\tvariacion_pct\tn\n'
    cat "$tabla_ordenada"
} > "$salida/banco.tsv"

avisos=$objetos/avisos.txt
: > "$avisos"
if [ -n "$base" ]; then
    awk -F "$tab" '
        FNR == NR {
            if ($1 != "prueba" && $1 !~ /^#/ && NF >= 2) base[$1] = $2
            next
        }
        ($1 in base) && base[$1] + 0 > 0 {
            cambio = ($2 - base[$1]) / base[$1] * 100
            if (cambio > 15) {
                printf "AVISO %s empeora %.1f %%: %.3f ms frente a %.3f ms de la base\n", \
                    $1, cambio, $2 / 1000, base[$1] / 1000
            }
        }
    ' "$base" "$tabla_ordenada" > "$avisos"
fi
cat "$avisos" >&2

echo
printf '%-30s %12s %12s %12s %9s\n' "prueba" "mediana" "mínimo" "máximo" "variación"
awk -F "$tab" '{ printf "%-30s %12.3f %12.3f %12.3f %8.1f %%\n", $1, $2 / 1000, $3 / 1000, $4 / 1000, $5 }' "$tabla_ordenada"
echo
echo "Tiempos en ms. TSV: $salida/banco.tsv. Resumen: $salida/resumen.md."

{
    echo "# Banco de tiempos de Anacleto"
    echo
    echo "- Fecha: $(date -u '+%Y-%m-%d %H:%M UTC')"
    echo "- Máquina: $(uname -sm)"
    echo "- Compilador: $compilador"
    echo "- Repeticiones por prueba: $repeticiones"
    echo "- Reloj: $descripcion_reloj"
    if [ -n "$base" ]; then
        echo "- Base: \`$base\`"
    else
        echo "- Base: ninguna"
    fi
    echo
    echo "| Prueba | Mediana (ms) | Mínimo (ms) | Máximo (ms) | Variación | vs base |"
    echo "|---|---:|---:|---:|---:|---:|"
    if [ -n "$base" ]; then
        awk -F "$tab" '
            FNR == NR {
                if ($1 != "prueba" && $1 !~ /^#/ && NF >= 2) base[$1] = $2
                next
            }
            {
                vs = "—"
                if (($1 in base) && base[$1] + 0 > 0) {
                    vs = sprintf("%+.1f %%", ($2 - base[$1]) / base[$1] * 100)
                }
                printf "| %s | %.3f | %.3f | %.3f | %.1f %% | %s |\n", \
                    $1, $2 / 1000, $3 / 1000, $4 / 1000, $5, vs
            }
        ' "$base" "$tabla_ordenada"
    else
        awk -F "$tab" '{ printf "| %s | %.3f | %.3f | %.3f | %.1f %% | — |\n", $1, $2 / 1000, $3 / 1000, $4 / 1000, $5 }' "$tabla_ordenada"
    fi
    echo
    if [ -s "$avisos" ]; then
        echo "## Avisos"
        echo
        sed 's/^/- /' "$avisos"
    else
        echo "Sin avisos de empeoramiento."
    fi
    echo
    if [ -s "$fallidas" ]; then
        echo "## Pruebas no medidas"
        echo
        sed 's/^/- /' "$fallidas"
    else
        echo "Todas las pruebas se midieron."
    fi
} > "$salida/resumen.md"

if [ "$fallos" -gt 0 ]; then
    echo "$fallos fallo(s) en $pruebas prueba(s); $medidas medida(s)." >&2
    exit 1
fi
if [ "$medidas" -eq 0 ]; then
    echo "No se midió ninguna prueba." >&2
    exit 1
fi
echo "Todo correcto: $medidas prueba(s) medidas."
exit 0
