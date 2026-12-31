cmake_minimum_required(VERSION 3.12...3.28)

# Use static runtime library on Windows to avoid DLL dependencies
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

find_package(Python3 COMPONENTS Interpreter REQUIRED)
execute_process(
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/version.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    RESULT_VARIABLE LEMONADE_VERSION_RESULT
    OUTPUT_VARIABLE LEMONADE_VERSION
    ERROR_VARIABLE LEMONADE_VERSION_ERROR
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
if(NOT LEMONADE_VERSION_RESULT EQUAL 0)
    message(FATAL_ERROR "Failed to determine Lemonade version: ${LEMONADE_VERSION_ERROR}")
endif()

string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)" LEMONADE_NUMERIC_VERSION "${LEMONADE_VERSION}")
if(NOT LEMONADE_NUMERIC_VERSION)
    set(LEMONADE_NUMERIC_VERSION "0.0.0")
endif()

project(lemon_cpp VERSION ${LEMONADE_NUMERIC_VERSION})
set(PROJECT_VERSION "${LEMONADE_VERSION}")
set(lemon_cpp_VERSION "${LEMONADE_VERSION}")

math(EXPR LEMONADE_MSI_VERSION_YEAR "${PROJECT_VERSION_MAJOR} % 100")
set(LEMONADE_MSI_VERSION
    "${LEMONADE_MSI_VERSION_YEAR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH}"
)
message(STATUS "Lemonade version: ${PROJECT_VERSION}")

include(CTest)

# Aggregate build target for the C++ tests selected by packaging CI.
# Platform-specific tests add themselves only inside their existing if() block.
if(NOT TARGET cpp-ci-tests)
    add_custom_target(cpp-ci-tests)
endif()

# Every test carries a wall-clock bound, so a stuck test fails the run instead of
# eating it. Measured across all 145 declared tests: the slowest is 14 s and all
# but four finish under 0.3 s, so reaching this bound means stuck rather than
# slow. A test whose runtime is defined by waiting on a timeout constant states a
# larger bound at its call site instead of raising this number for everyone.
set(cpp_ci_test_timeout 120)

# Label a CTest test for the packaging CI and make the aggregate build target
# depend on every executable/helper target needed by that test. Internal helper
# used by add_cpp_ci_test(); call add_cpp_ci_test() instead of this directly.
#
# Usage:
#   register_cpp_ci_test(TestName test_target [additional_target...])
function(register_cpp_ci_test test_name)
    set_tests_properties(
        ${test_name}
        PROPERTIES
            LABELS "cpp-ci"
    )

    if(ARGN)
        add_dependencies(
            cpp-ci-tests
            ${ARGN}
        )
    endif()
endfunction()

# Declare a CTest test with an explicit CI decision. This is the ONLY supported
# way to add a test: direct add_test() is disabled (see the override installed
# before the test section) so that every test states, at its call site, whether
# it runs in the packaging CI (`ctest -L cpp-ci`).
#
#   * CI ON  -> the test is labeled cpp-ci and its build target(s) become a
#               dependency of the cpp-ci-tests aggregate target.
#   * CI OFF -> the test is created for local/other runs but excluded from CI.
#
# The enclosing if() MUST test BUILD_TESTING. Distro packaging configures with
# BUILD_TESTING=OFF so it does not build ~40 test binaries it then discards, and
# calling this helper in that configuration is a fatal error rather than a
# silent return to the slow build:
#
#   if(BUILD_TESTING AND EXISTS "${_FOO_TEST_SRC}")
#       add_executable(test_foo ...)
#       add_cpp_ci_test(FooTest CI ON COMMAND test_foo)
#   endif()
#
# Usage:
#   add_cpp_ci_test(<TestName>
#                   CI <ON|OFF>                 # required, explicit CI decision
#                   COMMAND <command> [args...] # required, what CTest runs
#                   [DEPENDS <target>...])      # CI build deps; defaults to the
#                                               # first COMMAND token (the test
#                                               # executable target)
#                   [TIMEOUT <seconds>]         # wall-clock bound; defaults to
#                                               # cpp_ci_test_timeout. State one
#                                               # only when the test waits on a
#                                               # constant it does not control
function(add_cpp_ci_test test_name)
    cmake_parse_arguments(ACT "" "CI;TIMEOUT" "COMMAND;DEPENDS" ${ARGN})

    if(ACT_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR
            "add_cpp_ci_test(${test_name}): unexpected argument(s) '${ACT_UNPARSED_ARGUMENTS}' "
            "(check for a misspelled CI/COMMAND/DEPENDS keyword)")
    endif()
    if(NOT DEFINED ACT_CI)
        message(FATAL_ERROR
            "add_cpp_ci_test(${test_name}): required 'CI <ON|OFF>' argument is missing")
    endif()
    string(TOUPPER "${ACT_CI}" _act_ci)
    if(NOT _act_ci STREQUAL "ON" AND NOT _act_ci STREQUAL "OFF")
        message(FATAL_ERROR
            "add_cpp_ci_test(${test_name}): CI must be exactly ON or OFF, got '${ACT_CI}'")
    endif()
    if(NOT ACT_COMMAND)
        message(FATAL_ERROR
            "add_cpp_ci_test(${test_name}): required 'COMMAND <command>' argument is missing")
    endif()
    if(ACT_TIMEOUT AND NOT ACT_TIMEOUT MATCHES "^[1-9][0-9]*$")
        message(FATAL_ERROR
            "add_cpp_ci_test(${test_name}): TIMEOUT must be a positive number of seconds, "
            "got '${ACT_TIMEOUT}'")
    endif()
    # Distro packaging configures with BUILD_TESTING=OFF and never runs or ships
    # a test, so reaching here means the enclosing if() forgot to check it —
    # which silently puts the whole test suite back into every package build.
    if(NOT BUILD_TESTING)
        message(FATAL_ERROR
            "add_cpp_ci_test(${test_name}): declared with BUILD_TESTING=OFF. Add "
            "BUILD_TESTING to the enclosing if() guard, as the other test blocks do.")
    endif()

    # _add_test is the built-in add_test preserved by the override below, so this
    # helper stays exempt from the direct-add_test() ban it enforces.
    _add_test(NAME ${test_name} COMMAND ${ACT_COMMAND})

    # Applied whether or not the test runs in CI: a hang is just as costly in a
    # local run, which is how this bound came to exist.
    if(ACT_TIMEOUT)
        set_tests_properties(${test_name} PROPERTIES TIMEOUT ${ACT_TIMEOUT})
    else()
        set_tests_properties(${test_name} PROPERTIES TIMEOUT ${cpp_ci_test_timeout})
    endif()

    # get_config_dir() lives in the server core, so a test that does not link the
    # core cannot reach the real config dir and has nothing to redirect. That is
    # the exact set, not a heuristic: linking the isolation TU into the others
    # only breaks their link with undefined path_utils symbols.
    list(GET ACT_COMMAND 0 _act_target)
    if(TARGET ${_act_target})
        get_target_property(_act_libs ${_act_target} LINK_LIBRARIES)
        if(_act_libs AND "lemonade-server-core" IN_LIST _act_libs)
            if(NOT TARGET lemonade-test-isolation)
                message(FATAL_ERROR
                    "add_cpp_ci_test(${test_name}): lemonade-test-isolation does not exist, "
                    "so this test would run against the real config dir. Its source is pruned "
                    "from trees that carry no tests (see .dockerignore), which is also where "
                    "no test target is declared, so reaching here means the two disagree.")
            endif()
            target_link_libraries(${_act_target} PRIVATE lemonade-test-isolation)
        endif()
    endif()

    if(_act_ci STREQUAL "ON")
        if(ACT_DEPENDS)
            register_cpp_ci_test(${test_name} ${ACT_DEPENDS})
        else()
            list(GET ACT_COMMAND 0 _act_ci_target)
            register_cpp_ci_test(${test_name} ${_act_ci_target})
        endif()
    endif()
endfunction()


# Export compile_commands.json for clangd/IntelliSense
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Enable Objective-C++ for macOS Metal support
if(APPLE)
    enable_language(OBJCXX)
endif()

# Prevent finding Homebrew libraries on macOS to use system ones
if(APPLE)
    set(CMAKE_IGNORE_PATH "/opt/homebrew/lib" "/opt/homebrew/include")
endif()
# Set default install prefix to /opt on Linux if not specified
if(UNIX AND NOT APPLE AND CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "/opt" CACHE PATH "Install prefix" FORCE)
endif()

# Include GNUInstallDirs for standard installation directories
include(GNUInstallDirs)
     # Install man pages
     install(FILES
          ${CMAKE_SOURCE_DIR}/docs/man/man1/lemond.1
          ${CMAKE_SOURCE_DIR}/docs/man/man1/lemonade.1
          DESTINATION ${CMAKE_INSTALL_MANDIR}/man1
     )

# ============================================================
# Self-describing backends registry
# ============================================================
# The authoritative backend list. Each entry is "<recipe>|<stem>":
#   recipe - the recipe string used in server_models.json (may contain dashes)
#   stem   - identifier-safe name of the definition at resources/backends/<stem>.json.
#            The descriptor is generated from that definition. A schema-v1
#            definition registers through server/backends/<stem>/<stem>_server.cpp;
#            a schema-v2 definition registers through its fixed builtin policy.
#            A stem without a definition instead compiles a hand-written
#            include/lemon/backends/<stem>/<stem>.h descriptor and <stem>_server.h
#            factory.
#
# The codegen later in this file (see "Self-describing backends registry codegen")
# compiles each backend's sources and regenerates the registry headers. Because
# this list is a tracked input, editing it forces regeneration on the next build
# (a file(GLOB) would silently miss a newly added backend). Descriptors link into
# both the lemonade CLI and lemond; only lemond links the server sources.
set(LEMON_BACKENDS
    # "<recipe>|<stem>"
    "llamacpp|llamacpp"
    "llamacpp-hrx|hrx"
    "loom|loom"
    "strata|strata"
    "whispercpp|whispercpp"
    "moonshine|moonshine"
    "kokoro|kokoro"
    "sd-cpp|sdcpp"
    "flm|fastflowlm"
    "ryzenai-llm|ryzenai"
    "vllm|vllm"
    "thenoise|thenoise"
    "ds4|ds4"
    "cloud|cloud"
    "thinksound|thinksound"
    "acestep|acestep"
    "onnxruntime|onnxruntime"
    "trellis|trellis"
    "openmoss|openmoss"
    "gufo|gufo"
    "rocmfpx|rocmfpx"
    "halogen|halogen"
    "sglang|sglang"
)

# ============================================================
# Tauri app source paths (used by both runtime and installers)
# ============================================================
get_filename_component(TAURI_APP_SOURCE_DIR "${CMAKE_SOURCE_DIR}/src/app" ABSOLUTE)
set(TAURI_APP_CARGO_DIR "${TAURI_APP_SOURCE_DIR}/src-tauri")
set(TAURI_APP_CARGO_TARGET "${TAURI_APP_CARGO_DIR}/target/release")
# Staging directory that mirrors the Electron layout the installers expect.
# A post-build copy step lands the Tauri output here so downstream logic
# (WiX fragment generation, CPack component install, etc.) doesn't need to
# know where Cargo puts its artifacts.
set(TAURI_APP_BUILD_DIR "${CMAKE_BINARY_DIR}/app")
if(WIN32)
    set(TAURI_APP_UNPACKED_DIR "${TAURI_APP_BUILD_DIR}")
    set(TAURI_EXE_NAME "lemonade-app.exe")
elseif(APPLE)
    set(TAURI_APP_UNPACKED_DIR "${TAURI_APP_BUILD_DIR}")
    set(TAURI_EXE_NAME "lemonade-app.app")
else()
    set(TAURI_APP_UNPACKED_DIR "${TAURI_APP_BUILD_DIR}")
    set(TAURI_EXE_NAME "lemonade-app")
endif()

# ============================================================
# Web App source paths
# ============================================================
get_filename_component(WEB_APP_SOURCE_DIR "${CMAKE_SOURCE_DIR}/src/web-app" ABSOLUTE)
get_filename_component(APP_SOURCE_DIR "${CMAKE_SOURCE_DIR}/src/app" ABSOLUTE)
set(WEB_APP_BUILD_DIR "${CMAKE_BINARY_DIR}/resources/web-app")

# When ON, use system-provided Node.js modules (for example, webpack and distro-packaged JS deps)
# instead of installing project-local dependencies with npm for web-app builds.
option(USE_SYSTEM_NODEJS_MODULES "Use system-installed Node.js modules for building the Web app" OFF)


# C++ Standard
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Try system packages first, fall back to FetchContent if not available
# Define minimum version requirements based on FetchContent git tags
set(MIN_NLOHMANN_JSON_VERSION "3.11.3")
set(MIN_CLI11_VERSION "2.4.2")
set(MIN_CURL_VERSION "8.5.0")
set(MIN_ZSTD_VERSION "1.5.5")
set(DOWNLOAD_ZSTD_VERSION "1.5.7")
set(MIN_HTTPLIB_VERSION "0.26.0")
set(MIN_LWS_VERSION "4.3.3")

find_package(PkgConfig QUIET)

