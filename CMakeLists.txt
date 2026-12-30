cmake_minimum_required(VERSION 3.20)
project(Gruagach LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(GRUAGACH_ENABLE_COVERAGE "Enable GCC gcov coverage instrumentation" OFF)
option(GRUAGACH_ENABLE_LSAN "Enable LeakSanitizer (-fsanitize=leak)" OFF)
option(GRUAGACH_ENABLE_ASAN_UBSAN "Enable AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(GRUAGACH_BUILD_BENCHMARKS "Build performance benchmarks" ON)

set(GRUAGACH_COMPILE_OPTIONS
    -freflection
    -Wall
    -Wextra
    -Wpedantic
    -pthread
)

add_library(gruagach STATIC
    src/allocator.cpp
    src/gc_log.cpp
    src/memory_pressure.cpp
    src/thread_snapshot.cpp
    src/collector.cpp
)

target_include_directories(gruagach PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_options(gruagach PUBLIC ${GRUAGACH_COMPILE_OPTIONS})
target_link_options(gruagach PUBLIC -pthread)

if(WIN32)
    target_link_options(gruagach PUBLIC -static-libgcc -static-libstdc++)
    if(NOT GRUAGACH_ENABLE_COVERAGE)
        target_link_options(gruagach PUBLIC -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic)
    endif()
endif()

if(GRUAGACH_ENABLE_COVERAGE)
    target_compile_options(gruagach PUBLIC -O0 -g --coverage -DGRUAGACH_COVERAGE=1)
    target_link_options(gruagach PUBLIC --coverage)
endif()

if(GRUAGACH_ENABLE_LSAN)
    target_compile_options(gruagach PUBLIC -O1 -g -fno-omit-frame-pointer -fsanitize=leak)
    target_link_options(gruagach PUBLIC -fsanitize=leak)
endif()

if(GRUAGACH_ENABLE_ASAN_UBSAN)
    target_compile_options(gruagach PUBLIC -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all)
    target_link_options(gruagach PUBLIC -fsanitize=address,undefined)
endif()

enable_testing()

function(gruagach_add_test target source)
    add_executable(${target} ${source})
    target_link_libraries(${target} PRIVATE gruagach)
    add_test(NAME ${target} COMMAND ${target})
endfunction()

gruagach_add_test(test_treiber_stack tests/test_treiber_stack.cpp)
gruagach_add_test(test_reflection tests/test_reflection.cpp)
gruagach_add_test(test_reflection_complex tests/test_reflection_complex.cpp)
gruagach_add_test(test_allocator_edge_cases tests/test_allocator_edge_cases.cpp)
gruagach_add_test(test_gc_basic tests/test_gc_basic.cpp)
gruagach_add_test(test_gc_complex tests/test_gc_complex.cpp)
gruagach_add_test(test_crtp_hierarchy tests/test_crtp_hierarchy.cpp)
gruagach_add_test(test_gc_adversarial tests/test_gc_adversarial.cpp)
gruagach_add_test(test_gc_multithreaded tests/test_gc_multithreaded.cpp)
gruagach_add_test(test_gc_drain tests/test_gc_drain.cpp)
gruagach_add_test(test_gc_exit_drain tests/test_gc_exit_drain.cpp)
gruagach_add_test(test_gc_logging tests/test_gc_logging.cpp)
gruagach_add_test(test_gc_destruction_order tests/test_gc_destruction_order.cpp)
gruagach_add_test(test_gc_auto_trigger tests/test_gc_auto_trigger.cpp)
gruagach_add_test(test_gc_generational tests/test_gc_generational.cpp)
gruagach_add_test(test_gc_pathological tests/test_gc_pathological.cpp)
gruagach_add_test(test_gc_stl_and_heap_roots tests/test_gc_stl_and_heap_roots.cpp)

add_executable(gruagach_demo examples/demo.cpp)
target_link_libraries(gruagach_demo PRIVATE gruagach)

if(GRUAGACH_BUILD_BENCHMARKS)
    add_executable(gruagach_bench benchmarks/bench_gc.cpp)
    target_link_libraries(gruagach_bench PRIVATE gruagach)
endif()
