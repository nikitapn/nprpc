# NPRPC task runner — run `just` to list recipes.

set dotenv-load := true
set shell := ["bash", "-euo", "pipefail", "-c"]

build_dir := env_var_or_default("BUILD_DIR", ".build_relwith_debinfo")
build_type := env_var_or_default("BUILD_TYPE", "RelWithDebInfo")
nproc := `nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4`

# ── default ──────────────────────────────────────────────────────────────────

# List available recipes
default:
    @just --list --unsorted

# ── configure / build ────────────────────────────────────────────────────────

# Install Ubuntu 24.04 packages, fetch all submodules, make the test cert
setup-ubuntu *args:
    scripts/setup-dev-ubuntu.sh {{args}}

# Configure the CMake project (Ninja, all features)
configure:
    cmake -G Ninja -S . -B "{{build_dir}}" \
      -DCMAKE_BUILD_TYPE="{{build_type}}" \
      -DNPRPC_USE_BORINGSSL=ON \
      -DNPRPC_BUILD_TESTS=ON \
      -DNPRPC_BUILD_TOOLS=ON \
      -DNPRPC_ENABLE_QUIC=ON \
      -DNPRPC_ENABLE_HTTP3=ON \
      -DNPRPC_BUILD_DEV_DOCKER=ON \
      -DNPRPC_BUILD_EXAMPLES=ON

# Configure a shared-memory-only build (no TCP/HTTP/WebSocket/SSL/QUIC)
configure-shm:
    cmake -G Ninja -S . -B "{{build_dir}}_shm" \
      -DCMAKE_BUILD_TYPE="{{build_type}}" \
      -DNPRPC_ENABLE_TCP=OFF \
      -DNPRPC_ENABLE_HTTP=OFF \
      -DNPRPC_ENABLE_WEBSOCKET=OFF \
      -DNPRPC_ENABLE_SSL=OFF \
      -DNPRPC_ENABLE_QUIC=OFF \
      -DNPRPC_ENABLE_HTTP3=OFF \
      -DNPRPC_BUILD_TESTS=OFF \
      -DNPRPC_BUILD_TOOLS=ON \
      -DNPRPC_BUILD_JS=OFF \
      -DNPRPC_BUILD_ROUTER=OFF \
      -DNPRPC_USE_BORINGSSL=OFF

# Build a single CMake target (e.g. `just bt nprpc_test`)
bt target:
    cmake --build "{{build_dir}}" --target "{{target}}" -j{{nproc}}

# Build the whole project
build:
    cmake --build "{{build_dir}}" -j{{nproc}}

# ── helpers ──────────────────────────────────────────────────────────────────

[private]
_ensure-bpf binary:
    #!/usr/bin/env bash
    set -euo pipefail
    binary="{{binary}}"
    if [[ ! -x "$binary" ]]; then
      echo "binary not found or not executable: $binary" >&2
      exit 1
    fi
    command -v getcap >/dev/null
    command -v setcap >/dev/null
    caps="$(getcap "$binary" 2>/dev/null || true)"
    if [[ "$caps" == *"cap_net_admin"* && "$caps" == *"cap_bpf"* ]]; then
      exit 0
    fi
    if [[ ${EUID:-$(id -u)} -eq 0 ]]; then
      setcap cap_net_admin,cap_bpf+ep "$binary"
    else
      sudo setcap cap_net_admin,cap_bpf+ep "$binary"
    fi

[private]
_kill-test-procs:
    #!/usr/bin/env bash
    killall -9 npnameserver nprpc_server_test nprpc_test benchmark_server \
      grpc_benchmark_server capnp_benchmark_server 2>/dev/null || true

# ── tests ────────────────────────────────────────────────────────────────────

# Build and run C++ tests (pass ctest args after --, e.g. `just run-cpp-tests -R TestBasic`)
run-cpp-tests *args: (bt "nprpc_test") (bt "nprpc_server_test") (bt "test_http_utils")
    #!/usr/bin/env bash
    set -euo pipefail
    just _ensure-bpf "{{build_dir}}/test/nprpc_test"
    just _kill-test-procs
    set +e
    timeout 160 ctest --test-dir "{{build_dir}}/test" --output-on-failure {{args}}
    code=$?
    echo "Tests exited with code $code"
    exit $code

# Build server binary and run JavaScript/TypeScript tests
run-js-tests: (bt "nprpc_server_test")
    #!/usr/bin/env bash
    set -euo pipefail
    nprpc_js/build_if_stale.sh "{{build_dir}}"
    cd test/js
    if [[ ! -d node_modules ]]; then
      npm ci
    fi
    npm run build
    killall -9 nprpc_server_test npnameserver 2>/dev/null || true
    npm test

