#!/bin/sh
# Compila y ejecuta las pruebas de los módulos de Anacleto.
#
#   sh medir/adaptadores/anacleto/pruebas/ejecutar.sh
#
# Compila en modo prueba todo src/*.c y enlaza cada pruebas/test_*.c con su módulo:
# primero con todos los objetos de src/ y, si ese enlace falla, solo con el objeto del
# módulo del test. Un módulo roto no impide probar los demás. No abre PDFs grandes ni
# toca la arena.
set -u

raiz=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cc=${CC:-cc}
banderas="-std=c11 -O2 -g -Wall -Wextra -DANACLETO_PRUEBAS"

trabajo=$(mktemp -d "${TMPDIR:-/tmp}/anacleto_pruebas.XXXXXX") || exit 1
trap 'rm -rf "$trabajo"' EXIT INT TERM

fallos=0
pruebas=0
compilados=0

echo "Anacleto: pruebas en $raiz"

# 1. Cada módulo de src/ se compila por separado.
for fuente in "$raiz"/src/*.c; do
    [ -e "$fuente" ] || continue
    modulo=$(basename "$fuente" .c)
    if $cc $banderas -I "$raiz/include" -I "$raiz/src" -c "$fuente" -o "$trabajo/$modulo.o"; then
        echo "  compilado src/$modulo.c"
        compilados=$((compilados + 1))
    else
        echo "FALLO compilando src/$modulo.c"
        fallos=$((fallos + 1))
    fi
done

if [ "$compilados" -eq 0 ]; then
    echo "No hay módulos que compilar en src/."
    [ "$fallos" -eq 0 ] && exit 0
    exit 1
fi

# 2. Cada prueba se enlaza con todos los objetos; si eso falla, con el de su módulo.
for fuente in "$raiz"/pruebas/test_*.c; do
    [ -e "$fuente" ] || continue
    nombre=$(basename "$fuente" .c)
    modulo=${nombre#test_}
    pruebas=$((pruebas + 1))
    binario="$trabajo/$nombre"
    if $cc $banderas -I "$raiz/include" -I "$raiz/src" "$fuente" "$trabajo"/*.o -o "$binario" -lm \
            2> "$trabajo/enlace.log"; then
        :
    elif [ -f "$trabajo/$modulo.o" ] &&
         $cc $banderas -I "$raiz/include" -I "$raiz/src" "$fuente" "$trabajo/$modulo.o" \
             -o "$binario" -lm; then
        echo "  $nombre: enlazado solo con src/$modulo.c"
    else
        echo "FALLO enlazando pruebas/$nombre.c"
        sed 's/^/  /' "$trabajo/enlace.log"
        fallos=$((fallos + 1))
        continue
    fi
    if (cd "$trabajo" && "$binario"); then
        echo "OK   $nombre"
    else
        echo "FALLO $nombre"
        fallos=$((fallos + 1))
    fi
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
