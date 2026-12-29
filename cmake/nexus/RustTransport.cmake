find_program(NEXUS_CARGO_EXECUTABLE cargo REQUIRED)
option(NEXUS_CARGO_OFFLINE "Build Rust transport using locally packaged crates" OFF)
set(NEXUS_CARGO_VENDOR_DIR "" CACHE PATH "Directory from cargo vendor holding every locked crate")
set(NEXUS_CARGO_TARGET "" CACHE STRING "Rust target triple (e.g. Debian DEB_HOST_RUST_TYPE)")

set(_cargo_target "${NEXUS_CARGO_TARGET}")
set(_is_debian_cargo_wrapper FALSE)
if(NEXUS_CARGO_EXECUTABLE MATCHES "/share/cargo/bin/cargo$")
    set(_is_debian_cargo_wrapper TRUE)
    if(NOT _cargo_target AND DEFINED ENV{DEB_HOST_RUST_TYPE} AND NOT "$ENV{DEB_HOST_RUST_TYPE}" STREQUAL "")
        set(_cargo_target "$ENV{DEB_HOST_RUST_TYPE}")
    endif()
endif()

set(_cargo_flags "")
if(NEXUS_CARGO_VENDOR_DIR)
    if(NOT EXISTS "${NEXUS_CARGO_VENDOR_DIR}")
        message(FATAL_ERROR "NEXUS_CARGO_VENDOR_DIR does not exist: ${NEXUS_CARGO_VENDOR_DIR}")
    endif()
    set(_vendor_config "${CMAKE_CURRENT_BINARY_DIR}/cargo-vendor.toml")
    file(WRITE "${_vendor_config}" "[source.crates-io]\nreplace-with = \"vendored-sources\"\n\n"
        "[source.vendored-sources]\ndirectory = \"${NEXUS_CARGO_VENDOR_DIR}\"\n")
    list(APPEND _cargo_flags --locked --offline --config "${_vendor_config}")
elseif(_is_debian_cargo_wrapper)
    # /usr/share/cargo/bin/cargo adds -Zavoid-dev-deps and --target $(DEB_HOST_RUST_TYPE),
    # and uses $CARGO_HOME/config written by prepare-debian. Omit --locked because
    # -Zavoid-dev-deps prunes dev-dependencies that appear in the upstream Cargo.lock.
    list(APPEND _cargo_flags --offline)
else()
    list(APPEND _cargo_flags --locked)
    if(NEXUS_CARGO_OFFLINE)
        list(APPEND _cargo_flags --offline)
    endif()
endif()
if(_cargo_target AND NOT _is_debian_cargo_wrapper)
    list(APPEND _cargo_flags --target "${_cargo_target}")
endif()

set(_rust_environment)
# A versioned toolchain such as /usr/lib/rust-1.85/bin keeps its rustc beside cargo,
# while PATH may hold an older rustc.
get_filename_component(_cargo_dir "${NEXUS_CARGO_EXECUTABLE}" DIRECTORY)
if(EXISTS "${_cargo_dir}/rustc${CMAKE_EXECUTABLE_SUFFIX}")
    list(APPEND _rust_environment "RUSTC=${_cargo_dir}/rustc${CMAKE_EXECUTABLE_SUFFIX}")
endif()
if(MSVC AND NOT CMAKE_MSVC_RUNTIME_LIBRARY MATCHES "DLL")
    list(APPEND _rust_environment "RUSTFLAGS=-Ctarget-feature=+crt-static")
endif()
if(APPLE AND CMAKE_OSX_DEPLOYMENT_TARGET)
    list(APPEND _rust_environment "MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}")
endif()

# Share one Cargo target directory across both crates so dh-cargo-built-using
# finds every crate's dep-info under a single release/ directory.
set(_target_dir "${CMAKE_CURRENT_BINARY_DIR}/cargo")
if(APPLE AND CMAKE_OSX_DEPLOYMENT_TARGET)
    string(APPEND _target_dir "-${CMAKE_OSX_DEPLOYMENT_TARGET}")
endif()
if(_cargo_target)
    set(_release_dir "${_target_dir}/${_cargo_target}/release")
else()
    set(_release_dir "${_target_dir}/release")
endif()

set(_prev_transport_target "")
foreach(_transport boringtun-ffi virtual-netstack)
    string(REPLACE "-" "_" _crate "lemonade-${_transport}")
    set(_manifest "${NEXUS_SDK_ROOT}/crates/${_transport}/Cargo.toml")
    if(WIN32)
        set(_archive "${_release_dir}/${_crate}.lib")
    else()
        set(_archive "${_release_dir}/lib${_crate}.a")
    endif()
    file(GLOB_RECURSE _rust_sources CONFIGURE_DEPENDS "${NEXUS_SDK_ROOT}/crates/${_transport}/src/*.rs")
    add_custom_command(OUTPUT "${_archive}"
        COMMAND ${CMAKE_COMMAND} -E env ${_rust_environment} ${NEXUS_CARGO_EXECUTABLE}
            build --release ${_cargo_flags} --manifest-path "${_manifest}" --target-dir "${_target_dir}"
        DEPENDS ${_rust_sources} "${_manifest}" "${NEXUS_SDK_ROOT}/crates/${_transport}/Cargo.lock" ${_prev_transport_target}
        WORKING_DIRECTORY "${NEXUS_SDK_ROOT}/crates/${_transport}"
        VERBATIM)
    add_custom_target(${_transport}-build DEPENDS "${_archive}")
    set(_prev_transport_target "${_transport}-build")
    add_library(${_transport} STATIC IMPORTED GLOBAL)
    set_target_properties(${_transport} PROPERTIES IMPORTED_LOCATION "${_archive}"
        INTERFACE_INCLUDE_DIRECTORIES "${NEXUS_SDK_ROOT}/crates/${_transport}/include")
    add_dependencies(${_transport} ${_transport}-build)
    if(APPLE)
        target_link_libraries(${_transport} INTERFACE "-framework Security" "-framework SystemConfiguration")
    elseif(WIN32)
        target_link_libraries(${_transport} INTERFACE ws2_32 userenv bcrypt ntdll synchronization)
    else()
        target_link_libraries(${_transport} INTERFACE pthread dl m)
    endif()
endforeach()