# Generate Swift stubs then run Swift package tests (Docker — rebuilds nprpc)
run-swift-tests: gen-swift-stubs
    #!/usr/bin/env bash
    set -euo pipefail
    cd nprpc_swift
    if [[ ! -d ../.build_ubuntu_swift/boost_install/include/boost ]]; then
      echo "Boost not found – building via docker-build-boost.sh …"
      bash docker-build-boost.sh
    fi
    bash docker-build-nprpc.sh
    bash docker-build-swift.sh --test

# Host Swift tests against the local CMake build (no Docker)
run-swift-tests-host *args:
    python3 run_all_tests.py --skip-cmake --skip-cpp --skip-js --swift-host {{args}}

# Run C++, JS, and Swift test suites (wrapper around run_all_tests.py).
# Pre-merge: always run the full suite before merging to main, e.g.:
#   just test-all --swift-host    # preferred local loop
#   just test-all                 # Docker Swift (slower, closer to clean CI)
test-all *args:
    python3 run_all_tests.py {{args}}

# Alias: run C++ tests
test: run-cpp-tests

# ── stubs / codegen ──────────────────────────────────────────────────────────

# Generate Swift stubs from IDL (requires npidl built)
gen-swift-stubs: (bt "npidl")
    #!/usr/bin/env bash
    set -euo pipefail
    export NPIDL="{{build_dir}}/npidl/npidl"
    export BUILD_DIR="{{build_dir}}"
    bash nprpc_swift/gen_stubs.sh

# Quick npidl smoke: regenerate nprpc_test stubs into the build tree
gen-test-idl: (bt "npidl")
    #!/usr/bin/env bash
    set -euo pipefail
    NPIDL="{{build_dir}}/npidl/npidl"
    "$NPIDL" --cpp --output-dir /tmp test/idl/nprpc_test.npidl
    cp /tmp/nprpc_test.cpp "{{build_dir}}/nprpc_test_stub/src/gen/"
    cp /tmp/nprpc_test.hpp "{{build_dir}}/nprpc_test_stub/src/gen/include/"

# ── docs ─────────────────────────────────────────────────────────────────────

# Collect API docs (C++ headers, Swift package, IDL) into <build>/docs/api.json
docs-api:
    #!/usr/bin/env bash
    set -euo pipefail
    out="$PWD/{{build_dir}}/docs"
    export NPRPC_BUILD_DIR="{{build_dir}}"
    # Swift has no standalone extractor that copes with C++ interop; the
    # compiler writes the symbol graph during an ordinary build instead.
    modules=(NPRPC NPRPCWeb)
    graphs=()
    for module in "${modules[@]}"; do
      swift build --package-path nprpc_swift --target "$module" \
        --scratch-path "$out/swift-build" \
        -Xswiftc -emit-symbol-graph -Xswiftc -emit-symbol-graph-dir -Xswiftc "$out/swift-symbols" \
        -Xswiftc -symbol-graph-minimum-access-level -Xswiftc public
      graphs+=("$out/swift-symbols/$module.symbols.json")
    done
    cmake -S . -B "{{build_dir}}" -DNPRPC_DOCS_SWIFT_SYMBOLS="$(IFS=';'; echo "${graphs[*]}")" >/dev/null
    cmake --build "{{build_dir}}" --target docs_api
    echo "API docs: $out/api.json"

# Serve the docs site with live reload of api.json and templates (after docs-api)
docs-serve port="8080":
    cd docs/site && swift build --product docs-server
    cd docs/site && DOCS_PORT={{port}} DOCS_TEMPLATE_RELOAD=1 \
      DOCS_API="{{join(justfile_directory(), build_dir)}}/docs/api.json" \
      ./.build/debug/docs-server

# ── benchmarks ───────────────────────────────────────────────────────────────

# Build and run Google Benchmark suite (pass filters after --)
run-benchmarks *args: (bt "nprpc_benchmarks")
    #!/usr/bin/env bash
    set -euo pipefail
    # Both QUIC peers load the short-lived localhost certificate at startup.
    bash certs/create.sh --if-stale
    just _ensure-bpf "{{build_dir}}/benchmark/benchmark_server"
    just _kill-test-procs
    "./{{build_dir}}/benchmark/nprpc_benchmarks" {{args}} 2>&1 #\
      #| awk '/----------/{f=1} /NPRPC Benchmark Environment Teardown/{f=0} f'

