## hc-cadconv — hardcraft's CAD converter as a native OCCT executable.
##
## The C++ port of the python reference implementation: same argv, same
## sidecars, same `--protocol` handshake, no python
## and no VTK. Built against the conda-forge `occt 7.9.3 novtk` binaries — the
## SAME OCCT the OCP wheel carries, so the mesher output stays comparable to the
## python reference path (that comparison IS the gate).
##
## Configure with the OCCT tree on the prefix path (tools/cadconv/build.py does
## this for you):
##   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
##         -DCMAKE_PREFIX_PATH=<occt>/Library   (win) | <occt>  (linux/mac)
cmake_minimum_required(VERSION 3.21)
project(hc_cadconv CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(OpenCASCADE REQUIRED CONFIG)
find_package(Threads REQUIRED)       # std::async; a flag of its own on older linux
message(STATUS "OpenCASCADE ${OpenCASCADE_VERSION} at ${OpenCASCADE_INSTALL_PREFIX}")

## OCCT's own `FixShape` with one opening for our 2D curves (`pcurves_ahead`). It
## is OCCT's code, LGPL 2.1 and not MIT like the rest: a library of its own, in
## files of its own. It is linked in statically, which that licence allows because
## the whole source is public: anyone can change it and link the program again.
add_library(occt_fixshape STATIC src/occt_fixshape.cpp)
target_include_directories(occt_fixshape PUBLIC ${OpenCASCADE_INCLUDE_DIR})
target_link_libraries(occt_fixshape PUBLIC TKernel TKMath TKBRep TKShHealing)

add_executable(hc-cadconv
  src/main.cpp
  src/convert.cpp
  src/heal.cpp
  src/oracle.cpp
  src/outputs.cpp
  src/parts.cpp
  src/pcurves_ahead.cpp
  src/refine.cpp
  src/repair.cpp
)
## Windows' segment heap: OCCT allocates by the million small blocks, and the
## default heap costs a tenth of a big file's conversion (and serialises the
## mesher's threads). Windows 10 2004 and later; older ones ignore the element.
## The same file sets the process code page to UTF-8: OCCT takes every path as
## UTF-8, and Windows hands `main` its arguments in the code page. Without it a
## path with letters outside ASCII is not found (nor on Windows before 10 1903,
## which ignores this one).
if(WIN32)
  target_sources(hc-cadconv PRIVATE src/hc-cadconv.manifest)
endif()
target_include_directories(hc-cadconv PRIVATE ${OpenCASCADE_INCLUDE_DIR})

## MSVC's default is permissive: it binds a temporary to a NON-const reference,
## which clang and gcc reject outright — `src/refine.cpp` shipped with exactly
## that and only the macOS runner found it. Compile strict on the dev box so the
## next one dies here instead of costing a CI round trip.
if(MSVC)
  target_compile_options(hc-cadconv PRIVATE /permissive- /W3)
  target_compile_options(occt_fixshape PRIVATE /permissive- /W3)
endif()

## EXPLICIT toolkit list, not ${OpenCASCADE_LIBRARIES}: every linked toolkit is
## a dll that must ship next to the exe (and that the loader opens at start).
## Linking all 50 would triple the download for nothing.
##   TKDESTEP  STEP reader        TKDEGLTF/TKRWMesh  glTF writer
##   TKBinXCAF the "BinXCAF" document format the reader transfers into
##   TKService RWGltf's image/texture types (no visualization is used)
target_link_libraries(hc-cadconv PRIVATE
  occt_fixshape Threads::Threads
  TKernel TKMath TKG2d TKG3d TKGeomBase TKGeomAlgo
  TKBRep TKTopAlgo TKPrim TKShHealing TKMesh
  TKXSBase TKDESTEP TKRWMesh TKDEGLTF TKService
  TKCDF TKLCAF TKCAF TKXCAF TKBinXCAF
)

## The exe finds its own libs next to itself on every platform: win = dll in the
## same folder (no rpath concept), linux/mac = a relative rpath. Keeping this in
## CMake is what lets `build.py` stay a dumb copier.
##
## LINUX: `--disable-new-dtags` is NOT cosmetic. Modern linkers default to
## DT_RUNPATH, and DT_RUNPATH IS NOT INHERITED BY DEPENDENCIES: the exe finds the
## OCCT libs it names itself, and then one of THOSE asks for a third (TKDESTEP ->
## TKDE) and the loader searches without $ORIGIN and dies with «cannot open shared
## object file». DT_RPATH, which this flag restores, applies down the whole chain.
## `build.py`'s linux_relocate() stamps every bundled file as well — either fix
## alone is enough, and a bundle is not something to be clever about.
if(UNIX AND NOT APPLE)
  set_target_properties(hc-cadconv PROPERTIES
    BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "$ORIGIN")
  target_link_options(hc-cadconv PRIVATE "LINKER:--disable-new-dtags")
elseif(APPLE)
  set_target_properties(hc-cadconv PROPERTIES
    BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "@loader_path")
endif()
