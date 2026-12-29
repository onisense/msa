cmake_minimum_required(VERSION 3.20)
project(MotorStormRecomp
    VERSION 0.1.0
    LANGUAGES C CXX
    DESCRIPTION "MotorStorm Apocalypse BCUS98242 native port (ps3recomp)"
)

# ---------------------------------------------------------------------------
# Standards
# ---------------------------------------------------------------------------
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Prefer Ninja if available
if(NOT CMAKE_GENERATOR MATCHES "Ninja" AND NOT DEFINED ENV{CMAKE_GENERATOR})
    message(STATUS "Tip: use -G Ninja for faster builds")
endif()

# Profile-guided optimisation (clang), for the lifted code and the runtime alike.
#   PORT_PGO=gen  an instrumented build; MSA_PGO_WRITE=<s> writes its counters after <s> seconds
#   PORT_PGO=use  compile with PORT_PGO_PROFILE (tools/dev/pgo.sh does both steps)
# Counters are sampled: five SPU threads incrementing the same lines would crawl.
set(PORT_PGO "off" CACHE STRING "off, gen or use")
set(PORT_PGO_PROFILE "${CMAKE_CURRENT_SOURCE_DIR}/../build/pgo/port.profdata" CACHE FILEPATH "merged profile for PORT_PGO=use")
if(PORT_PGO STREQUAL "gen")
    add_compile_options(-fprofile-generate "SHELL:-mllvm -sampled-instrumentation" "SHELL:-mllvm -disable-vp=true")
    add_link_options(-fprofile-generate)
elseif(PORT_PGO STREQUAL "use")
    if(NOT EXISTS "${PORT_PGO_PROFILE}")
        message(FATAL_ERROR "PORT_PGO=use: no ${PORT_PGO_PROFILE}; run tools/dev/pgo.sh")
    endif()
    # The hash is in the command line only so that a new profile recompiles everything.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PORT_PGO_PROFILE}")
    file(SHA256 "${PORT_PGO_PROFILE}" _pgo_hash)
    string(SUBSTRING "${_pgo_hash}" 0 12 _pgo_hash)
    add_compile_options("-fprofile-use=${PORT_PGO_PROFILE}" "-DPORT_PGO_HASH=${_pgo_hash}" -Wno-profile-instr-unprofiled
                        -Wno-profile-instr-out-of-date -Wno-backend-plugin)
    # A profile that travels names static functions by their file alone: "spu_interp.c;f", not "/home/.../spu_interp.c;f".
    if(PORT_PGO_PROFILE MATCHES "/port/port\\.profdata$")
        add_compile_options("SHELL:-mllvm -static-func-full-module-prefix=false")
    endif()
    # Each function in a section of its own: lld then puts those that call each other next to each other, by the profile.
    # The game's hot code is 11 MB, and its main thread waited for instructions a tenth of the time.
    if((UNIX OR MINGW) AND NOT APPLE)
        add_compile_options(-ffunction-sections)
    endif()
endif()

