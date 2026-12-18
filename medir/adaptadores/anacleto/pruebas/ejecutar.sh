#!/bin/sh
# Compila y ejecuta las pruebas de los módulos de Anacleto, en paralelo.
#
#   sh medir/adaptadores/anacleto/pruebas/ejecutar.sh
#   TRABAJOS=4 sh medir/adaptadores/anacleto/pruebas/ejecutar.sh
#
# Compila en modo prueba todo src/*.c y enlaza cada pruebas/test_*.c con su módulo:
# primero con todos los objetos de src/ y, si ese enlace falla, solo con el objeto del
# módulo del test. Un módulo roto no impide probar los demás. No abre PDFs grandes ni
# toca la arena.
#
# La compilación y la ejecución van en paralelo con TRABAJOS procesos a la vez (por
# defecto, los núcleos del sistema o 4). El diagnóstico de cada módulo y la salida de
# cada prueba se guardan en su fichero y se vuelcan al final en orden, sin
# entrelazarse. CC y BANDERAS se pueden dar por entorno.
set -u

raiz=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cc=${CC:-cc}          # puede traer banderas: "$cc" se parte a propósito
# Las banderas de siempre; -DANACLETO_PRUEBAS va siempre (es el modo prueba).
banderas="${BANDERAS--std=c11 -O2 -g -Wall -Wextra} -DANACLETO_PRUEBAS"

# Trabajos en paralelo: TRABAJOS, o los núcleos del sistema, o 4.
trabajos=${TRABAJOS:-}
if [ -z "$trabajos" ]; then
    trabajos=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
fi
case $trabajos in
    '' | *[!0-9]*) trabajos=4 ;;
esac
[ "$trabajos" -ge 1 ] || trabajos=4

trabajo=$(mktemp -d "${TMPDIR:-/tmp}/anacleto_pruebas.XXXXXX") || exit 1

# Cola de trabajos en marcha (PIDs separados por espacios) y cuántos son.
cola=""
en_marcha=0

# Borra el directorio temporal también al cortar a mitad de la ejecución en
# paralelo: antes mata y recoge los trabajos que sigan vivos, para que no
# escriban en él después de borrarlo.
limpiar() {
    if [ -n "${cola:-}" ]; then
        # shellcheck disable=SC2086
        kill $cola 2>/dev/null
        wait 2>/dev/null
        cola=""
    fi
    rm -rf "$trabajo"
}
trap 'limpiar' EXIT
trap 'limpiar; exit 130' INT
trap 'limpiar; exit 143' TERM

# Espera al trabajo más antiguo de la cola: así nunca hay más de $trabajos a la
# vez sin necesitar «wait -n», que no es POSIX.
esperar_uno() {
    if [ -z "$cola" ]; then
        en_marcha=0  # no debería pasar; evita un bucle infinito si pasara
        return 0
    fi
    # shellcheck disable=SC2086
    set -- $cola
    pid=$1
    wait "$pid"
    shift
    cola=$*
    en_marcha=$((en_marcha - 1))
}

fallos=0
pruebas=0
compilados=0

echo "Anacleto: pruebas en $raiz ($trabajos trabajo(s) en paralelo)"

