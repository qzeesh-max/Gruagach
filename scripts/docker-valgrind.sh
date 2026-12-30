#!/usr/bin/env bash
set -euo pipefail

IMAGE_TAG="gruagach-linux:toolchain"
REBUILD=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --rebuild)
            REBUILD=1
            shift
            ;;
        --tag)
            IMAGE_TAG="$2"
            shift 2
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

if ! docker info >/dev/null 2>&1; then
    echo "Docker daemon is not reachable. Start Docker (e.g., 'colima start') and retry." >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

if [[ "$REBUILD" -eq 1 ]] || ! docker image inspect "$IMAGE_TAG" >/dev/null 2>&1; then
    "$SCRIPT_DIR/docker-build.sh" --target toolchain --tag "$IMAGE_TAG"
elif ! docker run --rm "$IMAGE_TAG" command -v valgrind >/dev/null 2>&1; then
    echo "Valgrind not found in $IMAGE_TAG; rebuilding toolchain image..."
    "$SCRIPT_DIR/docker-build.sh" --target toolchain --tag "$IMAGE_TAG"
fi

exec docker run --rm \
    --cap-add=SYS_PTRACE \
    -v "$REPO_ROOT":/workspace \
    -w /workspace \
    "$IMAGE_TAG" \
    bash -euo pipefail -c '
        echo "=== 1. Valgrind Memcheck (non-forking tests incl. exit drain) ==="
        cmake -S /workspace -B /tmp/gruagach-valgrind-build -G Ninja \
            -DCMAKE_CXX_COMPILER=g++ \
            -DCMAKE_BUILD_TYPE=Debug \
            -DGRUAGACH_BUILD_BENCHMARKS=OFF
        cmake --build /tmp/gruagach-valgrind-build

        for t in test_gc_exit_drain test_allocator_edge_cases test_treiber_stack test_reflection test_reflection_complex; do
            echo "--- valgrind: $t ---"
            valgrind \
                --leak-check=full \
                --show-leak-kinds=all \
                --errors-for-leak-kinds=all \
                --track-origins=yes \
                --error-exitcode=1 \
                "/tmp/gruagach-valgrind-build/$t"
        done

        echo "--- valgrind: test_gc_pathological --drain-only ---"
        valgrind \
            --leak-check=full \
            --show-leak-kinds=all \
            --errors-for-leak-kinds=all \
            --track-origins=yes \
            --error-exitcode=1 \
            /tmp/gruagach-valgrind-build/test_gc_pathological --drain-only

        echo "--- valgrind: test_gc_stl_and_heap_roots --drain-only ---"
        valgrind \
            --leak-check=full \
            --show-leak-kinds=all \
            --errors-for-leak-kinds=all \
            --track-origins=yes \
            --error-exitcode=1 \
            /tmp/gruagach-valgrind-build/test_gc_stl_and_heap_roots --drain-only

        echo "--- valgrind: test_gc_multi_tu --drain-only ---"
        valgrind \
            --leak-check=full \
            --show-leak-kinds=all \
            --errors-for-leak-kinds=all \
            --track-origins=yes \
            --error-exitcode=1 \
            /tmp/gruagach-valgrind-build/test_gc_multi_tu --drain-only

        echo "--- valgrind: test_gc_shared_object --drain-only ---"
        valgrind \
            --leak-check=full \
            --show-leak-kinds=all \
            --errors-for-leak-kinds=all \
            --track-origins=yes \
            --error-exitcode=1 \
            /tmp/gruagach-valgrind-build/test_gc_shared_object --drain-only

        echo "--- valgrind: test_gc_exit_drain (GRUAGACH_GC_LOG=trace) ---"
        GRUAGACH_GC_LOG=trace valgrind \
            --leak-check=full \
            --show-leak-kinds=all \
            --errors-for-leak-kinds=all \
            --track-origins=yes \
            --error-exitcode=1 \
            --log-file=/tmp/vg_gc_log.txt \
            /tmp/gruagach-valgrind-build/test_gc_exit_drain 2>/tmp/gc_log_stderr.txt
        cat /tmp/vg_gc_log.txt
        grep -q "Pause Full (Exit Drain)" /tmp/gc_log_stderr.txt
        echo "Verified async GC log flushed cleanly on exit:"
        cat /tmp/gc_log_stderr.txt

        echo ""
        echo "=== 2. AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer (ALL test suites + demo) ==="
        cmake -S /workspace -B /tmp/gruagach-asan-build -G Ninja \
            -DCMAKE_CXX_COMPILER=g++ \
            -DCMAKE_BUILD_TYPE=Debug \
            -DGRUAGACH_ENABLE_ASAN_UBSAN=ON \
            -DGRUAGACH_BUILD_BENCHMARKS=OFF
        cmake --build /tmp/gruagach-asan-build --parallel 2
        ASAN_OPTIONS=detect_leaks=1:detect_stack_use_after_return=0:abort_on_error=1 \
            UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
            ctest --test-dir /tmp/gruagach-asan-build --output-on-failure -V
        ASAN_OPTIONS=detect_leaks=1:detect_stack_use_after_return=0:abort_on_error=1 \
            UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
            /tmp/gruagach-asan-build/gruagach_demo
        ASAN_OPTIONS=detect_leaks=1:detect_stack_use_after_return=0:abort_on_error=1 \
            UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
            /tmp/gruagach-asan-build/gruagach_example_multi_tu
        ASAN_OPTIONS=detect_leaks=1:detect_stack_use_after_return=0:abort_on_error=1 \
            UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
            /tmp/gruagach-asan-build/gruagach_example_shared_plugin

        echo ""
        echo "=== 3. LeakSanitizer (ALL test suites + demo) ==="
        cmake -S /workspace -B /tmp/gruagach-lsan-build -G Ninja \
            -DCMAKE_CXX_COMPILER=g++ \
            -DCMAKE_BUILD_TYPE=Debug \
            -DGRUAGACH_ENABLE_LSAN=ON \
            -DGRUAGACH_BUILD_BENCHMARKS=OFF
        cmake --build /tmp/gruagach-lsan-build
        LSAN_OPTIONS=detect_leaks=1 ctest --test-dir /tmp/gruagach-lsan-build --output-on-failure -V
        LSAN_OPTIONS=detect_leaks=1 /tmp/gruagach-lsan-build/gruagach_demo
        LSAN_OPTIONS=detect_leaks=1 /tmp/gruagach-lsan-build/gruagach_example_multi_tu
        LSAN_OPTIONS=detect_leaks=1 /tmp/gruagach-lsan-build/gruagach_example_shared_plugin
    '