# Distributions' clang adds a stack canary to every function with an array and CET landing pads;
# the runtime's hot functions (an MFC command, a drain) paid for both on every call.
if(CMAKE_C_COMPILER_ID MATCHES "Clang" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64" AND (UNIX OR MINGW) AND NOT APPLE)
    add_compile_options(-fno-stack-protector -fcf-protection=none $<$<NOT:$<BOOL:${MINGW}>>:-fno-semantic-interposition>)
endif()

# ---------------------------------------------------------------------------
# The two directories this project is built from
# ---------------------------------------------------------------------------
# PS3RECOMP_DIR is the toolkit checkout: include/, runtime/, libs/, tools/.
# RECOMP_DIR is where the lifter's output for THIS game lives. They are
# separate on purpose -- a port keeps its generated code in its own tree and
# points at whatever toolkit checkout it is building against:
#
#   cmake -B build -G Ninja \
#         -DPS3RECOMP_DIR=/path/to/ps3recomp \
#         -DRECOMP_DIR=/path/to/my_game/recompiled
#
if(NOT DEFINED PS3RECOMP_DIR)
    # Default: this project is still sitting inside ps3recomp/templates/project/
    get_filename_component(PS3RECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../" ABSOLUTE)
endif()
get_filename_component(PS3RECOMP_DIR "${PS3RECOMP_DIR}" ABSOLUTE)

set(RECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/recompiled" CACHE PATH
    "Directory holding the lifter's output: ppu_recomp.h and the lifted sources")
get_filename_component(RECOMP_DIR "${RECOMP_DIR}" ABSOLUTE)

message(STATUS "ps3recomp SDK:   ${PS3RECOMP_DIR}")
message(STATUS "Lifted output:   ${RECOMP_DIR}")

if(NOT EXISTS "${RECOMP_DIR}/ppu_recomp.h")
    message(FATAL_ERROR
        "No ppu_recomp.h in ${RECOMP_DIR}.\n"
        "That header and the lifted sources beside it are what "
        "tools/ppu_lifter.py writes. Run the lifter, drop its output there, "
        "or point -DRECOMP_DIR= at wherever it already is.")
endif()

# The lifted translation units. A game's lift is hundreds of generated files,
# so they are globbed rather than listed; re-run CMake after a fresh lift.
file(GLOB RECOMP_SOURCES CONFIGURE_DEPENDS
    "${RECOMP_DIR}/*.c"
    "${RECOMP_DIR}/*.cpp"
)
if(NOT RECOMP_SOURCES)
    message(FATAL_ERROR
        "${RECOMP_DIR} has a ppu_recomp.h but no .c or .cpp beside it. The "
        "lifted functions and the function table live in those; without them "
        "there is nothing to run.")
endif()
list(LENGTH RECOMP_SOURCES RECOMP_SOURCE_COUNT)
message(STATUS "Lifted sources:  ${RECOMP_SOURCE_COUNT} file(s)")

# ---------------------------------------------------------------------------
# ps3recomp runtime library
# ---------------------------------------------------------------------------
# Built from source as a subdirectory rather than imported as a prebuilt
# archive. A static library carries none of its own link requirements, so an
# imported one arrives without SDL2, pthreads, the Metal frameworks or the
# Winsock/XInput imports -- the link then fails on every platform for a
# different reason. add_subdirectory hands all of that over with the target.
add_subdirectory("${PS3RECOMP_DIR}" "${CMAKE_BINARY_DIR}/ps3recomp_sdk"
                 EXCLUDE_FROM_ALL)
# MotorStorm port: the runtime too (SPU interpreter runs Multistream's DSP plugins through the
# same helpers). See PORT_AVX2 at the SPU sources below.
option(PORT_SPU_AVX2 "Use AVX2 and FMA for lifted SPU modules only" OFF)
option(PORT_AVX2 "Build SPU code and the runtime for AVX2+FMA hosts (measured 2026-11-11: no gain, MLAA floats take the slow fix-up path)" OFF)
if(PORT_AVX2 AND (NOT MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
    target_compile_options(ps3recomp_runtime PRIVATE -mavx2 -mfma)
endif()

# ---------------------------------------------------------------------------
# The HLE NID table
# ---------------------------------------------------------------------------
# Maps each firmware import NID onto the handler in the runtime that answers
# it. A port may keep a hand-curated one beside its lift; otherwise generate
# the canonical every-module table, which is what the toolkit's own boot
# harness uses.
if(EXISTS "${RECOMP_DIR}/ppu_hle_nids.cpp")
    set(HLE_NID_TABLE "${RECOMP_DIR}/ppu_hle_nids.cpp")
    message(STATUS "HLE NID table:   ${HLE_NID_TABLE}")
else()
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    set(HLE_NID_TABLE "${CMAKE_CURRENT_BINARY_DIR}/ppu_hle_nids.cpp")
    # The generator discovers handlers from library definitions. Rebuild when
    # an existing module changes, and reconfigure when a new module is added.
    file(GLOB_RECURSE HLE_NID_SOURCES CONFIGURE_DEPENDS
        "${PS3RECOMP_DIR}/libs/*.c")
    # A removed input cannot make the output older than a remaining dependency.
    # Track the list itself so deletions also remove stale handler references.
    set(HLE_NID_SOURCE_LIST "${CMAKE_CURRENT_BINARY_DIR}/hle_nid_sources.txt")
    file(GENERATE OUTPUT "${HLE_NID_SOURCE_LIST}" CONTENT "${HLE_NID_SOURCES}\n")
    add_custom_command(
        OUTPUT "${HLE_NID_TABLE}"
        COMMAND "${Python3_EXECUTABLE}"
                "${PS3RECOMP_DIR}/tools/gen_hle_nids.py"
                --out "${HLE_NID_TABLE}" --all
        DEPENDS "${PS3RECOMP_DIR}/tools/gen_hle_nids.py"
                "${PS3RECOMP_DIR}/tools/nid_database.py"
                ${HLE_NID_SOURCES} "${HLE_NID_SOURCE_LIST}"
        COMMENT "Generating the HLE NID -> handler table")
    message(STATUS "HLE NID table:   generated (every module)")
endif()

# ---------------------------------------------------------------------------
# The game executable
# ---------------------------------------------------------------------------
# The PPU boot scaffold is compiled here rather than taken from the runtime
# library: every one of these files #includes the lifter's per-game
# ppu_recomp.h, so they can only be built against a particular lift.
set(PS3RECOMP_SCAFFOLD
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_loader.cpp"
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_hle.cpp"
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_fs.cpp"
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_sysprx.cpp"
)

# ---------------------------------------------------------------------------
# Lifted SPU images (optional)
# ---------------------------------------------------------------------------
# A title that runs SPU work gets its images lifted into <SPU_DIR>/<image>/ by
# tools/spu_lifter.py, with a registration TU generated by
# tools/build_spu_workloads.py. cellSpurs dispatches them by content
# fingerprint, so the generated table is keyed to the images THIS build ships:
# a table generated from another release registers signatures that can never
# match, which is worse than shipping none. Both the table and the job-module
# registry self-register from constructors and are therefore optional -- a tree
# that has not lifted its SPU images yet configures and links without them.
set(SPU_DIR "${CMAKE_CURRENT_SOURCE_DIR}/spu" CACHE PATH
    "Directory holding the lifted SPU images (<SPU_DIR>/<image>/spu_recomp.c)")
option(PORT_ENABLE_SPU "Compile and register the title's lifted SPU images" ON)

set(PORT_SPU_INPUTS "" CACHE STRING
    "Input files to scan for all embedded SPU ELF programs (semicolon-separated decrypted ELF/PRX/data paths)")
set(SPU_SOURCES "")
if(PORT_ENABLE_SPU AND PORT_SPU_INPUTS)
    include("${PS3RECOMP_DIR}/cmake/PS3RecompSPU.cmake")
    ps3recomp_generate_spu("${CMAKE_CURRENT_BINARY_DIR}/generated_spu" ${PORT_SPU_INPUTS})
    list(APPEND SPU_SOURCES ${SPU_GENERATED_SOURCES}
         "${PS3RECOMP_DIR}/runtime/spu/spu_dispatch_mt.c")
elseif(PORT_ENABLE_SPU)
    file(GLOB SPU_LIFTED CONFIGURE_DEPENDS "${SPU_DIR}/*/spu_recomp.c")
    if(SPU_LIFTED)
        list(LENGTH SPU_LIFTED SPU_IMAGE_COUNT)
        message(STATUS "Lifted SPU:      ${SPU_IMAGE_COUNT} image(s)")
        # The musttail indirect-branch fast path. Excluded from the runtime
        # library on purpose (see the SDK root CMakeLists): it must be built
        # here, by clang, or the tail call degrades to a plain call and a guest
        # loop that branches indirectly walks the thread stack off its guard
        # page a few thousand iterations in.
        # Registers in locals instead of ctx->gpr (repo/tools/spu_regcache.py): the
        # lift itself is untouched. OFF compiles it as it is, with the SPU_LS_* diagnostics.
        option(PORT_SPU_REGCACHE "Keep SPU registers in locals within a lifted function" ON)
        if(PORT_SPU_REGCACHE AND NOT MSVC)
            set(_rc_tool "${PS3RECOMP_DIR}/tools/spu_regcache.py")
            set(_rc_out "")
            foreach(src IN LISTS SPU_LIFTED)
                get_filename_component(_dir "${src}" DIRECTORY)
                get_filename_component(_img "${_dir}" NAME)
                set(_gen "${CMAKE_CURRENT_BINARY_DIR}/spu_regcache/${_img}/spu_recomp.c")
                add_custom_command(OUTPUT "${_gen}"
                    COMMAND ${Python3_EXECUTABLE} "${_rc_tool}" "${src}" "${_gen}"
                    COMMAND ${CMAKE_COMMAND} -E touch "${_gen}"
                    DEPENDS "${src}" "${_rc_tool}" "${PS3RECOMP_DIR}/tools/spu_lanes.py" VERBATIM)
                set_property(SOURCE "${_gen}" APPEND PROPERTY OBJECT_DEPENDS "${_dir}/spu_recomp.h")
                set_property(SOURCE "${_gen}" PROPERTY PORT_RC_DIR "${_dir}")
                list(APPEND _rc_out "${_gen}")
            endforeach()
            set(SPU_LIFTED ${_rc_out})
        endif()
        list(APPEND SPU_SOURCES ${SPU_LIFTED}
             "${PS3RECOMP_DIR}/runtime/spu/spu_dispatch_mt.c")
        # Generated beside the lift; each is present only once its generator
        # has been run, so each is included only if it is actually here.
        foreach(gen IN ITEMS spu_workloads.c jobmods_register.c taskset_policy_bytes.c dsp_register.c picjobs_register.c havok_register.c lsovl_register.c)
            if(EXISTS "${SPU_DIR}/${gen}")
                list(APPEND SPU_SOURCES "${SPU_DIR}/${gen}")
            else()
                message(STATUS "  (no ${gen} -- not registered)")
            endif()
        endforeach()
    else()
        message(STATUS "Lifted SPU:      none found in ${SPU_DIR}")
    endif()
endif()

add_executable(${PROJECT_NAME}
    main.cpp
    diag.cpp
    prx_modules.cpp
    game_fixes.cpp
    race_clock.cpp
    cores.cpp
    peek.cpp
    menu_cursor.cpp
    wide.cpp
    wheel.cpp
    osk.cpp
    neon.cpp
    mod_files.cpp
    stubs.cpp
    ${PS3RECOMP_SCAFFOLD}
    ${HLE_NID_TABLE}
    ${RECOMP_SOURCES}
    ${SPU_SOURCES}
)

# The lifted SPU sources use bare #include "spu_context.h". Scope that include
# directory (and their flags) to those TUs alone: adding it to the whole target
# changes the compile command of every lifted PPU TU, and those are large enough
# that the needless rebuild is measured in tens of minutes.
#   SPU_USE_DISPATCH_MT -- route SPU_IB_DISPATCH through the musttail path.
#   -O2                 -- the target-wide -O1 exists for the huge PPU TUs; the
#                          SPU sources are small and decode-hot, so they get
#                          full optimization. The last -O on the line wins.
if(SPU_SOURCES)
    set_source_files_properties(${SPU_SOURCES} PROPERTIES
        INCLUDE_DIRECTORIES "${PS3RECOMP_DIR}/runtime/spu"
        COMPILE_DEFINITIONS SPU_USE_DISPATCH_MT)
    foreach(src IN LISTS SPU_SOURCES)      # a rewritten file finds its header beside the lift
        get_source_file_property(_dir "${src}" PORT_RC_DIR)
        if(_dir)
            set_source_files_properties("${src}" PROPERTIES INCLUDE_DIRECTORIES "${_dir};${PS3RECOMP_DIR}/runtime/spu")
        endif()
    endforeach()
    if(NOT MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        # MotorStorm port: -msse4.1 as well. spu_helpers.h only takes its pshufb/blendv paths
        # (spu_shufb, spu_selb) under __SSE4_1__; the runtime target gets the flag from ps3recomp,
        # but these lifted TUs did not, so every shufb in lifted SPU code ran the byte loop
        # (37% of in-exe samples in the 2026-11-08 profile).
        # PORT_AVX2 or PORT_SPU_AVX2 (both default OFF): -mavx2 -mfma too. With __AVX2__ spu_helpers.h takes its 4-lane
        # float paths (fa/fm/fma, csflt, fi...) instead of the per-lane scalar ones (spu__fma_any
        # was 13% of in-exe samples, MLAA is float-heavy). The exe then needs an AVX2 CPU.
        if(PORT_AVX2 OR PORT_SPU_AVX2)
            set_source_files_properties(${SPU_SOURCES} PROPERTIES COMPILE_OPTIONS "-O2;-msse4.1;-mavx2;-mfma")
            # The native float path is chosen by reading MXCSR before every operation.
            # ON makes it the only path (SPU_FLOAT_RZ=1, what run_port.sh sets anyway).
            option(PORT_SPU_RZ "Lifted SPU code for SPU_FLOAT_RZ=1 only" ON)
            if(PORT_SPU_RZ)
                set_source_files_properties(${SPU_SOURCES} PROPERTIES
                    COMPILE_OPTIONS "-O2;-msse4.1;-mavx2;-mfma;-mbmi;-mbmi2;-mlzcnt;-mmovbe;-frounding-math;-ffp-exception-behavior=ignore;-fdenormal-fp-math=dynamic"
                    COMPILE_DEFINITIONS "SPU_USE_DISPATCH_MT;SPU_FLOAT_RZ_STATIC")
                foreach(src IN LISTS SPU_SOURCES)      # spu_helpers.h, spu__x8_native
                    if(src MATCHES "/(msngSPURS_MP3|lsovl_mp3dec_1AD00|dsp_filter_39800)/")
                        set_source_files_properties("${src}" PROPERTIES COMPILE_DEFINITIONS "SPU_USE_DISPATCH_MT;SPU_FLOAT_RZ_STATIC;SPU_FLOAT_SOUND")
                    endif()
                endforeach()
            endif()
        else()
            set_source_files_properties(${SPU_SOURCES} PROPERTIES COMPILE_OPTIONS "-O2;-msse4.1")
        endif()
    endif()
endif()

# app.rc carries the icon, the version block and the manifest, and needs a
# resource compiler. Listing it as a source on a host that has none is not a
# link error, it is a "no rule to make" for a file nothing can consume.
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/app.rc")
    target_sources(${PROJECT_NAME} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/app.rc")
endif()

# The runtime for the same CPU as the lifted code beside it.
if(PORT_SPU_AVX2 AND (UNIX OR MINGW) AND NOT APPLE)
    target_compile_options(ps3recomp_runtime PRIVATE -march=x86-64-v3)
endif()

target_include_directories(${PROJECT_NAME} PRIVATE
    "${RECOMP_DIR}"                            # the generated ppu_recomp.h
    "${PS3RECOMP_DIR}/include"
    "${PS3RECOMP_DIR}/runtime/ppu"
    "${PS3RECOMP_DIR}/runtime/spu"
    "${PS3RECOMP_DIR}/runtime/memory"
    "${PS3RECOMP_DIR}/runtime/syscalls"
    "${PS3RECOMP_DIR}/runtime/platform"        # win32_compat.h and friends
    "${PS3RECOMP_DIR}/libs/video"
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(${PROJECT_NAME} PRIVATE
    ps3recomp_runtime
)
if(MINGW)
    # SDL2 and the others of the build kit (toolchain/libs): the on-screen keyboard and the mouse in the menus use it here
    target_include_directories(${PROJECT_NAME} PRIVATE "${CMAKE_PREFIX_PATH}/include")
endif()

# The runtime is C++, and on Apple also Objective-C. Letting CMake infer the
# link language from the generated C would leave the C++ standard library out.
set_target_properties(${PROJECT_NAME} PROPERTIES LINKER_LANGUAGE CXX)
# MotorStorm port: a link map so host RVAs from diag output can be symbolised.
if(MSVC)
    target_link_options(${PROJECT_NAME} PRIVATE "/MAP:${CMAKE_BINARY_DIR}/MotorStormRecomp.map")
elseif((UNIX OR MINGW) AND NOT APPLE)
    target_link_options(${PROJECT_NAME} PRIVATE "-Wl,-Map=${CMAKE_BINARY_DIR}/MotorStormRecomp.map")
endif()

# MotorStorm port, Linux: present through the toolkit's Vulkan backend instead of the
# headless null one. PS3RECOMP_RSX_VULKAN is the SDK option (see its CMakeLists); the
# define selects the backend in main.cpp.
if(PS3RECOMP_RSX_VULKAN)
    target_compile_definitions(${PROJECT_NAME} PRIVATE PS3RECOMP_RSX_VULKAN=1)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR MINGW)
        # Intercept the direct call from the PPU lift without modifying generated code.
        target_link_options(${PROJECT_NAME} PRIVATE "-Wl,--wrap=_Z13func_007E89ECP11ppu_context")
    endif()
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR MINGW)
    # taking and giving back a lock: the memory of the SPU jobs' records is watched there (rec_place in game_fixes.cpp)
    foreach(f 00F52854 00F5265C)
        target_link_options(${PROJECT_NAME} PRIVATE "-Wl,--wrap=_Z13func_${f}P11ppu_context")
    endforeach()
    # the mouse in the menus (menu_cursor.cpp): a widget is drawn, a screen is drawn
    foreach(f 0077C6AC 00785228)
        target_link_options(${PROJECT_NAME} PRIVATE "-Wl,--wrap=_Z13func_${f}P11ppu_context")
    endforeach()
    # a wide screen: the scene's camera (wide.cpp)
    target_link_options(${PROJECT_NAME} PRIVATE "-Wl,--wrap=_Z13func_006628E0P11ppu_context")
    # letters drawn as large as the picture is (game_fixes.cpp): reading the size at the end of a font's name
    target_link_options(${PROJECT_NAME} PRIVATE "-Wl,--wrap=_Z13func_00AA3308P11ppu_context")
    # files changed by a mod and their old copies on the disk cache (mod_files.cpp)
    target_link_options(${PROJECT_NAME} PRIVATE "-Wl,--wrap=_Z13func_006F7B88P11ppu_context")
    # MSA_SPUS: the game's four ways into libsre that carry an SPU count or per-SPU priorities (game_fixes.cpp)
    foreach(f 00F4D3AC 00F5100C 00F4D224 00F50BE4)
        target_link_options(${PROJECT_NAME} PRIVATE "-Wl,--wrap=_Z13func_${f}P11ppu_context")
    endforeach()
endif()
if(UNIX AND NOT APPLE)
    # the lifted code and the runtime use threads, dlopen (libvulkan, FFmpeg) and libm
    find_package(Threads REQUIRED)
    target_link_libraries(${PROJECT_NAME} PRIVATE Threads::Threads ${CMAKE_DL_LIBS} m)
endif()

# Windows system import libraries. dbghelp symbolizes crash-handler addresses
# against the PDB, user32 and gdi32 are what the backend's window and its GDI
# present are made of, and winmm is timeBeginPeriod. None of the four names
# anything a POSIX linker can find; the D3D12 backend's own imports come in
# through the #pragma comment(lib) in libs/video/rsx_d3d12_backend.c.
if(MINGW)
    target_link_options(${PROJECT_NAME} PRIVATE -static)      # libc++, libunwind and winpthread inside the program
endif()
if(WIN32)
    target_link_libraries(${PROJECT_NAME} PRIVATE
        dbghelp
        user32
        gdi32
        winmm
    )
endif()

# ---------------------------------------------------------------------------
# Compiler-specific flags
# ---------------------------------------------------------------------------
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(${PROJECT_NAME} PRIVATE
        -Wall -Wextra -Wno-unused-parameter
        -fno-strict-aliasing
        # The lift spells PPC arithmetic as signed C arithmetic, which must wrap;
        # without this, clang exploits overflow UB (e.g. folds "x*x < 0" to false).
        -fwrapv
        # The target-wide -O1 the SPU note above relies on, for a build whose
        # configuration sets no optimisation level (no CMAKE_BUILD_TYPE, or one
        # CMake has no defaults for). Without it every lifted PPU TU compiled at
        # -O0: each static inline helper (ppc_rlw64, vmx_w, vm_read32_inl) is a
        # real call that spills to the stack, and those calls were most of the
        # PPU thread's profile. -O1 keeps the huge TUs' build time sane. Debug
        # and the optimised configurations keep their own levels.
        $<$<NOT:$<CONFIG:Debug,Release,RelWithDebInfo,MinSizeRel>>:-O1>
    )
elseif(MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE
        /W3 /wd4100 /wd4244 /wd4267
        /Zc:__cplusplus         # report correct __cplusplus value
        # ppu_recomp.h defines PPU_FENCE, the lowering of the guest's
        # sync/lwsync/eieio/isync, and in C that is <stdatomic.h>. The lifter
        # writes C++ by default, but --single-file writes ppu_recomp.c, and a
        # port that took it would not compile without this. The runtime's own
        # build already carries the same flag for the same reason.
        /experimental:c11atomics
    )
    target_compile_definitions(${PROJECT_NAME} PRIVATE
        _CRT_SECURE_NO_WARNINGS
    )
endif()

# The lifted translation units are machine-generated and can run to hundreds of
# thousands of lines each, so they get their own flags:
#
#   - warnings off. They are about generated code and nobody will act on them,
#     and at this volume they bury the diagnostics that matter.
#   - no floating-point contraction. arm64 fuses a multiply and an add by
#     default; a PPC fmadd is spelt as one where the lifter means one.
#   - /bigobj on MSVC. A single lifted file routinely passes the 65,536-section
#     limit of the default object format.
if(MSVC)
    set_source_files_properties(${RECOMP_SOURCES} PROPERTIES
        COMPILE_OPTIONS "/w;/bigobj")
else()
    # MotorStorm port: PORT_PPU_AVX2=ON builds the lifted PPU code for x86-64-v3
    # (AVX2, FMA, BMI2, MOVBE). ppu_vmx.h then takes its four-lane float paths
    # (vmaddfp has ~25k call sites) and fmaf is one instruction instead of a libm
    # call. Results stay bit-identical (repo/runtime/ppu/tests/test_vmx_simd.c);
    # -ffp-contract=off still forbids fusing what the guest did not fuse.
    # The exe then needs an AVX2+FMA CPU (Haswell / Zen 1 or newer).
    option(PORT_PPU_AVX2 "Build the lifted PPU code for x86-64-v3 (AVX2+FMA)" OFF)
    if(PORT_PPU_AVX2)
        set_source_files_properties(${RECOMP_SOURCES} PROPERTIES
            COMPILE_OPTIONS "-w;-ffp-contract=off;-march=x86-64-v3;-fno-exceptions;-DPPU_FAST_STORES;-DPPU_FIXED_VM=0x100000000000ull;-DPPU_COH_AT=0xFFFFFC00000ull;-DPPU_REF_DISP8")
        # the same addresses for the mappings themselves
        set_source_files_properties(main.cpp PROPERTIES COMPILE_DEFINITIONS "PPU_FIXED_VM=0x100000000000ull;PPU_COH_AT=0xFFFFFC00000ull")
        set_source_files_properties("${PS3RECOMP_DIR}/runtime/spu/spu_coherency.c" TARGET_DIRECTORY ps3recomp_runtime
            PROPERTIES COMPILE_DEFINITIONS "PPU_COH_AT=0xFFFFFC00000ull")
        # A lifted function keeps the guest's registers in *ctx, which no callee can reach but through the pointer
        # it is given (PPU_CTX: noescape, restrict). clang stops looking for a leak after 100 uses of a pointer and
        # then assumes one, so in every larger function each call -- the out-of-line half of each store among them
        # -- made it write all registers back and read them again.
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            set_property(SOURCE ${RECOMP_SOURCES} APPEND PROPERTY COMPILE_OPTIONS "-mllvm=-capture-tracking-max-uses-to-explore=100000")
        endif()
    else()
        set_source_files_properties(${RECOMP_SOURCES} PROPERTIES
            COMPILE_OPTIONS "-w;-ffp-contract=off")
    endif()
endif()

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION bin)

# ---------------------------------------------------------------------------
# The window launcher (macOS)
# ---------------------------------------------------------------------------
# A title that replaces its executable (sys_game_process_exitspawn, done by a
# port as an exec) loses its window with the old process image. The launcher
# holds the window for the whole session instead: it runs the port with
# PS3RECOMP_HOST_SURFACES set, the Metal backend renders into IOSurfaces it
# shares (libs/video/rsx_host_surface.h), and the image an exec brings up
# attaches to the same window again. One Objective-C file and no runtime
# library, so it builds in seconds:
#
#   ./MyGameRecomp_window [--title T] [--size WxH] -- ./MyGameRecomp <args>
if(APPLE)
    enable_language(OBJC)
    add_executable(${PROJECT_NAME}_window "${PS3RECOMP_DIR}/tools/host_window/host_window.m")
    target_include_directories(${PROJECT_NAME}_window PRIVATE "${PS3RECOMP_DIR}/libs/video")
    target_compile_definitions(${PROJECT_NAME}_window PRIVATE HOST_WINDOW_TITLE="${PROJECT_NAME}")
    target_compile_options(${PROJECT_NAME}_window PRIVATE -fobjc-arc -Wall -Wextra -Wno-unused-parameter)
    target_link_libraries(${PROJECT_NAME}_window PRIVATE
        "-framework AppKit" "-framework Metal" "-framework QuartzCore" "-framework IOSurface")
    install(TARGETS ${PROJECT_NAME}_window RUNTIME DESTINATION bin)
endif()

# ---------------------------------------------------------------------------
# MotorStorm port: LLE firmware modules from the user's own decrypted PRX
# (tools/lift_prx_module.sh <name> <base> -> recompiled_prx/<name>; not committed).
# ---------------------------------------------------------------------------
set(LLE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../recompiled_prx" CACHE PATH "lifted firmware modules")
set(LLE_MODULES libsre libfont libfontFT libfreetype)
foreach(m IN LISTS LLE_MODULES)
    file(GLOB _src CONFIGURE_DEPENDS "${LLE_DIR}/${m}/*.cpp" "${LLE_DIR}/${m}/*.c")
    if(NOT _src)
        message(FATAL_ERROR "No lifted ${m} in ${LLE_DIR}/${m}; run tools/lift_prx_module.sh")
    endif()
    # each lift has its own header defining the same types: one include dir per module's TUs
    if(MSVC)
        set(_lle_opts "/w;/bigobj")
    else()
        set(_lle_opts "-w;-ffp-contract=off")
    endif()
    set_source_files_properties(${_src} PROPERTIES COMPILE_OPTIONS "${_lle_opts}"
        INCLUDE_DIRECTORIES "${LLE_DIR}/${m};${PS3RECOMP_DIR}/runtime/prx")
    target_sources(${PROJECT_NAME} PRIVATE ${_src})
    message(STATUS "LLE module:      ${m}")
endforeach()
target_include_directories(${PROJECT_NAME} PRIVATE "${PS3RECOMP_DIR}/runtime/prx")

# MotorStorm port: lifted SPURS policy modules registered as LS-0xA00 overlays
# (tools/lift_spurs_pms.py -> ${SPU_DIR}/pm_register.c; local only).
if(PORT_ENABLE_SPU AND EXISTS "${SPU_DIR}/pm_register.c")
    target_sources(${PROJECT_NAME} PRIVATE "${SPU_DIR}/pm_register.c")
    set_source_files_properties("${SPU_DIR}/pm_register.c" PROPERTIES
        INCLUDE_DIRECTORIES "${PS3RECOMP_DIR}/runtime/spu")
    message(STATUS "SPURS PMs:       ${SPU_DIR}/pm_register.c")
endif()
