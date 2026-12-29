cmake_minimum_required(VERSION 3.25.1)
project(LemonadeNexusClientSDK LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
if(MSVC)
    add_compile_options(/MP)
endif()
# Lemonade's build rules live here so the vendored tree stays upstream.
set(NEXUS_SDK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../src/LemonadeNexusSDK" CACHE PATH "Vendored Nexus SDK")
get_filename_component(NEXUS_SDK_ROOT "${NEXUS_SDK_ROOT}" ABSOLUTE)
set(NEXUS_SDK_PROJECT "${NEXUS_SDK_ROOT}/projects/LemonadeNexusSDK")
list(APPEND CMAKE_MODULE_PATH "${NEXUS_SDK_ROOT}/cmake")
if(CMAKE_VERSION VERSION_GREATER_EQUAL 4.0 AND NOT DEFINED CMAKE_POLICY_VERSION_MINIMUM)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
endif()
include("${NEXUS_SDK_ROOT}/cmake/libraries/openssl.cmake")
include(libraries/nlohmann_json.cmake)
include(libraries/spdlog.cmake)
# Reuse Lemonade's system cpp-httplib detection on Linux; otherwise use the
# vendored SDK module (reusing FETCHCONTENT_SOURCE_DIR_HTTPLIB when provided).
add_library(nexus-httplib INTERFACE)
set(_nexus_httplib_resolved FALSE)
if(NOT APPLE AND NOT WIN32)
    include("${CMAKE_CURRENT_SOURCE_DIR}/../DetectSystemHttplib.cmake")
    detect_system_httplib(0.26.0)
    if(HTTPLIB_FOUND)
        if(NOT HTTPLIB_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)")
            message(FATAL_ERROR "cpp-httplib: version '${HTTPLIB_VERSION}' is not major.minor.patch")
        endif()
        math(EXPR _nexus_httplib_ver "${CMAKE_MATCH_1} * 100000 + ${CMAKE_MATCH_2} * 1000 + ${CMAKE_MATCH_3}")
        if(HTTPLIB_INCLUDE_DIRS)
            target_include_directories(nexus-httplib INTERFACE ${HTTPLIB_INCLUDE_DIRS})
        endif()
        if(TARGET httplib::httplib)
            target_link_libraries(nexus-httplib INTERFACE httplib::httplib)
        elseif(HTTPLIB_LINK_LIBRARIES)
            target_link_libraries(nexus-httplib INTERFACE ${HTTPLIB_LINK_LIBRARIES})
        elseif(HTTPLIB_LIBRARIES)
            target_link_libraries(nexus-httplib INTERFACE ${HTTPLIB_LIBRARIES})
            if(HTTPLIB_LIBRARY_DIRS)
                target_link_directories(nexus-httplib INTERFACE ${HTTPLIB_LIBRARY_DIRS})
            endif()
        endif()
        if(HTTPLIB_CFLAGS_OTHER)
            target_compile_options(nexus-httplib INTERFACE ${HTTPLIB_CFLAGS_OTHER})
        endif()
        if(NOT HTTPLIB_IS_COMPILED)
            target_compile_definitions(nexus-httplib INTERFACE CPPHTTPLIB_OPENSSL_SUPPORT)
        endif()
        target_link_libraries(nexus-httplib INTERFACE OpenSSL::SSL OpenSSL::Crypto)
        target_compile_definitions(nexus-httplib INTERFACE LEMONADE_NEXUS_HTTPLIB_VERSION=${_nexus_httplib_ver})
        message(STATUS "Nexus SDK: system cpp-httplib ${HTTPLIB_VERSION}")
        set(_nexus_httplib_resolved TRUE)
    endif()
endif()
if(NOT _nexus_httplib_resolved)
    if(FETCHCONTENT_FULLY_DISCONNECTED AND NOT FETCHCONTENT_SOURCE_DIR_HTTPLIB)
        message(FATAL_ERROR "System cpp-httplib (>= 0.26.0) not found and FETCHCONTENT_FULLY_DISCONNECTED is ON")
    endif()
    include("${NEXUS_SDK_ROOT}/cmake/libraries/httplib.cmake")
    target_link_libraries(nexus-httplib INTERFACE httplib::httplib)
endif()
include(libraries/libsodium.cmake)
include(RustTransport.cmake)
file(GLOB_RECURSE _sdk_sources CONFIGURE_DEPENDS "${NEXUS_SDK_PROJECT}/src/*.cpp")
# The SDK's Tier 1 verification compiles these server sources, as upstream's SDK build does.
set(_nexus_server_sources
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Api/TreeRouteGate.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Crypto/CryptoTypes.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Crypto/SecureBuffer.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Security/CanonicalEncoding.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Security/Consensus/CommitProof.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Security/Consensus/ConsensusTypes.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Security/Consensus/QuorumValidation.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Security/Consensus/VoteKey.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Security/Epoch/AuthorityChain.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Security/Epoch/NextEpochPlan.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Security/Epoch/Tier1Membership.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Security/Epoch/Tier1Set.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Security/Genesis/BootstrapCertificate.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Security/Transport/AuthorityChainCodec.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Tree/DeviceLabel.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Relay/RelayWire.cpp"
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Network/StunWire.cpp"
)
add_library(lemonade_nexus_sdk SHARED ${_sdk_sources} ${_nexus_server_sources}
    "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/src/Boringtun/UserspaceDataplane.cpp")
target_compile_features(lemonade_nexus_sdk PRIVATE cxx_std_20)
target_include_directories(lemonade_nexus_sdk PUBLIC "${NEXUS_SDK_PROJECT}/include"
    PRIVATE "${NEXUS_SDK_ROOT}/projects/LemonadeNexus/include")
target_link_libraries(lemonade_nexus_sdk PRIVATE nlohmann_json::nlohmann_json
    nexus-httplib spdlog sodium OpenSSL::SSL OpenSSL::Crypto
    boringtun-ffi virtual-netstack)
set_target_properties(lemonade_nexus_sdk PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON
    MACOSX_RPATH ON INSTALL_NAME_DIR "@rpath")
# The per-user identity store keeps its wrapping key in the OS keystore:
# Keychain on macOS, DPAPI on Windows, libsecret loaded with dlopen on Linux.
if(APPLE)
    target_link_libraries(lemonade_nexus_sdk PRIVATE "-framework Security" "-framework CoreFoundation")
elseif(WIN32)
    target_compile_definitions(lemonade_nexus_sdk PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(lemonade_nexus_sdk PRIVATE ws2_32 mswsock iphlpapi crypt32)
else()
    target_link_libraries(lemonade_nexus_sdk PRIVATE ${CMAKE_DL_LIBS})
endif()
if(UNIX AND NOT APPLE)
    target_link_options(lemonade_nexus_sdk PRIVATE "LINKER:--exclude-libs,ALL")
endif()

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${NEXUS_SDK_PROJECT}/include/LemonadeNexusSDK/lemonade_nexus.h")
file(STRINGS "${NEXUS_SDK_PROJECT}/include/LemonadeNexusSDK/lemonade_nexus.h" _c_api_lines REGEX "ln_[a-z0-9_]+\\(")
set(_exports "")
foreach(_line IN LISTS _c_api_lines)
    string(REGEX MATCH "(ln_[a-z0-9_]+)\\(" _match "${_line}")
    if(CMAKE_MATCH_1)
        list(APPEND _exports "${CMAKE_MATCH_1}")
    endif()
endforeach()
list(REMOVE_DUPLICATES _exports)
if(APPLE)
    set(_export_file "${CMAKE_CURRENT_BINARY_DIR}/sdk-exports.txt")
    file(WRITE "${_export_file}" "")
    foreach(_symbol IN LISTS _exports)
        file(APPEND "${_export_file}" "_${_symbol}\n")
    endforeach()
    target_link_options(lemonade_nexus_sdk PRIVATE "LINKER:-exported_symbols_list,${_export_file}")
elseif(WIN32)
    set(_export_file "${CMAKE_CURRENT_BINARY_DIR}/sdk-exports.def")
    file(WRITE "${_export_file}" "EXPORTS\n")
    foreach(_symbol IN LISTS _exports)
        file(APPEND "${_export_file}" "${_symbol}\n")
    endforeach()
    target_sources(lemonade_nexus_sdk PRIVATE "${_export_file}")
    set_target_properties(lemonade_nexus_sdk PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS OFF)
endif()

if(DEFINED _export_file)
    set_property(TARGET lemonade_nexus_sdk APPEND PROPERTY LINK_DEPENDS "${_export_file}")
endif()