# Swift↔Swift benches (SHM default). Ex: just run-swift-benchmarks -- --filter EmptyCall
run-swift-benchmarks *args: gen-swift-stubs (bt "nprpc")
    #!/usr/bin/env bash
    set -euo pipefail
    export NPRPC_BUILD_DIR="{{build_dir}}"
    cd nprpc_swift
    swift run -c release nprpc-swift-benchmark -- {{args}}

# Record Swift SHM baseline to benchmark/results/swift/ (JSON+CSV + latest aliases)
run-swift-benchmarks-baseline *args: gen-swift-stubs (bt "nprpc")
    #!/usr/bin/env bash
    set -euo pipefail
    export NPRPC_BUILD_DIR="{{build_dir}}"
    out_dir="benchmark/results/swift"
    mkdir -p "$out_dir"
    stamp="$(date -u +%Y%m%dT%H%M%SZ)"
    json="${out_dir}/baseline_${stamp}.json"
    csv="${out_dir}/baseline_${stamp}.csv"
    cd nprpc_swift
    # User args first; force transport + output paths last so baselines stay predictable.
    swift run -c release nprpc-swift-benchmark -- \
      {{args}} \
      --transport shm \
      --json "../${json}" \
      --csv "../${csv}"
    # Keep stable names pointing at the latest run for easy diffs.
    cp -f "../${json}" "../${out_dir}/baseline.json"
    cp -f "../${csv}" "../${out_dir}/baseline.csv"
    echo "Baseline written:"
    echo "  ${json}"
    echo "  ${csv}"
    echo "  ${out_dir}/baseline.json (latest)"

# ── docker / images ──────────────────────────────────────────────────────────

# Build the shared GPAC tools once for development and production images.
build-gpac-image image="nprpc-gpac" tag="26.07.0":
    DOCKER_BUILDKIT=1 docker build -f Dockerfile.gpac -t "{{image}}:{{tag}}" .

# Build the nprpc-dev Docker image (`just build-dev-image` or `just build-dev-image myrepo/nprpc 1.0`)
build-dev-image image="nprpc-dev" tag="latest":
    #!/usr/bin/env bash
    set -euo pipefail
    root="$(pwd)"
    image="${IMAGE_NAME:-{{image}}}"
    tag="${IMAGE_TAG:-{{tag}}}"
    get_git_commit() {
      if git -C "$1" rev-parse HEAD >/dev/null 2>&1; then
        git -C "$1" rev-parse HEAD
      else
        printf '%s' "unavailable"
      fi
    }
    third_party_commits="${THIRD_PARTY_GIT_COMMITS:-}"
    if [[ -z "$third_party_commits" && -d third_party ]]; then
      while IFS= read -r name; do
        [[ -n "$name" ]] || continue
        [[ -n "$third_party_commits" ]] && third_party_commits+="|"
        third_party_commits+="${name}=$(get_git_commit "third_party/$name")"
      done < <(find third_party -mindepth 1 -maxdepth 1 -type d -printf '%f\n' | sort)
    fi
    project_commit="${PROJECT_GIT_COMMIT:-$(get_git_commit "$root")}"
    export DOCKER_BUILDKIT=1
    echo "Building ${image}:${tag} …"
    just build-gpac-image
    docker build \
      -f Dockerfile.dev \
      -t "${image}:${tag}" \
      --build-arg NPRPC_PROJECT_GIT_COMMIT="${project_commit}" \
      --build-arg NPRPC_THIRD_PARTY_GIT_COMMITS="${third_party_commits}" \
      .
    echo "✓ Image built: ${image}:${tag}"

# Build nprpc-runtime from a dev image: the production base for NPRPC apps (see docs/DOCKER_RUNTIME_IMAGE.md)
build-runtime-image dev_image="nprpc-dev:latest" image="nprpc-runtime":
    #!/usr/bin/env bash
    set -euo pipefail
    label() { docker image inspect "{{dev_image}}" --format "{{{{index .Config.Labels \"$1\"}}"; }
    version="$(label org.opencontainers.image.version)"
    revision="$(label org.opencontainers.image.revision)"
    if [[ -z "$revision" || "$revision" == "unknown" || "$revision" == "<no value>" ]]; then
      # Dev images built before the revision label: identify by image id.
      revision="$(docker image inspect "{{dev_image}}" --format '{{{{.Id}}' | sed 's/^sha256://')"
      short="img${revision:0:10}"
    else
      short="${revision:0:10}"
    fi
    tag="${version:-0}-${short}"
    # Identifies the exact libnprpc apps must be built against (see Dockerfile.runtime).
    lib_sha="$(docker run --rm --entrypoint sha256sum "{{dev_image}}" /opt/nprpc/lib/libnprpc.so.1.0.0 | cut -d' ' -f1)"
    export DOCKER_BUILDKIT=1
    echo "Building {{image}}:${tag} from {{dev_image}} …"
    docker build -f Dockerfile.runtime \
      --build-arg DEV_IMAGE="{{dev_image}}" \
      --build-arg NPRPC_VERSION="${version}" \
      --build-arg NPRPC_REVISION="${revision}" \
      --build-arg NPRPC_LIB_SHA256="${lib_sha}" \
      -t "{{image}}:${tag}" -t "{{image}}:latest" .
    echo "✓ Image built: {{image}}:${tag} (also tagged latest)"
    docker image ls "{{image}}"

