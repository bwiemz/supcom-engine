# Project-wide compile options.
#
# Warnings apply only to first-party targets (link osc::warnings PRIVATE);
# vendored code keeps its own settings. Sanitizers apply to every target so
# ASan/UBSan see the whole process, vendored Lua included.

# MSVC: /EHs instead of the default /EHsc. Lua is built as C++ and raises
# errors as C++ exceptions through its extern "C" API; /EHsc lets the
# compiler assume extern "C" functions never throw and drop the unwind
# (destructor) code around every Lua call.
if(MSVC)
    string(REPLACE "/EHsc" "/EHs" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    if(NOT CMAKE_CXX_FLAGS MATCHES "/EHs")
        string(APPEND CMAKE_CXX_FLAGS " /EHs")
    endif()
endif()

# Floating point: the sim must compute the same bits on every compiler and
# CPU (lockstep, replays). No contraction into fused multiply-adds -- GCC's
# default outside ISO mode and Clang's within an expression; it changes the
# rounding wherever the CPU has FMA (ARM64, x86-64 built for AVX2) -- and
# MSVC's precise model. Passed at both compile and link time so LTO codegen
# never re-enables FMA contraction. x86-64 uses SSE2, so there is no x87
# excess precision; 32-bit x86 would have it.
if(MSVC)
    add_compile_options(/fp:precise)
else()
    add_compile_options(-ffp-contract=off)
    add_link_options(-ffp-contract=off)
endif()
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(WARNING "32-bit builds may use x87 excess precision: the sim would not be "
                    "deterministic across platforms")
endif()

# Plain char is unsigned on aarch64 Linux, signed on x86-64, under MSVC and on Apple's arm64.
if(NOT MSVC)
    add_compile_options(-fsigned-char)
endif()

# Release / RelWithDebInfo optimization: CMake's RelWithDebInfo defaults to -O2
# on GCC/Clang (and /Ob1 on MSVC). Upgrade to -O3 while keeping -g so profiles
# and crash backtraces retain full DWARF symbolication.
if(MSVC)
    foreach(_osc_var IN ITEMS CMAKE_C_FLAGS_RELWITHDEBINFO CMAKE_CXX_FLAGS_RELWITHDEBINFO)
        string(REPLACE "/Ob1" "/Ob2" ${_osc_var} "${${_osc_var}}")
    endforeach()
else()
    add_compile_options($<$<OR:$<CONFIG:RelWithDebInfo>,$<CONFIG:Release>>:-O3>)
endif()

add_library(osc_warnings INTERFACE)
add_library(osc::warnings ALIAS osc_warnings)
if(MSVC)
    target_compile_options(osc_warnings INTERFACE /W3 /permissive- /utf-8)
else()
    target_compile_options(osc_warnings INTERFACE -Wall -Wextra -Wno-unused-parameter)
endif()

# Warnings as errors for first-party code on GCC/Clang. Off by default, so a
# newer local compiler's new warnings don't stop a build; CI's Linux jobs
# turn it on, so the code stays warning-clean on the compilers CI pins.
option(OSC_WERROR "Treat first-party warnings as errors (GCC/Clang)" OFF)
if(OSC_WERROR AND NOT MSVC)
    target_compile_options(osc_warnings INTERFACE -Werror)
endif()

set(OSC_SANITIZE "" CACHE STRING
    "Sanitizers to enable on GCC/Clang, e.g. address;undefined")
if(OSC_SANITIZE)
    if(MSVC)
        message(WARNING "OSC_SANITIZE is only supported with GCC/Clang; ignoring")
    else()
        list(JOIN OSC_SANITIZE "," _osc_sanitizers)
        add_compile_options(-fsanitize=${_osc_sanitizers} -fno-omit-frame-pointer)
        add_link_options(-fsanitize=${_osc_sanitizers})
        message(STATUS "Sanitizers enabled: ${_osc_sanitizers}")
    endif()
endif()

# Link-Time Optimization (LTO on GCC/MSVC, ThinLTO on Clang) for Release and
# RelWithDebInfo. Targets that rely on -fno-strict-aliasing (osc_fdlibm) opt
# out via INTERPROCEDURAL_OPTIMIZATION FALSE.
option(OSC_LTO "Enable Link-Time Optimization (LTO/ThinLTO) for Release/RelWithDebInfo" OFF)
if(OSC_LTO AND NOT OSC_SANITIZE)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _osc_ipo_supported OUTPUT _osc_ipo_error)
    if(_osc_ipo_supported)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO ON)
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            add_link_options($<$<OR:$<CONFIG:RelWithDebInfo>,$<CONFIG:Release>>:-flto=auto>)
        endif()
        message(STATUS "LTO enabled for Release/RelWithDebInfo")
    else()
        message(STATUS "OSC_LTO requested but IPO not supported: ${_osc_ipo_error}")
    endif()
endif()

# Optional Profile-Guided Optimization (PGO).
set(OSC_PGO_GENERATE "" CACHE PATH
    "Directory for PGO instrumentation profiles (non-empty enables profile generation)")
set(OSC_PGO_USE "" CACHE PATH
    "Profile directory (GCC) or merged .profdata/.pgd file (Clang/MSVC) for PGO use")
if(OSC_PGO_GENERATE AND OSC_PGO_USE)
    message(FATAL_ERROR "OSC_PGO_GENERATE and OSC_PGO_USE are mutually exclusive")
endif()
if(OSC_PGO_GENERATE)
    if(MSVC)
        add_compile_options(/GL)
        add_link_options(/LTCG "/GENPROFILE:PGD=${OSC_PGO_GENERATE}/opensupcom.pgd")
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_compile_options("-fprofile-generate=${OSC_PGO_GENERATE}")
        add_link_options("-fprofile-generate=${OSC_PGO_GENERATE}")
    else()
        add_compile_options("-fprofile-generate=${OSC_PGO_GENERATE}" -fprofile-update=atomic)
        add_link_options("-fprofile-generate=${OSC_PGO_GENERATE}")
    endif()
    message(STATUS "PGO profile generation enabled -> ${OSC_PGO_GENERATE}")
elseif(OSC_PGO_USE)
    if(MSVC)
        add_compile_options(/GL)
        add_link_options(/LTCG "/USEPROFILE:PGD=${OSC_PGO_USE}")
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_compile_options("-fprofile-use=${OSC_PGO_USE}"
                            -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date)
        add_link_options("-fprofile-use=${OSC_PGO_USE}")
    else()
        add_compile_options("-fprofile-use=${OSC_PGO_USE}" -fprofile-correction -Wno-missing-profile)
        add_link_options("-fprofile-use=${OSC_PGO_USE}")
    endif()
    message(STATUS "PGO optimization enabled <- ${OSC_PGO_USE}")
endif()

# Compile-time gate for lua_lock(L) cross-thread check (OE-134): active in
# Debug and sanitizer builds by default, compiled out in Release/RelWithDebInfo
# unless explicitly overridden with -DOSC_LUA_THREAD_CHECK=ON.
set(OSC_LUA_THREAD_CHECK "AUTO" CACHE STRING
    "Enable Lua cross-thread lua_lock check (AUTO=Debug/Sanitizers only, ON, OFF)")
set_property(CACHE OSC_LUA_THREAD_CHECK PROPERTY STRINGS AUTO ON OFF)
