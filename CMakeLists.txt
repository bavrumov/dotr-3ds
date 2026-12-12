cmake_minimum_required(VERSION 3.20)
project(dotr_headless LANGUAGES C)

# Headless native build of the decomp (macOS arm64).
#
# The decomp's C assumes the PS2 EE data model: 32-bit pointers stored in int words, 64-bit
# `long`, and data at fixed PS2 addresses. A 64-bit host can satisfy none of that directly (and
# macOS arm64 cannot map memory below 4 GiB), so the C is compiled for wasm32, whose linear memory
# is the PS2 address space, then translated to native C with wasm2c:
#
#   decomp .c (in place) --tools/wasmcc.py--> wasm32 bitcode --llvm-link--> one module
#     --tools/bind_symbols.py--> PS2 symbols bound to their addresses --clang/wasm-ld--> game.wasm
#     --wasm2c + tools/patch_wasm2c.py--> C --host clang--> dotr-headless (+ platform/host)
#
# The upstream decomp is only read. Nothing from the disc is embedded: the executable loads the
# game's ELF and reads the ISO at run time.

# Your own paths may go in local.cmake (not tracked), e.g. set(DOTR_DECOMP /path/to/decomp CACHE PATH "").
include(${CMAKE_SOURCE_DIR}/local.cmake OPTIONAL)
set(DOTR_DECOMP "${CMAKE_SOURCE_DIR}/../dotr-decompilation" CACHE PATH
    "Upstream decomp checkout with `make prepare` done (out/ntsc-u/SLUS_205.15)")
set(DOTR_ISO_DIR "${CMAKE_SOURCE_DIR}/../disc" CACHE PATH
    "Directory holding the disc image (.iso); --iso overrides it at run time")

# The wasm module's own stack (only locals whose address is taken live there). The module region
# behind the segment table (platform/host/segmem.c) is 1 MB of module data plus this.
set(DOTR_WASM_STACK 262144 CACHE STRING "wasm module stack size in bytes (a duel uses about 7 KB)")
math(EXPR DOTR_MODULE_SIZE "1048576 + ${DOTR_WASM_STACK}" OUTPUT_FORMAT HEXADECIMAL)
option(DOTR_SEG_CHECK "Check every memory access against the mapped PS2 regions" ON)

