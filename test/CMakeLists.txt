# NPRPC Tests

# Find GTest
find_package(GTest REQUIRED)

# Exercise the Swift ABI boundary and completion ownership from C++ as well.
add_executable(test_swift_bridge_errors
  src/test_swift_bridge_errors.cpp
  ../nprpc_swift/Sources/CNprpc/nprpc_bridge.cpp
)
target_link_libraries(test_swift_bridge_errors PRIVATE nprpc::nprpc GTest::gtest_main)
add_test(NAME SwiftBridgeErrors COMMAND test_swift_bridge_errors)

# Generate test IDL files
include(../cmake/npidl.cmake)

set(IDL_FILES 
  ${CMAKE_CURRENT_SOURCE_DIR}/idl/nprpc_test.npidl
)

npidl_generate_idl_files("${IDL_FILES}" nprpc_test_stub)

add_custom_target(
  nprpc_test_gen
  DEPENDS 
    ${nprpc_test_stub_GENERATED_SOURCES}
    ${nprpc_test_stub_GENERATED_HEADERS}
    ${nprpc_test_stub_GENERATED_TS}
  COMMENT
    "Generating all nprpc_test_stub files"
)

# Integration tests need TCP + HTTP + WebSocket + SSL (nameserver + all
# transport permutations). Shared-memory unit tests below still build when
# those transports are compiled out.
if(NPRPC_ENABLE_TCP AND NPRPC_ENABLE_HTTP AND NPRPC_ENABLE_WEBSOCKET AND NPRPC_ENABLE_SSL)

# Main test executable for C++ tests
add_executable(nprpc_test
  src/main.cpp
  src/basic.cpp
  src/streams.cpp
  src/concurrent.cpp
  src/fd_passing.cpp
  ${nprpc_test_stub_GENERATED_SOURCES}
)

add_dependencies(nprpc_test nprpc_test_gen)
if(TARGET npnameserver)
  add_dependencies(nprpc_test npnameserver)
endif()

target_include_directories(nprpc_test
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${nprpc_test_stub_INCLUDE_DIR}
)

target_link_libraries(nprpc_test
  PRIVATE
    GTest::gtest_main
    nprpc::nprpc
)

target_compile_definitions(nprpc_test
  PRIVATE
    NPRPC_USE_GTEST
    NPRPC_BUILD_DIR="${CMAKE_BINARY_DIR}"
    NPRPC_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
    $<$<BOOL:${NPRPC_ENABLE_QUIC}>:NPRPC_HAS_QUIC>
)

# Server for JavaScript tests
add_executable(nprpc_server_test
  src/server.cpp
  ${nprpc_test_stub_GENERATED_SOURCES}
)

add_dependencies(nprpc_server_test nprpc_test_gen)

target_include_directories(nprpc_server_test
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${nprpc_test_stub_INCLUDE_DIR}
)

target_link_libraries(nprpc_server_test
  PRIVATE
    nprpc::nprpc
)

target_compile_definitions(nprpc_server_test
  PRIVATE
    NPRPC_BUILD_DIR="${CMAKE_BINARY_DIR}"
    NPRPC_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
    $<$<BOOL:${NPRPC_ENABLE_QUIC}>:NPRPC_HAS_QUIC>
)

# Add JavaScript tests if enabled
if(NPRPC_BUILD_JS AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/js)
  add_subdirectory(js)
  # Keep C++ server and JS stubs in lockstep: building the JS test server
  # also regenerates/copies TypeScript stubs from the IDL so they cannot drift.
  add_dependencies(nprpc_server_test nprpc_test_js_gen)
endif()

# Enable testing
include(GoogleTest)

# Add a simple test that runs the executable
add_test(
  NAME nprpc_all_tests
  COMMAND nprpc_test
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/..
)

# Set test properties
set_tests_properties(nprpc_all_tests PROPERTIES
  TIMEOUT 120
)