# 1. Cada módulo de src/ se compila por separado, en paralelo. Cada uno escribe
#    su estado y su diagnóstico en ficheros propios; se vuelcan luego en orden.
modulos=""
for fuente in "$raiz"/src/*.c; do
    [ -e "$fuente" ] || continue
    modulo=$(basename "$fuente" .c)
    modulos="$modulos $modulo"
    if [ "$en_marcha" -ge "$trabajos" ]; then
        esperar_uno
    fi
    (
        if $cc $banderas -I "$raiz/include" -I "$raiz/src" -c "$fuente" \
                -o "$trabajo/$modulo.o" > "$trabajo/$modulo.log" 2>&1; then
            echo 0 > "$trabajo/$modulo.estado"
        else
            echo 1 > "$trabajo/$modulo.estado"
        fi
    ) &
    cola="$cola $!"
    en_marcha=$((en_marcha + 1))
done
while [ "$en_marcha" -gt 0 ]; do
    esperar_uno
done

for modulo in $modulos; do
    if [ "$(cat "$trabajo/$modulo.estado")" -eq 0 ]; then
        # Avisos del compilador, si los hubo, antes del «compilado».
        [ -s "$trabajo/$modulo.log" ] && sed 's/^/  /' "$trabajo/$modulo.log"
        echo "  compilado src/$modulo.c"
        compilados=$((compilados + 1))
    else
        echo "FALLO compilando src/$modulo.c"
        sed 's/^/  /' "$trabajo/$modulo.log"
        fallos=$((fallos + 1))
    fi
done

if [ "$compilados" -eq 0 ]; then
    echo "No hay módulos que compilar en src/."
    if [ "$fallos" -eq 0 ]; then
        exit 0
    fi
    exit 1
fi

# 2. Cada prueba se enlaza con todos los objetos y, si eso falla, con el de su
#    módulo, y se ejecuta; todo en paralelo. Estado: 0 = OK, 1 = falló al
#    ejecutar, 2 = falló al enlazar. La salida de cada prueba va a su fichero.
nombres=""
for fuente in "$raiz"/pruebas/test_*.c; do
    [ -e "$fuente" ] || continue
    nombre=$(basename "$fuente" .c)
    modulo=${nombre#test_}
    nombres="$nombres $nombre"
    pruebas=$((pruebas + 1))
    if [ "$en_marcha" -ge "$trabajos" ]; then
        esperar_uno
    fi
    (
        binario="$trabajo/$nombre"
        estado=2
        enlazado=0
        # Primero aislado con su módulo: así una corrupción de memoria de otro
        # módulo no contamina el resultado de la prueba. Si no basta (la prueba
        # usa varios módulos), se enlaza con todos.
        if [ -f "$trabajo/$modulo.o" ] &&
           $cc $banderas -I "$raiz/include" -I "$raiz/src" "$fuente" \
               "$trabajo/$modulo.o" -o "$binario" -lm \
               2> "$trabajo/$nombre.enlace.log"; then
            enlazado=1
        elif $cc $banderas -I "$raiz/include" -I "$raiz/src" "$fuente" \
                "$trabajo"/*.o -o "$binario" -lm 2> "$trabajo/$nombre.enlace2.log"; then
            enlazado=1
            echo "  $nombre: enlazado con todos los módulos" > "$trabajo/$nombre.salida"
            if [ -s "$trabajo/$nombre.enlace2.log" ]; then
                sed 's/^/  /' "$trabajo/$nombre.enlace2.log" >> "$trabajo/$nombre.salida"
            fi
        else
            echo "FALLO enlazando pruebas/$nombre.c" > "$trabajo/$nombre.salida"
            sed 's/^/  /' "$trabajo/$nombre.enlace.log" >> "$trabajo/$nombre.salida"
            [ -s "$trabajo/$nombre.enlace2.log" ] && sed 's/^/  /' "$trabajo/$nombre.enlace2.log" >> "$trabajo/$nombre.salida"
        fi
        if [ "$enlazado" -eq 1 ]; then
            estado=1
            if (cd "$trabajo" && "$binario") >> "$trabajo/$nombre.salida" 2>&1; then
                estado=0
            fi
        fi
        echo "$estado" > "$trabajo/$nombre.estado"
    ) &
    cola="$cola $!"
    en_marcha=$((en_marcha + 1))
done
while [ "$en_marcha" -gt 0 ]; do
    esperar_uno
done

# 3. Resultados en orden: la salida de cada prueba y su veredicto.
for nombre in $nombres; do
    [ -f "$trabajo/$nombre.salida" ] && cat "$trabajo/$nombre.salida"
    estado=$(cat "$trabajo/$nombre.estado" 2>/dev/null)
    case ${estado:-3} in
        0) echo "OK   $nombre" ;;
        1) echo "FALLO $nombre"; fallos=$((fallos + 1)) ;;
        2) fallos=$((fallos + 1)) ;;  # el error de enlace ya se volcó arriba
        *) echo "FALLO $nombre (sin resultado)"; fallos=$((fallos + 1)) ;;
    esac
done

if [ "$pruebas" -eq 0 ]; then
    echo "No hay pruebas en pruebas/."
fi

echo
if [ "$fallos" -eq 0 ]; then
    echo "Todo correcto: $pruebas prueba(s)."
    exit 0
fi
echo "$fallos fallo(s) en $pruebas prueba(s)."
exit 1
