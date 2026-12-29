cmake_minimum_required(VERSION 3.16)

project(RunCodeToolchain VERSION 0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)

add_library(rc_compiler STATIC
    compiler/src/lexer.cpp
    compiler/src/parser.cpp
    compiler/src/checker.cpp
    compiler/src/compiler.cpp
    compiler/src/rcif_lowering.cpp
)
target_include_directories(rc_compiler PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/common/include
    ${CMAKE_CURRENT_SOURCE_DIR}/compiler/include
)

add_library(rc_format STATIC
    format/src/isa.cpp
    format/src/rcif.cpp
    format/src/rcs.cpp
)
target_include_directories(rc_format PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/format/include
)

target_link_libraries(rc_compiler PUBLIC rc_format)

# Stage-1 AOT code generator: D17 RCIF1 -> standalone Windows x64 assembly.
# It deliberately links only the RCIF1 format library; it has no dependency on
# the runner, the D37 bytecode backend, the VM or the JIT.
add_library(rc_aot STATIC
    aot/src/aot_x64.cpp
)
target_include_directories(rc_aot PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/aot/include
    ${CMAKE_CURRENT_SOURCE_DIR}/common/include
)
target_link_libraries(rc_aot PUBLIC rc_format)

add_library(rc_backend STATIC
    backend/src/d37_backend.cpp
    backend/src/d37_verifier.cpp
    backend/src/rcs_emitter.cpp
    backend/src/rcs_loader.cpp
)
target_include_directories(rc_backend PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/backend/include
    ${CMAKE_CURRENT_SOURCE_DIR}/common/include
)
target_link_libraries(rc_backend PUBLIC rc_format)

add_library(RunCodeRunner STATIC
    runner/src/interpreter.cpp
    runner/src/d37_vm.cpp
    runner/src/d37_jit.cpp
)
target_include_directories(RunCodeRunner PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/runner/include
)
target_link_libraries(RunCodeRunner PUBLIC rc_compiler rc_backend)

add_library(RunCodeDebugger STATIC
    debugger/src/debugger.cpp
)
target_include_directories(RunCodeDebugger PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/debugger/include
)

add_executable(RunCodeCompiler compiler/src/main.cpp)
target_link_libraries(RunCodeCompiler PRIVATE rc_compiler rc_backend rc_aot)

add_executable(RunCodeCLI cli/src/main.cpp)
target_link_libraries(RunCodeCLI PRIVATE rc_compiler RunCodeRunner rc_backend)

add_executable(RunCodeBuilder builder/src/main.cpp)

if (BUILD_TESTING)
    add_subdirectory(tests)
endif()
