# Adaptador de LaminaPDF. No hay copia del motor en este repositorio: CMake lo descarga de su repositorio
# público, en la versión fijada abajo, y lo compila junto al adaptador. Lo invoca `medir/arena.py compilar`.
#
#   cmake -S medir/adaptadores/laminapdf -B lectores/laminapdf -DCMAKE_BUILD_TYPE=Release
#   cmake --build lectores/laminapdf
#
# -DLAMINAPDF_FUENTE=/ruta/al/codigo compila una copia local en lugar de descargarla.
cmake_minimum_required(VERSION 3.24)
project(arena_laminapdf C CXX)

set(LAMINAPDF_GIT https://github.com/SecureCMD/laminapdf.git CACHE STRING "Repositorio de LaminaPDF")
set(LAMINAPDF_REF v0.5.0 CACHE STRING "Etiqueta o commit de LaminaPDF")
set(LAMINAPDF_FUENTE "" CACHE PATH "Código local de LaminaPDF (en lugar de descargarlo)")

include(FetchContent)
if(LAMINAPDF_FUENTE)
  set(FETCHCONTENT_SOURCE_DIR_LAMINAPDF ${LAMINAPDF_FUENTE})
endif()
FetchContent_Declare(laminapdf GIT_REPOSITORY ${LAMINAPDF_GIT} GIT_TAG ${LAMINAPDF_REF} GIT_SHALLOW ON)
set(LAMINA_TESTS OFF CACHE BOOL "" FORCE)
set(LAMINA_TOOLS OFF CACHE BOOL "" FORCE)
set(LAMINA_WERROR OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(laminapdf)

add_executable(adaptador lamina.c)
set_target_properties(adaptador PROPERTIES OUTPUT_NAME laminapdf)
target_include_directories(adaptador PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
# Fuentes libres (Liberation) que el motor descarga para sustituir las que el PDF no incrusta.
target_compile_definitions(adaptador PRIVATE LAMINA_FUENTES="${LAMINA_SUBSTITUTE_FONT_DIR}")
target_link_libraries(adaptador PRIVATE LaminaPDF::laminapdf)
