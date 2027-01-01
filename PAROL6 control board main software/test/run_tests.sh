#!/usr/bin/env bash
# Tests del supervisor de seguridad (src/safety.cpp) en el host con g++.
# Se compila dos veces: parada con rampa (por defecto) y parada instantánea.
# Uso: bash test/run_tests.sh   (desde la raíz del proyecto PlatformIO)
set -u
DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${TMPDIR:-/tmp}/parol6_safety_tests.$USER"
RC=0
for MODE in 0 1; do
  echo "== compilación ESTOP_STOP_MODE=$MODE"
  g++ -std=gnu++11 -Wall -Wextra -Werror -DESTOP_STOP_MODE=$MODE -I"$DIR/../src" \
    "$DIR/test_safety.cpp" "$DIR/../src/safety.cpp" -o "$OUT" || { echo "FALLO DE COMPILACIÓN"; exit 2; }
  "$OUT" || RC=1
done
exit $RC
