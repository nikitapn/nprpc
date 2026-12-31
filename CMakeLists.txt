cmake_minimum_required(VERSION 3.15)

# Determine if nprpc is built as a subproject (using add_subdirectory) or standalone
if(NOT DEFINED PROJECT_NAME)
  set(NPRPC_IS_TOPLEVEL_PROJECT ON)
else()
  set(NPRPC_IS_TOPLEVEL_PROJECT OFF)
endif()

# Shared memory on macOS sleeps in os_sync_wait_on_address, new in 14.4.
# Has to be set before project().
if(NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET AND NOT DEFINED ENV{MACOSX_DEPLOYMENT_TARGET})
  set(CMAKE_OSX_DEPLOYMENT_TARGET "14.4" CACHE STRING "Minimum macOS version")
endif()

project(nprpc 
  VERSION 1.0.0
  DESCRIPTION "Multi-Transport RPC Framework and more"
  LANGUAGES CXX
)

# C++ Standard
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Export compile commands for IDE support
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_compile_definitions(BOOST_ASIO_NO_DEPRECATED)

# Options
option(NPRPC_BUILD_TOOLS "Build npidl tool and nameserver" ${NPRPC_IS_TOPLEVEL_PROJECT})
option(NPRPC_BUILD_TESTS "Build tests" ${NPRPC_IS_TOPLEVEL_PROJECT})
option(NPRPC_BUILD_JS "Build JavaScript bindings" ${NPRPC_IS_TOPLEVEL_PROJECT})
option(NPRPC_BUILD_EXAMPLES "Build examples" OFF)
option(NPRPC_INSTALL "Generate install target" ${NPRPC_IS_TOPLEVEL_PROJECT})
option(NPRPC_BUILD_DEV_DOCKER "Build developer Docker image from Dockerfile.dev" OFF)
option(NPRPC_ENABLE_TCP "Enable TCP transport" ON)
option(NPRPC_ENABLE_HTTP "Enable HTTP/1.1 server (static files, HTTP RPC, WebSocket upgrades)" ON)
option(NPRPC_ENABLE_WEBSOCKET "Enable WebSocket transport (WS/WSS)" ON)
option(NPRPC_ENABLE_SSL "Enable TLS (HTTPS/WSS) via OpenSSL/BoringSSL" ON)
option(NPRPC_ENABLE_QUIC "Enable raw QUIC transport using ngtcp2" OFF)
option(NPRPC_ENABLE_HTTP3 "Enable HTTP/3 server" OFF)
option(BUILD_SHARED_LIBS "Build shared libraries" ON)
option(NPRPC_USE_BORINGSSL "Use BoringSSL from third_party/boringssl instead of system OpenSSL" OFF)

# SSL here is Boost.Asio TLS for HTTPS/WSS. HTTP/3 and QUIC have their own
# TLS stacks and do not require NPRPC_ENABLE_SSL.
if(NPRPC_ENABLE_SSL AND NOT NPRPC_ENABLE_HTTP AND NOT NPRPC_ENABLE_WEBSOCKET)
  message(STATUS "NPRPC_ENABLE_SSL ignored: HTTP and WebSocket are disabled")
  set(NPRPC_ENABLE_SSL OFF)
endif()
if(NPRPC_ENABLE_WEBSOCKET AND NOT NPRPC_ENABLE_HTTP)
  message(STATUS "WebSocket enabled without HTTP: server-side WS upgrades are unavailable")
endif()

set(NPRPC_NEED_OPENSSL OFF)
if(NPRPC_ENABLE_SSL OR NPRPC_ENABLE_HTTP3 OR NPRPC_ENABLE_QUIC)
  set(NPRPC_NEED_OPENSSL ON)
endif()

# Derived: the default in-tree network stack. Tests and benchmarks assume
# TCP + HTTP + WebSocket + SSL. npnameserver still builds with a subset.
set(NPRPC_FULL_STACK OFF)
if(NPRPC_ENABLE_TCP AND NPRPC_ENABLE_HTTP AND NPRPC_ENABLE_WEBSOCKET AND NPRPC_ENABLE_SSL)
  set(NPRPC_FULL_STACK ON)
endif()