set(_brew /opt/homebrew/opt)
find_program(DOTR_CLANG clang HINTS ${_brew}/llvm/bin NO_DEFAULT_PATH REQUIRED)
find_program(DOTR_LLVM_LINK llvm-link HINTS ${_brew}/llvm/bin NO_DEFAULT_PATH REQUIRED)
find_program(DOTR_LLVM_DIS llvm-dis HINTS ${_brew}/llvm/bin NO_DEFAULT_PATH REQUIRED)
find_program(DOTR_WASM_LD wasm-ld HINTS ${_brew}/lld/bin ${_brew}/llvm/bin REQUIRED)
find_program(DOTR_WASM2C wasm2c HINTS ${_brew}/wabt/bin REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_path(DOTR_WASI_SYSROOT include/wasm32-wasip1/stdio.h HINTS ${_brew}/wasi-libc/share/wasi-sysroot REQUIRED)
find_file(DOTR_WASI_BUILTINS libclang_rt.builtins.a
    HINTS ${_brew}/wasi-runtimes/share/wasi-runtimes/lib/wasm32-unknown-wasip1 REQUIRED)
find_path(DOTR_WASM_RT_INCLUDE wasm-rt.h HINTS ${_brew}/wabt/include REQUIRED)
find_path(DOTR_WASM_RT_SRC wasm-rt-impl.c HINTS ${_brew}/wabt/share/wabt/wasm2c REQUIRED)

set(_elf "${DOTR_DECOMP}/out/ntsc-u/SLUS_205.15")
if(NOT EXISTS "${DOTR_DECOMP}/config/ntsc-u/function-builds.json")
    message(FATAL_ERROR "DOTR_DECOMP=${DOTR_DECOMP} is not the dotr-decompilation checkout")
endif()
if(NOT EXISTS "${_elf}")
    message(WARNING "${_elf} is missing: run `make prepare` in the decomp before running dotr-headless")
endif()

# ---- 1. every decomp translation unit and the wasm side of the platform layer -> bitcode ----
execute_process(
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/decomp_sources.py ${DOTR_DECOMP}
            ${CMAKE_SOURCE_DIR}/platform/overrides.txt
    OUTPUT_VARIABLE _sources OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
string(REPLACE "\n" ";" _sources "${_sources}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ${DOTR_DECOMP}/config/ntsc-u/function-builds.json ${CMAKE_SOURCE_DIR}/tools/decomp_sources.py
    ${CMAKE_SOURCE_DIR}/platform/overrides.txt)

# -ftrivial-auto-var-init=zero: the decomp keeps the original's uninitialized locals (on the EE they
# held stale register values). Without it clang treats reading one as impossible and optimizes on
# that: Taku_Camp_Ivent_Window's switch with no default became an unchecked table lookup, which
# read far outside the table on event 0x2757 (deck chosen) and crashed the O3DS.
set(_wasm_flags --sysroot=${DOTR_WASI_SYSROOT} -std=gnu11 -O2 -fno-strict-aliasing -fwrapv
    -fno-delete-null-pointer-checks -ftrivial-auto-var-init=zero -w
    -Wno-error=incompatible-pointer-types -Wno-error=int-conversion
    -Wno-error=implicit-function-declaration -Wno-error=incompatible-function-pointer-types
    -Wno-error=return-type)
set(_bc_dir ${CMAKE_BINARY_DIR}/bc)
set(_bitcode)
function(dotr_bitcode src_abs name)
    set(out ${_bc_dir}/${name}.bc)
    add_custom_command(OUTPUT ${out}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/wasmcc.py ${DOTR_CLANG} ${DOTR_DECOMP}
                ${src_abs} ${out} -MD -MF ${out}.d -MT ${out} ${_wasm_flags} -I${CMAKE_SOURCE_DIR}/platform/wasm
        DEPENDS ${src_abs} ${CMAKE_SOURCE_DIR}/tools/wasmcc.py
        DEPFILE ${out}.d
        COMMENT "wasm32 ${name}" VERBATIM)
    set(_bitcode ${_bitcode} ${out} PARENT_SCOPE)
endfunction()
file(MAKE_DIRECTORY ${_bc_dir})
foreach(src IN LISTS _sources)
    string(MAKE_C_IDENTIFIER "${src}" name)
    dotr_bitcode(${DOTR_DECOMP}/${src} ${name})
endforeach()
file(GLOB _platform_wasm CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/platform/wasm/*.c)
foreach(src IN LISTS _platform_wasm)
    get_filename_component(name ${src} NAME_WE)
    dotr_bitcode(${src} platform_${name})
endforeach()

# ---- 2. link, bind PS2 symbols, compile and link the wasm module ----
string(REPLACE ";" "\n" _bitcode_lines "${_bitcode}")
file(WRITE ${CMAKE_BINARY_DIR}/bitcode.rsp "${_bitcode_lines}\n")
set(_wasm_dir ${CMAKE_BINARY_DIR}/wasm)
file(MAKE_DIRECTORY ${_wasm_dir})
add_custom_command(OUTPUT ${_wasm_dir}/bound.ll ${_wasm_dir}/bind-report.txt
    COMMAND ${DOTR_LLVM_LINK} -o ${_wasm_dir}/game.bc @${CMAKE_BINARY_DIR}/bitcode.rsp
    COMMAND ${DOTR_LLVM_DIS} ${_wasm_dir}/game.bc -o ${_wasm_dir}/game.ll
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/bind_symbols.py ${DOTR_DECOMP}
            ${CMAKE_SOURCE_DIR}/platform/placeholder_symbols.txt ${_wasm_dir}/game.ll
            ${_wasm_dir}/bound.ll ${_wasm_dir}/bind-report.txt
    DEPENDS ${_bitcode} ${CMAKE_SOURCE_DIR}/tools/bind_symbols.py ${CMAKE_SOURCE_DIR}/tools/decomp_sources.py
            ${CMAKE_SOURCE_DIR}/platform/placeholder_symbols.txt
    COMMENT "Linking bitcode and binding PS2 symbols" VERBATIM)
# Memory map of the module (PS2 addresses are linear-memory offsets):
#   0x00000000-0x02000000 PS2 RAM (ELF at 0x100000)   0x05000000-0x05800000 platform heap
#   0x08000000-           module data, then its stack  0x0f000000-0x0f060000 host-only placeholders
#   0x10000000/0x12000000 EE/GS registers              0x20000000/0x30000000 RAM mirrors
#   0x70000000            scratchpad
# The declared memory (to 0x70010000) is never allocated: the host backs only these regions, behind
# a 16 MB segment table (platform/host/segmem.c).
add_custom_command(OUTPUT ${_wasm_dir}/game.wasm
    COMMAND ${DOTR_CLANG} --target=wasm32-wasip1 -O2 -c ${_wasm_dir}/bound.ll -o ${_wasm_dir}/game.o
    COMMAND ${DOTR_WASM_LD} ${_wasm_dir}/game.o -o ${_wasm_dir}/game.wasm --no-entry
            --export=dotr_run --export=dotr_boot --export=dotr_report --export=dotr_srand
            --export=dotr_fnmap --export=dotr_fnmap_count --export-table
            --global-base=134217728 --no-stack-first -z stack-size=${DOTR_WASM_STACK}
            --initial-memory=1879113728 --max-memory=4294967296
            -L${DOTR_WASI_SYSROOT}/lib/wasm32-wasip1 -lc ${DOTR_WASI_BUILTINS}
    DEPENDS ${_wasm_dir}/bound.ll
    COMMENT "Compiling and linking game.wasm" VERBATIM)

# ---- 3. wasm2c and the native executable ----
set(_w2c_dir ${CMAKE_BINARY_DIR}/w2c)
file(MAKE_DIRECTORY ${_w2c_dir})
set(_w2c_c)
foreach(i RANGE 7)
    list(APPEND _w2c_c ${_w2c_dir}/game_${i}.c)
endforeach()
add_custom_command(OUTPUT ${_w2c_c} ${_w2c_dir}/game.h ${_w2c_dir}/game-impl.h
    COMMAND ${DOTR_WASM2C} ${_wasm_dir}/game.wasm -n game -o ${_w2c_dir}/game.c --num-outputs=8
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/patch_wasm2c.py ${_w2c_dir}/game-impl.h ${_w2c_c}
    DEPENDS ${_wasm_dir}/game.wasm ${CMAKE_SOURCE_DIR}/tools/patch_wasm2c.py
    COMMENT "wasm2c game.wasm" VERBATIM)

# Settings the 3DS build (platform/3ds/Makefile) compiles the same generated C with.
file(GENERATE OUTPUT ${_w2c_dir}/dotr-config.mk CONTENT
"# generated by CMakeLists.txt
DOTR_WASM_STACK := ${DOTR_WASM_STACK}u
DOTR_MODULE_SIZE := ${DOTR_MODULE_SIZE}u
WASM_RT_INCLUDE := ${DOTR_WASM_RT_INCLUDE}
WASM_RT_SRC := ${DOTR_WASM_RT_SRC}
")

add_executable(dotr-headless
    platform/host/main.c platform/host/iso.c platform/host/sound.c platform/host/segmem.c platform/host/gs.c
    platform/host/gs_hw.c platform/host/gs_thread.c platform/host/gs_sim.c platform/host/memcard.c platform/host/vu1.c platform/host/vu1_hle.c
    ${_w2c_c}
    ${DOTR_WASM_RT_SRC}/wasm-rt-impl.c)
target_include_directories(dotr-headless PRIVATE ${_w2c_dir} ${DOTR_WASM_RT_INCLUDE} ${DOTR_WASM_RT_SRC}
    platform/host)
target_compile_definitions(dotr-headless PRIVATE
    DOTR_DEFAULT_ELF="${_elf}" DOTR_DEFAULT_ISO_DIR="${DOTR_ISO_DIR}"
    DOTR_WASM_STACK=${DOTR_WASM_STACK}u DOTR_MODULE_SIZE=${DOTR_MODULE_SIZE}u
    WASM_RT_USE_MMAP=0 WASM_RT_MEMCHECK_BOUNDS_CHECK=1 $<$<BOOL:${DOTR_SEG_CHECK}>:DOTR_SEG_CHECK>)
set_source_files_properties(${_w2c_c} PROPERTIES COMPILE_OPTIONS "-O2;-w")
set_source_files_properties(${DOTR_WASM_RT_SRC}/wasm-rt-impl.c PROPERTIES
    COMPILE_DEFINITIONS "WASM_RT_TRAP_HANDLER=dotr_trap_handler"
    COMPILE_OPTIONS "-include;${CMAKE_SOURCE_DIR}/platform/host/trap_handler.h")
target_compile_options(dotr-headless PRIVATE -Wall -Wextra)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()