# Discover individual tests
gtest_discover_tests(nprpc_test
  PROPERTIES
    TIMEOUT 120
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/..
  DISCOVERY_TIMEOUT 30
  DISCOVERY_MODE PRE_TEST
)

# Custom target to run tests manually
add_custom_target(run_nprpc_tests
  COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
  DEPENDS nprpc_test
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMENT "Running nprpc tests..."
)

# Custom target to run tests with verbose output
add_custom_target(run_nprpc_tests_verbose
  COMMAND ${CMAKE_CTEST_COMMAND} --verbose
  DEPENDS nprpc_test
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMENT "Running nprpc tests with verbose output..."
)

# Run tests automatically after building the main test executable
# add_custom_command(
#   TARGET nprpc_test
#   POST_BUILD
#   COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
#   WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
#   COMMENT "Automatically running nprpc C++ tests after build..."
# )

endif() # NPRPC_ENABLE_TCP AND HTTP AND WEBSOCKET AND SSL

# Test executable for lock-free ring buffer
add_executable(test_lock_free_ring_buffer
  src/test_lock_free_ring_buffer.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../src/thread_identity.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../src/logging.cpp
)

target_include_directories(test_lock_free_ring_buffer
  PRIVATE 
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
)

target_link_libraries(test_lock_free_ring_buffer
  PRIVATE
    Boost::headers
    GTest::gtest
    Threads::Threads
    $<$<PLATFORM_ID:Linux>:rt>   # shm_open
)

# They compile library sources, which include generated headers.
add_dependencies(test_lock_free_ring_buffer nprpc_copy_headers)
add_test(NAME LockFreeRingBuffer COMMAND test_lock_free_ring_buffer)

# Test executable for variant / one-of feature (pure type tests, no nameserver needed)
add_executable(test_variant
  src/test_variant.cpp
  src/test_variant_validation.cpp
)

add_dependencies(test_variant nprpc_test_gen)

target_include_directories(test_variant
  PRIVATE
    ${CMAKE_BINARY_DIR}/nprpc_test_stub/src/gen
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${nprpc_test_stub_INCLUDE_DIR}
)

target_compile_definitions(test_variant
  PRIVATE
    NPRPC_USE_GTEST
)

target_link_libraries(test_variant
  PRIVATE
    nprpc::nprpc
    GTest::gtest_main
)

gtest_discover_tests(test_variant
  PROPERTIES
    TIMEOUT 30
  DISCOVERY_TIMEOUT 15
  DISCOVERY_MODE PRE_TEST
)

# ObjectPtr reference counting (header-only, no runtime needed)
add_executable(test_object_ptr
  src/test_object_ptr.cpp
)

