include(ExternalProject)
set(LEMONADE_NEXUS_CMAKE_ARGS "" CACHE STRING "Additional client SDK CMake arguments")
set(LEMONADE_NEXUS_CARGO_VENDOR_DIR "" CACHE PATH "Directory from cargo vendor; builds the Rust transport offline with --locked")
set(LEMONADE_NEXUS_CARGO_TARGET "" CACHE STRING "Rust target triple for the Nexus transport (e.g. Debian DEB_HOST_RUST_TYPE)")
set(_nexus_prebuilt_env "$ENV{LEMONADE_NEXUS_PREBUILT_DIR}")
set(LEMONADE_NEXUS_PREBUILT_DIR "${_nexus_prebuilt_env}" CACHE PATH
    "Directory holding a prebuilt lemonade_nexus_sdk library to reuse instead of building from source")
set(_nexus_deployment_target "${CMAKE_OSX_DEPLOYMENT_TARGET}")
if(APPLE AND NOT _nexus_deployment_target)
    set(_nexus_deployment_target "10.15")
endif()
set(_nexus_lib_name "${CMAKE_SHARED_LIBRARY_PREFIX}lemonade_nexus_sdk${CMAKE_SHARED_LIBRARY_SUFFIX}")
set(_nexus_use_prebuilt FALSE)
if(LEMONADE_NEXUS_PREBUILT_DIR)
    file(TO_CMAKE_PATH "${LEMONADE_NEXUS_PREBUILT_DIR}" _nexus_prebuilt_dir)
    if(EXISTS "${_nexus_prebuilt_dir}/${_nexus_lib_name}" AND
       (NOT WIN32 OR EXISTS "${_nexus_prebuilt_dir}/lemonade_nexus_sdk.lib"))
        set(_nexus_use_prebuilt TRUE)
    endif()
endif()
if(_nexus_use_prebuilt)
    message(STATUS "Using prebuilt Nexus client SDK from ${_nexus_prebuilt_dir}")
    set(_nexus_link_dir "${_nexus_prebuilt_dir}")
    set(_nexus_runtime "${_nexus_prebuilt_dir}/${_nexus_lib_name}")
    add_custom_target(nexus-sdk-build)
else()
    set(_nexus_build "${CMAKE_BINARY_DIR}/nexus-sdk")
    set(_nexus_link_dir "${_nexus_build}")
    set(_nexus_runtime "${_nexus_build}/${_nexus_lib_name}")
    if(CMAKE_CONFIGURATION_TYPES)
        set(_nexus_link_dir "${_nexus_build}/Release")
        set(_nexus_runtime "${_nexus_build}/Release/${_nexus_lib_name}")
        set(_nexus_build_type "Release")
        set(_nexus_build_config --config Release)
    else()
        if(CMAKE_BUILD_TYPE)
            set(_nexus_build_type "${CMAKE_BUILD_TYPE}")
        else()
            set(_nexus_build_type "Release")
        endif()
        set(_nexus_build_config "")
    endif()
    set(_nexus_byproducts "${_nexus_runtime}")
    if(WIN32)
        list(APPEND _nexus_byproducts "${_nexus_link_dir}/lemonade_nexus_sdk.lib")
    endif()
    set(_nexus_forward_args "")
    foreach(_var
        CMAKE_C_COMPILER
        CMAKE_CXX_COMPILER
        CMAKE_C_FLAGS
        CMAKE_CXX_FLAGS
        CMAKE_SHARED_LINKER_FLAGS
        CMAKE_TOOLCHAIN_FILE
        PKG_CONFIG_EXECUTABLE
        CMAKE_INSTALL_LIBDIR
        CMAKE_C_COMPILER_LAUNCHER
        CMAKE_CXX_COMPILER_LAUNCHER
        FETCHCONTENT_FULLY_DISCONNECTED
    )
        if(DEFINED ${_var} AND NOT "${${_var}}" STREQUAL "")
            list(APPEND _nexus_forward_args "-D${_var}=${${_var}}")
        endif()
    endforeach()
    if(NOT USE_SYSTEM_HTTPLIB AND DEFINED httplib_SOURCE_DIR AND EXISTS "${httplib_SOURCE_DIR}")
        list(APPEND _nexus_forward_args "-DFETCHCONTENT_SOURCE_DIR_HTTPLIB=${httplib_SOURCE_DIR}")
    endif()
    if(LEMONADE_NEXUS_CARGO_TARGET)
        list(APPEND _nexus_forward_args "-DNEXUS_CARGO_TARGET=${LEMONADE_NEXUS_CARGO_TARGET}")
    endif()
    # On MSVC pass /m:2 directly instead of --parallel, which sets CL_MPCount=1 and cancels /MP.
    if(MSVC)
        set(_nexus_build_parallel -- /m:2)
    elseif(DEFINED ENV{CMAKE_BUILD_PARALLEL_LEVEL} AND NOT "$ENV{CMAKE_BUILD_PARALLEL_LEVEL}" STREQUAL "")
        set(_nexus_build_parallel --parallel "$ENV{CMAKE_BUILD_PARALLEL_LEVEL}")
    elseif("$ENV{DEB_BUILD_OPTIONS}" MATCHES "parallel=([0-9]+)")
        set(_nexus_build_parallel --parallel "${CMAKE_MATCH_1}")
    else()
        set(_nexus_build_parallel --parallel)
    endif()
    ExternalProject_Add(nexus-sdk-build
        SOURCE_DIR "${CMAKE_SOURCE_DIR}/cmake/nexus"
        BINARY_DIR "${_nexus_build}"
        CMAKE_ARGS
            -DCMAKE_BUILD_TYPE=${_nexus_build_type}
            -DCMAKE_MSVC_RUNTIME_LIBRARY=${CMAKE_MSVC_RUNTIME_LIBRARY}
            -DCMAKE_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}
            -DCMAKE_OSX_DEPLOYMENT_TARGET=${_nexus_deployment_target}
            -DNEXUS_CARGO_EXECUTABLE=${LEMONADE_CARGO_EXECUTABLE}
            -DNEXUS_CARGO_VENDOR_DIR=${LEMONADE_NEXUS_CARGO_VENDOR_DIR}
            ${_nexus_forward_args}
            ${LEMONADE_NEXUS_CMAKE_ARGS}
        # Cargo reads the deployment target from the environment.
        BUILD_COMMAND ${CMAKE_COMMAND} -E env MACOSX_DEPLOYMENT_TARGET=${_nexus_deployment_target}
            ${CMAKE_COMMAND} --build <BINARY_DIR> ${_nexus_build_config} --target lemonade_nexus_sdk ${_nexus_build_parallel}
        INSTALL_COMMAND ""
        BUILD_ALWAYS TRUE
        BUILD_BYPRODUCTS ${_nexus_byproducts}
    )