# Try to find system packages with version requirements
find_package(nlohmann_json ${MIN_NLOHMANN_JSON_VERSION} QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(CURL QUIET libcurl>=${MIN_CURL_VERSION})
    pkg_check_modules(ZSTD QUIET libzstd>=${MIN_ZSTD_VERSION})
    pkg_check_modules(LWS QUIET libwebsockets>=${MIN_LWS_VERSION})
endif()

include(${CMAKE_SOURCE_DIR}/cmake/DetectSystemHttplib.cmake)
if(NOT APPLE)
    detect_system_httplib(${MIN_HTTPLIB_VERSION})
else()
    set(HTTPLIB_FOUND FALSE)
endif()
find_path(CLI11_INCLUDE_DIRS "CLI/CLI.hpp")
# Verify CLI11 version if found
if(CLI11_INCLUDE_DIRS)
    if(EXISTS "${CLI11_INCLUDE_DIRS}/CLI/Version.hpp")
        file(STRINGS "${CLI11_INCLUDE_DIRS}/CLI/Version.hpp" CLI11_VERSION_LINE REGEX "^#define CLI11_VERSION ")
        if(CLI11_VERSION_LINE)
            string(REGEX REPLACE "^#define CLI11_VERSION \"([0-9]+\\.[0-9]+\\.[0-9]+)\"" "\\1" CLI11_VERSION "${CLI11_VERSION_LINE}")
            if(CLI11_VERSION VERSION_LESS MIN_CLI11_VERSION)
                message(STATUS "System CLI11 version ${CLI11_VERSION} is less than required ${MIN_CLI11_VERSION}")
                unset(CLI11_INCLUDE_DIRS)
            endif()
        endif()
    endif()
endif()

# Determine which dependencies need to be fetched
set(USE_SYSTEM_JSON ${nlohmann_json_FOUND})
set(USE_SYSTEM_CURL ${CURL_FOUND})
set(USE_SYSTEM_ZSTD ${ZSTD_FOUND})
set(USE_SYSTEM_CLI11 ${CLI11_INCLUDE_DIRS})
set(USE_SYSTEM_HTTPLIB ${HTTPLIB_FOUND})
set(USE_SYSTEM_LWS ${LWS_FOUND})

# On macOS, always statically link dependencies to avoid Homebrew dylib issues
if(APPLE)
    set(USE_SYSTEM_ZSTD OFF)
    set(USE_SYSTEM_CURL OFF)
    set(USE_SYSTEM_HTTPLIB OFF)
    set(USE_SYSTEM_LWS OFF)
endif()

if(USE_SYSTEM_JSON)
    message(STATUS "Using system nlohmann_json (>= ${MIN_NLOHMANN_JSON_VERSION})")
else()
    message(STATUS "System nlohmann_json not found or version < ${MIN_NLOHMANN_JSON_VERSION}, will use FetchContent")
endif()

if(USE_SYSTEM_CURL)
    message(STATUS "Using system libcurl (version ${CURL_VERSION}, >= ${MIN_CURL_VERSION})")
else()
    message(STATUS "System libcurl not found or version < ${MIN_CURL_VERSION}, will use FetchContent")
endif()

if(USE_SYSTEM_ZSTD)
    message(STATUS "Using system zstd (version ${ZSTD_VERSION}, >= ${MIN_ZSTD_VERSION})")
else()
    message(STATUS "System zstd not found or version < ${MIN_ZSTD_VERSION}, will use FetchContent")
endif()

if(USE_SYSTEM_CLI11)
    if(CLI11_VERSION)
        message(STATUS "Using system CLI11 (version ${CLI11_VERSION}, >= ${MIN_CLI11_VERSION})")
    else()
        message(STATUS "Using system CLI11 (>= ${MIN_CLI11_VERSION})")
    endif()
else()
    message(STATUS "System CLI11 not found or version < ${MIN_CLI11_VERSION}, will use FetchContent")
endif()

if(USE_SYSTEM_HTTPLIB)
    if(HTTPLIB_VERSION)
        message(STATUS "Using system cpp-httplib (version ${HTTPLIB_VERSION}, >= ${MIN_HTTPLIB_VERSION})")
    else()
        message(STATUS "Using system cpp-httplib (>= ${MIN_HTTPLIB_VERSION})")
    endif()
else()
    message(STATUS "System cpp-httplib not found or version < ${MIN_HTTPLIB_VERSION}, will use FetchContent")
endif()

if(USE_SYSTEM_LWS)
    if(LWS_VERSION)
        message(STATUS "Using system libwebsockets (version ${LWS_VERSION}, >= ${MIN_LWS_VERSION})")
    else()
        message(STATUS "Using system libwebsockets (>= ${MIN_LWS_VERSION})")
    endif()
else()
    message(STATUS "System libwebsockets not found or version < ${MIN_LWS_VERSION}, will use FetchContent")
endif()

# ============================================================
# Common dependency configurations
# ============================================================

# Common configurations for all dependencies
set(BUILD_SHARED_LIBS OFF CACHE INTERNAL "")  # Build static libraries
# Link to MSVC library statically
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Fetch missing dependencies
if(NOT USE_SYSTEM_JSON OR NOT USE_SYSTEM_CURL OR NOT USE_SYSTEM_ZSTD OR NOT USE_SYSTEM_CLI11 OR NOT USE_SYSTEM_HTTPLIB OR NOT USE_SYSTEM_LWS)
    include(FetchContent)
endif()

if(APPLE)
    # brotli (MIT License) - required by httplib for compression on macOS
    FetchContent_Declare(brotli
        GIT_REPOSITORY https://github.com/google/brotli.git
        GIT_TAG ed738e842d2fbdf2d6459e39267a633c4a9b2f5d  # v1.1.0
        GIT_SHALLOW TRUE
        EXCLUDE_FROM_ALL
    )
endif()

# === nlohmann/json ===
if(NOT USE_SYSTEM_JSON)
    FetchContent_Declare(json
        GIT_REPOSITORY https://github.com/nlohmann/json.git
        GIT_TAG 9cca280a4d0ccf0c08f47a99aa71d1b0e52f8d03  # v3.11.3
        GIT_SHALLOW TRUE
    )
    set(JSON_BuildTests OFF CACHE INTERNAL "")
    set(JSON_Install OFF CACHE INTERNAL "")
    FetchContent_MakeAvailable(json)
endif()

# === CLI11 ===
if(NOT USE_SYSTEM_CLI11)
    FetchContent_Declare(CLI11
        GIT_REPOSITORY https://github.com/CLIUtils/CLI11.git
        GIT_TAG 6c7b07a878ad834957b98d0f9ce1dbe0cb204fc9  # v2.4.2
        GIT_SHALLOW TRUE
    )
    set(CLI11_BUILD_TESTS OFF CACHE INTERNAL "")
    set(CLI11_BUILD_EXAMPLES OFF CACHE INTERNAL "")
    FetchContent_MakeAvailable(CLI11)
endif()

# === curl ===
if(NOT USE_SYSTEM_CURL)
    FetchContent_Declare(curl
        GIT_REPOSITORY https://github.com/curl/curl.git
        GIT_TAG 55b5fafb094ebe07ca8a5d4f79813c8b40670795  # curl-8_5_0
        GIT_SHALLOW TRUE
        EXCLUDE_FROM_ALL
    )
    set(BUILD_STATIC_LIBS ON CACHE INTERNAL "")
    set(BUILD_CURL_EXE OFF CACHE INTERNAL "")
    set(CURL_DISABLE_TESTS ON CACHE INTERNAL "")
    set(CURL_DISABLE_INSTALL ON CACHE INTERNAL "")
    set(HTTP_ONLY ON CACHE INTERNAL "")
    if(WIN32)
        set(CURL_STATIC_CRT ON CACHE INTERNAL "")
        set(CURL_USE_SCHANNEL ON CACHE INTERNAL "")
        set(CMAKE_USE_SCHANNEL ON CACHE INTERNAL "")
    elseif(APPLE)
        set(CURL_USE_SECTRANSP ON CACHE INTERNAL "")
    else()
        set(CURL_USE_OPENSSL ON CACHE INTERNAL "")
    endif()
    FetchContent_MakeAvailable(curl)
endif()

# === zstd ===
if(NOT USE_SYSTEM_ZSTD)
    FetchContent_Declare(zstd
        GIT_REPOSITORY https://github.com/facebook/zstd.git
        GIT_TAG ac66b19e6bd6b83238bf008eecc1298105298532  # v1.5.7
        GIT_SHALLOW TRUE
        SOURCE_SUBDIR build/cmake
        EXCLUDE_FROM_ALL
    )
    set(ZSTD_BUILD_STATIC ON CACHE INTERNAL "")
    set(ZSTD_BUILD_PROGRAMS OFF CACHE INTERNAL "")
    set(ZSTD_BUILD_SHARED OFF CACHE INTERNAL "")
    set(ZSTD_BUILD_TESTS OFF CACHE INTERNAL "")
    FetchContent_MakeAvailable(zstd)
    add_library(zstd::libzstd ALIAS libzstd_static)
else()
    # Create an imported target for system zstd so httplib can find it
    if(NOT TARGET zstd::libzstd)
        add_library(zstd::libzstd UNKNOWN IMPORTED)
        # Find the actual library file
        find_library(ZSTD_LIBRARY NAMES zstd HINTS ${ZSTD_LIBRARY_DIRS})
        if(ZSTD_LIBRARY)
            set_target_properties(zstd::libzstd PROPERTIES
                IMPORTED_LOCATION "${ZSTD_LIBRARY}"
                IMPORTED_LOCATION_RELEASE "${ZSTD_LIBRARY}"
                IMPORTED_LOCATION_DEBUG "${ZSTD_LIBRARY}"
                INTERFACE_INCLUDE_DIRECTORIES "${ZSTD_INCLUDE_DIRS}"
            )
        endif()
    endif()
endif()

if(APPLE)
    # === brotli ===
    set(BROTLI_BUILD_STATIC ON CACHE INTERNAL "")
    set(BROTLI_BUILD_PROGRAMS OFF CACHE INTERNAL "")
    set(BROTLI_BUILD_SHARED OFF CACHE INTERNAL "")
    set(BROTLI_BUILD_TESTS OFF CACHE INTERNAL "")

    FetchContent_MakeAvailable(brotli)

    if(TARGET brotlicommon)
        add_library(Brotli::common ALIAS brotlicommon)
    endif()

    if(TARGET brotlienc)
        add_library(Brotli::encoder ALIAS brotlienc)
    endif()

    if(TARGET brotlidec)
        add_library(Brotli::decoder ALIAS brotlidec)
    endif()
endif()

# === httplib ===
# Defined before httplib is added so its compiled library uses the same value as our code.
add_compile_definitions(CPPHTTPLIB_THREAD_POOL_COUNT=8)
if(NOT USE_SYSTEM_HTTPLIB)
    FetchContent_Declare(httplib
        GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
        GIT_TAG d66d9a95997d51a8ba9822a611d1267757741535  # v0.51.0
        GIT_SHALLOW TRUE
    )
    # Header-only mode compiles httplib's whole server, client and TLS code into
    # every file that includes httplib.h. Compiled mode builds it once.
    set(HTTPLIB_COMPILE ON CACHE INTERNAL "")
    set(HTTPLIB_REQUIRE_OPENSSL OFF CACHE INTERNAL "")
    set(HTTPLIB_USE_OPENSSL_IF_AVAILABLE OFF CACHE INTERNAL "")
    set(HTTPLIB_REQUIRE_ZSTD OFF CACHE INTERNAL "")
    set(HTTPLIB_USE_ZSTD_IF_AVAILABLE OFF CACHE INTERNAL "")
    set(HTTPLIB_IS_USING_ZSTD ON CACHE INTERNAL "")
    set(HTTPLIB_INSTALL OFF CACHE INTERNAL "")
    FetchContent_MakeAvailable(httplib)
    if(MSVC)
        # httplib parses network input, so it keeps the Control Flow Guard our code is built with.
        target_compile_options(httplib PRIVATE /guard:cf)
    endif()
    if(NOT USE_SYSTEM_ZSTD)
        target_include_directories(httplib PUBLIC
            ${zstd_SOURCE_DIR}/lib
            ${zstd_SOURCE_DIR}/lib/common
        )
    endif()
endif()

# ============================================================
# TLS and digest verification dependency (OpenSSL)
# ============================================================
if(NOT TARGET lemonade-digest-crypto)
    if(WIN32)
        set(OPENSSL_USE_STATIC_LIBS TRUE)
        set(OPENSSL_MSVC_STATIC_RT TRUE)
        # FindOpenSSL (CMake 3.28) ignores CMAKE_LIBRARY_PATH when OPENSSL_ROOT_DIR is set and
        # does not search lib/VC/x64/MT, so pre-seed the libraries from that layout.
        if(NOT OPENSSL_ROOT_DIR AND DEFINED ENV{OPENSSL_ROOT_DIR})
            set(OPENSSL_ROOT_DIR "$ENV{OPENSSL_ROOT_DIR}")
        endif()
        if(OPENSSL_ROOT_DIR)
            set(_ossl_mt "${OPENSSL_ROOT_DIR}/lib/VC/x64/MT")
            set(_ossl_mtd "${OPENSSL_ROOT_DIR}/lib/VC/x64/MTd")
            if(EXISTS "${_ossl_mt}/libcrypto_static.lib" AND EXISTS "${_ossl_mt}/libssl_static.lib")
                set(LIB_EAY_RELEASE "${_ossl_mt}/libcrypto_static.lib" CACHE FILEPATH "" FORCE)
                set(SSL_EAY_RELEASE "${_ossl_mt}/libssl_static.lib" CACHE FILEPATH "" FORCE)
            endif()
            # Never fall back to the release (MT) libraries for Debug: that mixes MSVC runtimes.
            if(EXISTS "${_ossl_mtd}/libcrypto_static.lib" AND EXISTS "${_ossl_mtd}/libssl_static.lib")
                set(LIB_EAY_DEBUG "${_ossl_mtd}/libcrypto_static.lib" CACHE FILEPATH "" FORCE)
                set(SSL_EAY_DEBUG "${_ossl_mtd}/libssl_static.lib" CACHE FILEPATH "" FORCE)
            endif()
        endif()
    elseif(APPLE)
        set(OPENSSL_USE_STATIC_LIBS TRUE)
        if(NOT OPENSSL_ROOT_DIR)
            foreach(_brew_openssl
                "/opt/homebrew/opt/openssl@3"
                "/usr/local/opt/openssl@3"
                "/opt/homebrew/opt/openssl"
                "/usr/local/opt/openssl"
            )
                if(EXISTS "${_brew_openssl}")
                    set(OPENSSL_ROOT_DIR "${_brew_openssl}")
                    break()
                endif()
            endforeach()
        endif()
    endif()

    find_package(OpenSSL 3.0 REQUIRED COMPONENTS SSL Crypto)
    message(STATUS "Using OpenSSL ${OPENSSL_VERSION} for HTTPS and digest verification")

    add_library(lemonade-digest-crypto INTERFACE)
    target_link_libraries(lemonade-digest-crypto INTERFACE OpenSSL::Crypto)
endif()

if(UNIX AND NOT APPLE)
    find_package(Threads REQUIRED)
endif()

# ============================================================
# lemonade-httplib target (Single Source of Truth for HTTPS)
# ============================================================
add_library(lemonade-httplib INTERFACE)

if(NOT USE_SYSTEM_HTTPLIB)
    target_compile_definitions(httplib PUBLIC CPPHTTPLIB_OPENSSL_SUPPORT)
    target_link_libraries(httplib PUBLIC OpenSSL::SSL OpenSSL::Crypto)
    if(APPLE)
        find_library(COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
        find_library(SECURITY_FRAMEWORK Security REQUIRED)
        target_link_libraries(httplib PUBLIC ${COREFOUNDATION_FRAMEWORK} ${SECURITY_FRAMEWORK})
    elseif(WIN32)
        target_link_libraries(httplib PUBLIC crypt32 ws2_32)
    endif()
    target_link_libraries(lemonade-httplib INTERFACE httplib::httplib)
else()
    # System cpp-httplib path
    if(HTTPLIB_INCLUDE_DIRS)
        target_include_directories(lemonade-httplib INTERFACE ${HTTPLIB_INCLUDE_DIRS})
    endif()

    if(TARGET httplib::httplib)
        target_link_libraries(lemonade-httplib INTERFACE httplib::httplib)
    elseif(HTTPLIB_LINK_LIBRARIES)
        target_link_libraries(lemonade-httplib INTERFACE ${HTTPLIB_LINK_LIBRARIES})
    else()
        target_link_libraries(lemonade-httplib INTERFACE ${HTTPLIB_LIBRARIES})
        target_link_directories(lemonade-httplib INTERFACE ${HTTPLIB_LIBRARY_DIRS})
    endif()

    if(UNIX AND NOT APPLE AND TARGET Threads::Threads)
        target_link_libraries(lemonade-httplib INTERFACE Threads::Threads)
    endif()

    # Propagate compiler options from pkg-config (e.g. -DCPPHTTPLIB_OPENSSL_SUPPORT)
    if(HTTPLIB_CFLAGS_OTHER)
        target_compile_options(lemonade-httplib INTERFACE ${HTTPLIB_CFLAGS_OTHER})
    endif()

    if(HTTPLIB_IS_USING_MBEDTLS OR HTTPLIB_CFLAGS_OTHER MATCHES "CPPHTTPLIB_MBEDTLS_SUPPORT")
        message(FATAL_ERROR
            "System cpp-httplib is configured with mbedTLS, which is no longer supported. "
            "Use a system cpp-httplib built with OpenSSL, WolfSSL, or SChannel, or build with bundled cpp-httplib.")
    endif()

    # Determine and propagate the TLS backend configured on system httplib
    set(SYSTEM_HTTPLIB_HAS_TLS FALSE)
    set(SYSTEM_HTTPLIB_USES_OPENSSL FALSE)
    set(SYSTEM_HTTPLIB_USES_WOLFSSL FALSE)
    set(SYSTEM_HTTPLIB_USES_SCHANNEL FALSE)

    # 1. Use exported configuration variables from find_package(httplib)
    if(HTTPLIB_IS_USING_OPENSSL)
        set(SYSTEM_HTTPLIB_HAS_TLS TRUE)
        set(SYSTEM_HTTPLIB_USES_OPENSSL TRUE)
    elseif(HTTPLIB_IS_USING_WOLFSSL)
        set(SYSTEM_HTTPLIB_HAS_TLS TRUE)
        set(SYSTEM_HTTPLIB_USES_WOLFSSL TRUE)
    endif()

    # 2. Fall back to checking pkg-config flags
    if(NOT SYSTEM_HTTPLIB_HAS_TLS AND HTTPLIB_CFLAGS_OTHER)
        if(HTTPLIB_CFLAGS_OTHER MATCHES "CPPHTTPLIB_OPENSSL_SUPPORT")
            set(SYSTEM_HTTPLIB_HAS_TLS TRUE)
            set(SYSTEM_HTTPLIB_USES_OPENSSL TRUE)
        elseif(HTTPLIB_CFLAGS_OTHER MATCHES "CPPHTTPLIB_WOLFSSL_SUPPORT")
            set(SYSTEM_HTTPLIB_HAS_TLS TRUE)
            set(SYSTEM_HTTPLIB_USES_WOLFSSL TRUE)
        elseif(HTTPLIB_CFLAGS_OTHER MATCHES "CPPHTTPLIB_SCHANNEL_SUPPORT")
            set(SYSTEM_HTTPLIB_HAS_TLS TRUE)
            set(SYSTEM_HTTPLIB_USES_SCHANNEL TRUE)
        endif()
    endif()

    # 3. Propagate definitions and link requirements
    if(SYSTEM_HTTPLIB_USES_OPENSSL)
        target_compile_definitions(lemonade-httplib INTERFACE CPPHTTPLIB_OPENSSL_SUPPORT)
        target_link_libraries(lemonade-httplib INTERFACE OpenSSL::SSL OpenSSL::Crypto)
        if(APPLE)
            find_library(COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
            find_library(SECURITY_FRAMEWORK Security REQUIRED)
            target_link_libraries(lemonade-httplib INTERFACE ${COREFOUNDATION_FRAMEWORK} ${SECURITY_FRAMEWORK})
        elseif(WIN32)
            target_link_libraries(lemonade-httplib INTERFACE crypt32 ws2_32)
        endif()
    elseif(SYSTEM_HTTPLIB_USES_WOLFSSL)
        target_compile_definitions(lemonade-httplib INTERFACE CPPHTTPLIB_WOLFSSL_SUPPORT)
    elseif(SYSTEM_HTTPLIB_USES_SCHANNEL)
        target_compile_definitions(lemonade-httplib INTERFACE CPPHTTPLIB_SCHANNEL_SUPPORT)
        if(WIN32)
            target_link_libraries(lemonade-httplib INTERFACE crypt32 secur32)
        endif()
    endif()

    # 4. If neither target nor pkg-config explicitly defined a TLS backend, configure OpenSSL fallback for header-only
    if(NOT SYSTEM_HTTPLIB_HAS_TLS AND NOT HTTPLIB_IS_COMPILED)
        target_compile_definitions(lemonade-httplib INTERFACE CPPHTTPLIB_OPENSSL_SUPPORT)
        target_link_libraries(lemonade-httplib INTERFACE OpenSSL::SSL OpenSSL::Crypto)
        if(APPLE)
            find_library(COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
            find_library(SECURITY_FRAMEWORK Security REQUIRED)
            target_link_libraries(lemonade-httplib INTERFACE ${COREFOUNDATION_FRAMEWORK} ${SECURITY_FRAMEWORK})
        elseif(WIN32)
            target_link_libraries(lemonade-httplib INTERFACE crypt32 ws2_32)
        endif()
    endif()
endif()

# === libwebsockets (for WebSocket support) ===
if(NOT USE_SYSTEM_LWS)
    # Workaround: libwebsockets v4.3.3 uses cmake_minimum_required(VERSION 2.8.12)
    # which CMake 4.x rejects. Allow older policy versions for subdirectory builds.
    if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.27")
        cmake_policy(SET CMP0148 OLD)
    endif()
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)
    # pkg_check_modules(LWS ...) caches LWS_LIBRARIES even when the system lib
    # is unused; libwebsockets' own CMake unsets the directory variable, which
    # un-shadows the stale cache entry and duplicates the "websockets" target
    # in its export set — a hard error on CMake >= 4. Clear it before the fetch.
    unset(LWS_LIBRARIES CACHE)
    FetchContent_Declare(libwebsockets
        GIT_REPOSITORY https://github.com/warmcat/libwebsockets.git
        GIT_TAG 4415e84c095857629863804e941b9e1c2e9347ef  # v4.3.3
        GIT_SHALLOW TRUE
    )
    # Build as static library, disable features we don't need
    set(LWS_WITH_SHARED OFF CACHE BOOL "" FORCE)
    set(LWS_WITHOUT_TESTAPPS ON CACHE BOOL "" FORCE)
    set(LWS_WITHOUT_TEST_SERVER ON CACHE BOOL "" FORCE)
    set(LWS_WITHOUT_TEST_PING ON CACHE BOOL "" FORCE)
    set(LWS_WITHOUT_TEST_CLIENT ON CACHE BOOL "" FORCE)
    set(LWS_WITH_MINIMAL_EXAMPLES OFF CACHE BOOL "" FORCE)
    # Disable TLS for now (can be enabled later for WSS/network access)
    set(LWS_WITH_SSL OFF CACHE BOOL "" FORCE)
    set(LWS_WITH_ZLIB OFF CACHE BOOL "" FORCE)
    set(LWS_WITH_ZIP_FOPS OFF CACHE BOOL "" FORCE)
    # Disable -Werror for libwebsockets — newer GCC/Clang triggers warnings in upstream code
    # First populate to get the source
    FetchContent_Populate(libwebsockets)
    # Patch the CMakeLists.txt files to remove -Werror
    file(READ "${libwebsockets_SOURCE_DIR}/CMakeLists.txt" LWS_CMAKE_MAIN)
    # CRLF-safe: normalize CR before any line-based patching (autocrlf leaves \r\n on Windows)
    string(REPLACE "\r" "" LWS_CMAKE_MAIN "${LWS_CMAKE_MAIN}")
    string(REPLACE "-Werror" "" LWS_CMAKE_MAIN "${LWS_CMAKE_MAIN}")
    # remove directory from OUTPUT list (MSBuild interprets it as file path — MSB8065)
    string(REPLACE "\t\t\t\${PROJECT_BINARY_DIR}/include/libwebsockets\n" ""
           LWS_CMAKE_MAIN "${LWS_CMAKE_MAIN}")
    # copy_directory only adds/overwrites — wipe the destination first so stale
    # headers removed upstream don't survive a GENHDR rerun across a dep update.
    # Works on every generator (ADDITIONAL_CLEAN_FILES below is Make/Ninja only).
    if(NOT LWS_CMAKE_MAIN MATCHES "rm -rf.*include/libwebsockets")
        string(REPLACE
            "COMMAND \${CMAKE_COMMAND} -E copy_directory \${CMAKE_CURRENT_SOURCE_DIR}/include/libwebsockets/"
            "COMMAND \${CMAKE_COMMAND} -E rm -rf \${CMAKE_CURRENT_BINARY_DIR}/include/libwebsockets\n\t\tCOMMAND \${CMAKE_COMMAND} -E copy_directory \${CMAKE_CURRENT_SOURCE_DIR}/include/libwebsockets/"
            LWS_CMAKE_MAIN "${LWS_CMAKE_MAIN}")
    endif()
    file(WRITE "${libwebsockets_SOURCE_DIR}/CMakeLists.txt" "${LWS_CMAKE_MAIN}")
    file(READ "${libwebsockets_SOURCE_DIR}/lib/CMakeLists.txt" LWS_CMAKE_LIB)
    string(REPLACE "\r" "" LWS_CMAKE_LIB "${LWS_CMAKE_LIB}")
    string(REPLACE "-Werror" "" LWS_CMAKE_LIB "${LWS_CMAKE_LIB}")
    file(WRITE "${libwebsockets_SOURCE_DIR}/lib/CMakeLists.txt" "${LWS_CMAKE_LIB}")
    # Now add the subdirectory
    add_subdirectory(${libwebsockets_SOURCE_DIR} ${libwebsockets_BINARY_DIR})
    # Removing the directory from OUTPUT above also drops it from the GENHDR clean
    # rules. Re-attach it as an additional clean file so stale LWS headers don't
    # survive a `clean` target across a dependency update (copy_directory only
    # adds/overwrites, never deletes).
    if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.15")
        set_property(
            TARGET GENHDR
            APPEND
            PROPERTY ADDITIONAL_CLEAN_FILES
            "${libwebsockets_BINARY_DIR}/include/libwebsockets"
        )
    endif()
    message(STATUS "libwebsockets will be fetched (v${MIN_LWS_VERSION})")
endif()

# Use brotli for compression on macOS
if(APPLE)
    set(HTTPLIB_REQUIRE_BROTLI OFF CACHE INTERNAL "")           # Skip brotli checks
    set(HTTPLIB_USE_BROTLI_IF_AVAILABLE OFF CACHE INTERNAL "")  # Skip brotli checks
    set(HTTPLIB_IS_USING_BROTLI ON CACHE INTERNAL "")           # brotli is provided
endif()


# ============================================================
# Application: lemond
# ============================================================

set(EXECUTABLE_NAME "lemond")


# ============================================================
# Compilation configurations
# ============================================================

# Platform-specific compiler definitions
if(WIN32)
    # Set Windows target version to Windows 10 for httplib v0.26.0, and prevent Windows.h min/max macro definitions
    add_compile_definitions(_WIN32_WINNT=0x0A00 NOMINMAX)
    if(MSVC)
        # Add security-hardening compiler flags for MSVC
        # Control Flow Guard - prevents control flow hijacking
        add_compile_options(/guard:cf)
        # Buffer Security Check - stack buffer overflow detection
        add_compile_options(/GS)
        # MSBuild parallelizes across projects, but within one project cl.exe
        # compiles a single file at a time, which leaves most cores idle.
        # Ninja already schedules per file, so /MP would oversubscribe there.
        # Applies to this project's targets only — the FetchContent
        # dependencies above were already configured by this point.
        # Do not pass --parallel to `cmake --build` with a Visual Studio
        # generator: CMake then sets CL_MPCount=1, which disables this.
        if(CMAKE_GENERATOR MATCHES "Visual Studio")
            add_compile_options(/MP)
        endif()
    endif()
endif()


# ============================================================
# Compilation
# ============================================================

# Generate version header from template
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include/lemon/version.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/include/lemon/version.h
    @ONLY
)

# Generate manifest files from templates (Windows only)
if(WIN32)
    # src/cpp/tray embeds the LemonadeServer copy.
    foreach(lemonade_manifest_target ${EXECUTABLE_NAME} LemonadeServer)
        set(LEMONADE_MANIFEST_EXE "${lemonade_manifest_target}.exe")
        configure_file(
            ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/lemonade.manifest.in
            ${CMAKE_CURRENT_BINARY_DIR}/server/${lemonade_manifest_target}.manifest
            @ONLY
        )
    endforeach()

    # ============================================================
    # WiX Toolset Configuration (Windows MSI Installer)
    # ============================================================

    # Configure WiX Product.wxs template with version
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/installer/Product.wxs.in
        ${CMAKE_CURRENT_BINARY_DIR}/installer/Product.wxs
        @ONLY
    )

    set(WIX_PRODUCT_WXS "${CMAKE_CURRENT_BINARY_DIR}/installer/Product.wxs")
    set(WIX_FRAGMENT_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/installer/generate_tauri_fragment.py")

    # Find WiX Toolset 5.0+ (unified 'wix' command) and Python for fragment generation
    find_program(WIX_EXECUTABLE wix)
    find_package(Python3 COMPONENTS Interpreter)

    if(WIX_EXECUTABLE)
        execute_process(
            COMMAND ${WIX_EXECUTABLE} --version
            OUTPUT_VARIABLE WIX_VERSION_OUTPUT
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
        message(STATUS "WiX Toolset found: ${WIX_EXECUTABLE}")
        message(STATUS "WiX version: ${WIX_VERSION_OUTPUT}")

        file(TO_NATIVE_PATH "${CMAKE_CURRENT_SOURCE_DIR}" WIX_SOURCE_DIR_NATIVE)
        file(TO_NATIVE_PATH "${WIX_PRODUCT_WXS}" WIX_PRODUCT_WXS_NATIVE)
        file(TO_NATIVE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/lemonade-server-minimal.msi" WIX_MINIMAL_OUTPUT_NATIVE)
        file(TO_NATIVE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/lemonade.msi" WIX_FULL_OUTPUT_NATIVE)
        file(TO_NATIVE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp" WIX_CPP_SOURCE_DIR_NATIVE)
        file(TO_NATIVE_PATH "${CMAKE_BINARY_DIR}" WIX_BUILD_DIR_NATIVE)
        file(TO_NATIVE_PATH "${TAURI_APP_UNPACKED_DIR}" WIX_TAURI_SOURCE_NATIVE)
        set(WIX_TAURI_FRAGMENT "${CMAKE_CURRENT_BINARY_DIR}/installer/TauriAppFragment.wxs")
        file(TO_NATIVE_PATH "${WIX_TAURI_FRAGMENT}" WIX_TAURI_FRAGMENT_NATIVE)


        # Request the extension matching the CLI that was actually found, so
        # `wix build` cannot resolve a newer major from NuGet that this CLI then
        # refuses to load. Derived rather than hardcoded: the project supports
        # WiX 5.0+, so pinning a literal would break a newer supported CLI.
        # Falls back to unversioned if the banner is not parseable.
        string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" WIX_EXT_VERSION "${WIX_VERSION_OUTPUT}")
        if(WIX_EXT_VERSION)
            set(WIX_UI_EXTENSION "WixToolset.UI.wixext/${WIX_EXT_VERSION}")
        else()
            set(WIX_UI_EXTENSION "WixToolset.UI.wixext")
        endif()
        message(STATUS "WiX UI extension: ${WIX_UI_EXTENSION}")

        # Web app fragment paths. The minimal and full installers each get
        # their own file: both regenerate it and then feed it to wix build, so
        # a shared path makes the two targets race whenever a build runs them
        # in parallel (`cmake --build --target wix_installers -- /m`).
        # Their wix intermediate folders are separated below for the same
        # reason — both compile Product.wxs, so a shared obj/ would collide on
        # Product.wixobj with different -d IncludeTauriApp values.
        set(WIX_INTERMEDIATE_MINIMAL "${CMAKE_CURRENT_BINARY_DIR}/installer/obj-minimal")
        file(TO_NATIVE_PATH "${WIX_INTERMEDIATE_MINIMAL}" WIX_INTERMEDIATE_MINIMAL_NATIVE)
        set(WIX_INTERMEDIATE_FULL "${CMAKE_CURRENT_BINARY_DIR}/installer/obj-full")
        file(TO_NATIVE_PATH "${WIX_INTERMEDIATE_FULL}" WIX_INTERMEDIATE_FULL_NATIVE)
        file(TO_NATIVE_PATH "${WEB_APP_BUILD_DIR}" WIX_WEBAPP_SOURCE_NATIVE)
        set(WIX_WEBAPP_FRAGMENT_MINIMAL "${CMAKE_CURRENT_BINARY_DIR}/installer/WebAppFragment.minimal.wxs")
        file(TO_NATIVE_PATH "${WIX_WEBAPP_FRAGMENT_MINIMAL}" WIX_WEBAPP_FRAGMENT_MINIMAL_NATIVE)
        set(WIX_WEBAPP_FRAGMENT_FULL "${CMAKE_CURRENT_BINARY_DIR}/installer/WebAppFragment.full.wxs")
        file(TO_NATIVE_PATH "${WIX_WEBAPP_FRAGMENT_FULL}" WIX_WEBAPP_FRAGMENT_FULL_NATIVE)
        set(DOCS_STAGE_DIR "${CMAKE_BINARY_DIR}/resources/docs")
        file(TO_NATIVE_PATH "${DOCS_STAGE_DIR}" WIX_DOCS_SOURCE_NATIVE)
        set(WIX_DOCS_FRAGMENT_MINIMAL "${CMAKE_CURRENT_BINARY_DIR}/installer/DocsFragment.minimal.wxs")
        file(TO_NATIVE_PATH "${WIX_DOCS_FRAGMENT_MINIMAL}" WIX_DOCS_FRAGMENT_MINIMAL_NATIVE)
        set(WIX_DOCS_FRAGMENT_FULL "${CMAKE_CURRENT_BINARY_DIR}/installer/DocsFragment.full.wxs")
        file(TO_NATIVE_PATH "${WIX_DOCS_FRAGMENT_FULL}" WIX_DOCS_FRAGMENT_FULL_NATIVE)
        # Both installers require Python3 for fragment generation and always include the web app
        if(NOT Python3_FOUND)
            message(FATAL_ERROR "Python 3 is required for WiX installer fragment generation. Install Python 3 and ensure it is in PATH.")
        endif()

        # Minimal installer (server + web-app)
        add_custom_target(wix_installer_minimal
            COMMAND ${CMAKE_COMMAND} -E echo "Building WiX MSI installer (server + web-app)..."
            # Generate web-app fragment
            COMMAND ${Python3_EXECUTABLE} ${WIX_FRAGMENT_SCRIPT}
                --source "${WEB_APP_BUILD_DIR}"
                --output "${WIX_WEBAPP_FRAGMENT_MINIMAL}"
                --component-group "WebAppComponents"
                --root-id "WebAppDir"
                --path-variable "WebAppSourceDir"
            COMMAND ${Python3_EXECUTABLE} ${WIX_FRAGMENT_SCRIPT}
                --source "${DOCS_STAGE_DIR}"
                --output "${WIX_DOCS_FRAGMENT_MINIMAL}"
                --component-group "DocsComponents"
                --root-id "DocsDir"
                --path-variable "DocsSourceDir"
                --id-prefix "Docs"
            COMMAND ${WIX_EXECUTABLE} build
                -arch x64
                -intermediateFolder "${WIX_INTERMEDIATE_MINIMAL_NATIVE}"
                -ext ${WIX_UI_EXTENSION}
                -d SourceDir="${WIX_SOURCE_DIR_NATIVE}"
                -d CppSourceDir="${WIX_CPP_SOURCE_DIR_NATIVE}"
                -d BuildDir="${WIX_BUILD_DIR_NATIVE}"
                -d IncludeTauriApp=0
                -d IncludeWebApp=1
                -d WebAppSourceDir="${WIX_WEBAPP_SOURCE_NATIVE}"
                -d DocsSourceDir="${WIX_DOCS_SOURCE_NATIVE}"
                -out "${WIX_MINIMAL_OUTPUT_NATIVE}"
                "${WIX_PRODUCT_WXS_NATIVE}"
                "${WIX_WEBAPP_FRAGMENT_MINIMAL_NATIVE}"
                "${WIX_DOCS_FRAGMENT_MINIMAL_NATIVE}"
            COMMAND ${CMAKE_COMMAND} -E echo "MSI installer created: lemonade-server-minimal.msi"
            DEPENDS ${EXECUTABLE_NAME}
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
            COMMENT "Building WiX MSI installer (server + web-app)"
        )

        set(WIX_INSTALLER_TARGETS wix_installer_minimal)

        # Full installer (server + Tauri app + web-app)
        add_custom_target(wix_installer_full
            COMMAND ${CMAKE_COMMAND} -E echo "Building WiX MSI installer (with Tauri app)..."
            # Generate web-app fragment
            COMMAND ${Python3_EXECUTABLE} ${WIX_FRAGMENT_SCRIPT}
                --source "${WEB_APP_BUILD_DIR}"
                --output "${WIX_WEBAPP_FRAGMENT_FULL}"
                --component-group "WebAppComponents"
                --root-id "WebAppDir"
                --path-variable "WebAppSourceDir"
            # Generate Tauri app fragment
            COMMAND ${Python3_EXECUTABLE} ${WIX_FRAGMENT_SCRIPT}
                --source "${TAURI_APP_UNPACKED_DIR}"
                --output "${WIX_TAURI_FRAGMENT}"
                --component-group "TauriAppComponents"
                --root-id "TauriAppDir"
                --path-variable "TauriSourceDir"
            COMMAND ${Python3_EXECUTABLE} ${WIX_FRAGMENT_SCRIPT}
                --source "${DOCS_STAGE_DIR}"
                --output "${WIX_DOCS_FRAGMENT_FULL}"
                --component-group "DocsComponents"
                --root-id "DocsDir"
                --path-variable "DocsSourceDir"
                --id-prefix "Docs"
            COMMAND ${WIX_EXECUTABLE} build
                -arch x64
                -intermediateFolder "${WIX_INTERMEDIATE_FULL_NATIVE}"
                -ext ${WIX_UI_EXTENSION}
                -d SourceDir="${WIX_SOURCE_DIR_NATIVE}"
                -d CppSourceDir="${WIX_CPP_SOURCE_DIR_NATIVE}"
                -d BuildDir="${WIX_BUILD_DIR_NATIVE}"
                -d IncludeTauriApp=1
                -d IncludeWebApp=1
                -d TauriSourceDir="${WIX_TAURI_SOURCE_NATIVE}"
                -d WebAppSourceDir="${WIX_WEBAPP_SOURCE_NATIVE}"
                -d DocsSourceDir="${WIX_DOCS_SOURCE_NATIVE}"
                -out "${WIX_FULL_OUTPUT_NATIVE}"
                "${WIX_PRODUCT_WXS_NATIVE}"
                "${WIX_TAURI_FRAGMENT_NATIVE}"
                "${WIX_WEBAPP_FRAGMENT_FULL_NATIVE}"
                "${WIX_DOCS_FRAGMENT_FULL_NATIVE}"
            COMMAND ${CMAKE_COMMAND} -E echo "MSI installer created: lemonade.msi"
            DEPENDS ${EXECUTABLE_NAME}
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
            COMMENT "Building WiX MSI installer (with Tauri app)"
        )

        list(APPEND WIX_INSTALLER_TARGETS wix_installer_full)

        add_custom_target(wix_installers
            DEPENDS ${WIX_INSTALLER_TARGETS}
        )

        message(STATUS "WiX installer targets configured. Run 'cmake --build . --target wix_installer_minimal' or 'wix_installer_full'.")
    else()
        message(STATUS "WiX Toolset not found. MSI installers will not be available.")
        message(STATUS "  Install WiX Toolset 5.0.2 from: https://github.com/wixtoolset/wix/releases/download/v5.0.2/wix-cli-x64.msi")
        message(STATUS "  Or visit: https://wixtoolset.org/")
    endif()

endif()

# Include directories
include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
    ${CMAKE_CURRENT_BINARY_DIR}/include
    ${CMAKE_CURRENT_BINARY_DIR}
)

# ============================================================
# Server core sources (everything except entry points)
# ============================================================
# Globbed so a new route or service needs no CMake edit.
file(GLOB_RECURSE HTTP_SERVER_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/core/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/services/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/routes/*.cpp
)

set(SOURCES_CORE
    src/cpp/server/server.cpp
    ${HTTP_SERVER_SOURCES}
    src/cpp/server/collection_orchestrator.cpp
    src/cpp/server/jobs/job_ops.cpp
    src/cpp/server/jobs/job_manager.cpp
    src/cpp/server/router.cpp
    src/cpp/server/global_vram_monitor.cpp
    src/cpp/server/eviction_engine.cpp
    src/cpp/server/cli_parser.cpp
    src/cpp/server/cloud_provider_registry.cpp
    src/cpp/server/config_file.cpp
    src/cpp/server/directory_watcher.cpp
    src/cpp/server/models/alias_manager.cpp
    src/cpp/server/model_manager.cpp
    src/cpp/server/model_registry.cpp
    src/cpp/server/registry_files.cpp
    src/cpp/server/models/artifact_layout.cpp
    src/cpp/server/models/artifact_ref.cpp
    src/cpp/server/models/artifact_resolver.cpp
    src/cpp/server/models/artifact_store.cpp
    src/cpp/server/models/artifact_transfer.cpp
    src/cpp/server/models/catalog.cpp
    src/cpp/server/models/change_notifier.cpp
    src/cpp/server/models/download_markers.cpp
    src/cpp/server/models/entry_identity.cpp
    src/cpp/server/models/fetchable_repository.cpp
    src/cpp/server/models/host_availability.cpp
    src/cpp/server/models/ingest.cpp
    src/cpp/server/models/json_catalog.cpp
    src/cpp/server/models/listed_catalog.cpp
    src/cpp/server/models/model_sources.cpp
    src/cpp/server/models/ingest_collections.cpp
    src/cpp/server/models/repository_provenance.cpp
    src/cpp/server/models/catalog_set.cpp
    src/cpp/server/models/catalog_fetch_clock.cpp
    src/cpp/server/models/catalog_locator.cpp
    src/cpp/server/models/configured_catalog.cpp
    src/cpp/server/models/registry_documents.cpp
    src/cpp/server/models/model_index.cpp
    src/cpp/server/gguf_shard_utils.cpp
    src/cpp/server/models/cloud_rows.cpp
    src/cpp/server/models/recipe_option_layers.cpp
    src/cpp/server/models/composition.cpp
    src/cpp/server/models/store.cpp
    src/cpp/server/models/store_builder.cpp
    src/cpp/server/models/sync_service.cpp
    src/cpp/server/models/update_scan.cpp
    src/cpp/server/models/recipe_options_store.cpp
    src/cpp/server/models/scan_catalog.cpp
    src/cpp/server/models/registry_id.cpp
    src/cpp/server/models/registry_descriptors.cpp
    src/cpp/server/models/routing_parse_options.cpp
    src/cpp/server/models/registry_repository.cpp
    src/cpp/server/hf_variants.cpp
    src/cpp/server/backend_operation.cpp
    src/cpp/server/wrapped_server.cpp
    src/cpp/server/server_process.cpp
    src/cpp/server/container_process.cpp
    src/cpp/server/utils/container_manager.cpp
    src/cpp/server/streaming_proxy.cpp
    src/cpp/server/chat_context.cpp
    src/cpp/server/parallel_requests.cpp
    src/cpp/server/system_info.cpp
    src/cpp/server/recipe_options.cpp
    src/cpp/server/routing_classifier_services.cpp
    src/cpp/server/routing_classifier_services_router.cpp
    src/cpp/server/thinking_controls.cpp
    src/cpp/server/routing_policy.cpp
    src/cpp/server/routing_policy_parser.cpp
    src/cpp/server/routing_policy_store.cpp
    src/cpp/server/route_decision_response.cpp
    src/cpp/server/runtime_config.cpp
    src/cpp/server/telemetry.cpp
    src/cpp/server/usage_log.cpp
    src/cpp/server/logging_config.cpp
    src/cpp/server/log_stream.cpp
    src/cpp/server/api_docs.cpp
    src/cpp/server/prometheus_metrics.cpp
    src/cpp/server/utils/audio_mime.cpp
    src/cpp/server/utils/http_client.cpp
    src/cpp/server/utils/json_file.cpp
    src/cpp/server/utils/json_utils.cpp
    src/cpp/server/utils/process_manager.cpp
    src/cpp/server/utils/path_utils.cpp
    src/cpp/server/utils/safe_fs.cpp
    src/cpp/server/utils/rate_limit_utils.cpp
    src/cpp/server/utils/url_utils.cpp
    src/cpp/server/utils/version_utils.cpp
    src/cpp/server/utils/windows_args.cpp
    src/cpp/server/utils/wmi_helper.cpp
    src/cpp/server/utils/network_beacon.cpp
    src/cpp/server/utils/tcp_jsonl_client.cpp
    src/cpp/server/backends/backend_utils.cpp
    src/cpp/server/backends/systemone_classify.cpp
    src/cpp/server/backend_manager.cpp
    src/cpp/server/mcp_server.cpp
    src/cpp/server/streaming_audio_buffer.cpp
    src/cpp/server/vad.cpp
    src/cpp/server/realtime_session.cpp
    src/cpp/server/websocket_server.cpp
)

# Add platform-specific source files to core
if(WIN32)
    list(APPEND SOURCES_CORE src/cpp/server/utils/platform/path_windows.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/platform/metrics_windows.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/platform/process_memory_windows.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/platform/suspend_stub.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/utils/platform/archive_windows.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/utils/platform/process_windows.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/utils/platform/network_windows.cpp)
elseif(APPLE)
    list(APPEND SOURCES_CORE src/cpp/server/macos_system_info.mm)
    list(APPEND SOURCES_CORE src/cpp/server/utils/platform/path_macos.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/platform/metrics_macos.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/platform/process_memory_macos.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/platform/suspend_stub.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/utils/platform/archive_unix.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/utils/platform/process_macos.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/utils/platform/network_unix.cpp)
    set_source_files_properties(src/cpp/server/macos_system_info.mm PROPERTIES LANGUAGE OBJCXX)
elseif(UNIX)
    list(APPEND SOURCES_CORE src/cpp/server/utils/platform/path_linux.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/platform/metrics_linux.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/platform/process_memory_linux.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/platform/suspend_linux.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/utils/platform/archive_unix.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/utils/platform/process_linux.cpp)
    list(APPEND SOURCES_CORE src/cpp/server/utils/platform/network_unix.cpp)
endif()

# ============================================================
# Self-describing backends registry codegen
# ============================================================
# Consumes LEMON_BACKENDS (defined near the top of this file): the foreach below
# compiles each backend's server source and regenerates the registry headers that
# bind every descriptor to its create().
set(LEMON_DESCRIPTOR_INCLUDES "")
set(LEMON_DESCRIPTOR_DEFINITIONS "")
set(LEMON_DESCRIPTOR_ENTRIES "")
set(LEMON_FACTORY_INCLUDES "")
set(LEMON_FACTORY_ENTRIES "")
set(LEMON_CAPABILITY_ENTRIES "")
# The data registry (descriptors, header-only) links into both binaries; the
# factory registry + per-backend server sources are server-only.
# Absolute paths so the CLI subdirectory can reuse LEMON_BACKEND_DESCRIPTOR_SOURCES.
set(LEMON_BACKEND_DESCRIPTOR_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/backend_descriptor_registry.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/backend_option_contract.cpp)
file(GLOB LEMON_BACKEND_DEFINITION_FILES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/resources/backends/*.json)
set(LEMON_BACKEND_DEFINITION_SCHEMA ${CMAKE_CURRENT_SOURCE_DIR}/schemas/backend-definition-v1.schema.json)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/BackendDefinitionResources.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/ReviewedContainerOwners.cmake)
lemon_backend_definition_resources(LEMON_DEFINITION_RESOURCES
    ${LEMON_BACKEND_DEFINITION_SCHEMA}
    ${LEMON_BACKEND_DEFINITION_FILES})
configure_file(src/cpp/server/backends/configured/backend_definition_resources.h.in
    "${CMAKE_CURRENT_BINARY_DIR}/include/backend_definition_resources.h" @ONLY)
lemon_backend_builtin_source_resources(_builtin_source_resources ${LEMON_BACKEND_DEFINITION_FILES})
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/include/backend_builtin_source_resources.h" "${_builtin_source_resources}")
set(LEMON_BACKEND_DEFINITION_V2_SCHEMA ${CMAKE_CURRENT_SOURCE_DIR}/schemas/backend-definition-v2.schema.json)
lemon_backend_definition_v2_resources(LEMON_DEFINITION_V2_RESOURCES
    ${LEMON_BACKEND_DEFINITION_V2_SCHEMA})
configure_file(src/cpp/server/backends/configured/backend_definition_v2_resources.h.in
    "${CMAKE_CURRENT_BINARY_DIR}/include/backend_definition_v2_resources.h" @ONLY)
add_library(lemonade-backend-definition-v2 STATIC
    src/cpp/server/backends/configured/backend_builtin_sources.cpp
    src/cpp/server/backends/configured/backend_definition_v2_contract.cpp
    src/cpp/server/backends/configured/backend_definition_v2_parse.cpp
    src/cpp/server/backends/configured/backend_catalog_ledger.cpp
    src/cpp/server/backends/configured/backend_definition_budget.cpp
    src/cpp/server/backends/configured/backend_definition_edits.cpp
    src/cpp/server/backends/configured/backend_definition_provenance.cpp
    src/cpp/server/backends/configured/backend_definition_resolver.cpp
    src/cpp/server/backends/configured/backend_definition_descriptor.cpp
    src/cpp/server/backends/configured/backend_definition_exports.cpp
    src/cpp/server/backends/configured/backend_definition_policy.cpp
    src/cpp/server/backends/configured/backend_definition_authorization.cpp
    src/cpp/server/backends/configured/backend_builtin_authorization.cpp
    src/cpp/server/backends/configured/backend_reviewed_container_owners.cpp
    src/cpp/server/backends/configured/backend_llamacpp_export.cpp
    src/cpp/server/backends/configured/backend_active_container_policies.cpp
    src/cpp/server/backends/configured/backend_llamacpp_policy.cpp
    src/cpp/server/backends/configured/backend_hook_abi.cpp)
target_include_directories(lemonade-backend-definition-v2 PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
    PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/include)
target_link_libraries(lemonade-backend-definition-v2 PUBLIC nlohmann_json::nlohmann_json lemonade-digest-crypto)

add_executable(backend-definition-pins EXCLUDE_FROM_ALL tools/backend_definition_pins.cpp)
target_include_directories(backend-definition-pins PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured")
target_link_libraries(backend-definition-pins PRIVATE lemonade-backend-definition-v2)



add_library(lemonade-backend-definition-execution STATIC
    src/cpp/server/backends/configured/backend_definition_execution.cpp
    src/cpp/server/backends/configured/backend_execution_expression.cpp
    src/cpp/server/backends/configured/backend_execution_hooks.cpp
    src/cpp/server/backends/configured/backend_execution_program.cpp)
target_link_libraries(lemonade-backend-definition-execution PUBLIC lemonade-backend-definition-v2)

set(LEMON_BACKEND_DEFINITION_DATA_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backend_operation_data.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/backend_definition_store.cpp)
set(LEMON_TYPED_HOOK_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/backend_typed_hook_registry_internal.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/typed/llamacpp_artifacts.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/typed/llamacpp_hooks.cpp)
set(LEMON_BACKEND_FACTORY_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/backend_builtin_seeds.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/backend_registry.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/backend_effects.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/backend_load_helpers.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/backend_hook_registry.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/backend_catalog_admission.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/backend_catalog_projection.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/backend_catalog_execution.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/backend_catalog.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/request_mapper.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/backend_transport.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/backend_definition_runner.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/backend_runtime_services.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/backend_artifact_services.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/configured_v2_backend_ops.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/configured_server.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/memory_report.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/configured_vllm_sdcpp_thenoise_runtime.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/configured_cloud_flm_loom_runtime.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/container_execution.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/launch_planner.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/configured_backend_ops.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/configured_backend_entry.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/backend_ops.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/hf_cache_util.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/openai_proxy_server.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/python_env.cpp)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/BackendDescriptorFromDefinition.cmake)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/backend_about.json)
foreach(_backend_entry ${LEMON_BACKENDS})
    string(REPLACE "|" ";" _backend_parts "${_backend_entry}")
    list(GET _backend_parts 0 _backend_recipe)
    list(GET _backend_parts 1 _backend_stem)
    # The descriptor is header-only (no source). Compile every .cpp in the
    # backend's folder (server class + any backend-private helpers like GGUF
    # parsing) — CONFIGURE_DEPENDS re-globs when a file is added/removed so a new
    # helper in a folder needs no CMake edit. (The backend LIST is still explicit
    # above so a whole new backend is never silently missed.)
    file(GLOB _backend_srcs CONFIGURE_DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/${_backend_stem}/*.cpp)
    list(APPEND LEMON_BACKEND_FACTORY_SOURCES ${_backend_srcs})
    set(_backend_version 0)
    set(_backend_definition ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/resources/backends/${_backend_stem}.json)
    if(_backend_stem STREQUAL "ds4")
        set(_backend_definition ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/resources/backends/ds4_rocm.json)
    endif()
    if(_backend_definition IN_LIST LEMON_BACKEND_DEFINITION_FILES)
        lemon_backend_definition_version(_backend_version "${_backend_definition}")
        lemon_backend_descriptor_dispatch(_backend_descriptor
            ${_backend_stem} ${_backend_recipe} ${_backend_definition})
        lemon_backend_descriptor_attach_about(_backend_descriptor "${_backend_descriptor}" ${_backend_recipe}
            ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/backend_about.json)
        string(APPEND LEMON_DESCRIPTOR_DEFINITIONS "${_backend_descriptor}")
    else()
        string(APPEND LEMON_DESCRIPTOR_INCLUDES
            "#include \"lemon/backends/${_backend_stem}/${_backend_stem}.h\"\n")
    endif()
    string(APPEND LEMON_DESCRIPTOR_ENTRIES
        "        &lemon::backends::${_backend_stem}::descriptor,\n")
    lemon_backend_registration_seed(_seed_includes _seed_entry _seed_capability
        ${_backend_stem} "${_backend_definition}")
    string(APPEND LEMON_FACTORY_INCLUDES "${_seed_includes}")
    string(APPEND LEMON_FACTORY_ENTRIES "${_seed_entry}")
    string(APPEND LEMON_CAPABILITY_ENTRIES "${_seed_capability}")
endforeach()

foreach(_selector halobox nathanw)
    set(_definition "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/resources/backends/${_selector}.json")
    lemon_backend_descriptor_dispatch(_descriptor ${_selector} llamacpp "${_definition}")
    string(APPEND LEMON_DESCRIPTOR_DEFINITIONS "${_descriptor}")
    string(APPEND LEMON_FACTORY_ENTRIES
        "        { &lemon::backends::${_selector}::descriptor, \"${_selector}\", {}, \"${_selector}\" },\n")
    string(APPEND LEMON_CAPABILITY_ENTRIES
        "        { &lemon::backends::${_selector}::descriptor, lemon::CAP_EMBEDDINGS | lemon::CAP_RERANKING },\n")
endforeach()

configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/backend_descriptors_generated.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/include/backend_descriptors_generated.h
    @ONLY)
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/backend_factories_generated.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/include/backend_factories_generated.h
    @ONLY)
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/backend_capabilities_generated.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/include/backend_capabilities_generated.h
    @ONLY)

# lemond gets both descriptor data and factories; the CLI gets only the data
# (see src/cpp/cli/CMakeLists.txt, which reuses LEMON_BACKEND_DESCRIPTOR_SOURCES).
list(APPEND SOURCES_CORE ${LEMON_BACKEND_DESCRIPTOR_SOURCES} ${LEMON_BACKEND_DEFINITION_DATA_SOURCES} ${LEMON_BACKEND_FACTORY_SOURCES})

# ============================================================
# Server core OBJECT library (shared by lemond and Lemonade.exe)
# ============================================================
add_library(lemonade-server-core OBJECT ${SOURCES_CORE})
add_library(lemonade-backend-artifacts OBJECT
    src/cpp/server/backends/configured/typed/llamacpp_artifacts.cpp)
target_include_directories(lemonade-backend-artifacts PRIVATE src/cpp/include)
target_link_libraries(lemonade-backend-artifacts PRIVATE nlohmann_json::nlohmann_json)
add_library(lemonade-backend-typed-hooks STATIC
    src/cpp/server/backends/configured/backend_typed_hook_registry_internal.cpp
    src/cpp/server/backends/configured/typed/llamacpp_hooks.cpp
    $<TARGET_OBJECTS:lemonade-backend-artifacts>)
target_include_directories(lemonade-backend-typed-hooks PRIVATE src/cpp/include)
target_link_libraries(lemonade-backend-typed-hooks PRIVATE nlohmann_json::nlohmann_json)

add_library(lemonade-backend-definition-binding STATIC
    src/cpp/server/backends/configured/backend_definition_binding.cpp)
target_link_libraries(lemonade-backend-definition-binding PUBLIC
    lemonade-backend-definition-execution PRIVATE lemonade-backend-typed-hooks)

# ============================================================
# lemond executable
# ============================================================
add_executable(${EXECUTABLE_NAME} src/cpp/server/main.cpp)
if(WIN32)
    target_sources(${EXECUTABLE_NAME} PRIVATE src/cpp/server/version.rc)
endif()


# ============================================================
# Linking configurations
# ============================================================

# Platform-specific linking options
if(WIN32)
    if(MSVC)
        # Linker security flags
        add_link_options(
            /DYNAMICBASE      # Address Space Layout Randomization (ASLR)
            /NXCOMPAT         # Data Execution Prevention (DEP)
            /GUARD:CF         # Control Flow Guard
        )
        # Embed manifest file. /MANIFESTINPUT's path must be quoted; unquoted,
        # a path containing a space breaks the linker with LNK1181.
        set_target_properties(${EXECUTABLE_NAME} PROPERTIES
            LINK_FLAGS "/MANIFEST:EMBED /MANIFESTINPUT:\"${CMAKE_CURRENT_BINARY_DIR}/server/${EXECUTABLE_NAME}.manifest\""
        )
    endif()

    # Reports HIP's device order to the server; it must sit beside lemond.exe
    # and LemonadeServer.exe, which look for it in their own directory.
    add_executable(lemonade-hip-probe src/cpp/hip_probe/main.cpp)
    if(MINGW)
        target_link_options(lemonade-hip-probe PRIVATE -municode)
    endif()
    target_compile_definitions(lemonade-hip-probe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
    set_target_properties(lemonade-hip-probe PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/Debug"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/Release"
    )
    add_dependencies(${EXECUTABLE_NAME} lemonade-hip-probe)
endif()


# ============================================================
# Server core dependencies (PUBLIC — inherited by consumers)
# ============================================================

target_link_libraries(lemonade-server-core PUBLIC
    lemonade-backend-definition-binding
    lemonade-backend-typed-hooks
    lemonade-backend-definition-v2
    nlohmann_json::nlohmann_json
    lemonade-httplib
)

if(USE_SYSTEM_CLI11)
    target_include_directories(lemonade-server-core PUBLIC ${CLI11_INCLUDE_DIRS})
else()
    target_link_libraries(lemonade-server-core PUBLIC CLI11::CLI11)
endif()

if(USE_SYSTEM_CURL)
    target_link_libraries(lemonade-server-core PUBLIC ${CURL_LIBRARIES})
    target_include_directories(lemonade-server-core PUBLIC ${CURL_INCLUDE_DIRS})
    target_compile_options(lemonade-server-core PUBLIC ${CURL_CFLAGS_OTHER})
else()
    target_link_libraries(lemonade-server-core PUBLIC libcurl)
endif()

if(USE_SYSTEM_ZSTD)
    target_link_libraries(lemonade-server-core PUBLIC ${ZSTD_LIBRARIES})
    target_include_directories(lemonade-server-core PUBLIC ${ZSTD_INCLUDE_DIRS})
    target_link_directories(lemonade-server-core PUBLIC ${ZSTD_LIBRARY_DIRS})
    target_compile_options(lemonade-server-core PUBLIC ${ZSTD_CFLAGS_OTHER})
endif()

# Disable direct add_test() from here on: every test below must be declared with
# add_cpp_ci_test(... CI <ON|OFF> ...) so its CI status is explicit. Overriding
# the built-in command preserves the original as _add_test (used by the helper
# above). Installed after all third-party dependencies are configured so their
# vendored test suites keep working.
function(add_test)
    message(FATAL_ERROR
        "Direct add_test() is disabled in this project. Declare the test with "
        "add_cpp_ci_test(<Name> CI <ON|OFF> COMMAND <...>) so its CI status is explicit.")
endfunction()

# Points get_cache_dir()/get_config_dir() at a throwaway directory before main()
# runs. add_cpp_ci_test() links it into every test executable, so isolating a
# test from the developer's real ~/.config/lemonade is not something a test
# author can forget to do. An OBJECT library because a static one would let the
# linker drop the translation unit: nothing references it.
set(_TEST_ISOLATION_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/support/test_state_isolation.cpp")
if(BUILD_TESTING AND EXISTS "${_TEST_ISOLATION_SRC}")
    add_library(lemonade-test-isolation OBJECT test/cpp/support/test_state_isolation.cpp)
    target_include_directories(lemonade-test-isolation PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp"
    )
endif()

set(_TEST_ISOLATION_GUARD_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_state_isolation_guard.cpp"
)
if(BUILD_TESTING AND EXISTS "${_TEST_ISOLATION_GUARD_SRC}")
    add_executable(test_state_isolation_guard ${_TEST_ISOLATION_GUARD_SRC})
    target_link_libraries(test_state_isolation_guard PRIVATE lemonade-server-core)
    add_cpp_ci_test(StateIsolationGuardTest CI ON COMMAND test_state_isolation_guard)
endif()

set(VLLM_ARG_RESOLVER_TEST_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_vllm_arg_resolver.cpp")
if(BUILD_TESTING AND EXISTS "${VLLM_ARG_RESOLVER_TEST_SOURCE}")
    add_executable(test_vllm_arg_resolver
        ${VLLM_ARG_RESOLVER_TEST_SOURCE}
        src/cpp/server/backends/vllm/vllm_arg_resolver.cpp
    )
    target_link_libraries(test_vllm_arg_resolver PRIVATE nlohmann_json::nlohmann_json)
    add_cpp_ci_test(vllm_arg_resolver CI ON COMMAND test_vllm_arg_resolver)
endif()

set(LLAMACPP_REQUEST_TEST_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_llamacpp_request.cpp")
if(BUILD_TESTING AND EXISTS "${LLAMACPP_REQUEST_TEST_SOURCE}")
    add_executable(test_llamacpp_request
        ${LLAMACPP_REQUEST_TEST_SOURCE}
    )
    target_link_libraries(test_llamacpp_request PRIVATE lemonade-server-core)
    add_cpp_ci_test(llamacpp_request CI ON COMMAND test_llamacpp_request)
endif()

set(CHAT_CONTEXT_TEST_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_chat_context.cpp")
if(BUILD_TESTING AND EXISTS "${CHAT_CONTEXT_TEST_SOURCE}")
    add_executable(test_chat_context
        ${CHAT_CONTEXT_TEST_SOURCE}
        src/cpp/server/chat_context.cpp
    )
    target_link_libraries(test_chat_context PRIVATE nlohmann_json::nlohmann_json)
    add_cpp_ci_test(chat_context CI ON COMMAND test_chat_context)
endif()

set(PARALLEL_REQUESTS_TEST_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_parallel_requests.cpp")
if(BUILD_TESTING AND EXISTS "${PARALLEL_REQUESTS_TEST_SOURCE}")
    add_executable(test_parallel_requests
        ${PARALLEL_REQUESTS_TEST_SOURCE}
        src/cpp/server/parallel_requests.cpp
    )
    target_link_libraries(test_parallel_requests PRIVATE nlohmann_json::nlohmann_json)
    add_cpp_ci_test(parallel_requests CI ON COMMAND test_parallel_requests)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_reasoning_efforts.cpp")
    add_executable(test_reasoning_efforts test/cpp/test_reasoning_efforts.cpp)
    target_include_directories(test_reasoning_efforts PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include)
    target_link_libraries(test_reasoning_efforts PRIVATE nlohmann_json::nlohmann_json)
    add_cpp_ci_test(reasoning_efforts CI ON COMMAND test_reasoning_efforts)
endif()

set(LLAMACPP_SYSTEMONE_TEST_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_llamacpp_systemone.cpp")
if(BUILD_TESTING AND EXISTS "${LLAMACPP_SYSTEMONE_TEST_SOURCE}")
    add_executable(test_llamacpp_systemone
        ${LLAMACPP_SYSTEMONE_TEST_SOURCE}
        src/cpp/server/backends/llamacpp/llamacpp_systemone.cpp
        src/cpp/server/backends/systemone_classify.cpp
    )
    target_link_libraries(test_llamacpp_systemone PRIVATE nlohmann_json::nlohmann_json)
    add_cpp_ci_test(llamacpp_systemone CI ON COMMAND test_llamacpp_systemone)
endif()

set(LLAMACPP_RULEHEAD_TEST_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_llamacpp_rulehead.cpp")
if(BUILD_TESTING AND EXISTS "${LLAMACPP_RULEHEAD_TEST_SOURCE}")
    add_executable(test_llamacpp_rulehead
        ${LLAMACPP_RULEHEAD_TEST_SOURCE}
        src/cpp/server/backends/llamacpp/llamacpp_rulehead.cpp
    )
    target_link_libraries(test_llamacpp_rulehead PRIVATE nlohmann_json::nlohmann_json)
    add_cpp_ci_test(llamacpp_rulehead CI ON COMMAND test_llamacpp_rulehead)
endif()

set(FLM_MODEL_LABELS_TEST_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_flm_model_labels.cpp")
if(BUILD_TESTING AND EXISTS "${FLM_MODEL_LABELS_TEST_SOURCE}")
    add_executable(test_flm_model_labels
        ${FLM_MODEL_LABELS_TEST_SOURCE}
        src/cpp/server/backends/fastflowlm/flm_model_labels.cpp
    )
    add_cpp_ci_test(flm_model_labels CI ON COMMAND test_flm_model_labels)
endif()

# libwebsockets for the realtime and log-stream WebSocket server
if(USE_SYSTEM_LWS)
    target_link_libraries(lemonade-server-core PUBLIC ${LWS_LIBRARIES})
    target_include_directories(lemonade-server-core PUBLIC ${LWS_INCLUDE_DIRS})
    target_link_directories(lemonade-server-core PUBLIC ${LWS_LIBRARY_DIRS})
    target_compile_options(lemonade-server-core PUBLIC ${LWS_CFLAGS_OTHER})
else()
    target_link_libraries(lemonade-server-core PUBLIC websockets)
    target_include_directories(lemonade-server-core PUBLIC ${libwebsockets_BINARY_DIR}/include ${libwebsockets_SOURCE_DIR}/include)
endif()

# Enable ARC (Automatic Reference Counting) for macOS Objective-C++ files
if(APPLE)
    target_compile_options(lemonade-server-core PUBLIC -fobjc-arc)
endif()

# Platform-specific linking
if(WIN32)
    target_link_libraries(lemonade-server-core PUBLIC
    lemonade-backend-definition-v2
        ws2_32
        wsock32
        wbemuuid
        ole32
        oleaut32
        shell32
        dxgi
        pdh
    )
elseif(APPLE)
    target_link_libraries(lemonade-server-core PUBLIC
    lemonade-backend-definition-v2
        "-framework Metal"
        "-framework IOKit"
        "-framework Foundation"
        "-framework CoreServices"
        "-lobjc"
    )
    target_link_options(lemonade-server-core PUBLIC -Wl,-no_weak_imports)
elseif(UNIX)
    # Link systemd for journal support
    if(PkgConfig_FOUND)
        pkg_check_modules(SYSTEMD QUIET libsystemd)
        if(SYSTEMD_FOUND)
            set(LEMONADE_SYSTEMD_UNIT_NAME "lemond.service" CACHE STRING
                "Systemd unit name to match for journald log mode (overridable at runtime via LEMONADE_SYSTEMD_UNIT env var)")
            target_include_directories(lemonade-server-core PUBLIC ${SYSTEMD_INCLUDE_DIRS})
            target_link_libraries(lemonade-server-core PUBLIC ${SYSTEMD_LIBRARIES})
            target_compile_definitions(lemonade-server-core PUBLIC
                HAVE_SYSTEMD
                LEMONADE_SYSTEMD_UNIT_NAME="${LEMONADE_SYSTEMD_UNIT_NAME}")
        endif()
    endif()

    # Link libcap for capability management on Linux
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_libraries(lemonade-server-core PRIVATE
            ${CMAKE_DL_LIBS}
        )

        if(PkgConfig_FOUND)
            pkg_check_modules(LIBDRM QUIET libdrm_amdgpu)
            if(LIBDRM_FOUND)
                target_include_directories(lemonade-server-core PUBLIC ${LIBDRM_INCLUDE_DIRS})
                target_link_directories(lemonade-server-core PUBLIC ${LIBDRM_LIBRARY_DIRS})
                target_link_libraries(lemonade-server-core PUBLIC ${LIBDRM_LIBRARIES})
                message(STATUS "libdrm_amdgpu found")
            else()
                message(FATAL_ERROR "libdrm_amdgpu not found - required for lemonade-server-core!")
            endif()
            pkg_check_modules(LIBCAP QUIET libcap)
            if(LIBCAP_FOUND)
                target_include_directories(lemonade-server-core PUBLIC ${LIBCAP_INCLUDE_DIRS})
                target_link_libraries(lemonade-server-core PUBLIC ${LIBCAP_LIBRARIES})
                target_compile_definitions(lemonade-server-core PUBLIC HAVE_LIBCAP)
                message(STATUS "libcap found - capability inheritance will be enabled")
            else()
                message(STATUS "libcap not found - capability inheritance will be disabled")
            endif()
        endif()
    endif()
endif()

# lemond inherits all deps from lemonade-server-core
target_link_libraries(${EXECUTABLE_NAME} PRIVATE lemonade-server-core)

# ============================================================
# Resources
# ============================================================

# Resources are self-contained in src/cpp/resources/:
#   - static/index.html, static/favicon.ico (web UI)
#   - server_models.json (model registry)
#   - backend_versions.json (backend version configuration)
#   - defaults.json (default config values)
#   - bench_scenarios.json (benchmark scenarios)
#   - docs/api/ (bundled API reference, served at <prefix>/docs)

# Collect resource files for dependency tracking
file(GLOB_RECURSE RESOURCE_FILES
    CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/resources/*"
)

# The Omni tool definitions are authored in the frontend tree and are the single
# source of truth (the desktop app imports them directly). Stage a copy into the
# resources tree so the C++ server reads the same file via get_resource_path.
set(TOOL_DEFINITIONS_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/app/src/tools/toolDefinitions.json")

# Scoped to docs/api: the rest of docs/ is the published website, not API reference.
file(GLOB API_DOC_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/api/*.md")

set(API_DOC_COPY_COMMAND)
if(API_DOC_FILES)
    set(API_DOC_COPY_COMMAND
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${API_DOC_FILES}
            ${CMAKE_BINARY_DIR}/resources/docs/api/)
endif()

# Create a custom target that depends on resource files
# This ensures resources are copied when source files change
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/resources.stamp
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/resources
        ${CMAKE_BINARY_DIR}/resources
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${TOOL_DEFINITIONS_SRC}
        ${CMAKE_BINARY_DIR}/resources/toolDefinitions.json
    COMMAND ${CMAKE_COMMAND} -E make_directory
        ${CMAKE_BINARY_DIR}/resources/docs/api
    ${API_DOC_COPY_COMMAND}
    COMMAND ${CMAKE_COMMAND} -E touch ${CMAKE_CURRENT_BINARY_DIR}/resources.stamp
    DEPENDS ${RESOURCE_FILES} ${TOOL_DEFINITIONS_SRC} ${API_DOC_FILES}
    COMMENT "Copying resources to build directory"
)

add_custom_target(copy_resources ALL
    DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/resources.stamp
)

# Copy resources to the runtime directory after build
add_custom_command(TARGET ${EXECUTABLE_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_BINARY_DIR}/resources
        $<TARGET_FILE_DIR:${EXECUTABLE_NAME}>/resources
    COMMENT "Copying resources to output directory"
)

# Ensure resources are copied before building the executable
add_dependencies(${EXECUTABLE_NAME} copy_resources)

# ============================================================
# Tauri App Integration (Cross-Platform)
# ============================================================

# Find Node.js and npm for the renderer bundle, and Cargo for the Rust host.
find_program(NODE_EXECUTABLE node)
# On Windows, npm is a batch file (npm.cmd), so we need to find it explicitly
# or invoke it through cmd.exe to avoid MSBuild custom build step issues
if(WIN32)
    find_program(NPM_EXECUTABLE npm.cmd)
else()
    find_program(NPM_EXECUTABLE npm)
endif()

find_program(CARGO_EXECUTABLE cargo HINTS "$ENV{HOME}/.cargo/bin" "$ENV{USERPROFILE}/.cargo/bin")
find_program(RUSTC_EXECUTABLE rustc HINTS "$ENV{HOME}/.cargo/bin" "$ENV{USERPROFILE}/.cargo/bin")

# Custom target to build the Tauri app (must be called manually)
if(NODE_EXECUTABLE AND NPM_EXECUTABLE AND CARGO_EXECUTABLE)
    if(WIN32)
        # On Windows, wrap npm calls with cmd /c to handle batch file execution properly
        set(NPM_COMMAND cmd /c "${NPM_EXECUTABLE}")
    else()
        set(NPM_COMMAND "${NPM_EXECUTABLE}")
    endif()

    set(TAURI_APP_OUTPUT "${TAURI_APP_UNPACKED_DIR}/${TAURI_EXE_NAME}")

    file(GLOB_RECURSE TAURI_APP_SOURCES
        CONFIGURE_DEPENDS
        "${TAURI_APP_SOURCE_DIR}/src/*"
        "${TAURI_APP_SOURCE_DIR}/src-tauri/src/*"
        "${TAURI_APP_SOURCE_DIR}/src-tauri/Cargo.toml"
        "${TAURI_APP_SOURCE_DIR}/src-tauri/tauri.conf.json"
        "${TAURI_APP_SOURCE_DIR}/src-tauri/capabilities/*.json"
        "${TAURI_APP_SOURCE_DIR}/assets/*"
        "${TAURI_APP_SOURCE_DIR}/*.json"
        "${TAURI_APP_SOURCE_DIR}/*.js"
        "${TAURI_APP_SOURCE_DIR}/*.ts"
        "${TAURI_APP_SOURCE_DIR}/*.tsx"
        "${TAURI_APP_SOURCE_DIR}/*.css"
        "${TAURI_APP_SOURCE_DIR}/*.html"
    )
    list(FILTER TAURI_APP_SOURCES EXCLUDE REGEX "[/\\\\](node_modules|dist|target)[/\\\\]")

    # On macOS we need the .app bundle for productbuild; on Linux/Windows we
    # just need the bare executable and can skip Tauri's own bundlers.
    # Each platform has a dedicated `npm run build:*` script in src/app/package.json
    # so we can use the same `npm run <script>` invocation pattern as the
    # previous electron-app target (which MSBuild custom-commands handle cleanly —
    # `npm exec --` with cmd /c chaining breaks MSBuild's VCEnd label).
    if(APPLE)
        set(TAURI_BUILD_SCRIPT "build:mac")
        set(TAURI_BUILD_OUTPUT_SOURCE "${TAURI_APP_CARGO_TARGET}/bundle/macos/lemonade-app.app")
        set(TAURI_COPY_COMMAND ${CMAKE_COMMAND} -E copy_directory "${TAURI_BUILD_OUTPUT_SOURCE}" "${TAURI_APP_UNPACKED_DIR}/lemonade-app.app")
    else()
        set(TAURI_BUILD_SCRIPT "build:nobundle")
        if(WIN32)
            set(TAURI_BUILD_OUTPUT_SOURCE "${TAURI_APP_CARGO_TARGET}/lemonade-app.exe")
        else()
            set(TAURI_BUILD_OUTPUT_SOURCE "${TAURI_APP_CARGO_TARGET}/lemonade-app")
        endif()
        set(TAURI_COPY_COMMAND ${CMAKE_COMMAND} -E copy "${TAURI_BUILD_OUTPUT_SOURCE}" "${TAURI_APP_OUTPUT}")
    endif()

    # `tauri build` shells out to `cargo` (e.g. `cargo metadata` at startup),
    # so cargo MUST be on PATH for the npm subprocess. CI sets this on every
    # platform via dtolnay/rust-toolchain@stable. For local developers we
    # also inject CARGO_EXECUTABLE's directory into PATH for the build
    # subprocess, so a developer who has Rust installed but hasn't sourced
    # rustup's env in their current shell still gets a working build.
    #
    # IMPORTANT: this PATH injection is gated on NOT WIN32. On Windows,
    # MSBuild's custom-build cmd-file generator can't handle the nested
    # `cmake -E env ... cmake -E chdir ... cmd /c npm.cmd run ...` shape —
    # it produces a `The system cannot find the batch label specified -
    # VCEnd` error (the same MSBuild quirk that commit 2b515ceb already had
    # to dance around). Windows builds rely on cargo being on the parent
    # shell's PATH, which CI satisfies and local Windows developers get
    # automatically because rustup-init.exe updates the user PATH.
    get_filename_component(TAURI_CARGO_BIN_DIR "${CARGO_EXECUTABLE}" DIRECTORY)
    if(WIN32)
        set(TAURI_BUILD_COMMAND
            ${CMAKE_COMMAND} -E chdir "${TAURI_APP_SOURCE_DIR}" ${NPM_COMMAND} run ${TAURI_BUILD_SCRIPT})
    else()
        set(TAURI_BUILD_COMMAND
            ${CMAKE_COMMAND} -E env "PATH=${TAURI_CARGO_BIN_DIR}:$ENV{PATH}"
            ${CMAKE_COMMAND} -E chdir "${TAURI_APP_SOURCE_DIR}" ${NPM_COMMAND} run ${TAURI_BUILD_SCRIPT})
    endif()

    # Note: On Windows, NPM_COMMAND uses 'cmd /c' wrapper to handle npm.cmd batch file
    # Note: Avoid shell-special characters in echo messages (no parentheses, etc.)
    add_custom_command(
        OUTPUT "${TAURI_APP_OUTPUT}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${TAURI_APP_UNPACKED_DIR}"
        COMMAND ${CMAKE_COMMAND} -E echo "============================================================"
        COMMAND ${CMAKE_COMMAND} -E echo "Building Tauri desktop app (cargo + webpack)"
        COMMAND ${CMAKE_COMMAND} -E echo "First build downloads ~80 Rust crates and compiles them with"
        COMMAND ${CMAKE_COMMAND} -E echo "LTO; expect several minutes the first time. Incremental"
        COMMAND ${CMAKE_COMMAND} -E echo "rebuilds are much faster. For UI iteration, prefer:"
        COMMAND ${CMAKE_COMMAND} -E echo "    cd src/app && npm run dev"
        COMMAND ${CMAKE_COMMAND} -E echo "============================================================"
        COMMAND ${CMAKE_COMMAND} -E echo "Installing npm dependencies for Tauri app..."
        COMMAND ${CMAKE_COMMAND} -E chdir "${TAURI_APP_SOURCE_DIR}" ${NPM_COMMAND} ci --ignore-scripts
        COMMAND ${CMAKE_COMMAND} -E echo "Compiling Rust host and bundling renderer..."
        COMMAND ${TAURI_BUILD_COMMAND}
        COMMAND ${CMAKE_COMMAND} -E echo "Staging Tauri build output into ${TAURI_APP_UNPACKED_DIR}..."
        COMMAND ${TAURI_COPY_COMMAND}
        DEPENDS ${TAURI_APP_SOURCES}
        COMMENT "Building Tauri app with cargo + webpack"
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
        VERBATIM
    )

    add_custom_target(tauri-app
        DEPENDS "${TAURI_APP_OUTPUT}"
    )

    message(STATUS "Node.js found: ${NODE_EXECUTABLE}")
    message(STATUS "npm found: ${NPM_EXECUTABLE}")
    message(STATUS "Cargo found: ${CARGO_EXECUTABLE}")
    if(WIN32)
        message(STATUS "Tauri app can be built with: cmake --build --preset windows --target tauri-app")
    else()
        message(STATUS "Tauri app can be built with: cmake --build --preset default --target tauri-app")
    endif()
else()
    if(NOT CARGO_EXECUTABLE)
        message(STATUS "Cargo not found - Tauri app build target disabled")
        message(STATUS "Install Rust via https://rustup.rs to enable")
    endif()
    if(NOT NODE_EXECUTABLE OR NOT NPM_EXECUTABLE)
        message(STATUS "Node.js or npm not found - Tauri app build target disabled")
        message(STATUS "Install Node.js to enable: https://nodejs.org/")
    endif()
endif()

# ============================================================
# Web App Integration (Cross-Platform)
# ============================================================

# Enable automatic web app build on all platforms (can be disabled with -DBUILD_WEB_APP=OFF)
option(BUILD_WEB_APP "Build the Web app automatically" ON)

# Check if webpack is available for system-package mode
if(USE_SYSTEM_NODEJS_MODULES)
    find_program(WEBPACK_EXECUTABLE webpack)
    if(WEBPACK_EXECUTABLE)
        message(STATUS "Using system webpack: ${WEBPACK_EXECUTABLE}")
        set(CAN_BUILD_WEB_APP TRUE)
    endif()
else()
    # Non-system mode requires npm for dependency install + build
    if(NODE_EXECUTABLE AND NPM_EXECUTABLE)
        set(CAN_BUILD_WEB_APP TRUE)
    endif()
endif()

# Custom target to build the Web app with proper dependency tracking
if(CAN_BUILD_WEB_APP AND BUILD_WEB_APP)
    # Create a stamp file to track build state
    set(WEB_APP_STAMP "${CMAKE_CURRENT_BINARY_DIR}/web-app.stamp")
    set(WEB_APP_BUILD_STAGING_DIR "${CMAKE_CURRENT_BINARY_DIR}/web-app-staging")

    # Track sources from BOTH src/app (the shared renderer) and src/web-app
    # (this build's package.json + webpack config) so the staged copies
    # rebuild whenever either tree changes.
    file(GLOB_RECURSE WEB_APP_SOURCES
        CONFIGURE_DEPENDS
        "${APP_SOURCE_DIR}/src/*"
        "${APP_SOURCE_DIR}/assets/*"
        "${APP_SOURCE_DIR}/styles/*"
        "${WEB_APP_SOURCE_DIR}/*.json"
        "${WEB_APP_SOURCE_DIR}/*.js"
        "${WEB_APP_SOURCE_DIR}/*.ts"
        "${WEB_APP_SOURCE_DIR}/*.tsx"
        "${WEB_APP_SOURCE_DIR}/*.css"
    )

    # Add custom command to build web app (only runs if sources change)
    add_custom_command(
        OUTPUT ${WEB_APP_STAMP}
        COMMAND ${CMAKE_COMMAND}
            -DAPP_SOURCE_DIR=${APP_SOURCE_DIR}
            -DWEB_APP_SOURCE_DIR=${WEB_APP_SOURCE_DIR}
            -DWEB_APP_BUILD_STAGING_DIR=${WEB_APP_BUILD_STAGING_DIR}
            -DWEB_APP_BUILD_DIR=${WEB_APP_BUILD_DIR}
            -DNPM_EXECUTABLE=${NPM_EXECUTABLE}
            -DWEBPACK_EXECUTABLE=${WEBPACK_EXECUTABLE}
            -DUSE_SYSTEM_NODEJS_MODULES=${USE_SYSTEM_NODEJS_MODULES}
            -DWEB_APP_STAMP=${WEB_APP_STAMP}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/src/web-app/BuildWebApp.cmake
        DEPENDS ${WEB_APP_SOURCES}
        COMMENT "Building Web app"
    )

    # Add custom target that depends on the stamp file
    add_custom_target(web-app ALL DEPENDS ${WEB_APP_STAMP})

    message(STATUS "Web app will be built automatically (disable with -DBUILD_WEB_APP=OFF)")

    if (NOT WIN32 AND NOT APPLE AND NOT BUILD_TAURI_APP)
        # Install .desktop file for web app
        install(FILES ${CMAKE_SOURCE_DIR}/data/lemonade-web-app.desktop
            DESTINATION share/applications
        )
        # Install MetaInfo file for web app
        install(FILES ${CMAKE_SOURCE_DIR}/data/ai.lemonadeserver.webapp.metainfo.xml
            DESTINATION share/metainfo
        )
        # Create symlink in standard applications path only if not installing to /usr
        if(NOT CMAKE_INSTALL_PREFIX STREQUAL "/usr")
            install(CODE "
                file(MAKE_DIRECTORY \"\$ENV{DESTDIR}/usr/share/applications\")
                execute_process(
                    COMMAND ${CMAKE_COMMAND} -E create_symlink
                        ${CMAKE_INSTALL_PREFIX}/share/applications/lemonade-web-app.desktop
                        \"\$ENV{DESTDIR}/usr/share/applications/lemonade-web-app.desktop\"
                )
            ")
        endif()
        install(FILES ${CMAKE_SOURCE_DIR}/src/app/assets/logo.svg
            DESTINATION share/pixmaps
            RENAME lemonade-app.svg
        )
        # Create symlink in standard pixmaps path only if not installing to /usr
        if(NOT CMAKE_INSTALL_PREFIX STREQUAL "/usr")
            install(CODE "
                file(MAKE_DIRECTORY \"\$ENV{DESTDIR}/usr/share/pixmaps\")
                execute_process(
                    COMMAND ${CMAKE_COMMAND} -E create_symlink
                        ${CMAKE_INSTALL_PREFIX}/share/pixmaps/lemonade-app.svg
                        \"\$ENV{DESTDIR}/usr/share/pixmaps/lemonade-app.svg\"
                )
            ")
        endif()
        # Install launch script for web app
        install(FILES ${CMAKE_SOURCE_DIR}/data/lemonade-web-app
            DESTINATION bin
            PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE
        )
        # Create symlink in standard bin path only if not installing to /usr
        if(NOT CMAKE_INSTALL_PREFIX STREQUAL "/usr")
            install(CODE "
                file(MAKE_DIRECTORY \"\$ENV{DESTDIR}/usr/bin\")
                execute_process(
                    COMMAND ${CMAKE_COMMAND} -E create_symlink
                        ${CMAKE_INSTALL_PREFIX}/bin/lemonade-web-app
                        \"\$ENV{DESTDIR}/usr/bin/lemonade-web-app\"
                )
            ")
        endif()
    endif()
else()
    if(NOT CAN_BUILD_WEB_APP)
        if(USE_SYSTEM_NODEJS_MODULES)
            message(STATUS "Web app build disabled - webpack not found (install webpack package)")
        else()
            message(STATUS "Web app build disabled - Node.js or npm not found")
        endif()
    else()
        message(STATUS "Web app automatic build disabled (enable with -DBUILD_WEB_APP=ON)")
    endif()
endif()

# Add manual web-app target for platforms where automatic build is disabled.
# Reuse the shared build script so WiX/MSBuild gets output under ${WEB_APP_BUILD_DIR}.
if(CAN_BUILD_WEB_APP AND NOT BUILD_WEB_APP)
    set(WEB_APP_BUILD_STAGING_DIR_MANUAL "${CMAKE_CURRENT_BINARY_DIR}/web-app-manual-staging")
    set(WEB_APP_MANUAL_STAMP "${CMAKE_CURRENT_BINARY_DIR}/web-app-manual.stamp")

    add_custom_target(web-app
        COMMAND ${CMAKE_COMMAND}
            -DAPP_SOURCE_DIR=${APP_SOURCE_DIR}
            -DWEB_APP_SOURCE_DIR=${WEB_APP_SOURCE_DIR}
            -DWEB_APP_BUILD_STAGING_DIR=${WEB_APP_BUILD_STAGING_DIR_MANUAL}
            -DWEB_APP_BUILD_DIR=${WEB_APP_BUILD_DIR}
            -DNPM_EXECUTABLE=${NPM_EXECUTABLE}
            -DWEBPACK_EXECUTABLE=${WEBPACK_EXECUTABLE}
            -DUSE_SYSTEM_NODEJS_MODULES=${USE_SYSTEM_NODEJS_MODULES}
            -DWEB_APP_STAMP=${WEB_APP_MANUAL_STAMP}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/src/web-app/BuildWebApp.cmake
        COMMENT "Building Web app"
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
        VERBATIM
    )

    message(STATUS "Web app can be built manually with: cmake --build . --target web-app")
endif()

# ============================================================
# macOS Packaging & Notarization
# ============================================================
if(APPLE)
    # SETUP IDENTITIES
    set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
    set(CPACK_PACKAGE_VENDOR "Lemonade")
    set(CPACK_PACKAGE_CONTACT "lemonade@amd.com")
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Lemonade Local LLM Server")
    set(CPACK_PACKAGE_DESCRIPTION "A lightweight, high-performance local LLM server.")
    set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_SOURCE_DIR}/../../LICENSE")
    # Skip readme page entirely
    set(CPACK_INSTALL_README_DIR "")

    if(NOT DEFINED SIGNING_IDENTITY)
        if(DEFINED ENV{DEVELOPER_ID_APPLICATION_IDENTITY})
            set(SIGNING_IDENTITY "$ENV{DEVELOPER_ID_APPLICATION_IDENTITY}")
        else()
            # Ad-hoc sign so local dev builds work without an Apple Developer cert.
            # Distribution builds set DEVELOPER_ID_APPLICATION_IDENTITY explicitly.
            set(SIGNING_IDENTITY "-")
        endif()
    endif()

    if(NOT DEFINED INSTALLER_IDENTITY)
        if(DEFINED ENV{DEVELOPER_ID_INSTALLER_IDENTITY})
            set(INSTALLER_IDENTITY "$ENV{DEVELOPER_ID_INSTALLER_IDENTITY}")
        else()
            set(INSTALLER_IDENTITY "B69167355F20D364EE8FD7126D767B93B5344EBB")
        endif()
    endif()

    # Configure Plists & Entitlements
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/ai.lemonadeserver.server.plist.in ${CMAKE_CURRENT_BINARY_DIR}/ai.lemonadeserver.server.plist @ONLY)
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/ai.lemonadeserver.tray.plist.in ${CMAKE_CURRENT_BINARY_DIR}/ai.lemonadeserver.tray.plist @ONLY)

    set(ENTITLEMENTS_PATH "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/entitlements.plist")
    if(NOT EXISTS "${ENTITLEMENTS_PATH}")
        file(WRITE "${ENTITLEMENTS_PATH}"
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>
            <!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">
            <plist version=\"1.0\">
            <dict>
                <key>com.apple.security.cs.allow-jit</key><true/>
                <key>com.apple.security.cs.allow-unsigned-executable-memory</key><true/>
                <key>com.apple.security.cs.disable-library-validation</key><true/>
                <key>com.apple.security.cs.allow-dyld-environment-variables</key><true/>
            </dict>
            </plist>")
    endif()
endif()

# Add CLI application subdirectory
add_subdirectory(src/cpp/cli)

# Add tray application subdirectory
add_subdirectory(src/cpp/tray)

# Wire WiX installer targets to the binaries and frontend artifacts they package.
# Doing this after the subdirectories are added ensures MSBuild gets real project refs.
if(WIN32 AND WIX_EXECUTABLE)
    set(WIX_PACKAGED_TARGETS)

    if(TARGET LemonadeServer)
        list(APPEND WIX_PACKAGED_TARGETS LemonadeServer)
    endif()
    if(TARGET lemonade)
        list(APPEND WIX_PACKAGED_TARGETS lemonade)
    endif()
    if(TARGET ${EXECUTABLE_NAME})
        list(APPEND WIX_PACKAGED_TARGETS ${EXECUTABLE_NAME})
    endif()
    if(TARGET lemonade-hip-probe)
        list(APPEND WIX_PACKAGED_TARGETS lemonade-hip-probe)
    endif()

    if(TARGET wix_installer_minimal)
        if(TARGET web-app)
            add_dependencies(wix_installer_minimal web-app)
        endif()
        if(WIX_PACKAGED_TARGETS)
            add_dependencies(wix_installer_minimal ${WIX_PACKAGED_TARGETS})
        endif()
    endif()

    if(TARGET wix_installer_full)
        if(TARGET tauri-app)
            add_dependencies(wix_installer_full tauri-app)
        endif()
        if(TARGET web-app)
            add_dependencies(wix_installer_full web-app)
        endif()
        if(WIX_PACKAGED_TARGETS)
            add_dependencies(wix_installer_full ${WIX_PACKAGED_TARGETS})
        endif()
    endif()
endif()

if(APPLE)
    # SIGNING LOGIC (Release Only)
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        message(STATUS "Release Build: Configuring Hardened Runtime Signing for Router")

        # Sign 'lemond'
        add_custom_command(TARGET ${EXECUTABLE_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E echo "--- Signing ${EXECUTABLE_NAME} ---"
            COMMAND codesign --force --options runtime --timestamp --entitlements "${ENTITLEMENTS_PATH}" --sign "${SIGNING_IDENTITY}" -v $<TARGET_FILE:${EXECUTABLE_NAME}>
            COMMENT "Signing ${EXECUTABLE_NAME} with Hardened Runtime"
            VERBATIM
        )
    endif()

    # Prepare Tauri App
    set(TAURI_APP_BUILD_COPY "${CMAKE_BINARY_DIR}/lemonade-app.app")
    add_custom_target(prepare_tauri_app
        COMMAND ${CMAKE_COMMAND} -E remove_directory "${TAURI_APP_BUILD_COPY}"
        COMMAND cp -R "${TAURI_APP_UNPACKED_DIR}/lemonade-app.app" "${CMAKE_BINARY_DIR}/" || echo "Warning: Could not find lemonade-app.app in ${TAURI_APP_UNPACKED_DIR}"
        COMMENT "Copying Tauri App..."
        DEPENDS tauri-app
    )

    set(CPACK_PRE_BUILD_SCRIPTS "${CMAKE_BINARY_DIR}/cpack_prebuild.cmake")
    file(WRITE "${CMAKE_BINARY_DIR}/cpack_prebuild.cmake"
        "message(STATUS \"Pre-build: Ensuring Tauri app is prepared...\")\n"
        "execute_process(COMMAND ${CMAKE_COMMAND} --build \"${CMAKE_BINARY_DIR}\" --target prepare_tauri_app)\n"
    )

    # INSTALLATION (Component Structure)

    # Main Router -> /usr/local/bin
    install(TARGETS ${EXECUTABLE_NAME} RUNTIME DESTINATION "bin" COMPONENT Runtime)

    # Sign the router binary after installation (Release builds only)
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        install(CODE "
            execute_process(
                COMMAND codesign --force --options runtime --timestamp --entitlements \"${ENTITLEMENTS_PATH}\" --sign \"${SIGNING_IDENTITY}\" -v \"${CMAKE_BINARY_DIR}/_CPack_Packages/Darwin/productbuild/Lemonade-${PROJECT_VERSION}-Darwin/Runtime/usr/local/bin/${EXECUTABLE_NAME}\"
                RESULT_VARIABLE SIGN_RESULT
            )
            if(NOT SIGN_RESULT EQUAL 0)
                message(FATAL_ERROR \"Failed to sign ${EXECUTABLE_NAME}\")
            endif()
        " COMPONENT Runtime)
    endif()

    # Tray client -> /usr/local/bin
    if(TARGET lemonade-tray)
        install(TARGETS lemonade-tray RUNTIME DESTINATION "bin" COMPONENT Runtime)

        # Sign the tray binary after installation (Release builds only)
        if(CMAKE_BUILD_TYPE STREQUAL "Release")
            install(CODE "
                execute_process(
                    COMMAND codesign --force --options runtime --timestamp --entitlements \"${ENTITLEMENTS_PATH}\" --sign \"${SIGNING_IDENTITY}\" -v \"${CMAKE_BINARY_DIR}/_CPack_Packages/Darwin/productbuild/Lemonade-${PROJECT_VERSION}-Darwin/Runtime/usr/local/bin/lemonade-tray\"
                    RESULT_VARIABLE SIGN_RESULT
                )
                if(NOT SIGN_RESULT EQUAL 0)
                    message(FATAL_ERROR \"Failed to sign lemonade-tray\")
                endif()
            " COMPONENT Runtime)
        endif()
    endif()

    # CLI -> /usr/local/bin
    if(TARGET lemonade)
        install(TARGETS lemonade RUNTIME DESTINATION "bin" COMPONENT Runtime)

        # Sign the CLI binary after installation (Release builds only)
        if(CMAKE_BUILD_TYPE STREQUAL "Release")
            install(CODE "
                execute_process(
                    COMMAND codesign --force --options runtime --timestamp --entitlements \"${ENTITLEMENTS_PATH}\" --sign \"${SIGNING_IDENTITY}\" -v \"${CMAKE_BINARY_DIR}/_CPack_Packages/Darwin/productbuild/Lemonade-${PROJECT_VERSION}-Darwin/Runtime/usr/local/bin/lemonade\"
                    RESULT_VARIABLE SIGN_RESULT
                )
                if(NOT SIGN_RESULT EQUAL 0)
                    message(FATAL_ERROR \"Failed to sign lemonade\")
                endif()
            " COMPONENT Runtime)
        endif()
    endif()

    # Resources -> /Library/Application Support/Lemonade/resources
    install(DIRECTORY ${CMAKE_BINARY_DIR}/resources/ DESTINATION "/Library/Application Support/Lemonade/resources" COMPONENT Resources)

    # App Bundle -> /Applications
    install(DIRECTORY "${TAURI_APP_BUILD_COPY}"
        DESTINATION "/Applications"
        USE_SOURCE_PERMISSIONS
        COMPONENT Applications
    )

    # Plists -> /Library/...
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/ai.lemonadeserver.server.plist" DESTINATION "/Library/LaunchDaemons" COMPONENT Runtime)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/ai.lemonadeserver.tray.plist" DESTINATION "/Library/LaunchAgents" COMPONENT Runtime)

    # Placeholder -> /usr/local/share/lemonade-server
    file(WRITE "${CMAKE_BINARY_DIR}/.keep" "")
    install(FILES "${CMAKE_BINARY_DIR}/.keep" DESTINATION "usr/local/share/lemonade-server" COMPONENT Runtime)

    # ackaging & Notarization
    set(CPACK_GENERATOR "productbuild")
    set(CPACK_PACKAGE_NAME "Lemonade")
    set(CPACK_PRODUCTBUILD_IDENTIFIER "ai.lemonadeserver.server")

    # Declare the package arm64-only so the macOS Installer does not assume our
    # postflight script needs x86_64 and prompt to install Rosetta on Apple Silicon.
    set(CPACK_APPLE_PKG_INSTALLER_CONTENT "<hostArchitectures><hostArchitecture>arm64</hostArchitecture></hostArchitectures>")

    set(CPACK_PRODUCTBUILD_DOMAIN "system")

    if(INSTALLER_IDENTITY)
        set(CPACK_PRODUCTBUILD_IDENTITY_NAME "${INSTALLER_IDENTITY}")
    endif()
    set(CPACK_PRODUCTBUILD_RELOCATE OFF)  # Prevent install_name_tool from invalidating signatures
    set(CPACK_COMPONENTS_GROUPING ALL_COMPONENTS_IN_ONE)
    set(CPACK_PRODUCTBUILD_BUNDLE ai.lemonadeserver.server.Applications OFF)
    set(CPACK_PRODUCTBUILD_BUNDLE_ID ai.lemonadeserver.server.Applications)

    set(CPACK_PACKAGING_INSTALL_PREFIX "/usr/local")
    set(CPACK_SET_DESTDIR ON)
    set(CPACK_PACKAGE_RELOCATABLE OFF)
    set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY OFF)
    set(CPACK_COMPONENT_APPLICATIONS_IS_ABSOLUTE ON)

    # license file extension for CPack
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" "${CMAKE_BINARY_DIR}/LICENSE.txt" COPYONLY)
    set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_BINARY_DIR}/LICENSE.txt")

    set(CPACK_POSTFLIGHT_RUNTIME_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/postinst-full-mac")
    include(CPack)

    set(PACKAGE_DEPENDS prepare_tauri_app ${EXECUTABLE_NAME})

    add_custom_target(package-macos
        DEPENDS ${PACKAGE_DEPENDS}
        COMMAND ${CMAKE_COMMAND} --build . --config $<CONFIG> --target package
        COMMENT "Running CPack to create signed installer..."
        VERBATIM
    )

    find_program(XCRUN_EXE xcrun)
    if(XCRUN_EXE)
        set(PKG_NAME "Lemonade-${PROJECT_VERSION}-Darwin.pkg")
        add_custom_target(notarize
            COMMAND ${CMAKE_COMMAND} -E echo "Submitting ${PKG_NAME} for notarization..."
            COMMAND ${XCRUN_EXE} notarytool submit "${CMAKE_BINARY_DIR}/${PKG_NAME}" --keychain-profile "AC_PASSWORD" --wait --verbose
            COMMAND ${CMAKE_COMMAND} -E echo "Stapling ticket to ${PKG_NAME}..."
            COMMAND ${XCRUN_EXE} stapler staple "${CMAKE_BINARY_DIR}/${PKG_NAME}"
            WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
            COMMENT "Notarizing and Stapling macOS package..."
            VERBATIM
        )
        add_dependencies(notarize package-macos)
    endif()
endif()

# ============================================================
# CPack Configuration (Linux only)
# ============================================================
if(UNIX AND NOT APPLE)
    set(CPACK_SET_DESTDIR ON)
    set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
    set(CPACK_PACKAGE_VENDOR "Lemonade")
    set(CPACK_PACKAGE_CONTACT "lemonade@amd.com")
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Lemonade Local LLM Server")
    set(CPACK_PACKAGE_DESCRIPTION "A lightweight, high-performance local LLM server with support for multiple backends including llama.cpp, FastFlowLM, and RyzenAI.")

    # Only install our executables (not curl/development files)
    install(TARGETS ${EXECUTABLE_NAME}
        RUNTIME DESTINATION bin
    )

    # Install resources (all files including KaTeX fonts)
    install(DIRECTORY ${CMAKE_BINARY_DIR}/resources/
        DESTINATION share/lemonade-server/resources
    )

    # Install packaged config defaults for distro-managed overrides.
    install(FILES ${CMAKE_BINARY_DIR}/resources/defaults.json
        DESTINATION share/lemonade
    )

    # Install example scripts
    install(DIRECTORY ${CMAKE_SOURCE_DIR}/examples/
        DESTINATION share/lemonade-server/examples
        USE_SOURCE_PERMISSIONS
        PATTERN "*.sh" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE
    )

    # Helper: create a systemd unit symlink with fatal-error-on-failure semantics
    function(lemonade_install_systemd_symlink link_path target_path)
        get_filename_component(_link_dir "${link_path}" DIRECTORY)

        install(CODE "
            set(_link \"\$ENV{DESTDIR}${link_path}\")
            set(_target \"${target_path}\")

            file(MAKE_DIRECTORY \"\$ENV{DESTDIR}${_link_dir}\")

            if(IS_SYMLINK \"\${_link}\")
                file(REMOVE \"\${_link}\")
            elseif(EXISTS \"\${_link}\")
                message(FATAL_ERROR \"Refusing to replace existing non-symlink: \${_link}\")
            endif()

            execute_process(
                COMMAND \"${CMAKE_COMMAND}\" -E create_symlink \"\${_target}\" \"\${_link}\"
                RESULT_VARIABLE _result
                ERROR_VARIABLE _error
            )

            if(NOT _result EQUAL 0)
                message(FATAL_ERROR \"Failed to create systemd symlink \${_link} -> \${_target}: \${_error}\")
            endif()
        ")
    endfunction()

    # Configure systemd service file (uses CMAKE_INSTALL_FULL_* variables)
    configure_file(
        ${CMAKE_SOURCE_DIR}/data/lemond.service.in
        ${CMAKE_BINARY_DIR}/lemond.service
        @ONLY
    )

    # Install systemd service file
    install(FILES ${CMAKE_BINARY_DIR}/lemond.service
        DESTINATION ${CMAKE_INSTALL_PREFIX}/lib/systemd/system
    )
    # Create symlinks in standard systemd search paths only if not installing to /usr
    # (if prefix is /usr, the service is already in the standard location)
    if(NOT CMAKE_INSTALL_PREFIX STREQUAL "/usr")
        lemonade_install_systemd_symlink(
            "/usr/lib/systemd/system/lemond.service"
            "${CMAKE_INSTALL_PREFIX}/lib/systemd/system/lemond.service"
        )
        lemonade_install_systemd_symlink(
            "/usr/lib/systemd/user/lemond.service"
            "${CMAKE_INSTALL_PREFIX}/lib/systemd/user/lemond.service"
        )
    endif()

    # Install sysusers.d snippet so the 'lemonade' system user is created
    install(FILES ${CMAKE_SOURCE_DIR}/data/lemonade.sysusers
        DESTINATION ${CMAKE_INSTALL_PREFIX}/lib/sysusers.d
        RENAME lemonade.conf
    )

    # Configure + install the user-mode systemd unit
    configure_file(
        ${CMAKE_SOURCE_DIR}/data/lemond-user.service.in
        ${CMAKE_BINARY_DIR}/lemond-user.service
        @ONLY
    )
    install(FILES ${CMAKE_BINARY_DIR}/lemond-user.service
        DESTINATION ${CMAKE_INSTALL_PREFIX}/lib/systemd/user
        RENAME lemond.service
    )

    # Install the optional environment-file template loaded by the unit via
    # EnvironmentFile=-/etc/default/lemond (LEMONADE_API_KEY and other secrets).
    install(FILES ${CMAKE_SOURCE_DIR}/data/secrets.conf
        DESTINATION /etc/default
        RENAME lemond
        PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ
    )

    # Create symlinks for KaTeX fonts if they exist on the system
    # Check if fonts-katex package fonts are available
    set(KATEX_FONTS_DIR "/usr/share/fonts/truetype/katex")
    if(EXISTS "${KATEX_FONTS_DIR}")
        message(STATUS "KaTeX fonts found at ${KATEX_FONTS_DIR}, creating symlinks")

        # Ensure web-app directory exists in build directory
        file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/resources/web-app")

        set(KATEX_FONTS
            "KaTeX_AMS-Regular.ttf" "KaTeX_AMS-Regular.woff" "KaTeX_AMS-Regular.woff2"
            "KaTeX_Caligraphic-Bold.ttf" "KaTeX_Caligraphic-Bold.woff" "KaTeX_Caligraphic-Bold.woff2"
            "KaTeX_Caligraphic-Regular.ttf" "KaTeX_Caligraphic-Regular.woff" "KaTeX_Caligraphic-Regular.woff2"
            "KaTeX_Fraktur-Bold.ttf" "KaTeX_Fraktur-Bold.woff" "KaTeX_Fraktur-Bold.woff2"
            "KaTeX_Fraktur-Regular.ttf" "KaTeX_Fraktur-Regular.woff" "KaTeX_Fraktur-Regular.woff2"
            "KaTeX_Main-Bold.ttf" "KaTeX_Main-Bold.woff" "KaTeX_Main-Bold.woff2"
            "KaTeX_Main-BoldItalic.ttf" "KaTeX_Main-BoldItalic.woff" "KaTeX_Main-BoldItalic.woff2"
            "KaTeX_Main-Italic.ttf" "KaTeX_Main-Italic.woff" "KaTeX_Main-Italic.woff2"
            "KaTeX_Main-Regular.ttf" "KaTeX_Main-Regular.woff" "KaTeX_Main-Regular.woff2"
            "KaTeX_Math-BoldItalic.ttf" "KaTeX_Math-BoldItalic.woff" "KaTeX_Math-BoldItalic.woff2"
            "KaTeX_Math-Italic.ttf" "KaTeX_Math-Italic.woff" "KaTeX_Math-Italic.woff2"
            "KaTeX_SansSerif-Bold.ttf" "KaTeX_SansSerif-Bold.woff" "KaTeX_SansSerif-Bold.woff2"
            "KaTeX_SansSerif-Italic.ttf" "KaTeX_SansSerif-Italic.woff" "KaTeX_SansSerif-Italic.woff2"
            "KaTeX_SansSerif-Regular.ttf" "KaTeX_SansSerif-Regular.woff" "KaTeX_SansSerif-Regular.woff2"
            "KaTeX_Script-Regular.ttf" "KaTeX_Script-Regular.woff" "KaTeX_Script-Regular.woff2"
            "KaTeX_Size1-Regular.ttf" "KaTeX_Size1-Regular.woff" "KaTeX_Size1-Regular.woff2"
            "KaTeX_Size2-Regular.ttf" "KaTeX_Size2-Regular.woff" "KaTeX_Size2-Regular.woff2"
            "KaTeX_Size3-Regular.ttf" "KaTeX_Size3-Regular.woff" "KaTeX_Size3-Regular.woff2"
            "KaTeX_Size4-Regular.ttf" "KaTeX_Size4-Regular.woff" "KaTeX_Size4-Regular.woff2"
            "KaTeX_Typewriter-Regular.ttf" "KaTeX_Typewriter-Regular.woff" "KaTeX_Typewriter-Regular.woff2"
        )

        foreach(font ${KATEX_FONTS})
            set(FONT_LINK "${CMAKE_BINARY_DIR}/resources/web-app/${font}")
            set(FONT_TARGET "${KATEX_FONTS_DIR}/${font}")
            # Only create symlink if the target font exists
            if(EXISTS "${FONT_TARGET}")
                # Remove existing file/symlink if present
                if(EXISTS "${FONT_LINK}" OR IS_SYMLINK "${FONT_LINK}")
                    file(REMOVE "${FONT_LINK}")
                endif()
                # Create symlink in build directory
                file(CREATE_LINK "${FONT_TARGET}" "${FONT_LINK}" SYMBOLIC)
            endif()
        endforeach()
    else()
        message(STATUS "KaTeX fonts not found at ${KATEX_FONTS_DIR}, using bundled fonts")
    endif()

    # Check if Tauri app is available for full package
    option(BUILD_TAURI_APP "Build and include Tauri desktop app in deb package" OFF)

    # Build Tauri app if requested and target is available
    if(BUILD_TAURI_APP AND TARGET tauri-app)
        message(STATUS "BUILD_TAURI_APP is ON - building Tauri app...")
        execute_process(
            COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target tauri-app
            RESULT_VARIABLE TAURI_BUILD_RESULT
        )
        if(NOT TAURI_BUILD_RESULT EQUAL 0)
            message(FATAL_ERROR "Failed to build Tauri app")
        endif()
    endif()

    if(BUILD_TAURI_APP AND EXISTS "${TAURI_APP_UNPACKED_DIR}/${TAURI_EXE_NAME}")
        message(STATUS "Tauri app found at ${TAURI_APP_UNPACKED_DIR}")
        message(STATUS "Building full deb package with Tauri app")

        # Full package name
        set(CPACK_PACKAGE_NAME "lemonade-server")

        # Install the Tauri app binary (single file, unlike Electron's directory tree)
        install(PROGRAMS "${TAURI_APP_UNPACKED_DIR}/${TAURI_EXE_NAME}"
            DESTINATION share/lemonade-server/app
        )

        if (NOT WIN32 AND NOT APPLE)
            # Install .desktop file for the Tauri app
            install(FILES ${CMAKE_SOURCE_DIR}/data/lemonade-app.desktop
                DESTINATION share/applications
            )
            # Install MetaInfo file for the Tauri app
            install(FILES ${CMAKE_SOURCE_DIR}/data/ai.lemonadeserver.app.metainfo.xml
                DESTINATION share/metainfo
            )
            # Create symlink in standard applications path only if not installing to /usr
            if(NOT CMAKE_INSTALL_PREFIX STREQUAL "/usr")
                install(CODE "
                    file(MAKE_DIRECTORY \"\$ENV{DESTDIR}/usr/share/applications\")
                    execute_process(
                        COMMAND ${CMAKE_COMMAND} -E create_symlink
                            ${CMAKE_INSTALL_PREFIX}/share/applications/lemonade-app.desktop
                            \"\$ENV{DESTDIR}/usr/share/applications/lemonade-app.desktop\"
                    )
                ")
            endif()
            install(FILES ${CMAKE_SOURCE_DIR}/src/app/assets/logo.svg
                DESTINATION share/pixmaps
                RENAME lemonade-app.svg
            )

            # Create symlink in standard pixmaps path only if not installing to /usr
            if(NOT CMAKE_INSTALL_PREFIX STREQUAL "/usr")
                install(CODE "
                    file(MAKE_DIRECTORY \"\$ENV{DESTDIR}/usr/share/pixmaps\")
                    execute_process(
                        COMMAND ${CMAKE_COMMAND} -E create_symlink
                            ${CMAKE_INSTALL_PREFIX}/share/pixmaps/lemonade-app.svg
                            \"\$ENV{DESTDIR}/usr/share/pixmaps/lemonade-app.svg\"
                    )
                ")
            endif()
            # Create symlink in standard bin path only if not installing to /usr
            if(NOT CMAKE_INSTALL_PREFIX STREQUAL "/usr")
                install(CODE "
                    file(MAKE_DIRECTORY \"\$ENV{DESTDIR}/usr/bin\")
                    execute_process(
                        COMMAND ${CMAKE_COMMAND} -E create_symlink
                            \"\${CMAKE_INSTALL_PREFIX}/share/lemonade-server/app/lemonade-app\"
                            \"\$ENV{DESTDIR}/usr/bin/lemonade-app\"
                    )
                ")
            else()
                install(CODE "
                    file(CREATE_LINK
                        \"\${CMAKE_INSTALL_PREFIX}/share/lemonade-server/app/lemonade-app\"
                        \"\${CMAKE_INSTALL_PREFIX}/bin/lemonade-app\"
                        SYMBOLIC)
                ")
            endif()
        endif()

    else()
        set(CPACK_PACKAGE_NAME "lemonade-server")
    endif()

    # RPM specific variables defined within
    include(${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/CPackRPM.cmake)
    include(CPack)
endif()

# ============================================================
# Embeddable Archive Target (Cross-Platform)
# ============================================================
# Builds lemond + lemonade, assembles a portable archive with
# binaries, LICENSE, and resource files. Produces .tar.gz on
# Linux or .zip on Windows.
#
# Usage:
#   cmake --preset default -DBUILD_WEB_APP=OFF
#   cmake --build --preset default --target embeddable

if(WIN32)
    set(EMBEDDABLE_PLATFORM "windows-x64")
elseif(APPLE)
    if(DEFINED CMAKE_OSX_ARCHITECTURES AND CMAKE_OSX_ARCHITECTURES)
        set(_embeddable_arch "${CMAKE_OSX_ARCHITECTURES}")
    else()
        set(_embeddable_arch "${CMAKE_HOST_SYSTEM_PROCESSOR}")
    endif()
    if(_embeddable_arch STREQUAL "arm64")
        set(EMBEDDABLE_PLATFORM "macos-arm64")
    else()
        set(EMBEDDABLE_PLATFORM "macos-x64")
    endif()
else()
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        set(EMBEDDABLE_PLATFORM "ubuntu-arm64")
    else()
        set(EMBEDDABLE_PLATFORM "ubuntu-x64")
    endif()
endif()

set(EMBEDDABLE_DIR_NAME "lemonade-embeddable-${PROJECT_VERSION}-${EMBEDDABLE_PLATFORM}")
set(EMBEDDABLE_STAGING_DIR "${CMAKE_BINARY_DIR}/${EMBEDDABLE_DIR_NAME}")

if(WIN32)
    set(EMBEDDABLE_ARCHIVE_NAME "${EMBEDDABLE_DIR_NAME}.zip")
    set(EMBEDDABLE_TAR_CMD ${CMAKE_COMMAND} -E tar cf
        "${CMAKE_BINARY_DIR}/${EMBEDDABLE_ARCHIVE_NAME}" --format=zip
        "${EMBEDDABLE_DIR_NAME}")
else()
    set(EMBEDDABLE_ARCHIVE_NAME "${EMBEDDABLE_DIR_NAME}.tar.gz")
    set(EMBEDDABLE_TAR_CMD ${CMAKE_COMMAND} -E tar czf
        "${CMAKE_BINARY_DIR}/${EMBEDDABLE_ARCHIVE_NAME}"
        "${EMBEDDABLE_DIR_NAME}")
endif()

set(EMBEDDABLE_HIP_PROBE_COPY)
set(EMBEDDABLE_EXTRA_DEPENDS)
if(TARGET lemonade-hip-probe)
    set(EMBEDDABLE_HIP_PROBE_COPY
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:lemonade-hip-probe>" "${EMBEDDABLE_STAGING_DIR}/")
    set(EMBEDDABLE_EXTRA_DEPENDS lemonade-hip-probe)
endif()

add_custom_target(embeddable
    # Clean and create staging directory
    COMMAND ${CMAKE_COMMAND} -E remove_directory "${EMBEDDABLE_STAGING_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EMBEDDABLE_STAGING_DIR}/resources"

    # Copy binaries
    COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:lemond>" "${EMBEDDABLE_STAGING_DIR}/"
    COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:lemonade>" "${EMBEDDABLE_STAGING_DIR}/"
    ${EMBEDDABLE_HIP_PROBE_COPY}

    # Copy LICENSE
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" "${EMBEDDABLE_STAGING_DIR}/"

    # Copy resource files
    COMMAND ${CMAKE_COMMAND} -E copy
        "$<TARGET_FILE_DIR:lemond>/resources/server_models.json"
        "${EMBEDDABLE_STAGING_DIR}/resources/"
    COMMAND ${CMAKE_COMMAND} -E copy
        "$<TARGET_FILE_DIR:lemond>/resources/backend_versions.json"
        "${EMBEDDABLE_STAGING_DIR}/resources/"
    COMMAND ${CMAKE_COMMAND} -E copy
        "$<TARGET_FILE_DIR:lemond>/resources/vllm_model_config.json"
        "${EMBEDDABLE_STAGING_DIR}/resources/"
    COMMAND ${CMAKE_COMMAND} -E copy
        "$<TARGET_FILE_DIR:lemond>/resources/defaults.json"
        "${EMBEDDABLE_STAGING_DIR}/resources/"
    COMMAND ${CMAKE_COMMAND} -E copy
        "$<TARGET_FILE_DIR:lemond>/resources/bench_scenarios.json"
        "${EMBEDDABLE_STAGING_DIR}/resources/"
    COMMAND ${CMAKE_COMMAND} -E copy
        "$<TARGET_FILE_DIR:lemond>/resources/toolDefinitions.json"
        "$<TARGET_FILE_DIR:lemond>/resources/strata_prepare.py"
        "${EMBEDDABLE_STAGING_DIR}/resources/"

    # Create archive
    COMMAND ${CMAKE_COMMAND} -E chdir "${CMAKE_BINARY_DIR}" ${EMBEDDABLE_TAR_CMD}

    DEPENDS lemond lemonade ${EMBEDDABLE_EXTRA_DEPENDS}
    COMMENT "Assembling embeddable archive: ${EMBEDDABLE_ARCHIVE_NAME}"
    VERBATIM
)

message(STATUS "Embeddable archive target available: cmake --build . --target embeddable")
message(STATUS "  Archive: ${EMBEDDABLE_ARCHIVE_NAME}")

# ============================================================
# C++ Unit Tests
# ============================================================

set(_ARCHIVE_PLATFORM_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_archive_platform.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ARCHIVE_PLATFORM_TEST_SRC}")
    add_executable(test_archive_platform
        test/cpp/test_archive_platform.cpp
    )
    target_include_directories(test_archive_platform PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
    )
    add_cpp_ci_test(ArchivePlatformTest CI ON COMMAND test_archive_platform)
endif()

# How a Windows GPU-counter sample maps to npu_percent: idle vs unavailable.
set(_NPU_UTILIZATION_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_npu_utilization.cpp")
if(BUILD_TESTING AND EXISTS "${_NPU_UTILIZATION_TEST_SRC}")
    add_executable(test_npu_utilization
        test/cpp/test_npu_utilization.cpp
    )
    target_include_directories(test_npu_utilization PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
    )
    add_cpp_ci_test(NpuUtilizationTest CI ON COMMAND test_npu_utilization)
endif()

# cmd.exe command-line construction used by the Windows run_command().
set(_CMD_COMMAND_LINE_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_cmd_command_line.cpp")
if(BUILD_TESTING AND EXISTS "${_CMD_COMMAND_LINE_TEST_SRC}")
    add_executable(test_cmd_command_line
        test/cpp/test_cmd_command_line.cpp
    )
    target_include_directories(test_cmd_command_line PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
    )
    add_cpp_ci_test(CmdCommandLineTest CI ON COMMAND test_cmd_command_line)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_windows_args.cpp")
    add_executable(test_windows_args
        test/cpp/test_windows_args.cpp
        src/cpp/server/utils/windows_args.cpp
    )
    target_include_directories(test_windows_args PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
    )
    add_cpp_ci_test(WindowsArgsTest CI ON COMMAND test_windows_args)

    if(WIN32 AND
       EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/windows_argv_echo_child.cpp" AND
       EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_windows_process.cpp")
        add_executable(windows_argv_echo_child test/cpp/windows_argv_echo_child.cpp)
        target_link_libraries(windows_argv_echo_child PRIVATE nlohmann_json::nlohmann_json)
        add_executable(test_windows_process
            test/cpp/test_windows_process.cpp
            src/cpp/server/utils/platform/process_windows.cpp
            src/cpp/server/utils/windows_args.cpp
        )
        target_include_directories(test_windows_process PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
            ${CMAKE_CURRENT_BINARY_DIR}/include
        )
        target_link_libraries(test_windows_process PRIVATE nlohmann_json::nlohmann_json ws2_32)
        add_dependencies(test_windows_process windows_argv_echo_child)
        add_cpp_ci_test(WindowsProcessTest CI ON
            COMMAND test_windows_process $<TARGET_FILE:windows_argv_echo_child>)
        set_tests_properties(WindowsProcessTest PROPERTIES TIMEOUT 120)
    endif()
endif()

# ProcessManager zombie detection and non-mutating reap contract.
if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_PROCESS_MANAGER_TEST_SRC
        "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_process_manager.cpp"
    )
    if(EXISTS "${_PROCESS_MANAGER_TEST_SRC}")
        add_executable(test_process_manager
            test/cpp/test_process_manager.cpp
            src/cpp/server/utils/process_manager.cpp
            src/cpp/server/utils/platform/process_linux.cpp
        )
        target_include_directories(test_process_manager PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
            ${CMAKE_CURRENT_BINARY_DIR}/include
        )
        find_package(Threads REQUIRED)
        target_link_libraries(test_process_manager PRIVATE Threads::Threads)
        add_cpp_ci_test(ProcessManagerTest CI ON COMMAND test_process_manager)
    endif()
endif()

# FastFlowLM argument validation. Keep this test independent from the server
set(_FLM_ARG_RESOLVER_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_flm_arg_resolver.cpp"
)
set(_FLM_ARG_RESOLVER_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/fastflowlm/flm_arg_resolver.cpp"
)
if(BUILD_TESTING AND EXISTS "${_FLM_ARG_RESOLVER_TEST_SRC}" AND EXISTS "${_FLM_ARG_RESOLVER_SRC}")
    add_executable(test_flm_arg_resolver
        test/cpp/test_flm_arg_resolver.cpp
        src/cpp/server/backends/fastflowlm/flm_arg_resolver.cpp
    )
    target_include_directories(test_flm_arg_resolver PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )

    add_cpp_ci_test(FlmArgResolverTest CI ON COMMAND test_flm_arg_resolver)
endif()

set(_FLM_OUTPUT_LOG_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_flm_output_log.cpp"
)
if(BUILD_TESTING AND EXISTS "${_FLM_OUTPUT_LOG_TEST_SRC}")
    add_executable(test_flm_output_log ${_FLM_OUTPUT_LOG_TEST_SRC})
    target_include_directories(test_flm_output_log PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
    )
    add_cpp_ci_test(FlmOutputLogTest CI ON COMMAND test_flm_output_log)
endif()

# Pure SystemInfo mapping/matching helpers. The production server calls the same
# header-only implementation, so this replaces the old Python replica tests.
set(_SYSTEM_INFO_HELPERS_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_system_info_helpers.cpp"
)
if(BUILD_TESTING AND EXISTS "${_SYSTEM_INFO_HELPERS_TEST_SRC}")
    add_executable(test_system_info_helpers ${_SYSTEM_INFO_HELPERS_TEST_SRC})
    target_include_directories(test_system_info_helpers PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server
    )
    add_cpp_ci_test(SystemInfoHelpersTest CI ON COMMAND test_system_info_helpers)
endif()

# Bench scenario context planning (no GPU, network or model downloads required).
set(_BENCH_CONTEXT_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_bench_context.cpp"
)
if(BUILD_TESTING AND EXISTS "${_BENCH_CONTEXT_TEST_SRC}")
    add_executable(test_bench_context ${_BENCH_CONTEXT_TEST_SRC})
    target_include_directories(test_bench_context PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
    )
    add_cpp_ci_test(BenchContextTest CI ON COMMAND test_bench_context)
endif()

set(_BENCH_STREAM_TIMING_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_bench_stream_timing.cpp")
if(BUILD_TESTING AND EXISTS "${_BENCH_STREAM_TIMING_TEST_SRC}")
    add_executable(test_bench_stream_timing ${_BENCH_STREAM_TIMING_TEST_SRC})
    target_include_directories(test_bench_stream_timing PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include)
    add_cpp_ci_test(BenchStreamTimingTest CI ON COMMAND test_bench_stream_timing)
endif()

set(_BENCH_REGRESSION_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/test_bench_regression.py")
if(BUILD_TESTING AND EXISTS "${_BENCH_REGRESSION_TEST_SRC}" AND
   EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.github/scripts/validate_backend_bench.py")
    add_cpp_ci_test(BenchRegressionTest CI ON
        COMMAND ${Python3_EXECUTABLE} "${_BENCH_REGRESSION_TEST_SRC}"
        DEPENDS lemonade
    )
endif()

set(_BENCH_TIMING_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/test_bench_timing.py")
if(BUILD_TESTING AND EXISTS "${_BENCH_TIMING_TEST_SRC}")
    add_cpp_ci_test(BenchTimingTest CI ON
        COMMAND ${Python3_EXECUTABLE} "${_BENCH_TIMING_TEST_SRC}"
            --cli-binary "$<TARGET_FILE:lemonade>"
        DEPENDS lemonade
    )
endif()

# Custom arg parsing helpers (header-only utility shared by all arg resolvers).
set(_CUSTOM_ARGS_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_custom_args.cpp"
)
if(BUILD_TESTING AND EXISTS "${_CUSTOM_ARGS_TEST_SRC}")
    add_executable(test_custom_args ${_CUSTOM_ARGS_TEST_SRC})
    target_include_directories(test_custom_args PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
    )
    add_cpp_ci_test(CustomArgsTest CI ON COMMAND test_custom_args)
endif()

if(BUILD_TESTING)
    add_cpp_ci_test(BackendArgsAuthorizationTest CI ON
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/test/server_backend_args_auth.py"
            --server-binary "$<TARGET_FILE:lemond>"
        DEPENDS lemond
    )
endif()

# Recipe custom-argument scope resolution.
set(_RECIPE_ARG_RESOLVER_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_recipe_arg_resolution.cpp"
)
if(BUILD_TESTING AND EXISTS "${_RECIPE_ARG_RESOLVER_TEST_SRC}")
    add_executable(test_recipe_arg_resolution ${_RECIPE_ARG_RESOLVER_TEST_SRC})
    target_include_directories(test_recipe_arg_resolution PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
    )
    add_cpp_ci_test(RecipeArgResolutionTest CI ON COMMAND test_recipe_arg_resolution)
endif()

set(_DIR_WATCHER_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_directory_watcher.cpp"
)
set(_DIR_WATCHER_LIB_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/directory_watcher.cpp"
)
if(BUILD_TESTING AND EXISTS "${_DIR_WATCHER_TEST_SRC}" AND EXISTS "${_DIR_WATCHER_LIB_SRC}")
    add_executable(test_directory_watcher
        test/cpp/test_directory_watcher.cpp
        src/cpp/server/directory_watcher.cpp
    )
    target_include_directories(test_directory_watcher PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    if(UNIX)
        target_link_libraries(test_directory_watcher PRIVATE pthread)
        target_link_options(test_directory_watcher PRIVATE -pthread)
    endif()
    if(APPLE)
        target_link_libraries(test_directory_watcher PRIVATE "-framework CoreServices")
    endif()

    # Enable testing and register the test with CTest
    include(CTest)
    add_cpp_ci_test(DirectoryWatcherTest CI ON COMMAND test_directory_watcher)
endif()

# GGUF capability detection (MTP / vision / tool-calling label logic).
# Header-only unit under test, so no extra source files are required.
set(_GGUF_CAPS_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_gguf_capabilities.cpp"
)
if(BUILD_TESTING AND EXISTS "${_GGUF_CAPS_TEST_SRC}")
    add_executable(test_gguf_capabilities
        test/cpp/test_gguf_capabilities.cpp
    )
    target_include_directories(test_gguf_capabilities PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )

    # Enable testing and register the test with CTest
    include(CTest)
    add_cpp_ci_test(GgufCapabilitiesTest CI OFF COMMAND test_gguf_capabilities)
endif()

# Transcription response_format interpretation (issue #1833): the requested
# format, not a parse attempt, decides how a successful body is read.
# Header-only unit under test, so no extra source files are required.
set(_TRANSCRIPTION_FORMAT_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_transcription_response_format.cpp"
)
if(BUILD_TESTING AND EXISTS "${_TRANSCRIPTION_FORMAT_TEST_SRC}")
    add_executable(test_transcription_response_format
        test/cpp/test_transcription_response_format.cpp
    )
    target_include_directories(test_transcription_response_format PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_transcription_response_format PRIVATE nlohmann_json::nlohmann_json)

    include(CTest)
    add_cpp_ci_test(TranscriptionResponseFormatTest CI ON COMMAND test_transcription_response_format)
endif()

set(_WHISPERCPP_MULTIPART_FIELDS_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_whispercpp_multipart_fields.cpp"
)
if(BUILD_TESTING AND EXISTS "${_WHISPERCPP_MULTIPART_FIELDS_TEST_SRC}")
    add_executable(test_whispercpp_multipart_fields
        test/cpp/test_whispercpp_multipart_fields.cpp
    )
    target_include_directories(test_whispercpp_multipart_fields PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/whispercpp
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_whispercpp_multipart_fields PRIVATE nlohmann_json::nlohmann_json)

    include(CTest)
    add_cpp_ci_test(WhisperCppMultipartFieldsTest CI ON COMMAND test_whispercpp_multipart_fields)
endif()

set(_GGUF_SHARD_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_gguf_shard_utils.cpp"
)
if(BUILD_TESTING AND EXISTS "${_GGUF_SHARD_TEST_SRC}")
    add_executable(test_gguf_shard_utils
        test/cpp/test_gguf_shard_utils.cpp
    )
    target_include_directories(test_gguf_shard_utils PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_gguf_shard_utils PRIVATE lemonade-server-core)
    add_dependencies(test_gguf_shard_utils copy_resources)

    include(CTest)
    add_cpp_ci_test(GgufShardUtilsTest CI ON COMMAND test_gguf_shard_utils)
endif()

# The KV-header reader and the capability hints it may (and may not) take from
# the arrays it walks past.
set(_GGUF_READER_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_gguf_reader.cpp"
)
if(BUILD_TESTING AND EXISTS "${_GGUF_READER_TEST_SRC}")
    add_executable(test_gguf_reader
        test/cpp/test_gguf_reader.cpp
    )
    target_include_directories(test_gguf_reader PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_gguf_reader PRIVATE lemonade-server-core)
    add_dependencies(test_gguf_reader copy_resources)

    include(CTest)
    add_cpp_ci_test(GgufReaderTest CI ON COMMAND test_gguf_reader)
endif()

# Per-model artifact selection and snapshot baselines used to decide whether an
# upstream commit actually touches a downloaded model.
set(_HF_UPDATE_CHECK_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_hf_update_check.cpp"
)
if(BUILD_TESTING AND EXISTS "${_HF_UPDATE_CHECK_TEST_SRC}")
    add_executable(test_hf_update_check
        test/cpp/test_hf_update_check.cpp
    )
    target_include_directories(test_hf_update_check PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_hf_update_check PRIVATE lemonade-server-core)
    add_dependencies(test_hf_update_check copy_resources)

    include(CTest)
    add_cpp_ci_test(HfUpdateCheckTest CI ON COMMAND test_hf_update_check)
endif()

# Model residency role/pool contract for router dependencies
set(_MODEL_RESIDENCY_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_model_residency.cpp"
)
if(BUILD_TESTING AND EXISTS "${_MODEL_RESIDENCY_TEST_SRC}")
    add_executable(test_model_residency
        test/cpp/test_model_residency.cpp
    )
    target_include_directories(test_model_residency PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )

    include(CTest)
    add_cpp_ci_test(ModelResidencyTest CI ON COMMAND test_model_residency)
endif()

# Pure version-resolution policy test (lemon::resolve_latest_pin). Header-only
# logic, so the test links nothing beyond the standard library — regression
# coverage for #2265 (fall back to the installed binary when the GitHub
# "latest" lookup fails).
set(_LATEST_FALLBACK_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_latest_version_fallback.cpp"
)
if(BUILD_TESTING AND EXISTS "${_LATEST_FALLBACK_TEST_SRC}")
    add_executable(test_latest_version_fallback
        test/cpp/test_latest_version_fallback.cpp
    )
    target_include_directories(test_latest_version_fallback PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )

    include(CTest)
    add_cpp_ci_test(LatestVersionFallbackTest CI ON COMMAND test_latest_version_fallback)
endif()

# Label-to-deployment-mode mapping (lemon::get_model_type_from_labels). Header-only,
# so the test links nothing beyond the standard library.
set(_MODEL_TYPE_CLASSIFIER_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_model_type_classifier.cpp"
)
if(BUILD_TESTING AND EXISTS "${_MODEL_TYPE_CLASSIFIER_TEST_SRC}")
    add_executable(test_model_type_classifier
        test/cpp/test_model_type_classifier.cpp
    )
    target_include_directories(test_model_type_classifier PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )

    include(CTest)
    add_cpp_ci_test(ModelTypeClassifierTest CI ON COMMAND test_model_type_classifier)
endif()

set(_DOCS_ENDPOINT_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_docs_endpoint.cpp"
)
if(BUILD_TESTING AND EXISTS "${_DOCS_ENDPOINT_TEST_SRC}")
    add_executable(test_docs_endpoint
        test/cpp/test_docs_endpoint.cpp
        src/cpp/server/api_docs.cpp
    )
    target_include_directories(test_docs_endpoint PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    find_package(Threads REQUIRED)
    target_link_libraries(test_docs_endpoint PRIVATE Threads::Threads)

    include(CTest)
    add_cpp_ci_test(DocsEndpointTest CI ON COMMAND test_docs_endpoint)
endif()

# Descriptor contract: every mode a backend advertises in `supported_modes` is
# backed by a capability interface its server class implements. Compiles the
# server class definitions (for the compile-time capability mask) but calls
# nothing on them, so it links only the descriptor registry.
set(_BACKEND_MODE_CONTRACT_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_mode_contract.cpp"
)
if(BUILD_TESTING AND EXISTS "${_BACKEND_MODE_CONTRACT_TEST_SRC}")
    add_executable(test_backend_mode_contract
        test/cpp/test_backend_mode_contract.cpp
        ${LEMON_BACKEND_DESCRIPTOR_SOURCES}
    )
    target_include_directories(test_backend_mode_contract PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_compile_definitions(test_backend_mode_contract PRIVATE
        SERVER_MODELS_JSON_PATH="${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/resources/server_models.json"
    )
    target_link_libraries(test_backend_mode_contract PRIVATE
        nlohmann_json::nlohmann_json
        lemonade-httplib
        lemonade-backend-definition-v2
    )

    include(CTest)
    add_cpp_ci_test(BackendModeContractTest CI ON COMMAND test_backend_mode_contract)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_operation_contract.cpp")
    add_executable(test_backend_operation_contract test/cpp/test_backend_operation_contract.cpp)
    target_link_libraries(test_backend_operation_contract PRIVATE lemonade-server-core)
    add_cpp_ci_test(BackendOperationContractTest CI ON COMMAND test_backend_operation_contract)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_strata_contract.cpp")
    add_executable(test_strata_contract test/cpp/test_strata_contract.cpp)
    target_include_directories(test_strata_contract PRIVATE src/cpp/server/backends/configured)
    target_link_libraries(test_strata_contract PRIVATE lemonade-server-core)
    add_cpp_ci_test(StrataContractTest CI ON COMMAND test_strata_contract)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_operation_dispatch.cpp")
    add_executable(test_backend_operation_dispatch test/cpp/test_backend_operation_dispatch.cpp)
    target_link_libraries(test_backend_operation_dispatch PRIVATE lemonade-server-core)
    add_cpp_ci_test(BackendOperationDispatchTest CI ON COMMAND test_backend_operation_dispatch)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_load_helpers.cpp")
    add_executable(test_backend_load_helpers test/cpp/test_backend_load_helpers.cpp)
    target_link_libraries(test_backend_load_helpers PRIVATE lemonade-server-core)
    add_cpp_ci_test(BackendLoadHelpersTest CI ON COMMAND test_backend_load_helpers)
endif()

if(BUILD_TESTING AND (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_artifact_helpers.cpp"
    OR EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_hook_abi.cpp"))
    add_library(lemonade-typed-hook-test STATIC ${LEMON_TYPED_HOOK_SOURCES})
    target_compile_definitions(lemonade-typed-hook-test PRIVATE LEMONADE_TYPED_HOOK_TEST)
    target_link_libraries(lemonade-typed-hook-test PRIVATE lemonade-server-core)
endif()
if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_artifact_helpers.cpp")
    add_executable(test_backend_artifact_helpers test/cpp/test_backend_artifact_helpers.cpp)
    target_compile_definitions(test_backend_artifact_helpers PRIVATE LEMONADE_TYPED_HOOK_TEST)
    target_include_directories(test_backend_artifact_helpers PRIVATE src/cpp/server/backends/configured)
    target_link_libraries(test_backend_artifact_helpers PRIVATE lemonade-typed-hook-test lemonade-server-core)
    if(UNIX AND CMAKE_NM AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/backend_typed_hook_audit.py")
        add_custom_command(TARGET test_backend_artifact_helpers POST_BUILD
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/backend_typed_hook_audit.py
                --nm ${CMAKE_NM} --object $<TARGET_OBJECTS:lemonade-backend-artifacts>
                --production $<TARGET_FILE:lemonade-backend-typed-hooks>
            VERBATIM)
    endif()
    add_cpp_ci_test(BackendArtifactHelpersTest CI ON COMMAND test_backend_artifact_helpers)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_hrx_oracle.cpp")
    add_executable(test_hrx_oracle test/cpp/test_hrx_oracle.cpp)
    target_compile_definitions(test_hrx_oracle PRIVATE LEMONADE_TYPED_HOOK_TEST
        LEMON_ORACLE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/llamacpp-oracle")
    target_include_directories(test_hrx_oracle PRIVATE src/cpp/server/backends/configured)
    target_link_libraries(test_hrx_oracle PRIVATE lemonade-typed-hook-test lemonade-server-core)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_definitions(test_hrx_oracle PRIVATE LEMON_HRX_WRAP_V2)
        target_link_options(test_hrx_oracle PRIVATE
            "-Wl,--wrap=_ZN5lemon8backends7runtime5FrameC1ERKNS0_20ExecutableDefinitionE"
            "-Wl,--wrap=_ZN5lemon8backends7runtime16ArtifactServicesC1ERNS1_15InvocationGuardERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEb")
    endif()
    add_cpp_ci_test(HrxOracleTest CI ON COMMAND test_hrx_oracle)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_loom_contract.cpp")
    add_executable(test_loom_contract test/cpp/test_loom_contract.cpp)
    target_link_libraries(test_loom_contract PRIVATE lemonade-server-core)
    target_compile_definitions(test_loom_contract PRIVATE
        LOOM_TEST_CATALOG_PATH="${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/resources/server_models.json")
    add_dependencies(test_loom_contract copy_resources)
    get_property(_loom_test_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    if(_loom_test_is_multi_config)
        set(_loom_test_resource_dir "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/resources")
        set(_loom_test_resource_stamp
            "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/test_loom_contract_resources.stamp")
        add_custom_command(
            OUTPUT "${_loom_test_resource_stamp}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>"
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_BINARY_DIR}/resources"
                "${_loom_test_resource_dir}"
            COMMAND ${CMAKE_COMMAND} -E touch "${_loom_test_resource_stamp}"
            DEPENDS copy_resources ${RESOURCE_FILES} ${TOOL_DEFINITIONS_SRC} ${API_DOC_FILES}
            COMMENT "Copying resources to test_loom_contract output directory"
        )
        add_custom_target(test_loom_contract_resources
            DEPENDS "${_loom_test_resource_stamp}"
        )
        add_dependencies(test_loom_contract test_loom_contract_resources)
    endif()
    add_cpp_ci_test(LoomContractTest CI ON COMMAND test_loom_contract)
endif()

# Job engine pure core: the `when`/`branch` expression evaluator + reference
# resolution, and step-graph validation (forward-only ⇒ no loops). Header-only,
# so these link only nlohmann/json.
set(_JOB_EXPR_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_job_expr.cpp")
if(BUILD_TESTING AND EXISTS "${_JOB_EXPR_TEST_SRC}")
    add_executable(test_job_expr test/cpp/test_job_expr.cpp)
    target_include_directories(test_job_expr PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_job_expr PRIVATE nlohmann_json::nlohmann_json)
    include(CTest)
    add_cpp_ci_test(JobExprTest CI ON COMMAND test_job_expr)
endif()

# Where video clips are kept, and the file names allowed to reach the disk.
set(_VIDEO_STORE_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_video_store.cpp")
if(BUILD_TESTING AND EXISTS "${_VIDEO_STORE_TEST_SRC}")
    add_executable(test_video_store test/cpp/test_video_store.cpp)
    target_link_libraries(test_video_store PRIVATE lemonade-server-core)
    add_cpp_ci_test(VideoStoreTest CI ON COMMAND test_video_store)
endif()

# A load that stops waiting for a shared backend install leaves the install running.
set(_DOWNLOAD_WAIT_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_download_wait.cpp")
if(BUILD_TESTING AND EXISTS "${_DOWNLOAD_WAIT_TEST_SRC}")
    add_executable(test_download_wait test/cpp/test_download_wait.cpp)
    target_link_libraries(test_download_wait PRIVATE lemonade-server-core)
    add_cpp_ci_test(DownloadWaitTest CI ON COMMAND test_download_wait)
endif()

set(_JOB_GRAPH_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_job_graph.cpp")
if(BUILD_TESTING AND EXISTS "${_JOB_GRAPH_TEST_SRC}")
    add_executable(test_job_graph test/cpp/test_job_graph.cpp)
    target_include_directories(test_job_graph PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_job_graph PRIVATE nlohmann_json::nlohmann_json)
    include(CTest)
    add_cpp_ci_test(JobGraphTest CI ON COMMAND test_job_graph)
endif()

set(_JOB_MEDIA_LIMITS_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_job_media_limits.cpp")
if(BUILD_TESTING AND EXISTS "${_JOB_MEDIA_LIMITS_TEST_SRC}")
    add_executable(test_job_media_limits test/cpp/test_job_media_limits.cpp)
    target_include_directories(test_job_media_limits PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_job_media_limits PRIVATE nlohmann_json::nlohmann_json)
    include(CTest)
    add_cpp_ci_test(JobMediaLimitsTest CI ON COMMAND test_job_media_limits)
endif()

set(_JOB_MEDIA_IO_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_job_media_io.cpp")
if(BUILD_TESTING AND EXISTS "${_JOB_MEDIA_IO_TEST_SRC}")
    add_executable(test_job_media_io test/cpp/test_job_media_io.cpp)
    target_include_directories(test_job_media_io PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_job_media_io PRIVATE nlohmann_json::nlohmann_json)
    include(CTest)
    add_cpp_ci_test(JobMediaIoTest CI ON COMMAND test_job_media_io)
endif()

# Backend install atomicity (staging + verified atomic swap).
# Header-only unit under test, so no extra source files are required.
set(_INSTALL_ATOMICITY_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_install_atomicity.cpp"
)
if(BUILD_TESTING AND EXISTS "${_INSTALL_ATOMICITY_TEST_SRC}")
    add_executable(test_install_atomicity
        test/cpp/test_install_atomicity.cpp
    )
    target_include_directories(test_install_atomicity PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )

    # Enable testing and register the test with CTest
    include(CTest)
    add_cpp_ci_test(InstallAtomicityTest CI OFF COMMAND test_install_atomicity)
endif()

set(_LONG_PATH_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_long_path.cpp"
)
if(BUILD_TESTING AND EXISTS "${_LONG_PATH_TEST_SRC}")
    add_executable(test_long_path
        test/cpp/test_long_path.cpp
    )
    target_include_directories(test_long_path PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )

    include(CTest)
    add_cpp_ci_test(LongPathTest CI ON COMMAND test_long_path)
endif()

# Routing engine contract surface (issue #2407). Header-only foundation: the
# shared types/interfaces in routing_policy.h plus the fake ClassifierServices.
# The test loads the L0a-L3 fixtures from the source tree via ROUTING_FIXTURE_DIR.
set(_ROUTING_CONTRACT_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_routing_policy_contract.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ROUTING_CONTRACT_TEST_SRC}")
    add_executable(test_routing_policy_contract
        test/cpp/test_routing_policy_contract.cpp
        src/cpp/server/routing_policy.cpp
    )
    target_include_directories(test_routing_policy_contract PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_SOURCE_DIR}/test/cpp
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_routing_policy_contract PRIVATE nlohmann_json::nlohmann_json)
    target_compile_definitions(test_routing_policy_contract PRIVATE
        ROUTING_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/fixtures/routing"
    )

    include(CTest)
    add_cpp_ci_test(RoutingPolicyContractTest CI ON COMMAND test_routing_policy_contract)
endif()

# Routing match evaluator (issue #2378): composite Condition nodes,
# classifier-band leaf evaluation, MatchExpr compilation, trace and memoization.
set(_ROUTING_EVALUATOR_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_routing_policy_evaluator.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ROUTING_EVALUATOR_TEST_SRC}")
    add_executable(test_routing_policy_evaluator
        test/cpp/test_routing_policy_evaluator.cpp
        src/cpp/server/routing_policy.cpp
    )
    target_include_directories(test_routing_policy_evaluator PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_routing_policy_evaluator PRIVATE nlohmann_json::nlohmann_json)

    include(CTest)
    add_cpp_ci_test(RoutingPolicyEvaluatorTest CI ON COMMAND test_routing_policy_evaluator)
endif()

# Routing classifier/condition registry (issue #2379): classifier JSON
# instantiation, classifier leaf resolution, deterministic leaf dispatch seams.
set(_ROUTING_REGISTRY_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_routing_policy_registry.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ROUTING_REGISTRY_TEST_SRC}")
    add_executable(test_routing_policy_registry
        test/cpp/test_routing_policy_registry.cpp
        src/cpp/server/routing_policy.cpp
    )
    target_include_directories(test_routing_policy_registry PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_SOURCE_DIR}/test/cpp
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_routing_policy_registry PRIVATE nlohmann_json::nlohmann_json)

    include(CTest)
    add_cpp_ci_test(RoutingPolicyRegistryTest CI ON COMMAND test_routing_policy_registry)
endif()

# Routing semantic_similarity classifier (issue #2381): max-cosine scoring over
# reference phrases, reference-phrase embedding caching, inclusive band
# boundaries, and on_error handling, all against a fake embedder.
set(_ROUTING_SEMANTIC_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_routing_policy_semantic.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ROUTING_SEMANTIC_TEST_SRC}")
    add_executable(test_routing_policy_semantic
        test/cpp/test_routing_policy_semantic.cpp
        src/cpp/server/routing_policy.cpp
    )
    target_include_directories(test_routing_policy_semantic PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_SOURCE_DIR}/test/cpp
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_routing_policy_semantic PRIVATE nlohmann_json::nlohmann_json)

    include(CTest)
    add_cpp_ci_test(RoutingPolicySemanticTest CI ON COMMAND test_routing_policy_semantic)
endif()

# LLM router classifier + routing.router desugaring (issue #2405): the L0a
# on-ramp. Unit + parser + end-to-end tests against FakeClassifierServices.
set(_ROUTING_LLM_ROUTER_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_routing_policy_llm_router.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ROUTING_LLM_ROUTER_TEST_SRC}")
    add_executable(test_routing_policy_llm_router
        test/cpp/test_routing_policy_llm_router.cpp
        src/cpp/server/routing_policy.cpp
        src/cpp/server/routing_policy_parser.cpp
    )
    target_include_directories(test_routing_policy_llm_router PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_SOURCE_DIR}/test/cpp
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_routing_policy_llm_router PRIVATE nlohmann_json::nlohmann_json)

    include(CTest)
    add_cpp_ci_test(RoutingPolicyLlmRouterTest CI ON COMMAND test_routing_policy_llm_router)
endif()

# Cost classifier + routing.router "cost_select" desugaring (Phase B): the
# L0b on-ramp. Unit + parser + end-to-end tests against a fake CostServices.
set(_ROUTING_COST_ROUTER_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_routing_policy_cost_router.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ROUTING_COST_ROUTER_TEST_SRC}")
    add_executable(test_routing_policy_cost_router
        test/cpp/test_routing_policy_cost_router.cpp
        src/cpp/server/routing_policy.cpp
        src/cpp/server/routing_policy_parser.cpp
    )
    target_include_directories(test_routing_policy_cost_router PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_SOURCE_DIR}/test/cpp
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_routing_policy_cost_router PRIVATE nlohmann_json::nlohmann_json)

    include(CTest)
    add_cpp_ci_test(RoutingPolicyCostRouterTest CI ON COMMAND test_routing_policy_cost_router)
endif()

# Routing deterministic leaf conditions (issue #2380): keywords/regex/min_chars/
# max_chars/has_*/metadata conditions and their leaf-factory map.
set(_ROUTING_DETERMINISTIC_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_routing_policy_deterministic.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ROUTING_DETERMINISTIC_TEST_SRC}")
    add_executable(test_routing_policy_deterministic
        test/cpp/test_routing_policy_deterministic.cpp
        src/cpp/server/routing_policy.cpp
    )
    target_include_directories(test_routing_policy_deterministic PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_SOURCE_DIR}/test/cpp
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_routing_policy_deterministic PRIVATE nlohmann_json::nlohmann_json)

    include(CTest)
    add_cpp_ci_test(RoutingPolicyDeterministicTest CI ON COMMAND test_routing_policy_deterministic)
endif()

# Routing engine assembly (issue #2382): RoutingPolicyEngine constructor rule
# compilation, first-match-wins route(), default fail-open, trace opt-in,
# on_error error paths, and concurrent route() consistency against a fake.
set(_ROUTING_ENGINE_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_routing_policy_engine.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ROUTING_ENGINE_TEST_SRC}")
    add_executable(test_routing_policy_engine
        test/cpp/test_routing_policy_engine.cpp
        src/cpp/server/routing_policy.cpp
    )
    target_include_directories(test_routing_policy_engine PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_SOURCE_DIR}/test/cpp
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_routing_policy_engine PRIVATE nlohmann_json::nlohmann_json)
    find_package(Threads REQUIRED)
    target_link_libraries(test_routing_policy_engine PRIVATE Threads::Threads)

    include(CTest)
    add_cpp_ci_test(RoutingPolicyEngineTest CI ON COMMAND test_routing_policy_engine)
endif()

# Routing policy parser (issue #2383): collection.router JSON -> RoutePolicy,
# schema/parser key parity, component resolution, and validation errors.
set(_ROUTING_PARSER_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_routing_policy_parser.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ROUTING_PARSER_TEST_SRC}")
    add_executable(test_routing_policy_parser
        test/cpp/test_routing_policy_parser.cpp
        src/cpp/server/routing_policy.cpp
        src/cpp/server/routing_policy_parser.cpp
    )
    target_include_directories(test_routing_policy_parser PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_SOURCE_DIR}/test/cpp
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_routing_policy_parser PRIVATE nlohmann_json::nlohmann_json)
    target_compile_definitions(test_routing_policy_parser PRIVATE
        ROUTING_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/fixtures/routing"
        ROUTING_SCHEMA_FILE="${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/resources/schemas/route_policy.schema.json"
    )

    include(CTest)
    add_cpp_ci_test(RoutingPolicyParserTest CI ON COMMAND test_routing_policy_parser)
endif()


# Routing policy store (issue #2383): directory-backed policy loading and
# DirectoryWatcher-triggered shared_ptr snapshot swaps.
set(_ROUTING_STORE_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_routing_policy_store.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ROUTING_STORE_TEST_SRC}")
    add_executable(test_routing_policy_store
        test/cpp/test_routing_policy_store.cpp
        src/cpp/server/routing_policy.cpp
        src/cpp/server/routing_policy_parser.cpp
        src/cpp/server/routing_policy_store.cpp
        src/cpp/server/directory_watcher.cpp
    )
    target_include_directories(test_routing_policy_store PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_SOURCE_DIR}/test/cpp
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_routing_policy_store PRIVATE nlohmann_json::nlohmann_json)
    find_package(Threads REQUIRED)
    target_link_libraries(test_routing_policy_store PRIVATE Threads::Threads)
    if(APPLE)
        target_link_libraries(test_routing_policy_store PRIVATE "-framework CoreServices")
    endif()
    target_compile_definitions(test_routing_policy_store PRIVATE
        ROUTING_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/fixtures/routing"
    )

    include(CTest)
    add_cpp_ci_test(RoutingPolicyStoreTest CI ON COMMAND test_routing_policy_store)
endif()

set(_ROUTE_DECISION_RESPONSE_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_route_decision_response.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ROUTE_DECISION_RESPONSE_TEST_SRC}")
    add_executable(test_route_decision_response
        test/cpp/test_route_decision_response.cpp
        src/cpp/server/route_decision_response.cpp
    )
    target_include_directories(test_route_decision_response PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_route_decision_response PRIVATE nlohmann_json::nlohmann_json)
    if(USE_SYSTEM_HTTPLIB)
        target_link_libraries(test_route_decision_response PRIVATE lemonade-httplib)
    else()
        target_link_libraries(test_route_decision_response PRIVATE httplib::httplib)
    endif()

    include(CTest)
    add_cpp_ci_test(RouteDecisionResponseTest CI OFF COMMAND test_route_decision_response)
endif()

# Router back-compat conformance corpus (issue #2425): replays the golden
# policy -> Decision cases under test/conformance/routing/ through the real
# engine and asserts each emitted Decision equals its recorded expectation.
set(_ROUTING_CONFORMANCE_CORPUS_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_routing_conformance_corpus.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ROUTING_CONFORMANCE_CORPUS_TEST_SRC}")
    add_executable(test_routing_conformance_corpus
        test/cpp/test_routing_conformance_corpus.cpp
        src/cpp/server/route_decision_response.cpp
        src/cpp/server/routing_classifier_services.cpp
        src/cpp/server/thinking_controls.cpp
        src/cpp/server/routing_policy.cpp
        src/cpp/server/routing_policy_parser.cpp
    )
    target_include_directories(test_routing_conformance_corpus PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_SOURCE_DIR}/test/cpp
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_routing_conformance_corpus PRIVATE nlohmann_json::nlohmann_json)
    if(USE_SYSTEM_HTTPLIB)
        target_link_libraries(test_routing_conformance_corpus PRIVATE lemonade-httplib)
    else()
        target_link_libraries(test_routing_conformance_corpus PRIVATE httplib::httplib)
    endif()
    target_compile_definitions(test_routing_conformance_corpus PRIVATE
        CONFORMANCE_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/conformance/routing"
    )

    include(CTest)
    add_cpp_ci_test(RoutingConformanceCorpusTest CI ON COMMAND test_routing_conformance_corpus)
endif()

# Self-test for the conformance corpus runner's pure checks (issue #2425): locks the
# in-memory row guards (unknown key / missing, duplicate or malformed name / unknown
# service) and the Decision comparison, so a regression that neutered one fails CI
# instead of silently eroding coverage.
set(_ROUTING_CONFORMANCE_HARNESS_CHECKS_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_conformance_harness_checks.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ROUTING_CONFORMANCE_HARNESS_CHECKS_TEST_SRC}")
    add_executable(test_conformance_harness_checks test/cpp/test_conformance_harness_checks.cpp)
    target_include_directories(test_conformance_harness_checks PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/test/cpp
    )
    target_link_libraries(test_conformance_harness_checks PRIVATE nlohmann_json::nlohmann_json)

    include(CTest)
    add_cpp_ci_test(ConformanceHarnessChecksTest CI ON COMMAND test_conformance_harness_checks)
endif()

# ModelManager collection validation for collection.router registration:
# /pull-style validation rejects malformed routing and preserves the routing
# block in ModelInfo::extras after user-model registration.
set(_MODEL_MANAGER_COLLECTION_VALIDATION_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_model_manager_collection_validation.cpp"
)
if(BUILD_TESTING AND EXISTS "${_MODEL_MANAGER_COLLECTION_VALIDATION_TEST_SRC}")
    add_executable(test_model_manager_collection_validation
        test/cpp/test_model_manager_collection_validation.cpp
    )
    target_link_libraries(test_model_manager_collection_validation PRIVATE lemonade-server-core)
    add_dependencies(test_model_manager_collection_validation copy_resources)

    include(CTest)
    add_cpp_ci_test(ModelManagerCollectionValidationTest CI ON COMMAND test_model_manager_collection_validation)
endif()

# Cost/latency hints must survive user-model registration and `lemonade import`:
# they travel in ModelInfo::extras, so a key missing from either allowlist is
# dropped silently and the router prices the model as free.
set(_MODEL_MANAGER_COST_PROPS_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_model_manager_cost_props.cpp"
)
if(BUILD_TESTING AND EXISTS "${_MODEL_MANAGER_COST_PROPS_TEST_SRC}")
    add_executable(test_model_manager_cost_props
        test/cpp/test_model_manager_cost_props.cpp
        src/cpp/cli/lemonade_client.cpp
        src/cpp/cli/recipe_import.cpp
    )
    target_link_libraries(test_model_manager_cost_props PRIVATE lemonade-server-core)
    add_dependencies(test_model_manager_cost_props copy_resources)

    include(CTest)
    add_cpp_ci_test(ModelManagerCostPropsTest CI ON COMMAND test_model_manager_cost_props)
endif()

set(_EXTRA_MODEL_DISCOVERY_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_extra_model_discovery.cpp"
)
if(BUILD_TESTING AND EXISTS "${_EXTRA_MODEL_DISCOVERY_TEST_SRC}")
    add_executable(test_extra_model_discovery
        test/cpp/test_extra_model_discovery.cpp
    )
    target_link_libraries(test_extra_model_discovery PRIVATE lemonade-server-core)
    add_dependencies(test_extra_model_discovery copy_resources)

    include(CTest)
    add_cpp_ci_test(ExtraModelDiscoveryTest CI ON COMMAND test_extra_model_discovery)
endif()

set(_MODEL_CATALOG_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_model_catalog.cpp"
)
if(BUILD_TESTING AND EXISTS "${_MODEL_CATALOG_TEST_SRC}")
    add_executable(test_model_catalog
        test/cpp/test_model_catalog.cpp
    )
    target_link_libraries(test_model_catalog PRIVATE lemonade-server-core)

    include(CTest)
    add_cpp_ci_test(ModelCatalogTest CI ON COMMAND test_model_catalog)
endif()

set(_JSON_CATALOG_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_json_catalog.cpp"
)
if(BUILD_TESTING AND EXISTS "${_JSON_CATALOG_TEST_SRC}")
    add_executable(test_json_catalog
        test/cpp/test_json_catalog.cpp
    )
    target_link_libraries(test_json_catalog PRIVATE lemonade-server-core)

    include(CTest)
    add_cpp_ci_test(JsonCatalogTest CI ON COMMAND test_json_catalog)
endif()

set(_REGISTRY_DOCUMENTS_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_registry_documents.cpp"
)
if(BUILD_TESTING AND EXISTS "${_REGISTRY_DOCUMENTS_TEST_SRC}")
    add_executable(test_registry_documents
        test/cpp/test_registry_documents.cpp
    )
    target_link_libraries(test_registry_documents PRIVATE lemonade-server-core)
    find_package(Threads REQUIRED)
    target_link_libraries(test_registry_documents PRIVATE Threads::Threads)

    include(CTest)
    add_cpp_ci_test(RegistryDocumentsTest CI ON COMMAND test_registry_documents)
endif()

# The update_available flag: what a scan publishes to the row a client reads.
set(_MODEL_UPDATES_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_model_updates.cpp"
)
if(BUILD_TESTING AND EXISTS "${_MODEL_UPDATES_TEST_SRC}")
    add_executable(test_model_updates
        test/cpp/test_model_updates.cpp
    )
    target_link_libraries(test_model_updates PRIVATE lemonade-server-core)
    include(CTest)
    add_cpp_ci_test(ModelUpdatesTest CI ON COMMAND test_model_updates)
endif()


set(_DOWNLOAD_PLAN_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_download_plan.cpp"
)
if(BUILD_TESTING AND EXISTS "${_DOWNLOAD_PLAN_TEST_SRC}")
    add_executable(test_download_plan
        test/cpp/test_download_plan.cpp
    )
    target_link_libraries(test_download_plan PRIVATE lemonade-server-core)

    include(CTest)
    add_cpp_ci_test(DownloadPlanTest CI ON COMMAND test_download_plan)
endif()

set(_FILE_TRANSFER_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_file_transfer.cpp"
)
if(BUILD_TESTING AND EXISTS "${_FILE_TRANSFER_TEST_SRC}")
    add_executable(test_file_transfer
        test/cpp/test_file_transfer.cpp
    )
    target_link_libraries(test_file_transfer PRIVATE lemonade-server-core)

    include(CTest)
    add_cpp_ci_test(FileTransferTest CI ON COMMAND test_file_transfer)
endif()

set(_PULL_REGISTRY_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_pull_registry.cpp"
)
if(BUILD_TESTING AND EXISTS "${_PULL_REGISTRY_TEST_SRC}")
    add_executable(test_pull_registry
        test/cpp/test_pull_registry.cpp
    )
    target_link_libraries(test_pull_registry PRIVATE lemonade-server-core)

    include(CTest)
    add_cpp_ci_test(PullRegistryTest CI ON COMMAND test_pull_registry)
endif()

set(_EXTRA_DIR_UPDATES_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_extra_dir_updates.cpp"
)
if(BUILD_TESTING AND EXISTS "${_EXTRA_DIR_UPDATES_TEST_SRC}")
    add_executable(test_extra_dir_updates
        test/cpp/test_extra_dir_updates.cpp
    )
    target_link_libraries(test_extra_dir_updates PRIVATE lemonade-server-core)

    include(CTest)
    add_cpp_ci_test(ExtraDirUpdatesTest CI ON COMMAND test_extra_dir_updates)
endif()

set(_REGISTRY_PROVENANCE_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_registry_provenance.cpp"
)
if(BUILD_TESTING AND EXISTS "${_REGISTRY_PROVENANCE_TEST_SRC}")
    add_executable(test_registry_provenance
        test/cpp/test_registry_provenance.cpp
    )
    target_link_libraries(test_registry_provenance PRIVATE lemonade-server-core)

    include(CTest)
    add_cpp_ci_test(RegistryProvenanceTest CI ON COMMAND test_registry_provenance)
endif()

# Which memory a reported device can offer a model, and what the availability
set(_MACHINE_FIT_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_machine_fit.cpp"
)
if(BUILD_TESTING AND EXISTS "${_MACHINE_FIT_TEST_SRC}")
    add_executable(test_machine_fit
        test/cpp/test_machine_fit.cpp
    )
    target_link_libraries(test_machine_fit PRIVATE lemonade-server-core)
    add_dependencies(test_machine_fit copy_resources)

    include(CTest)
    add_cpp_ci_test(MachineFitTest CI ON COMMAND test_machine_fit)
endif()

set(_STORE_PUBLISH_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_store_publish.cpp"
)
if(BUILD_TESTING AND EXISTS "${_STORE_PUBLISH_TEST_SRC}")
    add_executable(test_store_publish
        test/cpp/test_store_publish.cpp
    )
    target_link_libraries(test_store_publish PRIVATE lemonade-server-core)
    add_dependencies(test_store_publish copy_resources)

    include(CTest)
    add_cpp_ci_test(StorePublishTest CI ON COMMAND test_store_publish)
endif()

set(_CHANGE_NOTIFIER_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_change_notifier.cpp"
)
if(BUILD_TESTING AND EXISTS "${_CHANGE_NOTIFIER_TEST_SRC}")
    add_executable(test_change_notifier
        test/cpp/test_change_notifier.cpp
    )
    target_link_libraries(test_change_notifier PRIVATE lemonade-server-core)

    include(CTest)
    add_cpp_ci_test(ChangeNotifierTest CI ON COMMAND test_change_notifier)
endif()

set(_REGISTRY_FACTS_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_registry_facts.cpp"
)
if(BUILD_TESTING AND EXISTS "${_REGISTRY_FACTS_TEST_SRC}")
    add_executable(test_registry_facts
        test/cpp/test_registry_facts.cpp
    )
    target_link_libraries(test_registry_facts PRIVATE lemonade-server-core)
    add_dependencies(test_registry_facts copy_resources)

    include(CTest)
    add_cpp_ci_test(RegistryFactsTest CI ON COMMAND test_registry_facts)
endif()

set(_ARTIFACT_SOURCES_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_artifact_sources.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ARTIFACT_SOURCES_TEST_SRC}")
    add_executable(test_artifact_sources
        test/cpp/test_artifact_sources.cpp
    )
    target_link_libraries(test_artifact_sources PRIVATE lemonade-server-core)
    include(CTest)
    add_cpp_ci_test(ArtifactSourcesTest CI ON COMMAND test_artifact_sources)
endif()

# What each backend says its models need fetched.
set(_BACKEND_CONTRACTS_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_contracts.cpp"
)
if(BUILD_TESTING AND EXISTS "${_BACKEND_CONTRACTS_TEST_SRC}")
    add_executable(test_backend_contracts
        test/cpp/test_backend_contracts.cpp
    )
    target_link_libraries(test_backend_contracts PRIVATE lemonade-server-core)
    add_dependencies(test_backend_contracts copy_resources)
    include(CTest)
    add_cpp_ci_test(BackendContractsTest CI ON COMMAND test_backend_contracts)
endif()

set(_HALOGEN_LOCAL_DIR_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_halogen_local_dir.cpp"
)
if(BUILD_TESTING AND EXISTS "${_HALOGEN_LOCAL_DIR_TEST_SRC}")
    add_executable(test_halogen_local_dir
        test/cpp/test_halogen_local_dir.cpp
    )
    target_link_libraries(test_halogen_local_dir PRIVATE lemonade-server-core)
    add_dependencies(test_halogen_local_dir copy_resources)
    include(CTest)
    add_cpp_ci_test(HalogenLocalDirTest CI ON COMMAND test_halogen_local_dir)
endif()

if(BUILD_TESTING)
    add_executable(test_llamacpp_decision test/cpp/test_llamacpp_decision.cpp)
    target_link_libraries(test_llamacpp_decision PRIVATE lemonade-server-core)
    add_cpp_ci_test(LlamaCppDecisionTest CI ON COMMAND test_llamacpp_decision)
endif()


set(_ARTIFACT_LAYOUT_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_artifact_layout.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ARTIFACT_LAYOUT_TEST_SRC}")
    add_executable(test_artifact_layout
        test/cpp/test_artifact_layout.cpp
    )
    target_link_libraries(test_artifact_layout PRIVATE lemonade-server-core)

    include(CTest)
    add_cpp_ci_test(ArtifactLayoutTest CI ON COMMAND test_artifact_layout)
endif()


set(_CATALOG_READS_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_catalog_reads.cpp"
)
if(BUILD_TESTING AND EXISTS "${_CATALOG_READS_TEST_SRC}")
    add_executable(test_catalog_reads
        test/cpp/test_catalog_reads.cpp
    )
    target_link_libraries(test_catalog_reads PRIVATE lemonade-server-core)
    add_dependencies(test_catalog_reads copy_resources)

    include(CTest)
    add_cpp_ci_test(CatalogReadsTest CI ON COMMAND test_catalog_reads)
endif()


set(_CATALOG_SET_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_catalog_set.cpp"
)
if(BUILD_TESTING AND EXISTS "${_CATALOG_SET_TEST_SRC}")
    add_executable(test_catalog_set
        test/cpp/test_catalog_set.cpp
    )
    target_link_libraries(test_catalog_set PRIVATE lemonade-server-core)
    add_dependencies(test_catalog_set copy_resources)

    include(CTest)
    add_cpp_ci_test(CatalogSetTest CI ON COMMAND test_catalog_set)
endif()


set(_MODEL_MANAGER_SHIM_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_model_manager_shim.cpp"
)
if(BUILD_TESTING AND EXISTS "${_MODEL_MANAGER_SHIM_TEST_SRC}")
    add_executable(test_model_manager_shim
        test/cpp/test_model_manager_shim.cpp
    )
    target_link_libraries(test_model_manager_shim PRIVATE lemonade-server-core)
    add_dependencies(test_model_manager_shim copy_resources)

    include(CTest)
    add_cpp_ci_test(ModelManagerShimTest CI ON COMMAND test_model_manager_shim)
endif()

set(_REPOSITORY_FIXTURE_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_repository_fixture.cpp"
)
if(BUILD_TESTING AND EXISTS "${_REPOSITORY_FIXTURE_TEST_SRC}")
    # The fixture host is one translation unit that registers itself; the test drives it
    # through the same factory, layout and transfer the shipped hosts use.
    add_executable(test_repository_fixture
        test/cpp/test_repository_fixture.cpp
        test/cpp/fixtures/fixture_hub_repository.cpp
    )
    target_link_libraries(test_repository_fixture PRIVATE lemonade-server-core)
    target_compile_definitions(test_repository_fixture PRIVATE
        LEMONADE_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    add_dependencies(test_repository_fixture copy_resources)

    include(CTest)
    add_cpp_ci_test(RepositoryFixtureTest CI ON COMMAND test_repository_fixture)
endif()

set(_FACADE_SHAPE_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_facade_shape.cpp"
)
if(BUILD_TESTING AND EXISTS "${_FACADE_SHAPE_TEST_SRC}")
    # Reads source text, so it needs no library and no fixture.
    add_executable(test_facade_shape
        test/cpp/test_facade_shape.cpp
    )
    target_compile_definitions(test_facade_shape PRIVATE
        LEMONADE_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")

    include(CTest)
    add_cpp_ci_test(FacadeShapeTest CI ON COMMAND test_facade_shape)
endif()

# The name tables a store build derives from its model set: precedence winners,
set(_ENTRY_IDENTITY_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_entry_identity.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ENTRY_IDENTITY_TEST_SRC}")
    add_executable(test_entry_identity
        test/cpp/test_entry_identity.cpp
    )
    target_link_libraries(test_entry_identity PRIVATE lemonade-server-core)
    add_dependencies(test_entry_identity copy_resources)

    include(CTest)
    add_cpp_ci_test(EntryIdentityTest CI ON COMMAND test_entry_identity)
endif()

set(_NAME_RESOLUTION_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_name_resolution.cpp"
)
if(BUILD_TESTING AND EXISTS "${_NAME_RESOLUTION_TEST_SRC}")
    add_executable(test_name_resolution
        test/cpp/test_name_resolution.cpp
    )
    target_link_libraries(test_name_resolution PRIVATE lemonade-server-core)
    add_dependencies(test_name_resolution copy_resources)

    include(CTest)
    add_cpp_ci_test(NameResolutionTest CI ON COMMAND test_name_resolution)
endif()


set(_COMPOSITION_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_composition.cpp"
)
if(BUILD_TESTING AND EXISTS "${_COMPOSITION_TEST_SRC}")
    add_executable(test_composition
        test/cpp/test_composition.cpp
    )
    target_link_libraries(test_composition PRIVATE lemonade-server-core)

    include(CTest)
    add_cpp_ci_test(CompositionTest CI ON COMMAND test_composition)
endif()

set(_CLOUD_ROWS_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_cloud_rows.cpp"
)
if(BUILD_TESTING AND EXISTS "${_CLOUD_ROWS_TEST_SRC}")
    add_executable(test_cloud_rows
        test/cpp/test_cloud_rows.cpp
    )
    target_link_libraries(test_cloud_rows PRIVATE lemonade-server-core)

    include(CTest)
    add_cpp_ci_test(CloudRowsTest CI ON COMMAND test_cloud_rows)
endif()



set(_MODEL_DOWNLOAD_STATE_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_model_download_state.cpp"
)
if(BUILD_TESTING AND EXISTS "${_MODEL_DOWNLOAD_STATE_TEST_SRC}")
    add_executable(test_model_download_state
        test/cpp/test_model_download_state.cpp
    )
    target_link_libraries(test_model_download_state PRIVATE lemonade-server-core)
    add_dependencies(test_model_download_state copy_resources)

    include(CTest)
    add_cpp_ci_test(ModelDownloadStateTest CI ON COMMAND test_model_download_state)
endif()

set(_MODEL_DELETE_SHARED_REPO_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_model_delete_shared_repo.cpp"
)
if(BUILD_TESTING AND EXISTS "${_MODEL_DELETE_SHARED_REPO_TEST_SRC}")
    add_executable(test_model_delete_shared_repo
        test/cpp/test_model_delete_shared_repo.cpp
    )
    target_link_libraries(test_model_delete_shared_repo PRIVATE lemonade-server-core)
    add_dependencies(test_model_delete_shared_repo copy_resources)

    include(CTest)
    add_cpp_ci_test(ModelDeleteSharedRepoTest CI ON COMMAND test_model_delete_shared_repo)
endif()


# Recipe hiding: a backend with every built-in model dropped by the system-memory
# heuristic (and no user model left) is hidden from the recipe/backends listing.
set(_RECIPE_HIDING_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_recipe_hiding.cpp")
if(BUILD_TESTING AND EXISTS "${_RECIPE_HIDING_TEST_SRC}")
    add_executable(test_recipe_hiding test/cpp/test_recipe_hiding.cpp)
    target_link_libraries(test_recipe_hiding PRIVATE lemonade-server-core)
    add_dependencies(test_recipe_hiding copy_resources)

    include(CTest)
    add_cpp_ci_test(RecipeHidingTest CI ON COMMAND test_recipe_hiding)
endif()



# Streaming memory filter: backends that stream the model from storage are
# size-filtered on their resident working set vs the device pool, not full size.
set(_STREAMING_MEM_FILTER_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_streaming_memory_filter.cpp")
if(BUILD_TESTING AND EXISTS "${_STREAMING_MEM_FILTER_TEST_SRC}")
    add_executable(test_streaming_memory_filter test/cpp/test_streaming_memory_filter.cpp)
    target_link_libraries(test_streaming_memory_filter PRIVATE lemonade-server-core)
    add_dependencies(test_streaming_memory_filter copy_resources)

    include(CTest)
    add_cpp_ci_test(StreamingMemoryFilterTest CI ON COMMAND test_streaming_memory_filter)
endif()

# Remote model registry source parsing, cache namespaces, snapshot fingerprints,
# and persistence of ModelScope provenance in ModelInfo.
set(_MODEL_REGISTRY_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_model_registry.cpp"
)
if(BUILD_TESTING AND EXISTS "${_MODEL_REGISTRY_TEST_SRC}")
    add_executable(test_model_registry test/cpp/test_model_registry.cpp)
    target_link_libraries(test_model_registry PRIVATE lemonade-server-core)
    add_dependencies(test_model_registry copy_resources)

    include(CTest)
    add_cpp_ci_test(ModelRegistryTest CI OFF COMMAND test_model_registry)
endif()

set(_MODEL_ALIAS_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_model_alias.cpp"
)
if(BUILD_TESTING AND EXISTS "${_MODEL_ALIAS_TEST_SRC}")
    add_executable(test_model_alias test/cpp/test_model_alias.cpp)
    target_link_libraries(test_model_alias PRIVATE lemonade-server-core)
    add_dependencies(test_model_alias copy_resources)

    include(CTest)
    add_cpp_ci_test(ModelAliasTest CI ON COMMAND test_model_alias)
endif()

# Deletion semantics per checkpoint source.
set(_MODEL_DELETION_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_model_deletion.cpp"
)
if(BUILD_TESTING AND EXISTS "${_MODEL_DELETION_TEST_SRC}")
    add_executable(test_model_deletion test/cpp/test_model_deletion.cpp)
    target_link_libraries(test_model_deletion PRIVATE lemonade-server-core)
    add_dependencies(test_model_deletion copy_resources)

    include(CTest)
    add_cpp_ci_test(ModelDeletionTest CI ON COMMAND test_model_deletion)
endif()


# Golden of the published model cache plus the file inventory and orphan sweep, the
# three build_cache() readers that later steps rewrite.
set(_STORE_SNAPSHOT_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_store_snapshot.cpp"
)
if(BUILD_TESTING AND EXISTS "${_STORE_SNAPSHOT_TEST_SRC}")
    add_executable(test_store_snapshot test/cpp/test_store_snapshot.cpp)
    target_link_libraries(test_store_snapshot PRIVATE lemonade-server-core)
    add_dependencies(test_store_snapshot copy_resources)

    include(CTest)
    add_cpp_ci_test(StoreSnapshotTest CI ON COMMAND test_store_snapshot)
endif()

# recipe_options.json persistence: key migration, replace/merge CRUD and read-back.
# Written against the pre-extraction ModelManager so step 1 cannot move behaviour.
set(_RECIPE_OPTIONS_PERSISTENCE_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_recipe_options_persistence.cpp"
)
if(BUILD_TESTING AND EXISTS "${_RECIPE_OPTIONS_PERSISTENCE_TEST_SRC}")
    add_executable(test_recipe_options_persistence
        test/cpp/test_recipe_options_persistence.cpp
    )
    target_link_libraries(test_recipe_options_persistence PRIVATE lemonade-server-core)
    add_dependencies(test_recipe_options_persistence copy_resources)

    include(CTest)
    add_cpp_ci_test(RecipeOptionsPersistenceTest CI ON COMMAND test_recipe_options_persistence)
endif()

# Router-backed ClassifierServices wiring (issue #2384): binds the pure engine's
# embed/run_classifier/chat lambdas to Router-style JSON calls.
set(_ROUTING_CLASSIFIER_SERVICES_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_routing_classifier_services.cpp"
)
if(BUILD_TESTING AND EXISTS "${_ROUTING_CLASSIFIER_SERVICES_TEST_SRC}")
    add_executable(test_routing_classifier_services
        test/cpp/test_routing_classifier_services.cpp
        src/cpp/server/routing_classifier_services.cpp
        src/cpp/server/thinking_controls.cpp
        src/cpp/server/routing_policy.cpp
    )
    target_include_directories(test_routing_classifier_services PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_routing_classifier_services PRIVATE nlohmann_json::nlohmann_json)

    include(CTest)
    add_cpp_ci_test(RoutingClassifierServicesTest CI ON COMMAND test_routing_classifier_services)
endif()

# Auto-tune: GGUF array storage, scalar derivation, weighted KV cache computation.
# Covers head_count_kv_per_layer, sliding_window_pattern, SWA precise weighted sum,
# full_attention_interval exact count, and scalar fallback paths.
set(_AUTO_TUNE_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_auto_tune.cpp"
)
if(BUILD_TESTING AND EXISTS "${_AUTO_TUNE_TEST_SRC}")
    add_executable(test_auto_tune
        test/cpp/test_auto_tune.cpp
    )
    target_include_directories(test_auto_tune PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
        ${CMAKE_CURRENT_BINARY_DIR}/include
    )
    target_link_libraries(test_auto_tune PRIVATE nlohmann_json::nlohmann_json)

    include(CTest)
    add_cpp_ci_test(AutoTuneTest CI ON COMMAND test_auto_tune)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_auto_context_flow.cpp")
    add_executable(test_auto_context_flow test/cpp/test_auto_context_flow.cpp)
    target_link_libraries(test_auto_context_flow PRIVATE lemonade-server-core)
    add_cpp_ci_test(AutoContextFlowTest CI ON COMMAND test_auto_context_flow)
endif()

set(_GPU_MEMORY_SELECTION_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_gpu_memory_selection.cpp"
)
if(BUILD_TESTING AND EXISTS "${_GPU_MEMORY_SELECTION_TEST_SRC}")
    add_executable(test_gpu_memory_selection test/cpp/test_gpu_memory_selection.cpp)
    target_include_directories(test_gpu_memory_selection PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
    )
    target_link_libraries(test_gpu_memory_selection PRIVATE nlohmann_json::nlohmann_json)
    include(CTest)
    add_cpp_ci_test(GpuMemorySelectionTest CI ON COMMAND test_gpu_memory_selection)
endif()

# Builds the Linux sampler on its own: the test runs itself as a process tree
# and needs nothing else from the server.
set(_PROCESS_MEMORY_LINUX_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_process_memory_linux.cpp"
)
if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND EXISTS "${_PROCESS_MEMORY_LINUX_TEST_SRC}")
    add_executable(test_process_memory_linux
        test/cpp/test_process_memory_linux.cpp
        src/cpp/server/platform/process_memory_linux.cpp
    )
    target_include_directories(test_process_memory_linux PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include
    )
    target_link_libraries(test_process_memory_linux PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
    include(CTest)
    add_cpp_ci_test(ProcessMemoryLinuxTest CI ON COMMAND test_process_memory_linux)
endif()

set(_TELEMETRY_HELPERS_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_telemetry_helpers.cpp")
if(BUILD_TESTING AND EXISTS "${_TELEMETRY_HELPERS_TEST_SRC}")
    add_executable(test_telemetry_helpers test/cpp/test_telemetry_helpers.cpp)
    target_include_directories(test_telemetry_helpers PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server")
    target_link_libraries(test_telemetry_helpers PRIVATE lemonade-server-core)
    add_cpp_ci_test(TelemetryHelpersTest CI ON COMMAND test_telemetry_helpers)
endif()

set(_USAGE_LOG_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_usage_log.cpp")
if(BUILD_TESTING AND EXISTS "${_USAGE_LOG_TEST_SRC}")
    add_executable(test_usage_log test/cpp/test_usage_log.cpp)
    target_include_directories(test_usage_log PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server")
    target_link_libraries(test_usage_log PRIVATE lemonade-server-core)
    add_cpp_ci_test(UsageLogTest CI ON COMMAND test_usage_log)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_live_throughput.cpp")
    add_executable(test_live_throughput test/cpp/test_live_throughput.cpp)
    target_include_directories(test_live_throughput PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include")
    add_cpp_ci_test(LiveThroughputTest CI ON COMMAND test_live_throughput)
endif()

set(_SUSPEND_INHIBITOR_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_suspend_inhibitor.cpp")
if(BUILD_TESTING AND EXISTS "${_SUSPEND_INHIBITOR_TEST_SRC}")
    add_executable(test_suspend_inhibitor test/cpp/test_suspend_inhibitor.cpp)
    target_link_libraries(test_suspend_inhibitor PRIVATE lemonade-server-core)
    add_cpp_ci_test(SuspendInhibitorTest CI OFF COMMAND test_suspend_inhibitor)
endif()

set(_CONFIG_MIGRATION_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_config_migration.cpp")
if(BUILD_TESTING AND EXISTS "${_CONFIG_MIGRATION_TEST_SRC}")
    add_executable(test_config_migration test/cpp/test_config_migration.cpp)
    target_link_libraries(test_config_migration PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfigMigrationTest CI OFF COMMAND test_config_migration)
endif()

set(_CONFIG_DIR_MIGRATION_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_config_dir_migration.cpp")
if(BUILD_TESTING AND EXISTS "${_CONFIG_DIR_MIGRATION_TEST_SRC}")
    add_executable(test_config_dir_migration test/cpp/test_config_dir_migration.cpp)
    target_link_libraries(test_config_dir_migration PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfigDirMigrationTest CI ON COMMAND test_config_dir_migration)
endif()

set(_CONFIG_MERGING_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_config_merging.cpp")
if(BUILD_TESTING AND EXISTS "${_CONFIG_MERGING_TEST_SRC}")
    add_executable(test_config_merging test/cpp/test_config_merging.cpp)
    target_link_libraries(test_config_merging PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfigMergingTest CI ON COMMAND test_config_merging)
endif()

set(_CONFIG_DISCOVERY_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_config_discovery.cpp")
if(BUILD_TESTING AND EXISTS "${_CONFIG_DISCOVERY_TEST_SRC}")
    add_executable(test_config_discovery test/cpp/test_config_discovery.cpp)
    target_link_libraries(test_config_discovery PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfigDiscoveryTest CI ON COMMAND test_config_discovery)
endif()

set(_CONFIG_TELEMETRY_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_config_telemetry.cpp")
if(BUILD_TESTING AND EXISTS "${_CONFIG_TELEMETRY_TEST_SRC}")
    add_executable(test_config_telemetry test/cpp/test_config_telemetry.cpp)
    target_link_libraries(test_config_telemetry PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfigTelemetryTest CI ON COMMAND test_config_telemetry)
endif()

set(_CONFIG_DOWNLOAD_RATE_LIMIT_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_config_download_rate_limit.cpp"
)
if(BUILD_TESTING AND EXISTS "${_CONFIG_DOWNLOAD_RATE_LIMIT_TEST_SRC}")
    add_executable(test_config_download_rate_limit
        test/cpp/test_config_download_rate_limit.cpp
    )
    target_link_libraries(test_config_download_rate_limit PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfigDownloadRateLimitTest CI ON
        COMMAND test_config_download_rate_limit
    )
endif()

set(_CONFIG_ALLOWED_ORIGINS_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_config_allowed_origins.cpp"
)
if(BUILD_TESTING AND EXISTS "${_CONFIG_ALLOWED_ORIGINS_TEST_SRC}")
    add_executable(test_config_allowed_origins
        test/cpp/test_config_allowed_origins.cpp
    )
    target_link_libraries(test_config_allowed_origins PRIVATE lemonade-server-core)
    add_dependencies(test_config_allowed_origins copy_resources)
    add_cpp_ci_test(ConfigAllowedOriginsTest CI ON
        COMMAND test_config_allowed_origins
    )
endif()

set(_RUNTIME_CONFIG_BACKEND_VALIDATION_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_runtime_config_backend_validation.cpp"
)
if(BUILD_TESTING AND EXISTS "${_RUNTIME_CONFIG_BACKEND_VALIDATION_TEST_SRC}")
    add_executable(test_runtime_config_backend_validation
        test/cpp/test_runtime_config_backend_validation.cpp
    )
    target_link_libraries(test_runtime_config_backend_validation PRIVATE lemonade-server-core)
    add_cpp_ci_test(RuntimeConfigBackendValidationTest CI ON
        COMMAND test_runtime_config_backend_validation
    )
endif()

set(_RUNTIME_CONFIG_DIRECTORY_VALIDATION_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_runtime_config_directory_validation.cpp"
)
if(BUILD_TESTING AND EXISTS "${_RUNTIME_CONFIG_DIRECTORY_VALIDATION_TEST_SRC}")
    add_executable(test_runtime_config_directory_validation
        test/cpp/test_runtime_config_directory_validation.cpp
    )
    target_link_libraries(test_runtime_config_directory_validation PRIVATE lemonade-server-core)
    add_cpp_ci_test(RuntimeConfigDirectoryValidationTest CI ON
        COMMAND test_runtime_config_directory_validation
    )
endif()

set(_CONFIG_DEFAULT_SOURCE_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_config_default_source.cpp")
if(BUILD_TESTING AND EXISTS "${_CONFIG_DEFAULT_SOURCE_TEST_SRC}")
    add_executable(test_config_default_source test/cpp/test_config_default_source.cpp)
    target_link_libraries(test_config_default_source PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfigDefaultSourceTest CI ON COMMAND test_config_default_source)
endif()

set(_BACKEND_SOURCE_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_source.cpp")
if(BUILD_TESTING AND EXISTS "${_BACKEND_SOURCE_TEST_SRC}")
    add_executable(test_backend_source test/cpp/test_backend_source.cpp)
    target_link_libraries(test_backend_source PRIVATE lemonade-server-core)
    add_cpp_ci_test(BackendSourceTest CI ON COMMAND test_backend_source)
endif()

set(_CLI_RUNTIME_OVERRIDE_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_cli_runtime_override.cpp")
if(BUILD_TESTING AND EXISTS "${_CLI_RUNTIME_OVERRIDE_TEST_SRC}")
    add_executable(test_cli_runtime_override test/cpp/test_cli_runtime_override.cpp)
    target_link_libraries(test_cli_runtime_override PRIVATE lemonade-server-core)
    add_cpp_ci_test(CliRuntimeOverrideTest CI ON COMMAND test_cli_runtime_override)
endif()

set(_LOG_ROTATION_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_log_rotation.cpp")
if(BUILD_TESTING AND EXISTS "${_LOG_ROTATION_TEST_SRC}")
    add_executable(test_log_rotation test/cpp/test_log_rotation.cpp)
    target_link_libraries(test_log_rotation PRIVATE lemonade-server-core)
    add_cpp_ci_test(LogRotationTest CI ON COMMAND test_log_rotation)
endif()

# ROCm root resolution (ROCM_PATH / rocm-sdk / /opt/rocm priority): covers the
# external-ROCm detection that lets Lemonade skip the bundled TheRock download.
set(_ROCM_ROOT_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_rocm_root_resolution.cpp")
if(BUILD_TESTING AND EXISTS "${_ROCM_ROOT_TEST_SRC}")
    add_executable(test_rocm_root_resolution test/cpp/test_rocm_root_resolution.cpp)
    target_link_libraries(test_rocm_root_resolution PRIVATE lemonade-server-core)
    add_cpp_ci_test(RocmRootResolutionTest CI OFF COMMAND test_rocm_root_resolution)
endif()

set(_GPU_ENV_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_utils_gpu_env.cpp")
if(BUILD_TESTING AND EXISTS "${_GPU_ENV_TEST_SRC}")
    add_executable(test_backend_utils_gpu_env test/cpp/test_backend_utils_gpu_env.cpp)
    target_link_libraries(test_backend_utils_gpu_env PRIVATE lemonade-server-core)
    add_cpp_ci_test(BackendUtilsGpuEnvTest CI ON COMMAND test_backend_utils_gpu_env)
endif()

set(_LLAMACPP_SYSTEM_BACKEND_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_llamacpp_system_backend.cpp"
)
if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND EXISTS "${_LLAMACPP_SYSTEM_BACKEND_TEST_SRC}")
    add_executable(test_llamacpp_system_backend
        test/cpp/test_llamacpp_system_backend.cpp
    )
    target_include_directories(test_llamacpp_system_backend PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server
    )
    target_link_libraries(test_llamacpp_system_backend PRIVATE lemonade-server-core)
    add_dependencies(test_llamacpp_system_backend copy_resources)
    add_cpp_ci_test(LlamaCppSystemBackendTest CI ON COMMAND test_llamacpp_system_backend)
endif()

set(_NVIDIA_DRIVER_GATING_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_nvidia_driver_gating.cpp")
if(BUILD_TESTING AND EXISTS "${_NVIDIA_DRIVER_GATING_TEST_SRC}")
    add_executable(test_nvidia_driver_gating test/cpp/test_nvidia_driver_gating.cpp)
    target_link_libraries(test_nvidia_driver_gating PRIVATE lemonade-server-core)
    add_dependencies(test_nvidia_driver_gating copy_resources)
    add_cpp_ci_test(NvidiaDriverGatingTest CI ON COMMAND test_nvidia_driver_gating)
endif()

set(_NPU_ACCESS_DENIED_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_npu_access_denied.cpp")
if(BUILD_TESTING AND EXISTS "${_NPU_ACCESS_DENIED_TEST_SRC}")
    add_executable(test_npu_access_denied test/cpp/test_npu_access_denied.cpp)
    target_link_libraries(test_npu_access_denied PRIVATE lemonade-server-core)
    target_include_directories(test_npu_access_denied PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server)
    add_dependencies(test_npu_access_denied copy_resources)
    add_cpp_ci_test(NpuAccessDeniedTest CI ON COMMAND test_npu_access_denied)
endif()

set(_DLL_VERSION_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_utils_dll_version.cpp")
if(BUILD_TESTING AND EXISTS "${_DLL_VERSION_TEST_SRC}")
    add_executable(test_backend_utils_dll_version test/cpp/test_backend_utils_dll_version.cpp)
    target_link_libraries(test_backend_utils_dll_version PRIVATE lemonade-server-core)
    add_cpp_ci_test(BackendUtilsDllVersionTest CI ON COMMAND test_backend_utils_dll_version)
endif()

set(_PIP_DL_PARSER_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_pip_download_parser.cpp")
if(BUILD_TESTING AND EXISTS "${_PIP_DL_PARSER_TEST_SRC}")
    add_executable(test_pip_download_parser test/cpp/test_pip_download_parser.cpp)
    target_link_libraries(test_pip_download_parser PRIVATE lemonade-server-core)
    add_cpp_ci_test(PipDownloadParserTest CI ON COMMAND test_pip_download_parser)
endif()

set(_GFX_ARCH_GATING_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_gfx_arch_gating.cpp")
if(BUILD_TESTING AND EXISTS "${_GFX_ARCH_GATING_TEST_SRC}")
    add_executable(test_gfx_arch_gating test/cpp/test_gfx_arch_gating.cpp)
    target_link_libraries(test_gfx_arch_gating PRIVATE lemonade-server-core)
    add_cpp_ci_test(GfxArchGatingTest CI ON COMMAND test_gfx_arch_gating)
endif()

set(_ROCM_PATH_MEASURE_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_rocm_path_measure.cpp")
if(BUILD_TESTING AND EXISTS "${_ROCM_PATH_MEASURE_TEST_SRC}")
    add_executable(test_rocm_path_measure test/cpp/test_rocm_path_measure.cpp)
    target_link_libraries(test_rocm_path_measure PRIVATE lemonade-server-core)
    add_cpp_ci_test(RocmPathMeasureTest CI ON COMMAND test_rocm_path_measure)
endif()

set(_THEROCK_CLEANUP_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_therock_cleanup.cpp")
if(BUILD_TESTING AND EXISTS "${_THEROCK_CLEANUP_TEST_SRC}")
    add_executable(test_therock_cleanup test/cpp/test_therock_cleanup.cpp)
    target_link_libraries(test_therock_cleanup PRIVATE lemonade-server-core)
    add_dependencies(test_therock_cleanup copy_resources)
    add_cpp_ci_test(TherockCleanupTest CI ON COMMAND test_therock_cleanup)
endif()

set(_NETWORK_UTILS_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_network_utils.cpp")
if(BUILD_TESTING AND EXISTS "${_NETWORK_UTILS_TEST_SRC}")
    add_executable(test_network_utils test/cpp/test_network_utils.cpp)
    target_link_libraries(test_network_utils PRIVATE lemonade-server-core)
    add_cpp_ci_test(NetworkUtilsTest CI ON COMMAND test_network_utils)
endif()

set(_URL_UTILS_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_url_utils.cpp")
if(BUILD_TESTING AND EXISTS "${_URL_UTILS_TEST_SRC}")
    add_executable(test_url_utils test/cpp/test_url_utils.cpp)
    target_link_libraries(test_url_utils PRIVATE lemonade-server-core)
    add_cpp_ci_test(UrlUtilsTest CI OFF COMMAND test_url_utils)
endif()

set(_GITHUB_API_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_github_api.cpp")
if(BUILD_TESTING AND EXISTS "${_GITHUB_API_TEST_SRC}")
    add_executable(test_github_api test/cpp/test_github_api.cpp)
    target_link_libraries(test_github_api PRIVATE lemonade-server-core)
    add_cpp_ci_test(GithubApiTest CI ON COMMAND test_github_api)
endif()

# GGUF variant enumeration: grouping, name disambiguation, and quant ordering.
set(_HF_VARIANTS_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_hf_variants.cpp")
if(BUILD_TESTING AND EXISTS "${_HF_VARIANTS_TEST_SRC}")
    add_executable(test_hf_variants test/cpp/test_hf_variants.cpp)
    target_link_libraries(test_hf_variants PRIVATE lemonade-server-core)
    add_cpp_ci_test(HfVariantsTest CI ON COMMAND test_hf_variants)
endif()

# vLLM CDNA gating: the vllm descriptor support row + asset-family resolution for
# AMD Instinct (gfx942), alongside the existing RDNA families.
set(_VLLM_CDNA_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_vllm_cdna_gating.cpp")
if(BUILD_TESTING AND EXISTS "${_VLLM_CDNA_TEST_SRC}")
    add_executable(test_vllm_cdna_gating test/cpp/test_vllm_cdna_gating.cpp)
    target_link_libraries(test_vllm_cdna_gating PRIVATE lemonade-server-core)
    add_dependencies(test_vllm_cdna_gating copy_resources)
    # vLLM is Linux-only, so only Linux CI runs it.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_cpp_ci_test(VllmCdnaGatingTest CI ON COMMAND test_vllm_cdna_gating)
    else()
        add_cpp_ci_test(VllmCdnaGatingTest CI OFF COMMAND test_vllm_cdna_gating)
    endif()
endif()

# sglang:rocm: profile validation, the locked-environment install state machine,
# device/argument policy, and a launch/proxy/unload cycle against a fake child.
set(_SGLANG_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_sglang_backend.cpp")
if(BUILD_TESTING AND EXISTS "${_SGLANG_TEST_SRC}" AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_executable(test_sglang_backend test/cpp/test_sglang_backend.cpp)
    target_link_libraries(test_sglang_backend PRIVATE lemonade-server-core)
    target_compile_definitions(test_sglang_backend PRIVATE
        SGLANG_PROFILE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/fixtures/sglang_profiles.json"
    )
    add_dependencies(test_sglang_backend copy_resources)
    add_cpp_ci_test(SGLangBackendTest CI ON
        COMMAND test_sglang_backend ${Python3_EXECUTABLE}
        TIMEOUT 300)
endif()

# llamacpp gfx950 (MI350) install gate: only the Linux + stable-channel asset is
# published, so the shared Windows/Linux support row must not advertise Windows
# or nightly installs for gfx950.
set(_LLAMACPP_GFX950_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_llamacpp_gfx950_gating.cpp")
if(BUILD_TESTING AND EXISTS "${_LLAMACPP_GFX950_TEST_SRC}")
    add_executable(test_llamacpp_gfx950_gating test/cpp/test_llamacpp_gfx950_gating.cpp)
    target_link_libraries(test_llamacpp_gfx950_gating PRIVATE lemonade-server-core)
    add_cpp_ci_test(LlamacppGfx950GatingTest CI OFF COMMAND test_llamacpp_gfx950_gating)
endif()

set(_HTTP_CLIENT_SECURITY_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_http_client_security.cpp")
if(BUILD_TESTING AND EXISTS "${_HTTP_CLIENT_SECURITY_TEST_SRC}")
    add_executable(test_http_client_security test/cpp/test_http_client_security.cpp)
    target_link_libraries(test_http_client_security PRIVATE lemonade-server-core)
    add_cpp_ci_test(HttpClientSecurityTest CI OFF COMMAND test_http_client_security)
endif()

# Network-free fixtures for the built-in web search result parser.
set(_WEB_SEARCH_PARSER_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_web_search_parser.cpp")
if(BUILD_TESTING AND EXISTS "${_WEB_SEARCH_PARSER_TEST_SRC}")
    add_executable(test_web_search_parser test/cpp/test_web_search_parser.cpp)
    target_link_libraries(test_web_search_parser PRIVATE lemonade-server-core)
    add_cpp_ci_test(WebSearchParserTest CI ON COMMAND test_web_search_parser)
endif()

set(_HTTP_CLIENT_TIMEOUT_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_http_client_timeout.cpp")
if(BUILD_TESTING AND EXISTS "${_HTTP_CLIENT_TIMEOUT_TEST_SRC}")
    add_executable(test_http_client_timeout test/cpp/test_http_client_timeout.cpp)
    target_link_libraries(test_http_client_timeout PRIVATE lemonade-server-core)
    # Measured 14 s. Bound raised above the default because the test waits on
    # kGiveUpCeilingSeconds (30 s per give-up), a constant the test is free to
    # retune; the bound must outlive it rather than pin it.
    add_cpp_ci_test(HttpClientTimeoutTest CI ON TIMEOUT 300 COMMAND test_http_client_timeout)
endif()

set(_HTTP_DOWNLOAD_RETRY_FORBIDDEN_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_http_download_retry_forbidden.cpp")
if(BUILD_TESTING AND EXISTS "${_HTTP_DOWNLOAD_RETRY_FORBIDDEN_TEST_SRC}")
    add_executable(test_http_download_retry_forbidden test/cpp/test_http_download_retry_forbidden.cpp)
    target_link_libraries(test_http_download_retry_forbidden PRIVATE lemonade-server-core)
    add_cpp_ci_test(HttpDownloadRetryForbiddenTest CI ON COMMAND test_http_download_retry_forbidden)
endif()

set(_HTTP_DOWNLOAD_PARTIAL_CLEANUP_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_http_download_partial_cleanup.cpp")
if(BUILD_TESTING AND EXISTS "${_HTTP_DOWNLOAD_PARTIAL_CLEANUP_TEST_SRC}")
    add_executable(test_http_download_partial_cleanup test/cpp/test_http_download_partial_cleanup.cpp)
    target_link_libraries(test_http_download_partial_cleanup PRIVATE lemonade-server-core)
    add_cpp_ci_test(HttpDownloadPartialCleanupTest CI ON COMMAND test_http_download_partial_cleanup)
endif()

set(_GLOBAL_TIMEOUT_REMOVAL_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_config_global_timeout_removal.cpp")
if(BUILD_TESTING AND EXISTS "${_GLOBAL_TIMEOUT_REMOVAL_TEST_SRC}")
    add_executable(test_config_global_timeout_removal test/cpp/test_config_global_timeout_removal.cpp)
    target_link_libraries(test_config_global_timeout_removal PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfigGlobalTimeoutRemovalTest CI ON COMMAND test_config_global_timeout_removal)
endif()

set(_REQUEST_CANCELLATION_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_request_cancellation.cpp")
if(BUILD_TESTING AND EXISTS "${_REQUEST_CANCELLATION_TEST_SRC}")
    add_executable(test_request_cancellation test/cpp/test_request_cancellation.cpp)
    target_link_libraries(test_request_cancellation PRIVATE lemonade-server-core)
    add_cpp_ci_test(RequestCancellationTest CI ON COMMAND test_request_cancellation)
endif()

set(_SDCPP_BACKEND_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_sdcpp_backend.cpp")
if(BUILD_TESTING AND EXISTS "${_SDCPP_BACKEND_TEST_SRC}")
    add_executable(test_sdcpp_backend test/cpp/test_sdcpp_backend.cpp)
    target_link_libraries(test_sdcpp_backend PRIVATE lemonade-server-core)
    add_cpp_ci_test(SdcppBackendTest CI ON COMMAND test_sdcpp_backend)
endif()

set(_THENOISE_VIDEO_POLL_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_thenoise_video_poll.cpp")
if(BUILD_TESTING AND EXISTS "${_THENOISE_VIDEO_POLL_TEST_SRC}")
    add_executable(test_thenoise_video_poll test/cpp/test_thenoise_video_poll.cpp)
    target_link_libraries(test_thenoise_video_poll PRIVATE lemonade-server-core)
    add_cpp_ci_test(TheNoiseVideoPollTest CI ON COMMAND test_thenoise_video_poll)
endif()

set(_THENOISE_MESH_TRANSPORT_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_thenoise_mesh_transport.cpp")
if(BUILD_TESTING AND EXISTS "${_THENOISE_MESH_TRANSPORT_TEST_SRC}")
    add_executable(test_thenoise_mesh_transport test/cpp/test_thenoise_mesh_transport.cpp)
    target_link_libraries(test_thenoise_mesh_transport PRIVATE lemonade-server-core)
    add_cpp_ci_test(TheNoiseMeshTransportTest CI ON COMMAND test_thenoise_mesh_transport)
endif()

set(_STREAMING_HEARTBEAT_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_streaming_heartbeat.cpp")
if(BUILD_TESTING AND EXISTS "${_STREAMING_HEARTBEAT_TEST_SRC}")
    add_executable(test_streaming_heartbeat test/cpp/test_streaming_heartbeat.cpp)
    target_link_libraries(test_streaming_heartbeat PRIVATE lemonade-server-core)
    add_cpp_ci_test(StreamingHeartbeatTest CI ON COMMAND test_streaming_heartbeat)
endif()

set(_STREAMING_SILENT_STREAM_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_streaming_silent_stream.cpp")
if(BUILD_TESTING AND EXISTS "${_STREAMING_SILENT_STREAM_TEST_SRC}")
    add_executable(test_streaming_silent_stream test/cpp/test_streaming_silent_stream.cpp)
    target_link_libraries(test_streaming_silent_stream PRIVATE lemonade-server-core)
    add_cpp_ci_test(StreamingSilentStreamTest CI ON COMMAND test_streaming_silent_stream)
endif()

set(_OLLAMA_STREAM_ERROR_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_ollama_stream_error.cpp")
if(BUILD_TESTING AND EXISTS "${_OLLAMA_STREAM_ERROR_TEST_SRC}")
    add_executable(test_ollama_stream_error test/cpp/test_ollama_stream_error.cpp)
    target_link_libraries(test_ollama_stream_error PRIVATE lemonade-server-core)
    add_cpp_ci_test(OllamaStreamErrorTest CI ON COMMAND test_ollama_stream_error)
endif()

set(_CLOUD_DISCOVERY_POLICY_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_cloud_discovery_policy.cpp")
if(BUILD_TESTING AND EXISTS "${_CLOUD_DISCOVERY_POLICY_TEST_SRC}")
    add_executable(test_cloud_discovery_policy test/cpp/test_cloud_discovery_policy.cpp)
    target_link_libraries(test_cloud_discovery_policy PRIVATE lemonade-server-core)
    add_cpp_ci_test(CloudDiscoveryPolicyTest CI ON COMMAND test_cloud_discovery_policy)
endif()

set(_SESSION_UTILS_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_session_utils.cpp")
if(BUILD_TESTING AND EXISTS "${_SESSION_UTILS_TEST_SRC}")
    add_executable(test_session_utils test/cpp/test_session_utils.cpp)
    target_link_libraries(test_session_utils PRIVATE lemonade-server-core)
    add_cpp_ci_test(SessionUtilsTest CI ON COMMAND test_session_utils)
endif()

set(_CLOUD_PROVIDER_REGISTRY_CONFIG_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_cloud_provider_registry_config.cpp")
if(BUILD_TESTING AND EXISTS "${_CLOUD_PROVIDER_REGISTRY_CONFIG_TEST_SRC}")
    add_executable(test_cloud_provider_registry_config test/cpp/test_cloud_provider_registry_config.cpp)
    target_link_libraries(test_cloud_provider_registry_config PRIVATE lemonade-server-core)
    add_cpp_ci_test(CloudProviderRegistryConfigTest CI ON COMMAND test_cloud_provider_registry_config)
endif()

set(_ANTHROPIC_ERROR_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_anthropic_error.cpp")
if(BUILD_TESTING AND EXISTS "${_ANTHROPIC_ERROR_TEST_SRC}")
    add_executable(test_anthropic_error test/cpp/test_anthropic_error.cpp)
    target_link_libraries(test_anthropic_error PRIVATE lemonade-server-core)
    add_cpp_ci_test(AnthropicErrorTest CI ON COMMAND test_anthropic_error)
endif()

set(_ANTHROPIC_THINKING_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_anthropic_thinking_stream.cpp")
if(BUILD_TESTING AND EXISTS "${_ANTHROPIC_THINKING_TEST_SRC}")
    add_executable(test_anthropic_thinking_stream test/cpp/test_anthropic_thinking_stream.cpp)
    target_link_libraries(test_anthropic_thinking_stream PRIVATE lemonade-server-core)
    add_cpp_ci_test(AnthropicThinkingStreamTest CI ON COMMAND test_anthropic_thinking_stream)
endif()

set(_ANTHROPIC_STREAM_KEEPALIVE_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_anthropic_stream_keepalive.cpp")
if(BUILD_TESTING AND EXISTS "${_ANTHROPIC_STREAM_KEEPALIVE_TEST_SRC}")
    add_executable(test_anthropic_stream_keepalive test/cpp/test_anthropic_stream_keepalive.cpp)
    target_link_libraries(test_anthropic_stream_keepalive PRIVATE lemonade-server-core)
    add_cpp_ci_test(AnthropicStreamKeepaliveTest CI ON COMMAND test_anthropic_stream_keepalive)
endif()

set(_OLLAMA_OUTPUT_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_ollama_output.cpp")
if(BUILD_TESTING AND EXISTS "${_OLLAMA_OUTPUT_TEST_SRC}")
    add_executable(test_ollama_output test/cpp/test_ollama_output.cpp)
    target_link_libraries(test_ollama_output PRIVATE lemonade-server-core)
    add_cpp_ci_test(OllamaOutputTest CI ON COMMAND test_ollama_output)
endif()

set(_OLLAMA_GENERATE_CHUNK_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_ollama_generate_chunk.cpp")
if(BUILD_TESTING AND EXISTS "${_OLLAMA_GENERATE_CHUNK_TEST_SRC}")
    add_executable(test_ollama_generate_chunk test/cpp/test_ollama_generate_chunk.cpp)
    target_link_libraries(test_ollama_generate_chunk PRIVATE lemonade-server-core)
    add_cpp_ci_test(OllamaGenerateChunkTest CI ON COMMAND test_ollama_generate_chunk)
endif()

set(_ANTHROPIC_RELAY_HEADERS_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_anthropic_relay_headers.cpp")
if(BUILD_TESTING AND EXISTS "${_ANTHROPIC_RELAY_HEADERS_TEST_SRC}")
    add_executable(test_anthropic_relay_headers test/cpp/test_anthropic_relay_headers.cpp)
    target_link_libraries(test_anthropic_relay_headers PRIVATE lemonade-server-core)
    add_cpp_ci_test(AnthropicRelayHeadersTest CI ON COMMAND test_anthropic_relay_headers)
endif()

set(_MESSAGE_CONTENT_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_message_content.cpp")
if(BUILD_TESTING AND EXISTS "${_MESSAGE_CONTENT_TEST_SRC}")
    add_executable(test_message_content test/cpp/test_message_content.cpp)
    target_link_libraries(test_message_content PRIVATE lemonade-server-core)
    add_cpp_ci_test(MessageContentTest CI ON COMMAND test_message_content)
endif()

set(_ORIGIN_UTILS_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_origin_utils.cpp")
if(BUILD_TESTING AND EXISTS "${_ORIGIN_UTILS_TEST_SRC}")
    add_executable(test_origin_utils test/cpp/test_origin_utils.cpp)
    target_link_libraries(test_origin_utils PRIVATE lemonade-server-core)
    add_cpp_ci_test(OriginUtilsTest CI ON COMMAND test_origin_utils)
endif()

# RecipeOptions precedence: verify that values are merged in the correct order:
#   1. Per-request settings (highest)
#   2. User-saved recipe options
#   3. Model recipe_options (registry entry)
#   4. Model image_defaults
#   5. Architecture defaults
#   6. Global config defaults (lowest)
set(_RECIPE_OPTIONS_PRECEDENCE_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_recipe_options_precedence.cpp")
if(BUILD_TESTING AND EXISTS "${_RECIPE_OPTIONS_PRECEDENCE_TEST_SRC}")
    add_executable(test_recipe_options_precedence test/cpp/test_recipe_options_precedence.cpp)
    target_link_libraries(test_recipe_options_precedence PRIVATE lemonade-server-core)
    add_cpp_ci_test(RecipeOptionsPrecedence CI ON COMMAND test_recipe_options_precedence)
endif()

set(_GLIBC_MALLOPT_PROBE_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/glibc_mallopt_probe.cpp"
)
set(_GLIBC_ALLOCATOR_POLICY_TEST_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/test/test_glibc_allocator_policy.py"
)
if(BUILD_TESTING AND
   CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   EXISTS "${_GLIBC_MALLOPT_PROBE_SRC}" AND
   EXISTS "${_GLIBC_ALLOCATOR_POLICY_TEST_SRC}")
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_library(test_glibc_mallopt_probe SHARED
            ${_GLIBC_MALLOPT_PROBE_SRC}
        )
        add_cpp_ci_test(
            GlibcAllocatorPolicyTest
            CI ON
            COMMAND
                ${Python3_EXECUTABLE}
                ${_GLIBC_ALLOCATOR_POLICY_TEST_SRC}
                --lemond $<TARGET_FILE:${EXECUTABLE_NAME}>
                --probe $<TARGET_FILE:test_glibc_mallopt_probe>
            DEPENDS
                ${EXECUTABLE_NAME}
                test_glibc_mallopt_probe
        )
        set_tests_properties(
            GlibcAllocatorPolicyTest
            PROPERTIES SKIP_RETURN_CODE 77
        )
    endif()
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cmake/CMakeLists.txt")
    add_cpp_ci_test(HttplibDetection_config_only CI OFF COMMAND ${CMAKE_COMMAND} -B ${CMAKE_CURRENT_BINARY_DIR}/test_httplib_config_only -S ${CMAKE_CURRENT_SOURCE_DIR}/test/cmake -DTEST_CASE=config_only -DDETECTION_MACRO_PATH=${CMAKE_SOURCE_DIR}/cmake/DetectSystemHttplib.cmake)
    add_cpp_ci_test(HttplibDetection_old_header CI OFF COMMAND ${CMAKE_COMMAND} -B ${CMAKE_CURRENT_BINARY_DIR}/test_httplib_old_header -S ${CMAKE_CURRENT_SOURCE_DIR}/test/cmake -DTEST_CASE=old_header -DDETECTION_MACRO_PATH=${CMAKE_SOURCE_DIR}/cmake/DetectSystemHttplib.cmake)
    add_cpp_ci_test(HttplibDetection_modern_header CI OFF COMMAND ${CMAKE_COMMAND} -B ${CMAKE_CURRENT_BINARY_DIR}/test_httplib_modern_header -S ${CMAKE_CURRENT_SOURCE_DIR}/test/cmake -DTEST_CASE=modern_header -DDETECTION_MACRO_PATH=${CMAKE_SOURCE_DIR}/cmake/DetectSystemHttplib.cmake)
    add_cpp_ci_test(HttplibDetection_openssl_target CI OFF COMMAND ${CMAKE_COMMAND} -B ${CMAKE_CURRENT_BINARY_DIR}/test_httplib_openssl_target -S ${CMAKE_CURRENT_SOURCE_DIR}/test/cmake -DTEST_CASE=openssl_target -DDETECTION_MACRO_PATH=${CMAKE_SOURCE_DIR}/cmake/DetectSystemHttplib.cmake)
    add_cpp_ci_test(HttplibDetection_disabled_generator_expression CI OFF COMMAND ${CMAKE_COMMAND} -B ${CMAKE_CURRENT_BINARY_DIR}/test_httplib_disabled_generator_expression -S ${CMAKE_CURRENT_SOURCE_DIR}/test/cmake -DTEST_CASE=disabled_generator_expression -DDETECTION_MACRO_PATH=${CMAKE_SOURCE_DIR}/cmake/DetectSystemHttplib.cmake)
    add_cpp_ci_test(HttplibDetection_too_old_config CI OFF COMMAND ${CMAKE_COMMAND} -B ${CMAKE_CURRENT_BINARY_DIR}/test_httplib_too_old_config -S ${CMAKE_CURRENT_SOURCE_DIR}/test/cmake -DTEST_CASE=too_old_config -DDETECTION_MACRO_PATH=${CMAKE_SOURCE_DIR}/cmake/DetectSystemHttplib.cmake)
    add_cpp_ci_test(HttplibDetection_compiled_no_tls CI OFF COMMAND ${CMAKE_COMMAND} -B ${CMAKE_CURRENT_BINARY_DIR}/test_httplib_compiled_no_tls -S ${CMAKE_CURRENT_SOURCE_DIR}/test/cmake -DTEST_CASE=compiled_no_tls -DDETECTION_MACRO_PATH=${CMAKE_SOURCE_DIR}/cmake/DetectSystemHttplib.cmake)
    add_cpp_ci_test(HttplibDetection_too_old_config_multiarch CI OFF COMMAND ${CMAKE_COMMAND} -B ${CMAKE_CURRENT_BINARY_DIR}/test_httplib_too_old_config_multiarch -S ${CMAKE_CURRENT_SOURCE_DIR}/test/cmake -DTEST_CASE=too_old_config_multiarch -DDETECTION_MACRO_PATH=${CMAKE_SOURCE_DIR}/cmake/DetectSystemHttplib.cmake)
    add_cpp_ci_test(HttplibDetection_header_only_pkgconfig CI OFF COMMAND ${CMAKE_COMMAND} -B ${CMAKE_CURRENT_BINARY_DIR}/test_httplib_header_only_pkgconfig -S ${CMAKE_CURRENT_SOURCE_DIR}/test/cmake -DTEST_CASE=header_only_pkgconfig -DDETECTION_MACRO_PATH=${CMAKE_SOURCE_DIR}/cmake/DetectSystemHttplib.cmake)
    add_cpp_ci_test(HttplibDetection_cli_composition_openssl_isolation CI OFF COMMAND ${CMAKE_COMMAND} -B ${CMAKE_CURRENT_BINARY_DIR}/test_httplib_cli_composition_openssl_isolation -S ${CMAKE_CURRENT_SOURCE_DIR}/test/cmake -DTEST_CASE=cli_composition_openssl_isolation -DDETECTION_MACRO_PATH=${CMAKE_SOURCE_DIR}/cmake/DetectSystemHttplib.cmake)
    add_cpp_ci_test(HttplibDetection_custom_httplib_dir_precheck CI OFF COMMAND ${CMAKE_COMMAND} -B ${CMAKE_CURRENT_BINARY_DIR}/test_httplib_custom_httplib_dir_precheck -S ${CMAKE_CURRENT_SOURCE_DIR}/test/cmake -DTEST_CASE=custom_httplib_dir_precheck -DDETECTION_MACRO_PATH=${CMAKE_SOURCE_DIR}/cmake/DetectSystemHttplib.cmake)
    add_cpp_ci_test(HttplibDetection_polluted_target_fatal CI OFF COMMAND ${CMAKE_COMMAND} -B ${CMAKE_CURRENT_BINARY_DIR}/test_httplib_polluted_target_fatal -S ${CMAKE_CURRENT_SOURCE_DIR}/test/cmake -DTEST_CASE=polluted_target_fatal -DDETECTION_MACRO_PATH=${CMAKE_SOURCE_DIR}/cmake/DetectSystemHttplib.cmake)
    set_tests_properties(HttplibDetection_polluted_target_fatal PROPERTIES WILL_FAIL TRUE)
    add_cpp_ci_test(HttplibDetection_wolfssl_target CI OFF COMMAND ${CMAKE_COMMAND} -B ${CMAKE_CURRENT_BINARY_DIR}/test_httplib_wolfssl_target -S ${CMAKE_CURRENT_SOURCE_DIR}/test/cmake -DTEST_CASE=wolfssl_target -DDETECTION_MACRO_PATH=${CMAKE_SOURCE_DIR}/cmake/DetectSystemHttplib.cmake)
endif()

# Routing-helper reconciliation: durable needed-set + non-blocking prune that
# skips busy/pinned helpers, plus a policy-update-vs-busy concurrency race.
set(_ROUTING_HELPER_RECONCILE_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_routing_helper_reconcile.cpp")
if(BUILD_TESTING AND EXISTS "${_ROUTING_HELPER_RECONCILE_TEST_SRC}")
    add_executable(test_routing_helper_reconcile test/cpp/test_routing_helper_reconcile.cpp)
    target_link_libraries(test_routing_helper_reconcile PRIVATE lemonade-server-core)
    # Measured 12 s: the scenario budget is the sum of eviction and reconcile
    # waits, so it drifts with routing constants rather than with this test.
    add_cpp_ci_test(RoutingHelperReconcileTest CI ON TIMEOUT 300
                    COMMAND test_routing_helper_reconcile)
endif()

# Launch command bookkeeping: the command recorded at spawn must keep describing
# the process currently held, so a restart replaces it and cleanup erases it.
set(_LAUNCH_COMMAND_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_launch_command.cpp")
if(BUILD_TESTING AND EXISTS "${_LAUNCH_COMMAND_TEST_SRC}")
    add_executable(test_launch_command test/cpp/test_launch_command.cpp)
    target_link_libraries(test_launch_command PRIVATE lemonade-server-core)
    add_cpp_ci_test(LaunchCommandTest CI ON COMMAND test_launch_command)
endif()

# What `lemonade launch pi` writes into pi's agent directory. The CLI sources
# are compiled in directly because the CLI is not a library.
set(_PI_PROFILE_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_pi_profile.cpp")
if(BUILD_TESTING AND EXISTS "${_PI_PROFILE_TEST_SRC}")
    add_executable(test_pi_profile
        test/cpp/test_pi_profile.cpp
        src/cpp/cli/agent_launcher.cpp
        src/cpp/cli/pi_profile.cpp
    )
    target_include_directories(test_pi_profile PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/include)
    target_link_libraries(test_pi_profile PRIVATE lemonade-server-core nlohmann_json::nlohmann_json)
    add_cpp_ci_test(PiProfileTest CI ON COMMAND test_pi_profile)
endif()

set(_MODEL_SYNC_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_model_sync_service.cpp")
if(BUILD_TESTING AND EXISTS "${_MODEL_SYNC_TEST_SRC}")
    add_executable(test_model_sync_service test/cpp/test_model_sync_service.cpp)
    target_link_libraries(test_model_sync_service PRIVATE lemonade-server-core)
    add_dependencies(test_model_sync_service copy_resources)

    include(CTest)
    add_cpp_ci_test(ModelSyncServiceTest CI ON COMMAND test_model_sync_service)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_thinksound_oracle.cpp")
    add_executable(test_thinksound_oracle test/cpp/test_thinksound_oracle.cpp)
    target_link_libraries(test_thinksound_oracle PRIVATE lemonade-server-core)
    add_cpp_ci_test(ThinkSoundOracleTest CI ON COMMAND test_thinksound_oracle)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_configured_acestep_openmoss_whispercpp.cpp")
    add_executable(test_configured_acestep_openmoss_whispercpp test/cpp/test_configured_acestep_openmoss_whispercpp.cpp)
    target_link_libraries(test_configured_acestep_openmoss_whispercpp PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfiguredAceStepOpenMossWhisperCppTest CI ON COMMAND test_configured_acestep_openmoss_whispercpp)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_configured_vllm_sdcpp_thenoise.cpp")
    add_executable(test_configured_vllm_sdcpp_thenoise test/cpp/test_configured_vllm_sdcpp_thenoise.cpp)
    target_link_libraries(test_configured_vllm_sdcpp_thenoise PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfiguredVllmSdCppTheNoiseTest CI ON COMMAND test_configured_vllm_sdcpp_thenoise)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_configured_cloud_flm_loom.cpp")
    add_executable(test_configured_cloud_flm_loom test/cpp/test_configured_cloud_flm_loom.cpp)
    target_link_libraries(test_configured_cloud_flm_loom PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfiguredCloudFlmLoomTest CI ON COMMAND test_configured_cloud_flm_loom)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_definition.cpp")
    add_executable(test_backend_definition test/cpp/test_backend_definition.cpp)
    target_compile_definitions(test_backend_definition PRIVATE LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_link_libraries(test_backend_definition PRIVATE lemonade-server-core)
    add_cpp_ci_test(BackendDefinitionTest CI ON COMMAND test_backend_definition)
endif()

if(BUILD_TESTING AND
   EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_definition_resources.cpp" AND
   EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/backend_definition_resource_files.h.in")
    lemon_backend_definition_resource_index(LEMON_DEFINITION_RESOURCE_INDEX
        ${LEMON_BACKEND_DEFINITION_SCHEMA}
        ${LEMON_BACKEND_DEFINITION_FILES})
    configure_file(test/cpp/backend_definition_resource_files.h.in
        "${CMAKE_CURRENT_BINARY_DIR}/test/include/backend_definition_resource_files.h" @ONLY)
    add_executable(test_backend_definition_resources test/cpp/test_backend_definition_resources.cpp)
    target_include_directories(test_backend_definition_resources PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}/include
        ${CMAKE_CURRENT_BINARY_DIR}/test/include)
    target_compile_definitions(test_backend_definition_resources PRIVATE
        LEMON_GENERATED_INCLUDE_DIR="${CMAKE_CURRENT_BINARY_DIR}/include"
        LEMON_CXX_LITERAL_BUDGET=${LEMON_CXX_LITERAL_BUDGET})
    add_cpp_ci_test(BackendDefinitionResourcesTest CI ON COMMAND test_backend_definition_resources)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_configured_planner.cpp")
    add_executable(test_configured_planner test/cpp/test_configured_planner.cpp)
    target_link_libraries(test_configured_planner PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfiguredPlannerTest CI ON COMMAND test_configured_planner)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_configured_execution.cpp")
    add_executable(test_configured_execution test/cpp/test_configured_execution.cpp)
    target_link_libraries(test_configured_execution PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfiguredExecutionTest CI ON COMMAND test_configured_execution)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_configured_llm_execution.cpp")
    add_executable(test_configured_llm_execution test/cpp/test_configured_llm_execution.cpp)
    target_link_libraries(test_configured_llm_execution PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfiguredRyzenAiExecutionTest CI ON COMMAND test_configured_llm_execution)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_configured_registration.cpp")
    add_executable(test_configured_registration test/cpp/test_configured_registration.cpp)
    target_link_libraries(test_configured_registration PRIVATE lemonade-server-core)
    add_cpp_ci_test(ConfiguredRegistrationTest CI ON COMMAND test_configured_registration)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_ryzenai_oracle.cpp")
    add_executable(test_ryzenai_oracle test/cpp/test_ryzenai_oracle.cpp)
    target_link_libraries(test_ryzenai_oracle PRIVATE lemonade-server-core)
    add_cpp_ci_test(RyzenAiOracleTest CI ON COMMAND test_ryzenai_oracle)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_kokoro_oracle.cpp")
    add_executable(test_kokoro_oracle test/cpp/test_kokoro_oracle.cpp)
    target_link_libraries(test_kokoro_oracle PRIVATE lemonade-server-core)
    add_cpp_ci_test(KokoroOracleTest CI ON COMMAND test_kokoro_oracle)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_moonshine_oracle.cpp")
    add_executable(test_moonshine_oracle test/cpp/test_moonshine_oracle.cpp)
    target_link_libraries(test_moonshine_oracle PRIVATE lemonade-server-core)
    add_cpp_ci_test(MoonshineOracleTest CI ON COMMAND test_moonshine_oracle)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_onnxruntime_oracle.cpp")
    add_executable(test_onnxruntime_oracle test/cpp/test_onnxruntime_oracle.cpp)
    target_link_libraries(test_onnxruntime_oracle PRIVATE lemonade-server-core)
    add_cpp_ci_test(OnnxRuntimeOracleTest CI ON COMMAND test_onnxruntime_oracle)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_trellis_oracle.cpp")
    add_executable(test_trellis_oracle test/cpp/test_trellis_oracle.cpp)
    target_link_libraries(test_trellis_oracle PRIVATE lemonade-server-core)
    add_cpp_ci_test(TrellisOracleTest CI ON COMMAND test_trellis_oracle)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_catalog.cpp")
    add_executable(test_backend_catalog test/cpp/test_backend_catalog.cpp)
    target_link_libraries(test_backend_catalog PRIVATE lemonade-server-core)
    add_cpp_ci_test(BackendCatalogTest CI ON COMMAND test_backend_catalog)
    add_cpp_ci_test(BackendCatalogLateBootstrapTest CI ON COMMAND test_backend_catalog --late)
    add_cpp_ci_test(BackendCatalogLateSchemaBootstrapTest CI ON COMMAND test_backend_catalog --late-schema)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/backend_catalog_http.py")
    add_cpp_ci_test(BackendCatalogHttpTest CI ON
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/backend_catalog_http.py $<TARGET_FILE:lemond>
        DEPENDS lemond)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/backend_schema_cli.py")
    add_cpp_ci_test(BackendSchemaCliTest CI ON
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/backend_schema_cli.py $<TARGET_FILE:lemonade>
        DEPENDS lemonade)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cli_repl_options.py")
    add_cpp_ci_test(CliReplOptionsTest CI ON
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/cli_repl_options.py $<TARGET_FILE:lemond> $<TARGET_FILE:lemonade>
        DEPENDS lemond lemonade)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_definition_v2_contract.cpp"
    AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_definition_v1_compat.cpp")
    add_executable(test_backend_definition_v2_contract test/cpp/test_backend_definition_v2_contract.cpp)
    target_include_directories(test_backend_definition_v2_contract PRIVATE src/cpp/server/backends/configured)
    target_compile_definitions(test_backend_definition_v2_contract PRIVATE
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_link_libraries(test_backend_definition_v2_contract PRIVATE lemonade-backend-definition-v2)
    add_cpp_ci_test(BackendDefinitionV2ContractTest CI ON COMMAND test_backend_definition_v2_contract)

    add_executable(test_backend_definition_v1_compat test/cpp/test_backend_definition_v1_compat.cpp)
    set(_v1_replay_sources)
    foreach(_stem hrx kokoro llamacpp moonshine onnxruntime ryzenai thinksound trellis)
        list(APPEND _v1_replay_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/resources/backends/${_stem}.json")
    endforeach()
    lemon_backend_definition_resource_index(LEMON_DEFINITION_RESOURCE_INDEX
        ${LEMON_BACKEND_DEFINITION_SCHEMA} ${_v1_replay_sources})
    configure_file(test/cpp/backend_definition_resource_files.h.in
        "${CMAKE_CURRENT_BINARY_DIR}/test/v1-compat/backend_definition_resource_files.h" @ONLY)
    target_include_directories(test_backend_definition_v1_compat PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/test/v1-compat)
    target_compile_definitions(test_backend_definition_v1_compat PRIVATE
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_link_libraries(test_backend_definition_v1_compat PRIVATE lemonade-server-core)
    add_cpp_ci_test(BackendDefinitionV1CompatTest CI ON COMMAND test_backend_definition_v1_compat)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_memory_report.cpp")
    add_executable(test_memory_report test/cpp/test_memory_report.cpp)
    target_link_libraries(test_memory_report PRIVATE lemonade-server-core lemonade-httplib)
    add_cpp_ci_test(MemoryReportTest CI ON COMMAND test_memory_report)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_definition_resolver_bounds.cpp")
    add_executable(test_backend_definition_resolver_bounds test/cpp/test_backend_definition_resolver_bounds.cpp)
    target_include_directories(test_backend_definition_resolver_bounds PRIVATE src/cpp/server/backends/configured)
    target_compile_definitions(test_backend_definition_resolver_bounds PRIVATE LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_link_libraries(test_backend_definition_resolver_bounds PRIVATE lemonade-backend-definition-v2)
    add_cpp_ci_test(BackendDefinitionResolverBoundsTest CI ON COMMAND test_backend_definition_resolver_bounds)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_definition_resolver.cpp")
    add_executable(test_backend_definition_resolver test/cpp/test_backend_definition_resolver.cpp)
    target_include_directories(test_backend_definition_resolver PRIVATE src/cpp/server/backends/configured)
    target_compile_definitions(test_backend_definition_resolver PRIVATE LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_link_libraries(test_backend_definition_resolver PRIVATE lemonade-backend-definition-v2)
    add_cpp_ci_test(BackendDefinitionResolverTest CI ON COMMAND test_backend_definition_resolver)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_definition_resolver_diagnostics.cpp")
    add_executable(test_backend_definition_resolver_diagnostics test/cpp/test_backend_definition_resolver_diagnostics.cpp)
    target_include_directories(test_backend_definition_resolver_diagnostics PRIVATE src/cpp/server/backends/configured)
    target_compile_definitions(test_backend_definition_resolver_diagnostics PRIVATE LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_link_libraries(test_backend_definition_resolver_diagnostics PRIVATE lemonade-backend-definition-v2)
    add_cpp_ci_test(BackendDefinitionResolverDiagnosticsTest CI ON COMMAND test_backend_definition_resolver_diagnostics)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_definition_descriptor.cpp"
    AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/backend_definition_descriptor_peer.cpp"
    AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/backend_definition_v2_descriptor.h.in")
    lemon_backend_descriptor_v2_initializer(LEMON_TEST_V2_DESCRIPTOR v2_fixture "fixture_resolved_definition()")
    set(_v2_fixture "${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/backend-v2/llamacpp.example.json")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_v2_fixture}")
    _lemon_embedded_definition(LEMON_TEST_V2_SOURCE k_fixture_source "${_v2_fixture}")
    configure_file(test/cpp/backend_definition_v2_descriptor.h.in
        "${CMAKE_CURRENT_BINARY_DIR}/include/backend_definition_v2_descriptor.h" @ONLY)
    add_executable(test_backend_definition_descriptor
        test/cpp/test_backend_definition_descriptor.cpp test/cpp/backend_definition_descriptor_peer.cpp)
    target_compile_definitions(test_backend_definition_descriptor PRIVATE
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures"
        LEMON_PRODUCTION_DEFINITIONS="${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/resources/backends")
    target_link_libraries(test_backend_definition_descriptor PRIVATE lemonade-backend-definition-v2)
    add_cpp_ci_test(BackendDefinitionDescriptorTest CI ON COMMAND test_backend_definition_descriptor)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_definition_exports.cpp")
    add_executable(test_backend_definition_exports
        test/cpp/test_backend_definition_exports.cpp
        src/cpp/server/backends/configured/backend_definition_exports.cpp)
    target_compile_definitions(test_backend_definition_exports PRIVATE
        LEMON_BACKEND_EXPORT_TESTING
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_include_directories(test_backend_definition_exports PRIVATE src/cpp/server/backends/configured)
    target_link_libraries(test_backend_definition_exports PRIVATE lemonade-backend-definition-v2)
    add_cpp_ci_test(BackendDefinitionExportsTest CI ON COMMAND test_backend_definition_exports)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_hook_abi.cpp")
    add_executable(test_backend_hook_abi test/cpp/test_backend_hook_abi.cpp)
    target_compile_definitions(test_backend_hook_abi PRIVATE
        LEMONADE_TYPED_HOOK_TEST LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_include_directories(test_backend_hook_abi PRIVATE src/cpp/server/backends/configured)
    target_link_libraries(test_backend_hook_abi PRIVATE lemonade-typed-hook-test lemonade-server-core)
    add_cpp_ci_test(BackendHookAbiTest CI ON COMMAND test_backend_hook_abi)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_definition_mutable_policy.cpp")
    add_executable(test_backend_definition_mutable_policy
        test/cpp/test_backend_definition_mutable_policy.cpp
        src/cpp/server/backends/configured/backend_definition_authorization.cpp
        src/cpp/server/backends/configured/backend_definition_exports.cpp)
    target_compile_definitions(test_backend_definition_mutable_policy PRIVATE
        LEMON_BACKEND_EXPORT_TESTING
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_include_directories(test_backend_definition_mutable_policy PRIVATE src/cpp/server/backends/configured)
    target_link_libraries(test_backend_definition_mutable_policy PRIVATE lemonade-backend-definition-v2)
    add_cpp_ci_test(BackendDefinitionMutablePolicyTest CI ON COMMAND test_backend_definition_mutable_policy)
endif()

if(BUILD_TESTING)
    add_executable(test_backend_definition_builtin_authorization
        test/cpp/test_backend_definition_builtin_authorization.cpp
        src/cpp/server/backends/configured/backend_definition_authorization.cpp
        src/cpp/server/backends/configured/backend_definition_exports.cpp)
    target_compile_definitions(test_backend_definition_builtin_authorization PRIVATE
        LEMON_BACKEND_EXPORT_TESTING
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_include_directories(test_backend_definition_builtin_authorization PRIVATE src/cpp/server/backends/configured)
    target_link_libraries(test_backend_definition_builtin_authorization PRIVATE lemonade-server-core lemonade-backend-definition-execution)
    add_cpp_ci_test(BackendDefinitionBuiltinAuthorizationTest CI ON COMMAND test_backend_definition_builtin_authorization)

    add_executable(test_backend_definition_owner_graph
        test/cpp/test_backend_definition_owner_graph.cpp
        src/cpp/server/backends/configured/backend_definition_authorization.cpp
        src/cpp/server/backends/configured/backend_definition_exports.cpp)
    target_compile_definitions(test_backend_definition_owner_graph PRIVATE
        LEMON_BACKEND_EXPORT_TESTING
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_include_directories(test_backend_definition_owner_graph PRIVATE src/cpp/server/backends/configured)
    target_link_libraries(test_backend_definition_owner_graph PRIVATE lemonade-backend-definition-v2)
    add_cpp_ci_test(BackendDefinitionOwnerGraphTest CI ON COMMAND test_backend_definition_owner_graph)
endif()

if(BUILD_TESTING)
    add_executable(test_backend_definition_authorization
        test/cpp/test_backend_definition_authorization.cpp
        src/cpp/server/backends/configured/backend_definition_authorization.cpp
        src/cpp/server/backends/configured/backend_definition_exports.cpp)
    target_compile_definitions(test_backend_definition_authorization PRIVATE
        LEMON_BACKEND_EXPORT_TESTING
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_include_directories(test_backend_definition_authorization PRIVATE src/cpp/server/backends/configured)
    target_link_libraries(test_backend_definition_authorization PRIVATE lemonade-backend-definition-v2)
    add_cpp_ci_test(BackendDefinitionAuthorizationTest CI ON COMMAND test_backend_definition_authorization)
endif()

if(BUILD_TESTING)
    foreach(_suite admission invalidation admission_bounds)
        add_executable(test_backend_catalog_${_suite}
            test/cpp/test_backend_catalog_${_suite}.cpp
            src/cpp/server/backends/configured/backend_definition_authorization.cpp
            src/cpp/server/backends/configured/backend_definition_exports.cpp)
        target_compile_definitions(test_backend_catalog_${_suite} PRIVATE
            LEMON_BACKEND_EXPORT_TESTING
            LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
        target_include_directories(test_backend_catalog_${_suite} PRIVATE src/cpp/server/backends/configured)
        target_link_libraries(test_backend_catalog_${_suite} PRIVATE lemonade-server-core)
        add_cpp_ci_test(BackendCatalog_${_suite}Test CI ON COMMAND test_backend_catalog_${_suite})
    endforeach()
endif()

if(BUILD_TESTING)
    add_cpp_ci_test(BackendCatalogNegotiationTest CI ON
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/backend_catalog_negotiation.py $<TARGET_FILE:lemond>
        DEPENDS lemond)
endif()

if(BUILD_TESTING)
    foreach(_suite execution execution_bounds execution_boundary)
        add_executable(test_backend_definition_${_suite}
            test/cpp/test_backend_definition_${_suite}.cpp
            src/cpp/server/backend_operation_data.cpp
            src/cpp/server/backends/backend_option_contract.cpp
            src/cpp/server/backends/configured/backend_definition_authorization.cpp
            src/cpp/server/backends/configured/backend_definition_exports.cpp)
        target_compile_definitions(test_backend_definition_${_suite} PRIVATE
            LEMON_BACKEND_EXPORT_TESTING
            LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
        target_include_directories(test_backend_definition_${_suite} PRIVATE src/cpp/server/backends/configured)
        target_compile_definitions(test_backend_definition_${_suite} PRIVATE LEMONADE_BINDING_TEST)
        target_link_libraries(test_backend_definition_${_suite} PRIVATE lemonade-binding-test)
    endforeach()
    add_cpp_ci_test(BackendDefinitionExecutionTest CI ON COMMAND test_backend_definition_execution)
    add_cpp_ci_test(BackendDefinitionExecutionBoundsTest CI ON COMMAND test_backend_definition_execution_bounds)
    add_cpp_ci_test(BackendDefinitionExecutionBoundaryTest CI ON COMMAND test_backend_definition_execution_boundary)
endif()

if(BUILD_TESTING AND CMAKE_NM AND NOT MSVC)
    add_cpp_ci_test(BackendDefinitionExecutionPurityTest CI ON
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/backend_execution_purity.py
            --nm ${CMAKE_NM} --library $<TARGET_FILE:lemonade-backend-definition-execution>
            --binder $<TARGET_FILE:lemonade-backend-definition-binding>
            --registry $<TARGET_FILE:lemonade-backend-typed-hooks>
            --authority $<TARGET_FILE:lemonade-backend-definition-v2>
        DEPENDS lemonade-backend-definition-execution lemonade-backend-definition-binding lemonade-backend-typed-hooks)
endif()

if(BUILD_TESTING)
    add_cpp_ci_test(BackendConformanceUnitTest CI ON
        COMMAND ${Python3_EXECUTABLE} -B -m unittest
            test.test_backend_conformance_definitions test.test_backend_conformance_levels
            test.test_backend_conformance_gpu
        DEPENDS lemond)
    set_tests_properties(BackendConformanceUnitTest PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_cpp_ci_test(BackendConformanceHttpTest CI ON
            COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/test/backend_conformance_http.py $<TARGET_FILE:lemond>
            DEPENDS lemond)
    endif()
endif()

if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(test_llamacpp_oracle_transport test/cpp/test_llamacpp_oracle_transport.cpp)
    target_compile_definitions(test_llamacpp_oracle_transport PRIVATE
        LEMON_ORACLE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/llamacpp-oracle")
    target_link_libraries(test_llamacpp_oracle_transport PRIVATE lemonade-server-core)
    add_cpp_ci_test(LlamaCppOracleTransportTest CI ON COMMAND test_llamacpp_oracle_transport)
endif()


if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_definition_binding.cpp")
    add_library(lemonade-binding-test STATIC
        src/cpp/server/backends/configured/backend_definition_binding.cpp
        src/cpp/server/backends/configured/backend_definition_execution.cpp
        src/cpp/server/backends/configured/backend_execution_expression.cpp
        src/cpp/server/backends/configured/backend_execution_hooks.cpp
        src/cpp/server/backends/configured/backend_execution_program.cpp)
    target_compile_definitions(lemonade-binding-test PRIVATE LEMONADE_BINDING_TEST)
    target_link_libraries(lemonade-binding-test PUBLIC lemonade-backend-definition-v2)
    foreach(_suite binding binding_bounds binding_boundary)
        add_executable(test_backend_definition_${_suite}
            test/cpp/test_backend_definition_${_suite}.cpp
            src/cpp/server/backends/configured/backend_definition_authorization.cpp
            src/cpp/server/backends/configured/backend_definition_exports.cpp)
        target_compile_definitions(test_backend_definition_${_suite} PRIVATE
            LEMON_BACKEND_EXPORT_TESTING LEMONADE_BINDING_TEST LEMONADE_TYPED_HOOK_TEST
            LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
        target_include_directories(test_backend_definition_${_suite} PRIVATE src/cpp/server/backends/configured)
        target_link_libraries(test_backend_definition_${_suite} PRIVATE
            lemonade-binding-test lemonade-typed-hook-test lemonade-server-core)
    endforeach()
    add_cpp_ci_test(BackendDefinitionBindingTest CI ON COMMAND test_backend_definition_binding
        DEPENDS test_backend_definition_binding lemonade-backend-definition-binding lemonade-backend-typed-hooks)
    add_cpp_ci_test(BackendDefinitionBindingBoundsTest CI ON COMMAND test_backend_definition_binding_bounds
        DEPENDS test_backend_definition_binding_bounds lemonade-backend-definition-binding)
    add_cpp_ci_test(BackendDefinitionBindingBoundaryTest CI ON COMMAND test_backend_definition_binding_boundary
        DEPENDS test_backend_definition_binding_boundary lemonade-backend-definition-binding lemonade-backend-definition-execution)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_definition_runner.cpp")
    foreach(_suite definition_runner runtime_services runtime_boundary)
        add_executable(test_backend_${_suite}
            test/cpp/test_backend_${_suite}.cpp
            src/cpp/server/backends/configured/backend_definition_authorization.cpp
            src/cpp/server/backends/configured/backend_definition_exports.cpp)
        target_compile_definitions(test_backend_${_suite} PRIVATE
            LEMON_BACKEND_EXPORT_TESTING LEMONADE_BINDING_TEST LEMONADE_RUNTIME_TEST LEMONADE_TYPED_HOOK_TEST
            LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
        target_include_directories(test_backend_${_suite} PRIVATE src/cpp/server/backends/configured)
        target_link_libraries(test_backend_${_suite} PRIVATE lemonade-binding-test lemonade-typed-hook-test lemonade-server-core)
    endforeach()
    add_cpp_ci_test(BackendDefinitionRunnerTest CI ON COMMAND test_backend_definition_runner
        DEPENDS test_backend_definition_runner lemonade-backend-definition-binding lemonade-backend-typed-hooks)
    add_cpp_ci_test(BackendRuntimeServicesTest CI ON COMMAND test_backend_runtime_services
        DEPENDS test_backend_runtime_services lemonade-backend-definition-binding lemonade-backend-typed-hooks)
    add_cpp_ci_test(BackendRuntimeBoundaryTest CI ON COMMAND test_backend_runtime_boundary
        DEPENDS test_backend_runtime_boundary lemonade-backend-definition-binding lemonade-backend-definition-execution)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_llamacpp_v2_oracle.cpp")
    foreach(_view linux_x64 linux_arm64 windows_x64 macos_arm64 deliberate_diff)
        if(_view STREQUAL "deliberate_diff")
            set(_target test_llamacpp_v2_deliberate_diff)
            set(_test LlamaCppV2DeliberateDiffTest)
        else()
            set(_target test_llamacpp_v2_oracle_${_view})
            set(_test LlamaCppV2Oracle_${_view}Test)
        endif()
        add_executable(${_target} test/cpp/test_llamacpp_v2_oracle.cpp
            src/cpp/server/backends/configured/backend_definition_authorization.cpp
            src/cpp/server/backends/configured/backend_definition_exports.cpp)
        target_compile_definitions(${_target} PRIVATE
            LEMON_BACKEND_EXPORT_TESTING LEMONADE_BINDING_TEST LEMONADE_RUNTIME_TEST LEMONADE_TYPED_HOOK_TEST
            LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
        if(NOT _view STREQUAL "deliberate_diff")
            target_compile_definitions(${_target} PRIVATE LEMON_V2_ORACLE_VIEW="${_view}")
        endif()
        target_include_directories(${_target} PRIVATE src/cpp/server/backends/configured)
        target_link_libraries(${_target} PRIVATE lemonade-binding-test lemonade-typed-hook-test lemonade-server-core)
        add_cpp_ci_test(${_test} CI ON COMMAND ${_target}
            DEPENDS ${_target} lemonade-backend-definition-binding lemonade-backend-typed-hooks)
    endforeach()
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_llamacpp_v2_upstream_launch.cpp")
    add_executable(test_llamacpp_v2_upstream_launch test/cpp/test_llamacpp_v2_upstream_launch.cpp
        src/cpp/server/backends/configured/backend_definition_authorization.cpp
        src/cpp/server/backends/configured/backend_definition_exports.cpp)
    target_compile_definitions(test_llamacpp_v2_upstream_launch PRIVATE
        LEMON_BACKEND_EXPORT_TESTING LEMONADE_BINDING_TEST LEMONADE_RUNTIME_TEST LEMONADE_TYPED_HOOK_TEST
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_include_directories(test_llamacpp_v2_upstream_launch PRIVATE src/cpp/server/backends/configured)
    target_link_libraries(test_llamacpp_v2_upstream_launch PRIVATE lemonade-binding-test lemonade-typed-hook-test lemonade-server-core)
    add_cpp_ci_test(LlamaCppV2UpstreamLaunchTest CI ON COMMAND test_llamacpp_v2_upstream_launch
        DEPENDS test_llamacpp_v2_upstream_launch lemonade-backend-definition-binding lemonade-backend-typed-hooks)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_catalog_execution.cpp")
    foreach(_suite execution accounting publication)
        add_executable(test_backend_catalog_${_suite}
            test/cpp/test_backend_catalog_${_suite}.cpp
            src/cpp/server/backends/configured/backend_definition_authorization.cpp
            src/cpp/server/backends/configured/backend_definition_exports.cpp)
        target_compile_definitions(test_backend_catalog_${_suite} PRIVATE
            LEMON_BACKEND_EXPORT_TESTING LEMONADE_BINDING_TEST LEMONADE_RUNTIME_TEST LEMONADE_TYPED_HOOK_TEST
            LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
        target_include_directories(test_backend_catalog_${_suite} PRIVATE
            src/cpp/server/backends src/cpp/server/backends/configured)
        target_link_libraries(test_backend_catalog_${_suite} PRIVATE
            lemonade-binding-test lemonade-typed-hook-test lemonade-server-core)
    endforeach()
    add_cpp_ci_test(BackendCatalogExecutionTest CI ON COMMAND test_backend_catalog_execution
        DEPENDS test_backend_catalog_execution lemonade-backend-definition-binding lemonade-backend-typed-hooks)
    add_cpp_ci_test(BackendCatalogAccountingTest CI ON COMMAND test_backend_catalog_accounting
        DEPENDS test_backend_catalog_accounting lemonade-backend-definition-binding lemonade-backend-definition-execution)
    add_cpp_ci_test(BackendCatalogPublicationTest CI ON COMMAND test_backend_catalog_publication
        DEPENDS test_backend_catalog_publication lemonade-backend-definition-binding lemonade-backend-definition-execution)
endif()

if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/test_backend_builtin_source_cache.cpp")
    set(_cache_include "${CMAKE_CURRENT_BINARY_DIR}/test/source-cache")
    file(MAKE_DIRECTORY "${_cache_include}")
    set(_cache_fixture "${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/backend-v2/source_cache.json")
    lemon_backend_definition_resources(LEMON_DEFINITION_RESOURCES
        ${LEMON_BACKEND_DEFINITION_SCHEMA} ${LEMON_BACKEND_DEFINITION_FILES} "${_cache_fixture}")
    configure_file(src/cpp/server/backends/configured/backend_definition_resources.h.in
        "${_cache_include}/backend_definition_resources.h" @ONLY)
    lemon_backend_builtin_source_resources(_cache_resources ${LEMON_BACKEND_DEFINITION_FILES} "${_cache_fixture}")
    file(WRITE "${_cache_include}/backend_builtin_source_resources.h" "${_cache_resources}")
    lemon_backend_descriptor_dispatch(_cache_descriptor source_cache_fixture source-cache-fixture "${_cache_fixture}")
    file(WRITE "${_cache_include}/backend_builtin_source_test_descriptor.h"
        "#pragma once\n#include \"lemon/backends/configured/backend_builtin_sources.h\"\n#include \"lemon/backends/configured/backend_definition_descriptor.h\"\n${_cache_descriptor}")
    string(APPEND LEMON_FACTORY_INCLUDES "#include \"backend_builtin_source_test_descriptor.h\"\n")
    lemon_backend_registration_seed(_cache_includes _cache_seed _cache_capability source_cache_fixture "${_cache_fixture}")
    string(APPEND LEMON_FACTORY_ENTRIES "${_cache_seed}")
    configure_file(src/cpp/server/backends/backend_factories_generated.h.in
        "${_cache_include}/backend_factories_generated.h" @ONLY)
    add_library(lemonade-source-cache-test-base STATIC
        $<FILTER:$<TARGET_OBJECTS:lemonade-server-core>,EXCLUDE,(backend_builtin_seeds|backend_catalog_admission).cpp.(o|obj)$>)
    target_link_libraries(lemonade-source-cache-test-base PUBLIC
        $<TARGET_GENEX_EVAL:lemonade-server-core,$<TARGET_PROPERTY:lemonade-server-core,INTERFACE_LINK_LIBRARIES>>)
    add_executable(test_backend_builtin_source_cache
        test/cpp/test_backend_builtin_source_cache.cpp
        test/cpp/backend_builtin_source_cache_peer.cpp
        src/cpp/server/backends/backend_builtin_seeds.cpp
        src/cpp/server/backends/configured/backend_builtin_sources.cpp
        src/cpp/server/backends/configured/backend_catalog_admission.cpp)
    target_include_directories(test_backend_builtin_source_cache BEFORE PRIVATE "${_cache_include}")
    target_include_directories(test_backend_builtin_source_cache PRIVATE src/cpp/server/backends src/cpp/server/backends/configured)
    target_compile_definitions(test_backend_builtin_source_cache PRIVATE
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_link_libraries(test_backend_builtin_source_cache PRIVATE lemonade-source-cache-test-base lemonade-test-isolation)
    add_executable(test_backend_builtin_source_data
        test/cpp/test_backend_builtin_source_cache.cpp
        test/cpp/backend_builtin_source_cache_peer.cpp
        src/cpp/server/backends/configured/backend_builtin_sources.cpp)
    target_include_directories(test_backend_builtin_source_data BEFORE PRIVATE "${_cache_include}")
    target_include_directories(test_backend_builtin_source_data PRIVATE src/cpp/server/backends src/cpp/server/backends/configured)
    target_compile_definitions(test_backend_builtin_source_data PRIVATE LEMON_SOURCE_CACHE_DATA_ONLY)
    target_link_libraries(test_backend_builtin_source_data PRIVATE lemonade-backend-definition-v2)
    foreach(_order source peer)
        add_cpp_ci_test(BackendBuiltinSourceDataTest_${_order} CI ON
            COMMAND test_backend_builtin_source_data ${_order}
            DEPENDS test_backend_builtin_source_data)
    endforeach()
    foreach(_order source peer freeze seeds registrations public-fallback)
        add_cpp_ci_test(BackendBuiltinSourceCacheTest_${_order} CI ON
            COMMAND test_backend_builtin_source_cache ${_order}
            DEPENDS test_backend_builtin_source_cache)
    endforeach()
endif()

if(BUILD_TESTING)
    add_executable(test_llamacpp_v2_production_switch
        test/cpp/test_llamacpp_v2_production_switch.cpp
        src/cpp/server/backends/configured/backend_definition_authorization.cpp
        src/cpp/server/backends/configured/backend_definition_exports.cpp)
    target_compile_definitions(test_llamacpp_v2_production_switch PRIVATE
        LEMON_BACKEND_EXPORT_TESTING LEMONADE_BINDING_TEST LEMONADE_RUNTIME_TEST LEMONADE_TYPED_HOOK_TEST
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures"
        LEMON_PRODUCTION_DEFINITIONS="${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/resources/backends")
    target_include_directories(test_llamacpp_v2_production_switch PRIVATE
        src/cpp/server/backends src/cpp/server/backends/configured)
    target_link_libraries(test_llamacpp_v2_production_switch PRIVATE
        lemonade-binding-test lemonade-typed-hook-test lemonade-server-core lemonade-test-isolation)
    add_cpp_ci_test(LlamaCppV2ProductionSwitchTest CI ON COMMAND test_llamacpp_v2_production_switch)
endif()

if(BUILD_TESTING)
    add_executable(test_external_fake_engine test/cpp/external_fake_engine.cpp)
    target_link_libraries(test_external_fake_engine PRIVATE lemonade-httplib nlohmann_json::nlohmann_json lemonade-digest-crypto)
    add_executable(test_llamacpp_external_fork
        test/cpp/test_llamacpp_external_fork.cpp
        src/cpp/server/backends/configured/backend_definition_authorization.cpp
        src/cpp/server/backends/configured/backend_definition_exports.cpp)
    target_compile_definitions(test_llamacpp_external_fork PRIVATE
        LEMON_BACKEND_EXPORT_TESTING
        LEMON_FAKE_ENGINE="$<TARGET_FILE:test_external_fake_engine>"
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_include_directories(test_llamacpp_external_fork PRIVATE
        src/cpp/server/backends src/cpp/server/backends/configured ${CMAKE_CURRENT_BINARY_DIR}/include)
    target_link_libraries(test_llamacpp_external_fork PRIVATE lemonade-server-core)
    add_cpp_ci_test(LlamaCppExternalForkTest CI ON
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/llamacpp_external_fork.py
            --build ${CMAKE_CURRENT_BINARY_DIR}
            --out "${CMAKE_CURRENT_BINARY_DIR}/test-scratch/llamacpp-external-fork/out"
            --scratch "${CMAKE_CURRENT_BINARY_DIR}/test-scratch/llamacpp-external-fork/work"
        DEPENDS test_llamacpp_external_fork test_external_fake_engine lemond)
endif()

if(BUILD_TESTING)
    add_cpp_ci_test(LlamaCppProductionForkTest CI ON
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/llamacpp_production_fork.py
            --build "${CMAKE_CURRENT_BINARY_DIR}"
            --out "${CMAKE_CURRENT_BINARY_DIR}/test-scratch/llamacpp-production-fork/out"
            --scratch "${CMAKE_CURRENT_BINARY_DIR}/test-scratch/llamacpp-production-fork/work"
        DEPENDS lemond lemonade test_external_fake_engine)
endif()

if(BUILD_TESTING)
    add_executable(test_container_manager test/cpp/test_container_manager.cpp)
    target_link_libraries(test_container_manager PRIVATE lemonade-server-core)
    add_cpp_ci_test(ContainerManagerTest CI ON COMMAND test_container_manager
        DEPENDS test_container_manager)
    set_tests_properties(ContainerManagerTest PROPERTIES TIMEOUT 60)
endif()

if(BUILD_TESTING)
    add_executable(test_container_definition_v2
        test/cpp/test_container_definition_v2.cpp
        src/cpp/server/backends/configured/backend_definition_authorization.cpp
        src/cpp/server/backends/configured/backend_definition_exports.cpp)
    target_compile_definitions(test_container_definition_v2 PRIVATE
        LEMON_BACKEND_EXPORT_TESTING LEMONADE_BINDING_TEST LEMONADE_TYPED_HOOK_TEST
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
    target_include_directories(test_container_definition_v2 PRIVATE
        src/cpp/server/backends src/cpp/server/backends/configured)
    target_link_libraries(test_container_definition_v2 PRIVATE
        lemonade-binding-test lemonade-typed-hook-test lemonade-server-core)
    add_cpp_ci_test(ContainerDefinitionV2Test CI ON COMMAND test_container_definition_v2
        DEPENDS test_container_definition_v2)
    set_tests_properties(ContainerDefinitionV2Test PROPERTIES TIMEOUT 60)
endif()

if(BUILD_TESTING)
    lemon_backend_registration_seed(_gufo_parity_includes _gufo_parity_seed _gufo_parity_capability
        gufo "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/resources/backends/gufo.json")
    string(REPLACE "&lemon::backends::gufo::descriptor" "nullptr" _gufo_parity_capability "${_gufo_parity_capability}")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/include/gufo_parity_capabilities.h"
        "#pragma once\n#include \"lemon/backends/backend_descriptor.h\"\n#include \"lemon/server_capabilities.h\"\nnamespace lemon::backends {\nstruct GufoParityCapability { const BackendDescriptor* descriptor; uint32_t mask; };\ninline const GufoParityCapability k_gufo_parity_capabilities[] = {\n${_gufo_parity_capability}};\n}\n")
    add_executable(test_container_execution
        test/cpp/test_container_execution.cpp
        src/cpp/server/backends/configured/backend_definition_authorization.cpp
        src/cpp/server/backends/configured/backend_definition_exports.cpp)
    target_compile_definitions(test_container_execution PRIVATE
        LEMON_BACKEND_EXPORT_TESTING LEMONADE_BINDING_TEST LEMONADE_TYPED_HOOK_TEST
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures"
        LEMON_CONTAINER_EXECUTION_SCRATCH="${CMAKE_CURRENT_BINARY_DIR}/test-scratch/container-execution")
    target_include_directories(test_container_execution PRIVATE
        src/cpp/server/backends src/cpp/server/backends/configured)
    target_link_libraries(test_container_execution PRIVATE
        lemonade-binding-test lemonade-typed-hook-test lemonade-server-core)
    add_cpp_ci_test(ContainerExecutionTest CI ON COMMAND test_container_execution
        DEPENDS test_container_execution)
    set_tests_properties(ContainerExecutionTest PROPERTIES TIMEOUT 60)
endif()

if(BUILD_TESTING)
    add_executable(test_container_prerequisites
        test/cpp/test_container_prerequisites.cpp
        src/cpp/server/backends/configured/backend_definition_authorization.cpp
        src/cpp/server/backends/configured/backend_definition_exports.cpp)
    target_compile_definitions(test_container_prerequisites PRIVATE
        LEMON_BACKEND_EXPORT_TESTING LEMONADE_BINDING_TEST LEMONADE_TYPED_HOOK_TEST
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures"
        LEMON_PREREQUISITE_SCRATCH="${CMAKE_CURRENT_BINARY_DIR}/test-scratch/container-prerequisites")
    target_include_directories(test_container_prerequisites PRIVATE
        src/cpp/server/backends src/cpp/server/backends/configured)
    target_link_libraries(test_container_prerequisites PRIVATE
        lemonade-binding-test lemonade-typed-hook-test lemonade-server-core)
    add_cpp_ci_test(ContainerPrerequisiteTest CI ON COMMAND test_container_prerequisites
        DEPENDS test_container_prerequisites)
    set_tests_properties(ContainerPrerequisiteTest PROPERTIES TIMEOUT 60)
endif()

if(BUILD_TESTING)
    add_executable(test_container_contracts
        test/cpp/test_container_contracts.cpp
        src/cpp/server/backends/configured/backend_definition_authorization.cpp
        src/cpp/server/backends/configured/backend_definition_exports.cpp)
    target_compile_definitions(test_container_contracts PRIVATE
        LEMON_BACKEND_EXPORT_TESTING LEMONADE_BINDING_TEST LEMONADE_TYPED_HOOK_TEST
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures"
        LEMON_LOAD_LOG_SCRATCH="${CMAKE_CURRENT_BINARY_DIR}/test-scratch/container-load-log"
        LEMON_DIAGNOSTICS_SCRATCH="${CMAKE_CURRENT_BINARY_DIR}/test-scratch/container-diagnostics")
    target_include_directories(test_container_contracts PRIVATE
        src/cpp/server/backends src/cpp/server/backends/configured)
    target_link_libraries(test_container_contracts PRIVATE
        lemonade-binding-test lemonade-typed-hook-test lemonade-server-core)
    add_cpp_ci_test(ContainerContractsTest CI ON COMMAND test_container_contracts
        DEPENDS test_container_contracts)
    set_tests_properties(ContainerContractsTest PROPERTIES TIMEOUT 60)
endif()

if(BUILD_TESTING)
    set(_production_capabilities "#pragma once\n#include \"lemon/backends/backend_descriptor.h\"\n#include \"lemon/server_capabilities.h\"\nnamespace lemon::backends {\ninline uint32_t container_production_capability(const std::string& id) {\n")
    file(GLOB _production_parity_files CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/server/backends/configured/reviewed_container_owners/*.json")
    foreach(_file IN LISTS _production_parity_files)
        get_filename_component(_id "${_file}" NAME_WE)
        string(REPLACE "-" "_" _stem "${_id}")
        if(_id STREQUAL "halobox" OR _id STREQUAL "nathanw")
            set(_stem llamacpp)
        endif()
        lemon_backend_registration_seed(_includes _seed _capability ${_stem}
            "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp/resources/backends/${_id}.json")
        string(REGEX REPLACE "\\{ [^,]+, ([^}]+) \\}," "return \\1;" _mask "${_capability}")
        string(APPEND _production_capabilities "    if (id == \"${_id}\") { ${_mask} }\n")
    endforeach()
    string(APPEND _production_capabilities "    throw std::invalid_argument(\"Unknown production capability\");\n}\n}\n")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/include/container_production_capabilities.h" "${_production_capabilities}")
    add_executable(test_container_production
        test/cpp/test_container_production.cpp
        src/cpp/server/backends/configured/backend_definition_authorization.cpp
        src/cpp/server/backends/configured/backend_definition_exports.cpp)
    target_compile_definitions(test_container_production PRIVATE
        LEMON_BACKEND_EXPORT_TESTING LEMONADE_BINDING_TEST LEMONADE_TYPED_HOOK_TEST
        LEMON_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures"
        LEMON_PARITY_SCRATCH="${CMAKE_CURRENT_BINARY_DIR}/test-scratch/container-production-parity"
        LEMON_PRODUCTION_CONTRACTS_SCRATCH="${CMAKE_CURRENT_BINARY_DIR}/test-scratch/container-production-contracts")
    target_include_directories(test_container_production PRIVATE
        src/cpp/server/backends src/cpp/server/backends/configured)
    target_link_libraries(test_container_production PRIVATE
        lemonade-binding-test lemonade-typed-hook-test lemonade-server-core)
    foreach(_file IN LISTS _production_parity_files)
        get_filename_component(_id "${_file}" NAME_WE)
        add_cpp_ci_test(ContainerProductionParity_${_id} CI ON
            COMMAND test_container_production "${_id}" DEPENDS test_container_production)
        set_tests_properties(ContainerProductionParity_${_id} PROPERTIES TIMEOUT 60)
        if(_id STREQUAL "halobox" OR _id STREQUAL "nathanw")
            add_cpp_ci_test(ContainerProductionSelector_${_id} CI ON
                COMMAND test_container_production --selector "${_id}" DEPENDS test_container_production)
            set_tests_properties(ContainerProductionSelector_${_id} PROPERTIES TIMEOUT 60)
        endif()
    endforeach()
endif()

if(BUILD_TESTING)
    target_compile_definitions(test_container_production PRIVATE
        LEMON_CONTAINER_CONTRACTS_SCRATCH="${CMAKE_CURRENT_BINARY_DIR}/test-scratch/container-pre-install")
    add_cpp_ci_test(ContainerPreInstallRefusalTest CI ON COMMAND test_container_production --pre-install
        DEPENDS test_container_production)
    set_tests_properties(ContainerPreInstallRefusalTest PROPERTIES TIMEOUT 60)
endif()

if(BUILD_TESTING)
    add_cpp_ci_test(ContainerCheckpointFallbackTest CI ON COMMAND test_container_production --checkpoint
        DEPENDS test_container_production)
    set_tests_properties(ContainerCheckpointFallbackTest PROPERTIES TIMEOUT 60)
endif()