target_include_directories(test_object_ptr
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

target_link_libraries(test_object_ptr
  PRIVATE
    GTest::gtest_main
)

gtest_discover_tests(test_object_ptr
  PROPERTIES
    TIMEOUT 30
  DISCOVERY_TIMEOUT 15
  DISCOVERY_MODE PRE_TEST
)

# Test executable for shared memory endpoint
add_executable(test_shared_memory_endpoint
  src/test_shared_memory_endpoint.cpp
)

target_include_directories(test_shared_memory_endpoint 
  PRIVATE 
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

target_link_libraries(test_shared_memory_endpoint 
  PRIVATE 
    nprpc::nprpc 
    GTest::gtest
)

add_test(NAME SharedMemoryEndpoint COMMAND test_shared_memory_endpoint)

# Test executable for shared memory listener
add_executable(test_shared_memory_listener
  src/test_shared_memory_listener.cpp
)

target_include_directories(test_shared_memory_listener 
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

target_link_libraries(test_shared_memory_listener 
  PRIVATE
    nprpc::nprpc
    GTest::gtest
    Threads::Threads
)

add_test(NAME SharedMemoryListener COMMAND test_shared_memory_listener)

# Test executable for shared memory peer-death detection
add_executable(test_shared_memory_peer_liveness
  src/test_shared_memory_peer_liveness.cpp
)

target_include_directories(test_shared_memory_peer_liveness
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

target_link_libraries(test_shared_memory_peer_liveness
  PRIVATE
    nprpc::nprpc
    GTest::gtest
    Threads::Threads
)

add_test(NAME SharedMemoryPeerLiveness COMMAND test_shared_memory_peer_liveness)

# Test executable for the stale-segment sweep
add_executable(test_shared_memory_reaper
  src/test_shared_memory_reaper.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../src/shm/process_identity.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../src/thread_identity.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../src/logging.cpp
)

target_include_directories(test_shared_memory_reaper
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
)

target_link_libraries(test_shared_memory_reaper
  PRIVATE
    Boost::headers
    GTest::gtest_main
    Threads::Threads
    $<$<PLATFORM_ID:Linux>:rt>   # shm_open
)

# They compile library sources, which include generated headers.
add_dependencies(test_shared_memory_reaper nprpc_copy_headers)
add_test(NAME SharedMemoryReaper COMMAND test_shared_memory_reaper)

# Test executable for stream backpressure (full ring / credit exhaustion)
add_executable(test_stream_backpressure
  src/test_stream_backpressure.cpp
)

add_dependencies(test_stream_backpressure nprpc_test_gen)

target_include_directories(test_stream_backpressure
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${nprpc_test_stub_INCLUDE_DIR}
)

target_link_libraries(test_stream_backpressure
  PRIVATE
    nprpc::nprpc
    GTest::gtest_main
    Threads::Threads
)

add_test(NAME StreamBackpressure COMMAND test_stream_backpressure)

set_tests_properties(StreamBackpressure PROPERTIES TIMEOUT 60)

# Test executable for stream teardown (what a dead session does to a handler)
add_executable(test_stream_teardown
  src/test_stream_teardown.cpp
)

add_dependencies(test_stream_teardown nprpc_test_gen)

target_include_directories(test_stream_teardown
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${nprpc_test_stub_INCLUDE_DIR}
)

target_link_libraries(test_stream_teardown
  PRIVATE
    nprpc::nprpc
    GTest::gtest_main
    Threads::Threads
)

add_test(NAME StreamTeardown COMMAND test_stream_teardown)

set_tests_properties(StreamTeardown PROPERTIES TIMEOUT 60)

# Test executable for HTTP utility helpers
if(NPRPC_ENABLE_HTTP)
add_executable(test_http_utils
  src/test_http_utils.cpp
  ../src/http/http_utils.cpp
)

target_include_directories(test_http_utils
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_SOURCE_DIR}/third_party/unordered_dense/include
)

target_link_libraries(test_http_utils
  PRIVATE
    nprpc::nprpc
    GTest::gtest
)

add_test(NAME HttpUtils COMMAND test_http_utils)

# Content-coding negotiation and the encoders, checked by round-tripping
# through the decoders. The sources are compiled in because libnprpc keeps
# these symbols hidden.
add_executable(test_http_compression
  src/test_http_compression.cpp
  ../src/http/http_compression.cpp
)

target_include_directories(test_http_compression
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

target_link_libraries(test_http_compression
  PRIVATE
    zlibstatic
    brotlienc
    brotlidec
    GTest::gtest
    GTest::gtest_main
)

add_test(NAME HttpCompression COMMAND test_http_compression)

add_executable(test_http_page_cache
  src/test_http_page_cache.cpp
  ../src/http/http_page_cache.cpp
  ../src/http/http_compression.cpp
)

target_include_directories(test_http_page_cache
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

target_link_libraries(test_http_page_cache
  PRIVATE
    zlibstatic
    brotlienc
    brotlidec
    GTest::gtest
    GTest::gtest_main
)

add_test(NAME HttpPageCache COMMAND test_http_page_cache)
endif() # NPRPC_ENABLE_HTTP

# HTTP/3 Shell Script Tests (requires server to be started manually or via wrapper)
if(NPRPC_ENABLE_HTTP3)
  # Create a wrapper script that starts the server, runs tests, and stops it
  configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/test_http3_rpc.sh
    ${CMAKE_CURRENT_BINARY_DIR}/test_http3_rpc.sh
    COPYONLY
  )

  # Create a test wrapper script
  file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/run_http3_tests.sh
"#!/bin/bash
# Auto-generated wrapper to run HTTP/3 tests with server

SCRIPT_DIR=\"$(cd \"$(dirname \"\${BASH_SOURCE[0]}\")\" && pwd)\"
SERVER=\"\${SCRIPT_DIR}/nprpc_server_test\"
TEST_SCRIPT=\"\${SCRIPT_DIR}/test_http3_rpc.sh\"

  ensure_nprpc_bpf_capabilities() {
    local binary=\"\${1:?binary path is required}\"
    local current_caps=\"\"

    command -v getcap >/dev/null 2>&1 || {
      echo \"Required command not found: getcap\" >&2
      exit 1
    }
    command -v setcap >/dev/null 2>&1 || {
      echo \"Required command not found: setcap\" >&2
      exit 1
    }

    if [[ ! -x \"\$binary\" ]]; then
      echo \"nprpc_server_test not found or not executable: \$binary\" >&2
      exit 1
    fi

    current_caps=\"$(getcap \"\$binary\" 2>/dev/null || true)\"
    if [[ \"\$current_caps\" == *\"cap_net_admin\"* && \"\$current_caps\" == *\"cap_bpf\"* ]]; then
      return 0
    fi

    if [[ \${EUID:-$(id -u)} -eq 0 ]]; then
      setcap cap_net_admin,cap_bpf+ep \"\$binary\"
    else
      # sudo -v || {
      #   echo \"Failed to obtain sudo permissions; cannot grant BPF capabilities to nprpc_server_test\" >&2
      #   exit 1
      # }
      sudo setcap cap_net_admin,cap_bpf+ep \"\$binary\"
    fi
  }

cleanup() {
    # Kill server and nameserver processes
    kill \$SERVER_PID 2>/dev/null
    pkill -P \$SERVER_PID 2>/dev/null  # Kill child processes (nameserver)
    sleep 1
    kill -9 \$SERVER_PID 2>/dev/null   # Force kill if still running
    pkill -9 -f npnameserver 2>/dev/null
}

trap cleanup EXIT

# Start server in background
ensure_nprpc_bpf_capabilities \"\$SERVER\"
\"\$SERVER\" &
SERVER_PID=\$!

# Wait for server to start
sleep 3

# Run tests
\"\$TEST_SCRIPT\"
RESULT=\$?

exit \$RESULT
")

  # Make the wrapper executable
  file(CHMOD ${CMAKE_CURRENT_BINARY_DIR}/run_http3_tests.sh
    PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                GROUP_READ GROUP_EXECUTE
                WORLD_READ WORLD_EXECUTE
  )
  
  # Needs setcap and a curl with HTTP/3.  Http3Client covers other systems.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(
      NAME HTTP3Transport
      COMMAND ${CMAKE_CURRENT_BINARY_DIR}/run_http3_tests.sh
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    )

    set_tests_properties(HTTP3Transport PROPERTIES
      TIMEOUT 60
      LABELS "http3;integration"
    )
  endif()
  
  # Add dependency on the server test executable
  if(TARGET nprpc_test)
    add_dependencies(nprpc_test nprpc_server_test)
  endif()
endif()

# Ensure the auxiliary shared-memory test executables are built before
# running the post-build CTest invocation on the main `nprpc_test` target.
if(TARGET nprpc_test)
  set(_nprpc_test_aux_deps
    test_lock_free_ring_buffer
    test_shared_memory_endpoint
    test_shared_memory_listener
    test_shared_memory_peer_liveness
  )
  if(TARGET test_http_utils)
    list(APPEND _nprpc_test_aux_deps test_http_utils)
  endif()
  add_dependencies(nprpc_test ${_nprpc_test_aux_deps})
endif()

# File descriptors between two processes over shared memory (forks; no
# nameserver needed)
add_executable(test_fd_passing_ipc
  src/test_fd_passing_ipc.cpp
  ${nprpc_test_stub_GENERATED_SOURCES}
)

add_dependencies(test_fd_passing_ipc nprpc_test_gen)

target_include_directories(test_fd_passing_ipc
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${nprpc_test_stub_INCLUDE_DIR}
)

target_link_libraries(test_fd_passing_ipc
  PRIVATE
    nprpc::nprpc
    GTest::gtest_main
)

gtest_discover_tests(test_fd_passing_ipc
  PROPERTIES
    TIMEOUT 60
  DISCOVERY_TIMEOUT 15
  DISCOVERY_MODE PRE_TEST
)

# Periodic stream pacing must preserve credit flow control and cancellation.
add_executable(test_stream_pacing src/test_stream_pacing.cpp)
target_link_libraries(test_stream_pacing PRIVATE nprpc::nprpc)
add_test(NAME stream_pacing COMMAND test_stream_pacing)

add_executable(test_telemetry_counters ${CMAKE_CURRENT_SOURCE_DIR}/../nprpc_monitor/tests/counters.cpp)
target_link_libraries(test_telemetry_counters PRIVATE nprpc::nprpc)
add_test(NAME telemetry_counters COMMAND test_telemetry_counters)

add_executable(test_router_country_table ${CMAKE_CURRENT_SOURCE_DIR}/src/test_router_country_table.cpp)
target_include_directories(test_router_country_table PRIVATE ${CMAKE_SOURCE_DIR}/npquicrouter/src)
add_test(NAME RouterCountryTable COMMAND test_router_country_table)

add_executable(test_quic_connection_limiter ${CMAKE_CURRENT_SOURCE_DIR}/src/test_quic_connection_limiter.cpp)
target_link_libraries(test_quic_connection_limiter PRIVATE nprpc::nprpc)
add_test(NAME QuicConnectionLimiter COMMAND test_quic_connection_limiter)

if(NPRPC_ENABLE_QUIC)
  add_executable(test_telemetry_builder src/test_telemetry_builder.cpp)
  target_link_libraries(test_telemetry_builder PRIVATE nprpc::nprpc)
  add_test(NAME telemetry_builder COMMAND test_telemetry_builder)
endif()

if(NPRPC_ENABLE_QUIC)
  add_executable(test_quic_frame_reader src/test_quic_frame_reader.cpp)
  target_include_directories(test_quic_frame_reader PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/quic)
  target_link_libraries(test_quic_frame_reader PRIVATE nprpc::nprpc GTest::gtest_main)
  add_test(NAME QuicFrameReader COMMAND test_quic_frame_reader)

  add_executable(test_quic_udp_receiver src/test_quic_udp_receiver.cpp)
  target_include_directories(test_quic_udp_receiver PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/quic)
  target_link_libraries(test_quic_udp_receiver PRIVATE nprpc::nprpc GTest::gtest_main)
  if(APPLE)
    target_compile_definitions(test_quic_udp_receiver PRIVATE __APPLE_USE_RFC_3542)
  endif()
  add_test(NAME QuicUdpReceiver COMMAND test_quic_udp_receiver)

  add_executable(quic_tls_fixture src/quic_tls_fixture.cpp ${nprpc_test_stub_GENERATED_SOURCES})
  target_include_directories(quic_tls_fixture PRIVATE ${nprpc_test_stub_INCLUDE_DIR})
  target_link_libraries(quic_tls_fixture PRIVATE nprpc::nprpc)
  add_dependencies(quic_tls_fixture nprpc_test_gen)
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_test(NAME QuicTLS COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/quic_tls_test.py $<TARGET_FILE:quic_tls_fixture>)
    set_tests_properties(QuicTLS PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
    add_test(NAME QuicListenerLimits COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/quic_listener_limits_test.py
      $<TARGET_FILE:quic_tls_fixture>
      ${CMAKE_SOURCE_DIR}/certs/out/localhost.crt ${CMAKE_SOURCE_DIR}/certs/out/localhost.key)
    set_tests_properties(QuicListenerLimits PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
  endif()
endif()

find_package(Python3 COMPONENTS Interpreter QUIET)
if(TARGET npidl AND Python3_Interpreter_FOUND)
  add_test(NAME NpidlSchemaHash COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/npidl/test/integration_tests/schema_hash_test.py $<TARGET_FILE:npidl>)
endif()

if(NPRPC_ENABLE_HTTP3)
  add_executable(http3_rebinding_fixture src/http3_rebinding_fixture.cpp)
  target_link_libraries(http3_rebinding_fixture PRIVATE nprpc::nprpc)
  add_dependencies(nprpc_test http3_rebinding_fixture)
  if(Python3_Interpreter_FOUND)
    add_test(NAME Http3Client COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/http3_transport_test.py $<TARGET_FILE:http3_rebinding_fixture>
      ${CMAKE_SOURCE_DIR}/certs/out/localhost.crt ${CMAKE_SOURCE_DIR}/certs/out/localhost.key)
    set_tests_properties(Http3Client PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
  endif()
endif()

if(NPRPC_ENABLE_HTTP3 AND NPRPC_BUILD_ROUTER)
  add_executable(http3_migration_client src/http3_migration_client.cpp)
  target_compile_features(http3_migration_client PRIVATE cxx_std_20)
  target_include_directories(http3_migration_client PRIVATE
    ${CMAKE_SOURCE_DIR}/third_party/ngtcp2/lib/includes
    ${CMAKE_BINARY_DIR}/third_party/ngtcp2/lib/includes
    ${CMAKE_SOURCE_DIR}/third_party/ngtcp2/crypto/includes)
  if(NPRPC_USE_BORINGSSL)
    target_link_libraries(http3_migration_client PRIVATE
      ngtcp2_crypto_boringssl_static ngtcp2_static OpenSSL::SSL OpenSSL::Crypto)
  else()
    target_link_libraries(http3_migration_client PRIVATE
      ngtcp2_crypto_ossl_static ngtcp2_static OpenSSL::SSL OpenSSL::Crypto)
  endif()

  # The test runs these, and the usual test targets are what gets built before it.
  add_dependencies(nprpc_test npquicrouter http3_migration_client)
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_test(NAME Http3RouterRebinding COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/http3_router_rebinding_test.py
      $<TARGET_FILE:http3_rebinding_fixture> $<TARGET_FILE:npquicrouter>
      ${CMAKE_SOURCE_DIR}/certs/out/localhost.crt ${CMAKE_SOURCE_DIR}/certs/out/localhost.key)
    set_tests_properties(Http3RouterRebinding PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
    add_test(NAME Http3RouterMigration COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/http3_router_migration_test.py
      $<TARGET_FILE:http3_rebinding_fixture> $<TARGET_FILE:npquicrouter>
      ${CMAKE_SOURCE_DIR}/certs/out/localhost.crt ${CMAKE_SOURCE_DIR}/certs/out/localhost.key
      $<TARGET_FILE:http3_migration_client>)
    set_tests_properties(Http3RouterMigration PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
    add_test(NAME RouterLimits COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/router_limits_test.py
      $<TARGET_FILE:http3_rebinding_fixture> $<TARGET_FILE:npquicrouter>
      ${CMAKE_SOURCE_DIR}/certs/out/localhost.crt ${CMAKE_SOURCE_DIR}/certs/out/localhost.key)
    set_tests_properties(RouterLimits PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
  endif()
endif()