message(STATUS "NPRPC transports: SHM=ON TCP=${NPRPC_ENABLE_TCP} HTTP=${NPRPC_ENABLE_HTTP} WS=${NPRPC_ENABLE_WEBSOCKET} SSL=${NPRPC_ENABLE_SSL} QUIC=${NPRPC_ENABLE_QUIC} HTTP3=${NPRPC_ENABLE_HTTP3} FULL_STACK=${NPRPC_FULL_STACK}")
set(NPRPC_PROJECT_GIT_COMMIT "" CACHE STRING "Override git commit hash recorded in build info")
set(NPRPC_THIRD_PARTY_GIT_COMMITS "" CACHE STRING "Override third-party git commits as name=commit|name=commit")

if(NPRPC_BUILD_DEV_DOCKER OR NPRPC_BUILD_EXAMPLES)
  find_program(DOCKER_EXECUTABLE NAMES docker REQUIRED)
  set(NPRPC_DEV_DOCKER_STAMP ${CMAKE_CURRENT_BINARY_DIR}/nprpc_dev_docker.stamp)
  set(NPRPC_DEV_DOCKER_DEPENDENCIES
    ${CMAKE_CURRENT_SOURCE_DIR}/Dockerfile.dev
    ${CMAKE_CURRENT_SOURCE_DIR}/Dockerfile.gpac
    ${CMAKE_CURRENT_SOURCE_DIR}/justfile
    ${CMAKE_CURRENT_SOURCE_DIR}/.dockerignore
    ${CMAKE_CURRENT_SOURCE_DIR}/build-dev-image.sh
  )

  add_custom_command(
    OUTPUT ${NPRPC_DEV_DOCKER_STAMP}
    COMMAND ${CMAKE_COMMAND} -E env
      IMAGE_NAME=nprpc-dev
      IMAGE_TAG=latest
      PROJECT_GIT_COMMIT=${NPRPC_PROJECT_GIT_COMMIT}
      THIRD_PARTY_GIT_COMMITS=${NPRPC_THIRD_PARTY_GIT_COMMITS}
      ${CMAKE_CURRENT_SOURCE_DIR}/build-dev-image.sh
    COMMAND ${CMAKE_COMMAND} -E touch ${NPRPC_DEV_DOCKER_STAMP}
    DEPENDS ${NPRPC_DEV_DOCKER_DEPENDENCIES}
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMENT "Building NPRPC development Docker image"
    USES_TERMINAL
    VERBATIM
  )

  if(NPRPC_BUILD_DEV_DOCKER)
    add_custom_target(nprpc_dev_docker ALL
      DEPENDS ${NPRPC_DEV_DOCKER_STAMP}
    )
  else()
    add_custom_target(nprpc_dev_docker
      DEPENDS ${NPRPC_DEV_DOCKER_STAMP}
    )
  endif()

  add_custom_target(nprpc_dev_docker_invalidate
    COMMAND ${CMAKE_COMMAND} -E rm -f ${NPRPC_DEV_DOCKER_STAMP}
    COMMENT "Invalidating NPRPC development Docker image stamp"
    VERBATIM
  )

  add_custom_target(nprpc_dev_docker_rebuild
    COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target nprpc_dev_docker_invalidate
    COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target nprpc_dev_docker
    COMMENT "Rebuilding NPRPC development Docker image"
    USES_TERMINAL
    VERBATIM
  )
endif()

# Find dependencies
find_package(Threads REQUIRED)
find_package(Git QUIET)

if(NPRPC_NEED_OPENSSL)
  if(NPRPC_USE_BORINGSSL)
    message(STATUS "Using BoringSSL from third_party/boringssl")
    # BoringSSL must always be static even when BUILD_SHARED_LIBS=ON
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON CACHE BOOL "" FORCE)
    set(_saved_BUILD_SHARED_LIBS ${BUILD_SHARED_LIBS})
    set(BUILD_SHARED_LIBS OFF)
    add_subdirectory(third_party/boringssl EXCLUDE_FROM_ALL)
    set(BUILD_SHARED_LIBS ${_saved_BUILD_SHARED_LIBS})
    # GCC issues a false-positive -Werror=array-bounds= on BoringSSL's own
    # e_aesgcmsiv.cc; suppress it so the build doesn't fail.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
      target_compile_options(crypto PRIVATE -Wno-array-bounds -Wno-stringop-overread)
    endif()
    # Expose BoringSSL under the conventional OpenSSL:: namespace so that
    # Boost.Asio and other consumers compile without changes.
    add_library(OpenSSL::Crypto ALIAS crypto)
    add_library(OpenSSL::SSL ALIAS ssl)
  else()
    find_package(OpenSSL REQUIRED)
  endif()
elseif(NPRPC_USE_BORINGSSL)
  message(STATUS "NPRPC_USE_BORINGSSL ignored: OpenSSL is not required for this configuration")
