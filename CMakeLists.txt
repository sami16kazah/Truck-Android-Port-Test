cmake_minimum_required(VERSION 3.18)
project(truckport C)

# Output of recomp/recomp.py. Empty = build without game code (placeholder app).
set(RECOMP_GEN_DIR "" CACHE PATH "Directory with recompiled game code")
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
set(TP ${CMAKE_CURRENT_SOURCE_DIR}/third_party)

file(GLOB RUNTIME_SRC ${CMAKE_CURRENT_SOURCE_DIR}/runtime/src/*.c)

# ---- recompiled game code
if(RECOMP_GEN_DIR AND EXISTS ${RECOMP_GEN_DIR}/sources.cmake)
  include(${RECOMP_GEN_DIR}/sources.cmake)
  add_library(gamecode STATIC ${RECOMP_GEN_SOURCES})
  target_include_directories(gamecode PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/runtime/include ${RECOMP_GEN_DIR})
  # translated code relies on wrapping integer math and exact FP semantics
  target_compile_options(gamecode PRIVATE -O2 -g0 -w -fwrapv -fno-strict-aliasing -ffp-contract=off)
  message(STATUS "truckport: building with recompiled game code from ${RECOMP_GEN_DIR}")
else()
  add_library(gamecode STATIC ${CMAKE_CURRENT_SOURCE_DIR}/runtime/nogame/tables.c)
  target_include_directories(gamecode PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/runtime/include)
  message(STATUS "truckport: no game code (RECOMP_GEN_DIR not set) - placeholder build")
endif()

set(RT_WARN -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable -Wno-format-truncation)

if(ANDROID)
  # SDL2 (shared, the Java side loads libSDL2.so and libmain.so)
  set(SDL_SHARED ON CACHE BOOL "" FORCE)
  set(SDL_STATIC OFF CACHE BOOL "" FORCE)
  set(SDL_TEST OFF CACHE BOOL "" FORCE)
  add_subdirectory(${TP}/SDL2 sdl2)
  # gl4es: OpenGL 1.x on top of GLES2, static, context comes from SDL
  set(NOX11 ON CACHE BOOL "" FORCE)
  set(NOEGL ON CACHE BOOL "" FORCE)
  set(STATICLIB ON CACHE BOOL "" FORCE)
  set(NO_LOADER ON CACHE BOOL "" FORCE)
  set(NO_INIT_CONSTRUCTOR ON CACHE BOOL "" FORCE)
  set(USE_ANDROID_LOG ON CACHE BOOL "" FORCE)
  set(DEFAULT_ES 2 CACHE STRING "" FORCE)
  add_subdirectory(${TP}/gl4es gl4es)
  # gl4es writes into <source>/lib by default, shared between builds: keep it per build
  set_target_properties(GL PROPERTIES ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/gl4es_lib)

  add_library(main SHARED ${RUNTIME_SRC})
  target_compile_definitions(main PRIVATE USE_GL4ES)
  target_compile_options(main PRIVATE -O2 ${RT_WARN})
  target_include_directories(main PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/runtime/include
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/src ${TP}/gl4es/include ${TP}/SDL2/include)
  target_link_libraries(main gamecode SDL2 GL log android m dl)
else()
  # desktop test build (Linux): links the system SDL2 at runtime
  option(TRUCKPORT_GL4ES "Desktop: render through gl4es on a GLES2 context, like Android" OFF)
  set(SDL2_LIBRARY "/usr/lib64/libSDL2-2.0.so.0" CACHE FILEPATH "SDL2 shared library")
  add_executable(truckport ${RUNTIME_SRC})
  target_compile_options(truckport PRIVATE -O1 -g ${RT_WARN})
  target_include_directories(truckport PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/runtime/include
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/src ${TP}/SDL2/include)
  target_link_libraries(truckport gamecode ${SDL2_LIBRARY} m pthread dl)
  if(TRUCKPORT_GL4ES)
    set(NOX11 ON CACHE BOOL "" FORCE)
    set(NOEGL ON CACHE BOOL "" FORCE)
    set(STATICLIB ON CACHE BOOL "" FORCE)
    set(NO_LOADER ON CACHE BOOL "" FORCE)
    set(NO_INIT_CONSTRUCTOR ON CACHE BOOL "" FORCE)
    set(DEFAULT_ES 2 CACHE STRING "" FORCE)
    add_subdirectory(${TP}/gl4es gl4es)
    set_target_properties(GL PROPERTIES ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/gl4es_lib)
    target_compile_definitions(truckport PRIVATE USE_GL4ES)
    target_include_directories(truckport PRIVATE ${TP}/gl4es/include)
    target_link_libraries(truckport GL)
  endif()
endif()
