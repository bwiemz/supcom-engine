# libFuzzer harnesses for untrusted binary parsers and network wire decoders.
#
# Built only when -DOSC_BUILD_FUZZERS=ON with Clang, typically alongside
# -DOSC_SANITIZE="fuzzer-no-link;address;undefined" so engine libraries receive
# coverage instrumentation and sanitizer checks.

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "OSC_BUILD_FUZZERS requires Clang (libFuzzer)")
endif()

function(osc_add_fuzzer name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE osc::warnings spdlog::spdlog ${ARGN})
    if(NOT "fuzzer-no-link" IN_LIST OSC_SANITIZE)
        target_compile_options(${name} PRIVATE -fsanitize=fuzzer)
    endif()
    target_link_options(${name} PRIVATE -fsanitize=fuzzer)
endfunction()

osc_add_fuzzer(fuzz_sca fuzz_sca.cpp osc::sim)
osc_add_fuzzer(fuzz_scm fuzz_scm.cpp osc::sim)
osc_add_fuzzer(fuzz_dds fuzz_dds.cpp osc::renderer)
osc_add_fuzzer(fuzz_scmap fuzz_scmap.cpp osc::map)
osc_add_fuzzer(fuzz_sfd fuzz_sfd.cpp osc::video)
osc_add_fuzzer(fuzz_wire fuzz_wire.cpp osc::sim)
osc_add_fuzzer(fuzz_lobby_wire fuzz_lobby_wire.cpp osc::lua)
osc_add_fuzzer(fuzz_reliable_udp fuzz_reliable_udp.cpp osc::sim)