endif()

# liburing is only used by the TCP io_uring backend.
if(NPRPC_ENABLE_TCP AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(uring REQUIRED IMPORTED_TARGET liburing)
endif()

# Custom Boost directory support (for Docker/CI builds with local Boost)
if(DEFINED BOOST_DIR)
  message(STATUS "Using custom Boost directory: ${BOOST_DIR}")
  set(BOOST_ROOT ${BOOST_DIR})
  set(Boost_NO_SYSTEM_PATHS ON)
  set(CMAKE_PREFIX_PATH ${BOOST_DIR} ${CMAKE_PREFIX_PATH})
endif()

# Find Boost (required for Asio and other header-only libraries)
find_package(Boost REQUIRED)

# Bundled dense hashmap used by request throttling and other hot-path state.
add_subdirectory(third_party/unordered_dense EXCLUDE_FROM_ALL)

# When using Swift's Clang 17, explicitly link libstdc++
if(CMAKE_CXX_COMPILER MATCHES "swift.*clang")
  link_libraries(stdc++)
  message(STATUS "Using Swift's Clang - linking libstdc++")
endif()

# ngtcp2 is shared by both QUIC transport and HTTP/3
if(NPRPC_ENABLE_HTTP3 OR NPRPC_ENABLE_QUIC)
  if(NPRPC_ENABLE_QUIC AND NOT NPRPC_ENABLE_HTTP3)
    message(STATUS "QUIC transport enabled - building ngtcp2")
  endif()

  # Build ngtcp2 (QUIC implementation)
  set(ENABLE_STATIC_LIB ON CACHE BOOL "" FORCE)
  set(ENABLE_SHARED_LIB OFF CACHE BOOL "" FORCE)
  set(ENABLE_LIB_ONLY ON CACHE BOOL "" FORCE)
  set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
  # Need PIC for static libs that will be linked into shared libraries
  set(CMAKE_POSITION_INDEPENDENT_CODE ON CACHE BOOL "" FORCE)
  if(NPRPC_USE_BORINGSSL)
    set(ENABLE_OPENSSL OFF CACHE BOOL "" FORCE)
    set(ENABLE_BORINGSSL ON CACHE BOOL "" FORCE)
    # BORINGSSL_INCLUDE_DIR is used by ngtcp2's configure-time header check
    # (OPENSSL_IS_BORINGSSL is a #define, so no linking needed for that check)
    set(BORINGSSL_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/boringssl/include CACHE PATH "" FORCE)
    set(BORINGSSL_LIBRARIES "" CACHE STRING "" FORCE)
  else()
    set(ENABLE_OPENSSL ON CACHE BOOL "" FORCE)
    set(ENABLE_BORINGSSL OFF CACHE BOOL "" FORCE)
  endif()
  add_subdirectory(third_party/ngtcp2 EXCLUDE_FROM_ALL)
endif()

# HTTP/3 support
if(NPRPC_ENABLE_HTTP3)
  message(STATUS "HTTP/3 server enabled - building nghttp3 backend")

  # Build nghttp3 (HTTP/3 framing)
  set(ENABLE_STATIC_LIB ON CACHE BOOL "" FORCE)
  set(ENABLE_SHARED_LIB OFF CACHE BOOL "" FORCE)
  set(ENABLE_LIB_ONLY ON CACHE BOOL "" FORCE)
  set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
  add_subdirectory(third_party/nghttp3 EXCLUDE_FROM_ALL)

  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(libbpf QUIET IMPORTED_TARGET libbpf)
    find_program(CLANG_EXECUTABLE NAMES clang)
    find_program(XXD_EXECUTABLE NAMES xxd)

    if(TARGET PkgConfig::libbpf AND CLANG_EXECUTABLE AND XXD_EXECUTABLE)
      set(NPRPC_HTTP3_REUSEPORT_BPF_OBJECT
        ${CMAKE_CURRENT_BINARY_DIR}/generated/http3_quic_reuseport.bpf.o)
      set(NPRPC_HTTP3_REUSEPORT_BPF_HEADER
        ${CMAKE_CURRENT_BINARY_DIR}/generated/http3_quic_reuseport_bpf.inc)

      add_custom_command(
        OUTPUT
          ${NPRPC_HTTP3_REUSEPORT_BPF_OBJECT}
          ${NPRPC_HTTP3_REUSEPORT_BPF_HEADER}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/generated
        COMMAND ${CLANG_EXECUTABLE}
          -target bpf
          -O2
          -g
          -c
          ${CMAKE_CURRENT_SOURCE_DIR}/src/http/http3_quic_reuseport.bpf.c
          -o
          ${NPRPC_HTTP3_REUSEPORT_BPF_OBJECT}
        COMMAND ${XXD_EXECUTABLE}
          -i
          -n nprpc_http3_quic_reuseport_bpf_obj
          ${NPRPC_HTTP3_REUSEPORT_BPF_OBJECT}
          ${NPRPC_HTTP3_REUSEPORT_BPF_HEADER}
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/http/http3_quic_reuseport.bpf.c
        COMMENT "Compiling HTTP/3 QUIC reuseport eBPF program"
        VERBATIM
      )

      add_custom_target(nprpc_http3_reuseport_bpf_gen
        DEPENDS
          ${NPRPC_HTTP3_REUSEPORT_BPF_OBJECT}
          ${NPRPC_HTTP3_REUSEPORT_BPF_HEADER}
      )

      set(NPRPC_HTTP3_REUSEPORT_BPF_ENABLED ON)
    else()
      message(WARNING "HTTP/3 reuseport eBPF support disabled: clang, xxd, or libbpf not found")
    endif()
  endif()
endif()

# Add subdirectories
if(NPRPC_BUILD_TOOLS)
  add_subdirectory(npidl)
endif()

file(GLOB NPRPC_THIRD_PARTY_CHILDREN RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}/third_party ${CMAKE_CURRENT_SOURCE_DIR}/third_party/*)
set(NPRPC_THIRD_PARTY_DIRS)
foreach(child IN LISTS NPRPC_THIRD_PARTY_CHILDREN)
  if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third_party/${child}")
    list(APPEND NPRPC_THIRD_PARTY_DIRS "${child}")
  endif()
endforeach()
list(SORT NPRPC_THIRD_PARTY_DIRS)

set(NPRPC_BUILD_INFO_HEADER ${CMAKE_CURRENT_BINARY_DIR}/include/nprpc/impl/build_info.hpp)

add_custom_target(nprpc_build_info_gen
  COMMAND ${CMAKE_COMMAND}
    "-DROOT_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
    "-DOUTPUT_FILE=${NPRPC_BUILD_INFO_HEADER}"
    "-DGIT_EXECUTABLE=${GIT_EXECUTABLE}"
    "-DPROJECT_VERSION=${PROJECT_VERSION}"
    "-DPROJECT_GIT_COMMIT=${NPRPC_PROJECT_GIT_COMMIT}"
    "-DTHIRD_PARTY_GIT_COMMITS=${NPRPC_THIRD_PARTY_GIT_COMMITS}"
    "-DTHIRD_PARTY_DIRS=${NPRPC_THIRD_PARTY_DIRS}"
    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/generate_build_info.cmake
  BYPRODUCTS ${NPRPC_BUILD_INFO_HEADER}
  COMMENT "Generating NPRPC build info header"
  VERBATIM
)

# Include IDL generation functions
include(cmake/npidl.cmake)

# Generate IDL files if npidl is available
set(nprpc_stub_GENERATED_SOURCES "")
set(IDL_FILES
  ${CMAKE_CURRENT_SOURCE_DIR}/idl/nprpc_base.npidl
  ${CMAKE_CURRENT_SOURCE_DIR}/idl/nprpc_monitor.npidl
  ${CMAKE_CURRENT_SOURCE_DIR}/idl/nprpc_nameserver.npidl
)

npidl_generate_idl_files("${IDL_FILES}" nprpc_stub)

# Copy generated headers to include directory
foreach(file ${nprpc_stub_GENERATED_HEADERS})
  get_filename_component(filename ${file} NAME)
  add_custom_command(
    OUTPUT ${CMAKE_CURRENT_SOURCE_DIR}/include/${filename}
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${file} ${CMAKE_CURRENT_SOURCE_DIR}/include
    DEPENDS ${file}
    COMMENT "Copying ${filename} to include directory"
  )
  list(APPEND nprpc_stub_COPIED_HEADERS ${CMAKE_CURRENT_SOURCE_DIR}/include/${filename})
endforeach()

# Add a custom target for the copied headers
add_custom_target(nprpc_copy_headers
  DEPENDS ${nprpc_stub_COPIED_HEADERS}
)

# add_definitions(-DBOOST_ASIO_HAS_IO_URING -DBOOST_ASIO_DISABLE_EPOLL)

# Main library target
add_library(nprpc
  ${nprpc_stub_GENERATED_SOURCES}
  # Shared Memory transport
  src/shm/lock_free_ring_buffer.cpp
  src/shm/peer_watch.cpp
  src/shm/process_identity.cpp
  src/shm/shared_memory_channel.cpp
  src/shm/shared_memory_connection.cpp
  src/shm/shared_memory_listener.cpp
  src/shm/shared_memory_reaper.cpp
  src/shm/shared_memory_server_session.cpp
  src/shm/shared_memory_init.cpp
  src/shm/shm_fd_link.cpp
  # Core framework files
  src/nprpc.cpp
  src/telemetry_service.cpp
  src/telemetry.cpp
  src/logging.cpp
  src/rpc_impl.cpp
  src/session_context.cpp
  src/session.cpp
  src/stream_manager.cpp
  src/helper.hpp
  src/helper.cpp
  src/flat_buffer.cpp
  src/unique_fd.cpp
  src/uuid.cpp
  src/thread_identity.cpp
  # Cookie helpers: no HTTP/Beast/OpenSSL dependency. Always linked so
  # Swift (and other consumers) resolve get_cookie/set_cookie even when
  # HTTP is compiled out — they already no-op on SHM/TCP sessions.
  src/http/http_auth.cpp
  # Public headers
  include/nprpc_base_ext.hpp
  include/nprpc_nameserver.hpp
  include/nprpc/common.hpp
  include/nprpc/basic.hpp
  include/nprpc/endpoint.hpp
  include/nprpc/exception.hpp
  include/nprpc/export.hpp
  include/nprpc/flat.hpp
  include/nprpc/nprpc.hpp
  include/nprpc/object_ptr.hpp
  include/nprpc/page_handler.hpp
  include/nprpc/session_context.h
  include/nprpc/utils.hpp
  include/nprpc/host_json.hpp
  include/nprpc/stream_base.hpp
  include/nprpc/stream_reader.hpp
  include/nprpc/stream_writer.hpp
  # Implementation headers
  include/nprpc/impl/async_connect.hpp
  include/nprpc/impl/nprpc_impl.hpp
  include/nprpc/impl/page_dispatch.hpp
  include/nprpc/impl/session.hpp
  include/nprpc/impl/quic_transport.hpp
  include/nprpc/impl/http3_server.hpp
  ${NPRPC_BUILD_INFO_HEADER}
  include/nprpc/impl/uuid.hpp
  include/nprpc/impl/websocket_session.hpp
  include/nprpc/impl/stream_manager.hpp
  include/nprpc/serialization/iarchive.h
  include/nprpc/serialization/nvp.hpp
  include/nprpc/serialization/oarchive.h
  include/nprpc/serialization/serialization.h
)

if(NPRPC_ENABLE_TCP)
  target_sources(nprpc PRIVATE
    src/tcp/client_socket_connection.cpp
    src/tcp/server_session_socket.cpp
  )
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(nprpc PRIVATE
      src/tcp/server_epoll.cpp
      src/tcp/server_uring.cpp
      src/tcp/client_uring_connection.cpp
    )
  endif()
  target_compile_definitions(nprpc PUBLIC NPRPC_TCP_ENABLED NPRPC_ENABLE_TCP)
endif()

if(NPRPC_ENABLE_HTTP OR NPRPC_ENABLE_HTTP3)
  target_sources(nprpc PRIVATE
    src/http/http_compression.cpp
    src/http/http_utils.cpp
    src/http/http_rpc_session.cpp
    src/http/http_file_cache.cpp
    src/http/http_file_watcher.cpp
    src/http/http_page_cache.cpp
    src/http/page_dispatch.cpp
  )
endif()

if(NPRPC_ENABLE_HTTP)
  target_sources(nprpc PRIVATE
    src/http/http_server.cpp
  )
  target_compile_definitions(nprpc PUBLIC NPRPC_HTTP_ENABLED NPRPC_ENABLE_HTTP)
endif()

if(NPRPC_ENABLE_WEBSOCKET)
  target_sources(nprpc PRIVATE
    src/ws/async_connect.cpp
    src/ws/client_websocket_connection.cpp
    src/ws/server_session_websocket.cpp
    src/ws/websocket_session.cpp
  )
  target_compile_definitions(nprpc PUBLIC NPRPC_WEBSOCKET_ENABLED NPRPC_ENABLE_WEBSOCKET)
endif()

if(NPRPC_ENABLE_SSL)
  target_compile_definitions(nprpc PUBLIC NPRPC_SSL_ENABLED NPRPC_ENABLE_SSL)
endif()

if(NPRPC_ENABLE_QUIC)
  target_sources(nprpc PRIVATE
    src/quic/quic_ngtcp2.cpp
  )
endif()

if(NPRPC_ENABLE_HTTP3)
  target_sources(nprpc PRIVATE
    src/http/http3_server_nghttp3.cpp
  )
endif()

# zlib (gzip/deflate response compression for the file cache and HTTP/3),
# built from the submodule as a static PIC library so it links into a shared
# libnprpc without adding a runtime dependency.
if(NPRPC_ENABLE_HTTP OR NPRPC_ENABLE_HTTP3)
  set(ZLIB_BUILD_SHARED OFF CACHE BOOL "" FORCE)
  set(ZLIB_BUILD_STATIC ON CACHE BOOL "" FORCE)
  set(ZLIB_BUILD_TESTING OFF CACHE BOOL "" FORCE)
  set(ZLIB_INSTALL OFF CACHE BOOL "" FORCE)
  add_subdirectory(third_party/zlib EXCLUDE_FROM_ALL)
  set_target_properties(zlibstatic PROPERTIES POSITION_INDEPENDENT_CODE ON)
  # z_-prefixed symbols, so this copy never clashes with a system libz loaded
  # in the same process. A compile definition rather than ZLIB_PREFIX: zlib.h
  # includes "zconf.h" from its own directory, the unconfigured one, so only a
  # definition reaches both zlib's sources and ours.
  target_compile_definitions(zlibstatic PUBLIC Z_PREFIX)
  target_link_libraries(nprpc PRIVATE zlibstatic)

  # Brotli ("br" content-coding), built the same way: static PIC from the
  # submodule. A function scope keeps BUILD_SHARED_LIBS=OFF from leaking out.
  # Hidden visibility keeps its symbols out of libnprpc's exports, so it never
  # clashes with a system libbrotli loaded in the same process.
  function(nprpc_add_brotli)
    set(BUILD_SHARED_LIBS OFF)
    set(BROTLI_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(BROTLI_DISABLE_TESTS ON CACHE BOOL "" FORCE)
    set(BROTLI_BUNDLED_MODE ON)
    add_subdirectory(third_party/brotli EXCLUDE_FROM_ALL)
    set_target_properties(brotlicommon brotlienc brotlidec PROPERTIES
      POSITION_INDEPENDENT_CODE ON
      C_VISIBILITY_PRESET hidden)
  endfunction()
  nprpc_add_brotli()
  target_link_libraries(nprpc PRIVATE brotlienc)
endif()

# Add alias for namespaced target (modern CMake practice)
add_library(nprpc::nprpc ALIAS nprpc)

add_dependencies(nprpc nprpc_build_info_gen)

# Set target properties
set_target_properties(nprpc PROPERTIES
  VERSION ${PROJECT_VERSION}
  SOVERSION ${PROJECT_VERSION_MAJOR}
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)

# Include directories
target_include_directories(nprpc
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
    $<INSTALL_INTERFACE:include>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_BINARY_DIR}/generated
)

# Link libraries
target_link_libraries(nprpc
  PUBLIC
    Threads::Threads
    Boost::headers
  PRIVATE
    unordered_dense::unordered_dense
)

if(NPRPC_ENABLE_TCP AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_libraries(nprpc PUBLIC PkgConfig::uring)
endif()

# When using BoringSSL, ssl/crypto are static and must not be re-exported as
# dynamic NEEDED entries from the shared library — make them PRIVATE.
if(NPRPC_NEED_OPENSSL)
  if(NPRPC_USE_BORINGSSL)
    target_link_libraries(nprpc PRIVATE
      OpenSSL::SSL
      OpenSSL::Crypto
    )
    # Re-export BoringSSL's include directory so consumers (npnameserver, etc.)
    # can find <openssl/...> headers.
    target_include_directories(nprpc PUBLIC
      $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/third_party/boringssl/include>
    )
    # BoringSSL is built with -fvisibility=hidden, so ERR_* and other OpenSSL
    # symbols are NOT exported from libnprpc.so.  Any consumer that directly
    # instantiates Boost.Asio SSL headers (e.g. boost/asio/ssl/impl/error.ipp)
    # must therefore also link the BoringSSL static archives directly.
    #
    # CMake deduplicates ALIAS/target-based dependencies when it knows the target
    # is already a PRIVATE dep of a shared library, so the explicit
    # "OpenSSL::SSL / OpenSSL::Crypto" entries in downstream targets' link lists
    # are silently dropped.  Using $<TARGET_FILE:...> produces a raw path that
    # bypasses that deduplication and always lands in the consumer's link command.
    # $<BUILD_INTERFACE:...> keeps it out of the installed-package targets file.
    target_link_libraries(nprpc INTERFACE
      $<BUILD_INTERFACE:$<TARGET_FILE:ssl>>
      $<BUILD_INTERFACE:$<TARGET_FILE:crypto>>
    )
  else()
    target_link_libraries(nprpc PUBLIC
      OpenSSL::SSL
      OpenSSL::Crypto
    )
  endif()
endif()



# ngtcp2 linking (shared by QUIC transport and HTTP/3)
if(NPRPC_ENABLE_HTTP3 OR NPRPC_ENABLE_QUIC)
  target_include_directories(nprpc PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ngtcp2/lib/includes
    ${CMAKE_CURRENT_BINARY_DIR}/third_party/ngtcp2/lib/includes
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ngtcp2/crypto/includes
  )
endif()

# QUIC transport (ngtcp2-based)
if(NPRPC_ENABLE_QUIC)
  target_compile_definitions(nprpc PUBLIC NPRPC_QUIC_ENABLED NPRPC_ENABLE_QUIC)
  if(NPRPC_USE_BORINGSSL)
    target_link_libraries(nprpc PRIVATE
      ngtcp2_static
      ngtcp2_crypto_boringssl_static
    )
  else()
    target_link_libraries(nprpc PRIVATE
      ngtcp2_static
      ngtcp2_crypto_ossl_static
    )
  endif()
endif()

# HTTP/3 linking
if(NPRPC_ENABLE_HTTP3)
  target_compile_definitions(nprpc PUBLIC NPRPC_HTTP3_ENABLED NPRPC_ENABLE_HTTP3)
  if(NPRPC_USE_BORINGSSL)
    target_link_libraries(nprpc PRIVATE
      ngtcp2_static
      ngtcp2_crypto_boringssl_static
      nghttp3_static
    )
  else()
    target_link_libraries(nprpc PRIVATE
      ngtcp2_static
      ngtcp2_crypto_ossl_static
      nghttp3_static
    )
  endif()
  target_include_directories(nprpc PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nghttp3/lib/includes
    ${CMAKE_CURRENT_BINARY_DIR}/third_party/nghttp3/lib/includes
  )
  target_compile_definitions(nprpc PRIVATE NPRPC_HTTP3_BACKEND_NGHTTP3)

  if(NPRPC_HTTP3_REUSEPORT_BPF_ENABLED)
    add_dependencies(nprpc nprpc_http3_reuseport_bpf_gen)
    target_link_libraries(nprpc PRIVATE PkgConfig::libbpf)
    target_compile_definitions(nprpc PRIVATE NPRPC_HTTP3_REUSEPORT_BPF_ENABLED)
  endif()
endif()

# Platform-specific settings
if(APPLE)
  # IPV6_RECVPKTINFO and IPV6_PKTINFO, for the QUIC listener.
  target_compile_definitions(nprpc PRIVATE __APPLE_USE_RFC_3542)
endif()
if(WIN32 AND NPRPC_NEED_OPENSSL)
  target_link_libraries(nprpc PUBLIC crypt32)
endif()

# Ensure export macro is defined when building the library so symbols are exported
target_compile_definitions(nprpc PRIVATE NPRPC_EXPORTS)

# Check size utility
add_library(npidl_check_size STATIC
  npidl/post_build/check_size.cpp
  ${nprpc_stub_COPIED_HEADERS}
)

target_include_directories(npidl_check_size
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/npidl/src
)

target_link_libraries(npidl_check_size
  PRIVATE
    Boost::headers
)

add_dependencies(npidl_check_size nprpc_copy_headers)
add_dependencies(nprpc npidl_check_size)

# Build nameserver executable
if(NPRPC_BUILD_TOOLS)
  # Filter nameserver generated sources
  set(nprpc_nameserver_GENERATED_SOURCES "")
  foreach(file ${nprpc_stub_GENERATED_SOURCES})
    if(file MATCHES "nprpc_nameserver")
      list(APPEND nprpc_nameserver_GENERATED_SOURCES ${file})
    endif()
  endforeach()

  add_executable(npnameserver
    npnameserver/npnameserver.cpp
    ${nprpc_nameserver_GENERATED_SOURCES}
  )

  target_link_libraries(npnameserver
    PRIVATE
      nprpc::nprpc
    )
  # Find the installed libnprpc in any prefix.
  include(GNUInstallDirs)
  if(APPLE)
    set(_nprpc_rpath_origin "@loader_path")
  else()
    set(_nprpc_rpath_origin "$ORIGIN")
  endif()
  set_target_properties(npnameserver PROPERTIES
    INSTALL_RPATH "${_nprpc_rpath_origin}/../${CMAKE_INSTALL_LIBDIR}")

  if(TARGET npidl)
    add_dependencies(npnameserver nprpc_stub_gen)
  endif()

  # After nprpc: the docs_api target reads its include dirs and definitions.
  add_subdirectory(npdoc)
endif()

# Optional components

# The root package.json is an npm workspace (nprpc_js, examples/live-blog/client)
# sharing one node_modules. Install it once, from the root: `npm ci` run inside
# a workspace folder deletes the shared node_modules and reinstalls only that
# workspace's dependencies. Everything that uses node_modules depends on this.
if((NPRPC_BUILD_JS AND UNIX) OR NPRPC_BUILD_EXAMPLES)
  find_program(NPM_EXECUTABLE NAMES npm REQUIRED)
  set(NPRPC_NPM_WORKSPACE_STAMP ${CMAKE_BINARY_DIR}/npm_workspace.stamp)
  add_custom_command(
    OUTPUT ${NPRPC_NPM_WORKSPACE_STAMP}
    COMMAND ${NPM_EXECUTABLE} ci
    COMMAND ${CMAKE_COMMAND} -E touch ${NPRPC_NPM_WORKSPACE_STAMP}
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    DEPENDS
      ${CMAKE_SOURCE_DIR}/package.json
      ${CMAKE_SOURCE_DIR}/package-lock.json
      ${CMAKE_SOURCE_DIR}/nprpc_js/package.json
      ${CMAKE_SOURCE_DIR}/examples/live-blog/client/package.json
    COMMENT "Installing npm workspace dependencies (npm ci at the repo root)"
    VERBATIM
  )
  add_custom_target(npm_workspace DEPENDS ${NPRPC_NPM_WORKSPACE_STAMP})
endif()

if(NPRPC_BUILD_JS AND UNIX)
  add_subdirectory(nprpc_js)
  add_subdirectory(nprpc_devtools)
endif()

if(NPRPC_BUILD_TESTS AND NPRPC_FULL_STACK AND UNIX)
  enable_testing()
  add_subdirectory(test)
  # Benchmarks (optional, requires Google Benchmark)
  add_subdirectory(benchmark)
elseif(NPRPC_BUILD_TESTS AND NOT NPRPC_FULL_STACK)
  message(STATUS "Skipping tests and benchmarks: NPRPC_FULL_STACK is OFF (needs TCP+HTTP+WebSocket+SSL)")
endif()

if(NPRPC_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

# SNI-based QUIC+TLS reverse proxy
# The router is built on Linux socket features (recvmmsg, GSO, reuseport eBPF).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(_nprpc_router_default ${NPRPC_IS_TOPLEVEL_PROJECT})
else()
  set(_nprpc_router_default OFF)
endif()
option(NPRPC_BUILD_ROUTER "Build npquicrouter SNI proxy" ${_nprpc_router_default})
if(NPRPC_BUILD_ROUTER)
  add_subdirectory(npquicrouter)
endif()

# Installation
if(NPRPC_INSTALL)
  include(GNUInstallDirs)
  include(CMakePackageConfigHelpers)

  # Install library
  install(TARGETS nprpc
    EXPORT nprpcTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
  )

  # Install headers
  install(DIRECTORY include/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
  )

  # Install tools
  if(NPRPC_BUILD_TOOLS)
    set(_nprpc_tool_targets npidl)
    if(TARGET npnameserver)
      list(APPEND _nprpc_tool_targets npnameserver)
    endif()
    install(TARGETS ${_nprpc_tool_targets}
      RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
  endif()

  # Export targets
  install(EXPORT nprpcTargets
    FILE nprpcTargets.cmake
    NAMESPACE nprpc::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/nprpc
  )

  # Create package config
  configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/nprpcConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/nprpcConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/nprpc
  )

  # Create version file
  write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/nprpcConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
  )

  # Install config files
  install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/nprpcConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/nprpcConfigVersion.cmake
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/npidl.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/nprpc
  )
endif()