# Copy a runtime image to a Docker host over ssh, unless it already has it (`just ship-runtime-image debian@host nprpc-runtime:1.0.0-abc`)
ship-runtime-image ssh image="nprpc-runtime:latest":
    #!/usr/bin/env bash
    set -euo pipefail
    id="$(docker image inspect "{{image}}" --format '{{{{.Id}}')"
    tags="$(docker image inspect "{{image}}" --format '{{{{join .RepoTags " "}}')"
    if ssh "{{ssh}}" "docker image inspect --format '{{{{.Id}}' {{image}} 2>/dev/null" | grep -qx "$id"; then
      echo "{{ssh}} already has {{image}} ($id)"
    else
      echo "Sending {{image}} ($tags) to {{ssh}} …"
      # docker save keeps the layer digests, so images built FROM it on the
      # host share its layers.
      docker save $tags | gzip | ssh "{{ssh}}" 'gunzip | docker load'
    fi

# ── profiling / misc ─────────────────────────────────────────────────────────

# Profile LargeData10MB TCP benchmark with perf
profile:
    #!/usr/bin/env bash
    set -euo pipefail
    cmake -S . -B .build_perf -G Ninja \
      -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DCMAKE_CXX_FLAGS="-fno-omit-frame-pointer" \
      -DNPRPC_BUILD_TESTS=ON \
      -DNPRPC_BUILD_TOOLS=ON \
      -DNPRPC_ENABLE_QUIC=ON \
      -DNPRPC_ENABLE_HTTP3=ON \
      -DNPRPC_BUILD_EXAMPLES=ON
    cmake --build .build_perf --target nprpc_benchmarks -j{{nproc}}
    just _kill-test-procs
    NPRPC_URING=1 perf record -g -F 999 \
      .build_perf/benchmark/nprpc_benchmarks \
      --benchmark_filter="LargeData10MB/1" \
      --benchmark_min_time=5s
    perf report --no-children -g graph,0.5,caller

# Profile HTTP/3 1MB serving (delegates to profile_http3.sh)
profile-http3-1mb *args:
    ./profile_http3.sh {{args}}

# Line counts (cloc), excluding generated/third_party noise
statistics:
    cloc . --exclude-lang=SVG,XML,zsh \
      --fullpath \
      --not-match-d='build|gen|Generated|node_modules|third_party|dist|\.build_.*|\.cache|\.github|\.clang-format' \
      --not-match-f='nprpc_nameserver\.hpp|package-lock\.json|nprpc_base\.hpp'

# ── nprpc_devtools ───────────────────────────────────────────────────────────

# Install deps if needed, then vite-build the Chrome extension into nprpc_devtools/dist
devtools-build:
    #!/usr/bin/env bash
    set -euo pipefail
    cd nprpc_devtools
    if [[ ! -d node_modules ]]; then
      npm ci
    fi
    npm run build

# Build (via prepack) and create the npm tarball in nprpc_devtools/
devtools-pack:
    #!/usr/bin/env bash
    set -euo pipefail
    cd nprpc_devtools
    if [[ ! -d node_modules ]]; then
      npm ci
    fi
    npm pack
    echo "Packed tarball in nprpc_devtools/ (see nprpc-devtools-*.tgz)"

# ── examples ─────────────────────────────────────────────────────────────────

# Live-blog: generate stubs
live-blog-stubs: (bt "npidl")
    python3 examples/live-blog/scripts/gen_stubs.py --npidl "{{build_dir}}/npidl/npidl"

# Live-blog: build Swift server
live-blog-build-swift *args:
    bash examples/live-blog/scripts/build-swift-server.sh {{args}}

# Live-blog: run Swift server
live-blog-run-swift *args:
    bash examples/live-blog/scripts/run-swift-server.sh {{args}}

# ── npquicrouter ─────────────────────────────────────────────────────────────

# Build (and optionally deploy) npquicrouter for VPS
npquicrouter-build-vps *args:
    bash npquicrouter/build-vps.sh {{args}}
