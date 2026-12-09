cmake_minimum_required(VERSION 3.16)
project(flypy VERSION 1.0.0 LANGUAGES CXX ASM)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(FLYPY_BUILD_STATIC "Build 100% static portable binary compatible with CentOS 7 (Linux 3.10)" OFF)
option(FLYPY_STATIC_LIBSTDCPP "Statically link libstdc++ and libgcc (for native CentOS 7 builds without glibc-static)" OFF)
option(FLYPY_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(FLYPY_BUILD_TESTS "Build Flypy unit and end-to-end test suite" ON)
option(FLYPY_BUILD_X11_E2E_CLIENT "Link test-only real libX11 interop check when Xlib is present on build host" ON)

add_compile_options(-Wall -Wextra -Wpedantic)

if(FLYPY_BUILD_STATIC)
    add_compile_options(-march=x86-64 -mtune=generic -ffunction-sections -fdata-sections)
    add_link_options(-static -Wl,--gc-sections)
elseif(FLYPY_STATIC_LIBSTDCPP)
    add_compile_options(-march=x86-64 -mtune=generic -ffunction-sections -fdata-sections)
    add_link_options(-static-libstdc++ -static-libgcc -Wl,--gc-sections)
endif()

if(FLYPY_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
endif()

# 1. Core library (zero GUI / external library dependencies)
add_library(flypy_core STATIC
    src/core/platform_nosudo.cpp
    src/core/utf8.cpp
    src/core/shuangpin.cpp
    src/core/dictionary.cpp
    src/core/decoder.cpp
    src/core/punctuation.cpp
    src/core/config.cpp
    src/core/ime_session.cpp
    src/ui/font_engine.cpp
    src/ui/candidate_renderer.cpp
    src/frontend/xim/x11_wire.cpp
    src/frontend/xim/xim_protocol.cpp
    src/frontend/xim/xim_server.cpp
    src/frontend/pty/pty_shell.cpp
    src/frontend/cli/cli_runner.cpp
)
target_include_directories(flypy_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

# 2. Build-time pure C++23 dictionary compiler (always native host executable)
add_executable(flypy_dict_gen tools/dict_gen.cpp)
target_link_libraries(flypy_dict_gen PRIVATE flypy_core)

set(FLYPY_GENERATED_DICT "${CMAKE_CURRENT_BINARY_DIR}/flypy_sys.dict")
set(FLYPY_FALLBACK_FONT "${CMAKE_CURRENT_SOURCE_DIR}/data/fallback_font_16.bin")

add_custom_command(
    OUTPUT "${FLYPY_GENERATED_DICT}"
    COMMAND flypy_dict_gen
            "${CMAKE_CURRENT_SOURCE_DIR}/data/lexicon.tsv"
            "${CMAKE_CURRENT_SOURCE_DIR}/data/bigrams.tsv"
            "${FLYPY_GENERATED_DICT}"
    DEPENDS flypy_dict_gen
            "${CMAKE_CURRENT_SOURCE_DIR}/data/lexicon.tsv"
            "${CMAKE_CURRENT_SOURCE_DIR}/data/bigrams.tsv"
    COMMENT "Compiling Flypy binary system dictionary (v2)"
    VERBATIM
)
add_custom_target(flypy_sys_dict_target DEPENDS "${FLYPY_GENERATED_DICT}")

# 3. 16-byte aligned .incbin embedded resource library (with .note.GNU-stack RW marker)
add_library(flypy_embedded STATIC
    src/embedded_resources.S
    src/embedded_resources.cpp
)
add_dependencies(flypy_embedded flypy_sys_dict_target)
target_include_directories(flypy_embedded PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_source_files_properties(src/embedded_resources.S PROPERTIES
    COMPILE_DEFINITIONS "FLYPY_SYS_DICT_BIN_PATH=\"${FLYPY_GENERATED_DICT}\";FLYPY_FONT16_BIN_PATH=\"${FLYPY_FALLBACK_FONT}\""
    OBJECT_DEPENDS "${FLYPY_GENERATED_DICT};${FLYPY_FALLBACK_FONT}"
)

# 4. Main unified `flypy` executable (zero external .so dependencies!)
add_executable(flypy src/main.cpp)
target_link_libraries(flypy PRIVATE flypy_core flypy_embedded)

# 5. Automated Unit & E2E Test Suite
if(FLYPY_BUILD_TESTS)
    enable_testing()

    set(FLYPY_TEST_SOURCES
        tests/test_main.cpp
        tests/test_shuangpin.cpp
        tests/test_dictionary_and_decoder.cpp
        tests/test_session_and_punct.cpp
        tests/test_ui_renderer.cpp
        tests/test_e2e_pty_and_pipe.cpp
        tests/test_e2e_xim.cpp
        tests/test_centos7_abi_seccomp.cpp
    )

    add_executable(flypy_tests ${FLYPY_TEST_SOURCES})
    target_include_directories(flypy_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(flypy_tests PRIVATE flypy_core flypy_embedded)
    target_compile_definitions(flypy_tests PRIVATE
        FLYPY_BIN_PATH="$<TARGET_FILE:flypy>"
        FLYPY_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )
    add_dependencies(flypy_tests flypy)

    # Optional real libX11.so.6 interoperability test (never linked into `flypy` itself, and skipped in -static build!)
    if(FLYPY_BUILD_X11_E2E_CLIENT AND NOT FLYPY_BUILD_STATIC)
        find_library(HOST_X11_LIB X11)
        find_path(HOST_X11_INC X11/Xlib.h)
        if(HOST_X11_LIB AND HOST_X11_INC)
            message(STATUS "Found host libX11 (${HOST_X11_LIB}): enabling live XOpenIM/Xutf8LookupString E2E test")
            target_compile_definitions(flypy_tests PRIVATE FLYPY_HAS_HOST_LIBX11=1)
            target_include_directories(flypy_tests PRIVATE ${HOST_X11_INC})
            target_link_libraries(flypy_tests PRIVATE ${HOST_X11_LIB})
        endif()
    endif()

    add_test(NAME flypy_all_tests COMMAND flypy_tests)
endif()
