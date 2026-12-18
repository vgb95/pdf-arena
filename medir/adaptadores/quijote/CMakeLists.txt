# Adaptador de Quijote. No hay copia del motor en este repositorio: CMake lo descarga de su repositorio
# público, en la versión fijada abajo, y lo compila junto al adaptador. Lo invoca `medir/arena.py compilar`.
#
#   cmake -S medir/adaptadores/quijote -B lectores/quijote -DCMAKE_BUILD_TYPE=Release \
#         -DQUIJOTE_MUPDF_DIR=lectores/mupdf/mupdf-1.28.7-source
#   cmake --build lectores/quijote --parallel
#
# -DQUIJOTE_FUENTE=/ruta/al/codigo compila una copia local en lugar de descargarla.
cmake_minimum_required(VERSION 3.22)
project(arena_quijote C)

set(QUIJOTE_GIT https://github.com/DVerdeV/quijote.git CACHE STRING "Repositorio de Quijote")
set(QUIJOTE_REF v2.0.0 CACHE STRING "Etiqueta o commit de Quijote")
set(QUIJOTE_FUENTE "" CACHE PATH "Código local de Quijote (en lugar de descargarlo)")

include(FetchContent)
if(QUIJOTE_FUENTE)
  set(FETCHCONTENT_SOURCE_DIR_QUIJOTE ${QUIJOTE_FUENTE})
endif()
FetchContent_Declare(quijote GIT_REPOSITORY ${QUIJOTE_GIT} GIT_TAG ${QUIJOTE_REF} GIT_SHALLOW ON)
set(QUIJOTE_BUILD_CLI OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(quijote)

add_executable(adaptador quijote.c)
set_target_properties(adaptador PROPERTIES
  OUTPUT_NAME quijote
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF
)
target_include_directories(adaptador PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(adaptador PRIVATE -Wall -Wextra)
endif()
target_link_libraries(adaptador PRIVATE quijote::quijote)
