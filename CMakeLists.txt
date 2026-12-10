cmake_minimum_required(VERSION 3.24)

project(ngramlut VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(NGRAMLUT_BUILD_TESTS "Build NgramLUT tests" ON)
option(NGRAMLUT_BUILD_BENCHMARKS "Build NgramLUT benchmarks" ON)
option(NGRAMLUT_BUILD_EXAMPLES "Build NgramLUT examples" ON)

add_library(ngramlut_core
    src/table.cpp
    src/placement.cpp
    src/remote.cpp
    src/row_file.cpp
    src/shared_table.cpp
    src/transport.cpp
    src/lookup_runtime.cpp
    src/qwen4_ngram.cpp
)
add_library(ngramlut::core ALIAS ngramlut_core)

target_include_directories(ngramlut_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_compile_features(ngramlut_core PUBLIC cxx_std_20)
target_compile_options(ngramlut_core PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>
)
find_package(Threads REQUIRED)
target_link_libraries(ngramlut_core PUBLIC Threads::Threads)
if(UNIX AND NOT APPLE)
    find_library(NGRAMLUT_RT_LIBRARY rt)
    if(NGRAMLUT_RT_LIBRARY)
        target_link_libraries(ngramlut_core PUBLIC ${NGRAMLUT_RT_LIBRARY})
    endif()
endif()

if(NGRAMLUT_BUILD_TESTS)
    enable_testing()

    add_executable(ngramlut_tests tests/test_lookup_runtime.cpp)
    target_link_libraries(ngramlut_tests PRIVATE ngramlut::core)
    target_compile_options(ngramlut_tests PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>
    )
    add_test(NAME ngramlut_tests COMMAND ngramlut_tests)

    add_executable(ngramlut_qwen_tests tests/test_qwen4_ngram.cpp)
    target_link_libraries(ngramlut_qwen_tests PRIVATE ngramlut::core)
    target_compile_options(ngramlut_qwen_tests PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>
    )
    add_test(NAME ngramlut_qwen_tests COMMAND ngramlut_qwen_tests)

    add_executable(ngramlut_shared_table_tests tests/test_shared_table.cpp)
    target_link_libraries(ngramlut_shared_table_tests PRIVATE ngramlut::core)
    target_compile_options(ngramlut_shared_table_tests PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>
    )
    add_test(NAME ngramlut_shared_table_tests COMMAND ngramlut_shared_table_tests)

    add_executable(ngramlut_placement_tests tests/test_placement.cpp)
    target_link_libraries(ngramlut_placement_tests PRIVATE ngramlut::core)
    target_compile_options(ngramlut_placement_tests PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>
    )
    add_test(NAME ngramlut_placement_tests COMMAND ngramlut_placement_tests)

    add_executable(ngramlut_remote_tests tests/test_remote.cpp)
    target_link_libraries(ngramlut_remote_tests PRIVATE ngramlut::core)
    target_compile_options(ngramlut_remote_tests PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>
    )
    add_test(NAME ngramlut_remote_tests COMMAND ngramlut_remote_tests)

    add_executable(ngramlut_row_file_tests tests/test_row_file.cpp)
    target_link_libraries(ngramlut_row_file_tests PRIVATE ngramlut::core)
    target_compile_options(ngramlut_row_file_tests PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>
    )
    add_test(NAME ngramlut_row_file_tests COMMAND ngramlut_row_file_tests)
endif()

if(NGRAMLUT_BUILD_BENCHMARKS)
    add_executable(ngramlut_bench benchmarks/bench_concurrent.cpp)
    target_link_libraries(ngramlut_bench PRIVATE ngramlut::core)
    target_compile_options(ngramlut_bench PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>
    )
endif()

if(NGRAMLUT_BUILD_EXAMPLES)
    add_executable(ngramlut_hello examples/hello_lookup.cpp)
    target_link_libraries(ngramlut_hello PRIVATE ngramlut::core)

    add_executable(ngramlut_shared_example examples/shared_table.cpp)
    target_link_libraries(ngramlut_shared_example PRIVATE ngramlut::core)

    add_executable(ngramlut_remote_example examples/remote_lookup.cpp)
    target_link_libraries(ngramlut_remote_example PRIVATE ngramlut::core)
endif()

add_executable(ngramlut_server examples/table_server.cpp)
target_link_libraries(ngramlut_server PRIVATE ngramlut::core)
target_compile_options(ngramlut_server PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>
)

install(TARGETS ngramlut_core
    EXPORT ngramlutTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/ngramlut DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT ngramlutTargets
    FILE ngramlutTargets.cmake
    NAMESPACE ngramlut::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ngramlut
)

configure_package_config_file(
    cmake/ngramlutConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/ngramlutConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ngramlut
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/ngramlutConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/ngramlutConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/ngramlutConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ngramlut
)