endif()
add_library(lemonade-nexus-sdk SHARED IMPORTED GLOBAL)
set_target_properties(lemonade-nexus-sdk PROPERTIES IMPORTED_LOCATION "${_nexus_runtime}"
    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/src/LemonadeNexusSDK/projects/LemonadeNexusSDK/include")
if(WIN32)
    set_target_properties(lemonade-nexus-sdk PROPERTIES IMPORTED_IMPLIB "${_nexus_link_dir}/lemonade_nexus_sdk.lib")
elseif(APPLE)
    # The library is built after configuration, so CMake cannot read its install name to add a build RPATH.
    set_target_properties(lemonade-nexus-sdk PROPERTIES IMPORTED_SONAME "@rpath/liblemonade_nexus_sdk.dylib")
endif()
add_dependencies(lemonade-nexus-sdk nexus-sdk-build)
target_link_libraries(lemonade-server-core PUBLIC lemonade-nexus-sdk)
set(LEMONADE_NEXUS_RUNTIME "${_nexus_runtime}")
# The macOS package installs the library into the same bin directory as lemond and
# lemonade-tray, which both find it through @loader_path.
set(_nexus_runtime_dir "${CMAKE_BINARY_DIR}")
if(CMAKE_CONFIGURATION_TYPES)
    set(_nexus_runtime_dir "${CMAKE_BINARY_DIR}/$<CONFIG>")
endif()
add_custom_target(nexus-sdk-runtime
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_nexus_runtime_dir}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_nexus_runtime}" "${_nexus_runtime_dir}/"
    VERBATIM)
add_dependencies(nexus-sdk-runtime nexus-sdk-build)
set(_nexus_libdir "${CMAKE_INSTALL_LIBDIR}")
if(NOT _nexus_libdir)
    set(_nexus_libdir "lib")
endif()
if(IS_ABSOLUTE "${_nexus_libdir}")
    set(_nexus_install_rpath "${_nexus_libdir}/lemonade")
else()
    set(_nexus_install_rpath "$ORIGIN/../${_nexus_libdir}/lemonade")
endif()
foreach(_server lemond LemonadeServer lemonade-tray)
    if(TARGET ${_server})
        add_dependencies(${_server} nexus-sdk-runtime)
        if(APPLE)
            set_property(TARGET ${_server} APPEND PROPERTY BUILD_RPATH "@loader_path")
            set_property(TARGET ${_server} APPEND PROPERTY INSTALL_RPATH "@loader_path")
        elseif(UNIX)
            set_property(TARGET ${_server} APPEND PROPERTY BUILD_RPATH "$ORIGIN")
            set_property(TARGET ${_server} APPEND PROPERTY INSTALL_RPATH "${_nexus_install_rpath}")
        endif()
    endif()
endforeach()
if(WIN32 OR APPLE)
    install(PROGRAMS "${_nexus_runtime}" DESTINATION bin COMPONENT Runtime)
else()
    install(FILES "${_nexus_runtime}" DESTINATION "${_nexus_libdir}/lemonade" COMPONENT Runtime)
endif()
if(APPLE AND CMAKE_BUILD_TYPE STREQUAL "Release")
    install(CODE "
        execute_process(COMMAND codesign --force --options runtime --timestamp
            --sign \"${SIGNING_IDENTITY}\" \"\$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/bin/liblemonade_nexus_sdk.dylib\"
            RESULT_VARIABLE nexus_sign_result)
        if(NOT nexus_sign_result EQUAL 0)
            message(FATAL_ERROR \"Failed to sign Nexus client SDK\")
        endif()
    " COMPONENT Runtime)
endif()
