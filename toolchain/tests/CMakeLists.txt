add_executable(rc_m0_tests m0_tests.cpp)
target_link_libraries(rc_m0_tests PRIVATE rc_compiler RunCodeRunner)

add_test(NAME rc_m0_tests COMMAND rc_m0_tests)

add_executable(rc_m0_conformance conformance_runner.cpp)
target_link_libraries(rc_m0_conformance PRIVATE rc_compiler RunCodeRunner)

add_test(
    NAME rc_m0_conformance
    COMMAND rc_m0_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m0/manifest.tsv
)

add_executable(rc_m1_tests m1_tests.cpp)
target_link_libraries(rc_m1_tests PRIVATE rc_compiler RunCodeRunner)
add_test(NAME rc_m1_tests COMMAND rc_m1_tests)
add_test(
    NAME rc_m1_conformance
    COMMAND rc_m1_tests
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1/manifest.tsv
)

# M1C inheritance/virtual front end + AST interpreter (no backend parity yet).
add_executable(rc_m1c_tests m1c_tests.cpp)
target_link_libraries(rc_m1c_tests PRIVATE rc_compiler RunCodeRunner)
add_test(NAME rc_m1c_tests COMMAND rc_m1c_tests)
add_test(
    NAME rc_m1c_conformance
    COMMAND rc_m1c_tests
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1c/manifest.tsv
)

# M1B backend parity: class programs through D17 RCIF1 -> D37 -> RCS1 ->
# verifier/VM/JIT and the native AOT CLI, compared with the AST interpreter.
add_executable(rc_m1b_backend_tests m1b_backend_tests.cpp)
target_link_libraries(
    rc_m1b_backend_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1b_backend_tests
    COMMAND rc_m1b_backend_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
)

# M1D-A non-virtual inheritance/class-pointer/reference backend parity:
# D17 RCIF1 -> D37 -> RCS1 -> verifier/VM/JIT and the native AOT CLI,
# compared with the AST interpreter.
add_executable(rc_m1d_backend_tests m1d_backend_tests.cpp)
target_link_libraries(
    rc_m1d_backend_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_backend_tests
    COMMAND rc_m1d_backend_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
)

# M1D-B1 virtual dispatch backend parity: D17 RCIF1 -> D37 -> RCS1 ->
# verifier/VM/JIT and the native AOT CLI, compared with the AST interpreter.
add_executable(rc_m1db_backend_tests m1db_backend_tests.cpp)
target_link_libraries(
    rc_m1db_backend_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1db_backend_tests
    COMMAND rc_m1db_backend_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
)

# M1D-B2a heap class-object new/delete backend parity: D17 RCIF1 -> D37 ->
# RCS1 -> verifier/VM/JIT and the native AOT CLI, compared with the AST
# interpreter, plus runtime-error and compile-error cases.
add_executable(rc_m1d2_backend_tests m1d2_backend_tests.cpp)
target_link_libraries(
    rc_m1d2_backend_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d2_backend_tests
    COMMAND rc_m1d2_backend_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
)

# M1D-B2b non-class heap new/new[]/delete backend parity: D17 RCIF1 -> D37 ->
# RCS1 -> verifier/VM/JIT and the native AOT CLI, compared with the AST
# interpreter, plus runtime-error and compile-error cases.
add_executable(rc_m1d_b2b_heap_tests m1d_b2b_heap_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_heap_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_heap_tests
    COMMAND rc_m1d_b2b_heap_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
)

# M1D-B2b class-object globals by value backend parity: D17 RCIF1 -> D37 ->
# RCS1 -> verifier/VM/JIT and the native AOT CLI, compared with the AST
# interpreter, plus compile-error cases for the still-excluded class surfaces.
add_executable(rc_m1d_b2b_global_tests m1d_b2b_global_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_global_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_global_tests
    COMMAND rc_m1d_b2b_global_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
)

# M1D-B2b fixed-size class-object arrays (locals and module-scope variables)
# backend parity: D17 RCIF1 -> D37 -> RCS1 -> verifier/VM/JIT and the native
# AOT CLI, compared with the AST interpreter, plus compile-error cases for the
# still-excluded class-array surfaces.
add_executable(rc_m1d_b2b_arrays_tests m1d_b2b_arrays_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_arrays_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_arrays_tests
    COMMAND rc_m1d_b2b_arrays_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
)

# M1D-B2b local same-type class copy initialization and default copy
# assignment backend parity: D17 RCIF1 -> D37 -> RCS1 -> verifier/VM/JIT and
# the native AOT CLI, compared with the AST interpreter, plus compile-error
# cases for the still-excluded copy surfaces.
add_executable(rc_m1d_b2b_copy_tests m1d_b2b_copy_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_copy_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_copy_tests
    COMMAND rc_m1d_b2b_copy_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
)

# M1D-B2b class copy conformance (AST interpreter): local copy initialization,
# memberwise assignment, class-array elements, user copy constructors,
# virtual/base copies, destructor registration and the still-rejected copy
# diagnostics.
add_executable(rc_m1d_b2b_copy_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b2b_copy_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_copy_conformance
    COMMAND rc_m1d_b2b_copy_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_copy/manifest.tsv
)

# M1D-B2b class-typed fields by value inside class objects backend parity:
# D17 RCIF1 -> D37 -> RCS1 -> verifier/VM/JIT and the native AOT CLI, compared
# with the AST interpreter, plus compile-error cases for the still-excluded
# class-field surfaces.
add_executable(rc_m1d_b2b_classfield_tests m1d_b2b_classfield_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_classfield_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_classfield_tests
    COMMAND rc_m1d_b2b_classfield_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
)

# M1D-B2b class-field conformance (AST interpreter): default and explicit
# field construction, constructor/destructor order, inherited and virtual
# fields, containing-class copies, globals/arrays/heap/class arrays, global
# teardown with class-field destructors and the still-rejected diagnostics.
add_executable(rc_m1d_b2b_classfield_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b2b_classfield_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_classfield_conformance
    COMMAND rc_m1d_b2b_classfield_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_classfield/manifest.tsv
)

# M1D-B2b class-typed fixed-array fields inside class objects: cross-path
# parity over the class-field-array conformance manifest. Every run case is
# compared across the AST interpreter, D37 verifier/VM/JIT and the native AOT
# CLI; every compile-error case must fail with its canonical diagnostic.
add_executable(rc_m1d_b2b_classfieldarray_tests m1d_b2b_classfieldarray_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_classfieldarray_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_classfieldarray_tests
    COMMAND rc_m1d_b2b_classfieldarray_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_classfieldarray/manifest.tsv
)

# M1D-B2b class-field-array conformance (AST interpreter): default and
# explicit construction, construction/destruction order, inherited and virtual
# elements, containing-class copy construction/assignment, globals/arrays/heap/
# teardown, const elements and the still-rejected diagnostics.
add_executable(rc_m1d_b2b_classfieldarray_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b2b_classfieldarray_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_classfieldarray_conformance
    COMMAND rc_m1d_b2b_classfieldarray_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_classfieldarray/manifest.tsv
)

# M1D-B2b class-typed non-array fields inside structs with implicit struct
# lifetime: cross-path parity over the struct-class-field conformance manifest.
# Every run case is compared across the AST interpreter, D37 verifier/VM/JIT and
# the native AOT CLI; every compile-error case must fail with its canonical
# diagnostic.
add_executable(rc_m1d_b2b_structclass_tests m1d_b2b_structclass_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_structclass_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_structclass_tests
    COMMAND rc_m1d_b2b_structclass_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_structclass/manifest.tsv
)

# M1D-B2b struct class-field conformance (AST interpreter): default/aggregate
# construction, destruction order, copy/move construction and assignment,
# nested structs, globals/arrays/params/returns/heap, virtual/const class
# fields, class/struct composition and the still-rejected diagnostics.
add_executable(rc_m1d_b2b_structclass_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b2b_structclass_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_structclass_conformance
    COMMAND rc_m1d_b2b_structclass_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_structclass/manifest.tsv
)

# RC-CLS-01/RC-CLS-05 struct inheritance: cross-path parity over the
# struct-inheritance conformance manifest. Every run case is compared across the
# AST interpreter, D37 verifier/VM/JIT and the native AOT CLI; every
# compile-error case must fail with its canonical diagnostic.
add_executable(rc_m1d_b2b_structinherit_tests m1d_b2b_structinherit_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_structinherit_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_structinherit_tests
    COMMAND rc_m1d_b2b_structinherit_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_structinherit/manifest.tsv
)

# RC-CLS-01/RC-CLS-05 struct inheritance conformance (AST interpreter): layout,
# EBO/sizeof, base/derived field access, aggregate and designated initialization,
# arrays/class arrays/class fields, globals/module init/teardown, heap,
# copy/move/assignment, value slicing, params/returns, overloads, explicit
# pointer conversions and the still-rejected diagnostics.
add_executable(rc_m1d_b2b_structinherit_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b2b_structinherit_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_structinherit_conformance
    COMMAND rc_m1d_b2b_structinherit_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_structinherit/manifest.tsv
)

# M1D-B2b class-typed fixed-array fields inside structs with implicit struct
# lifetime: cross-path parity over the struct-class-array-field conformance
# manifest. Every run case is compared across the AST interpreter, D37
# verifier/VM/JIT and the native AOT CLI; every compile-error case must fail
# with its canonical diagnostic.
add_executable(rc_m1d_b2b_structarray_tests m1d_b2b_structarray_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_structarray_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_structarray_tests
    COMMAND rc_m1d_b2b_structarray_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_structarray/manifest.tsv
)

# M1D-B2b struct class-array-field conformance (AST interpreter): default
# element construction, destruction order, element-wise copy/move construction
# and assignment, const elements, aggregate initialization, nested
# struct/class composition, globals/arrays/params/returns/class arrays/heap,
# virtual ids, module teardown and the still-rejected diagnostics.
add_executable(rc_m1d_b2b_structarray_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b2b_structarray_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_structarray_conformance
    COMMAND rc_m1d_b2b_structarray_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_structarray/manifest.tsv
)

# M1D-B3 designated aggregate initializers: cross-path parity over the
# designated-initializer conformance manifest. Every run row is compared across
# the AST interpreter, D37 verifier/VM/JIT and the native AOT CLI; every
# compile-error row must fail with its canonical diagnostic.
add_executable(rc_m1d_b2b_designated_tests m1d_b2b_designated_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_designated_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_designated_tests
    COMMAND rc_m1d_b2b_designated_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_designated/manifest.tsv
)

# M1D-B3 designated aggregate initializer conformance (AST interpreter).
add_executable(rc_m1d_b2b_designated_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b2b_designated_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_designated_conformance
    COMMAND rc_m1d_b2b_designated_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_designated/manifest.tsv
)

# RC-EXP-06 operator overloading phase 1: cross-path parity over the operator
# conformance manifest. Every run row is compared across the AST interpreter,
# D37 verifier/VM/JIT and the native AOT CLI; every compile-error row must
# fail with its canonical diagnostic.
add_executable(rc_m1d_b2b_operator_tests m1d_b2b_operator_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_operator_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_operator_tests
    COMMAND rc_m1d_b2b_operator_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_operator/manifest.tsv
)

# RC-EXP-06 operator overloading phase 1 conformance (AST interpreter).
add_executable(rc_m1d_b2b_operator_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b2b_operator_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_operator_conformance
    COMMAND rc_m1d_b2b_operator_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_operator/manifest.tsv
)

# RC-EXP-06 operator overloading phase 2a: member-only operator[] / operator()
# / operator->. The same cross-path harness is reused with the phase-2a
# manifest and its own label, plus the AST-interpreter conformance runner.
add_executable(rc_m1d_b4_operator2a_tests m1d_b2b_operator_tests.cpp)
target_link_libraries(
    rc_m1d_b4_operator2a_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b4_operator2a_tests
    COMMAND rc_m1d_b4_operator2a_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b4_operator2a/manifest.tsv
            "M1D-B4 operator phase-2a parity tests"
)

add_executable(rc_m1d_b4_operator2a_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b4_operator2a_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b4_operator2a_conformance
    COMMAND rc_m1d_b4_operator2a_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b4_operator2a/manifest.tsv
)

# RC-EXP-06 operator overloading phase 2b: conversion functions (member
# `R operator() const` and free `R operator(S)`), explicit constructors and
# conversion functions, and implicit user-defined conversion sequences. The
# same cross-path harness is reused with the phase-2b manifest and its own
# label, plus the AST-interpreter conformance runner.
add_executable(rc_m1d_b4_operator2b_tests m1d_b2b_operator_tests.cpp)
target_link_libraries(
    rc_m1d_b4_operator2b_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b4_operator2b_tests
    COMMAND rc_m1d_b4_operator2b_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b4_operator2b/manifest.tsv
            "M1D-B4 operator phase-2b parity tests"
)

add_executable(rc_m1d_b4_operator2b_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b4_operator2b_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b4_operator2b_conformance
    COMMAND rc_m1d_b4_operator2b_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b4_operator2b/manifest.tsv
)

# M1D-B5 RC-TYP-02 array-to-pointer decay: scalar/struct/class arrays decay to
# element pointers in value contexts, array parameters adjust to pointers
# (effective signature replacement) and sizeof/&/reference binding stay
# non-decayed. The same cross-path harness is reused with the decay manifest
# and its own label, plus the AST-interpreter conformance runner.
add_executable(rc_m1d_b5_decay_tests m1d_b2b_operator_tests.cpp)
target_link_libraries(
    rc_m1d_b5_decay_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b5_decay_tests
    COMMAND rc_m1d_b5_decay_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b5_decay/manifest.tsv
            "M1D-B5 array decay parity tests"
)

add_executable(rc_m1d_b5_decay_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b5_decay_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b5_decay_conformance
    COMMAND rc_m1d_b5_decay_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b5_decay/manifest.tsv
)

# M1D-B6 RC-EXP-04 object pointer arithmetic and relational ordering:
# scalar/struct/class/pointer-to-pointer/pointer-to-array arithmetic, pointer
# difference, compound/inc-dec, relational ordering, array-decay operands,
# physical class-record strides and rejected pointer-type/bool-context forms.
# The same cross-path harness is reused with the pointer-arithmetic manifest
# and its own label, plus the AST-interpreter conformance runner.
add_executable(rc_m1d_b6_ptrarith_tests m1d_b2b_operator_tests.cpp)
target_link_libraries(
    rc_m1d_b6_ptrarith_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b6_ptrarith_tests
    COMMAND rc_m1d_b6_ptrarith_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b6_ptrarith/manifest.tsv
            "M1D-B6 object pointer arithmetic parity tests"
)

add_executable(rc_m1d_b6_ptrarith_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b6_ptrarith_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b6_ptrarith_conformance
    COMMAND rc_m1d_b6_ptrarith_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b6_ptrarith/manifest.tsv
)

# M1E RC native string literals (RC-LEX-06 / RC-TYP-02 / RC-EXP-04): decoded
# escapes, UTF-8 encoding, embedded NUL, const char[N] typing, sizeof/indexing,
# adjacent literal concatenation, const char[] inference, fixed char[N]
# initialization, decay to const char*, pointer arithmetic, &array and
# pointer-to-array, local/global/field storage, read-only rejection and the
# still-staged surfaces. The same cross-path harness is reused with the string
# manifest and its own label, plus the AST-interpreter conformance runner.
add_executable(rc_m1e_string_tests m1d_b2b_operator_tests.cpp)
target_link_libraries(
    rc_m1e_string_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1e_string_tests
    COMMAND rc_m1e_string_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1e_strings/manifest.tsv
            "M1E native string literal parity tests"
)

add_executable(rc_m1e_string_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1e_string_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1e_string_conformance
    COMMAND rc_m1e_string_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1e_strings/manifest.tsv
)

# M1D-B2b module teardown (class-object global destructors) parity: D17 -> D37
# -> RCS1 -> verifier/VM/JIT and the native AOT CLI, compared with the AST
# interpreter on printed destructor order, normal return, explicit exit and
# runtime-error paths.
add_executable(rc_m1d_b2b_teardown_tests m1d_b2b_teardown_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_teardown_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_teardown_tests
    COMMAND rc_m1d_b2b_teardown_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
)

# M1D-B2b module-scope class copy initialization (`C g = h;` / `C g(h);`)
# parity: D17 RCIF1 -> D37 -> RCS1 -> verifier/VM/JIT and the native AOT CLI,
# compared with the AST interpreter on exit codes and printed sequences.
# Covers implicit/user copy construction, earlier-source ordering, class
# fields, class-array element sources, const sources, virtual class ids,
# module teardown order, existing global copy assignment and the still-rejected
# forms.
add_executable(rc_m1d_b2b_globalcopy_tests m1d_b2b_globalcopy_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_globalcopy_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_globalcopy_tests
    COMMAND rc_m1d_b2b_globalcopy_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
)

# M1D-B2b module-scope class copy initialization conformance (AST
# interpreter): copy construction, ordering, teardown, const/virtual sources,
# existing global copy assignment and the still-rejected diagnostics.
add_executable(rc_m1d_b2b_globalcopy_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b2b_globalcopy_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_globalcopy_conformance
    COMMAND rc_m1d_b2b_globalcopy_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_globalcopy/manifest.tsv
)

# M1D-B2b heap class arrays (`new C[n]` + unified class-pointer delete)
# backend parity: D17 RCIF1 -> D37 -> RCS1 -> verifier/VM/JIT and the native
# AOT CLI, compared with the AST interpreter, plus runtime-error and
# compile-error cases.
add_executable(rc_m1d_b2b_newclassarr_tests m1d_b2b_newclassarr_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_newclassarr_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_newclassarr_tests
    COMMAND rc_m1d_b2b_newclassarr_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
)

# M1D-B2b heap class arrays conformance (AST interpreter): literal/variable
# counts, per-element default construction, reverse destruction, virtual
# dispatch/base-pointer delete, null/zero-count delete and the negative
# parser/checker/runtime diagnostics.
add_executable(rc_m1d_b2b_newclassarr_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b2b_newclassarr_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_newclassarr_conformance
    COMMAND rc_m1d_b2b_newclassarr_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_newclassarr/manifest.tsv
)

# M1D-B2b by-value class function parameters and class-by-value returns:
# cross-path parity over the class-parameter conformance manifest. Every run
# row is compared across the AST interpreter, D37 verifier/VM/JIT and the
# native AOT CLI; every compile-error row must fail with its canonical
# diagnostic.
add_executable(rc_m1d_b2b_classparam_tests m1d_b2b_classparam_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_classparam_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_classparam_tests
    COMMAND rc_m1d_b2b_classparam_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_classparam/manifest.tsv
)

# M1D-B2b by-value class parameter/return conformance (AST interpreter):
# user/implicit parameter copies, destructor order, return copy construction,
# caller return-temporary lifetime, methods/constructors, class fields and
# class-array fields, recursion, pointer shallow copy, virtual ids, const
# qualifiers, function values and the still-rejected diagnostics.
add_executable(rc_m1d_b2b_classparam_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b2b_classparam_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_classparam_conformance
    COMMAND rc_m1d_b2b_classparam_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_classparam/manifest.tsv
)

# M1D-B2b class move construction: cross-path parity over the move
# conformance manifest. Every run row is compared across the AST interpreter,
# D37 verifier/VM/JIT and the native AOT CLI; every compile-error row must fail
# with its canonical diagnostic.
add_executable(rc_m1d_b2b_move_tests m1d_b2b_move_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_move_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_move_tests
    COMMAND rc_m1d_b2b_move_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_move/manifest.tsv
)

# M1D-B2b class move construction conformance (AST interpreter): user move
# constructors, lvalue copy vs rvalue move, default memberwise move of class and
# class-array fields, return-local implicit move, heap new, moved-from safety,
# virtual class ids and the still-rejected diagnostics.
add_executable(rc_m1d_b2b_move_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b2b_move_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_move_conformance
    COMMAND rc_m1d_b2b_move_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_move/manifest.tsv
)

# M1D-B2b class rvalue method calls and module-scope class initialization from a
# class-return temporary: cross-path parity over the rvalue conformance
# manifest. Every run row is compared across the AST interpreter, D37
# verifier/VM/JIT and the native AOT CLI; every compile-error row must fail with
# its canonical diagnostic.
add_executable(rc_m1d_b2b_rvalue_tests m1d_b2b_rvalue_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_rvalue_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_rvalue_tests
    COMMAND rc_m1d_b2b_rvalue_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_rvalue/manifest.tsv
)

# M1D-B2b class rvalue method calls and module-scope class initialization
# conformance (AST interpreter): rvalue receiver method calls, virtual dispatch,
# scalar/class/reference/void returns, nested chains, scope-based temporary
# lifetime, global initialization from return temporaries and the
# still-rejected diagnostics.
add_executable(rc_m1d_b2b_rvalue_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b2b_rvalue_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_rvalue_conformance
    COMMAND rc_m1d_b2b_rvalue_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_rvalue/manifest.tsv
)

# M1D-B2b class copy/move assignment operators and = delete special members:
# cross-path parity over the assignment conformance manifest. Every run row is
# compared across the AST interpreter, D37 verifier/VM/JIT and the native AOT
# CLI; every compile-error row must fail with its canonical diagnostic.
add_executable(rc_m1d_b2b_assign_tests m1d_b2b_assign_tests.cpp)
target_link_libraries(
    rc_m1d_b2b_assign_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_assign_tests
    COMMAND rc_m1d_b2b_assign_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_assign/manifest.tsv
)

# M1D-B2b class copy/move assignment conformance (AST interpreter): user copy
# and move assignment selection, default memberwise copy/move assignment,
# class/class-array field assignment, chaining/lvalue results, virtual
# class-id preservation, base-reference targets, deleted special-member
# selection errors and the still-rejected general operator/=default forms.
add_executable(rc_m1d_b2b_assign_conformance conformance_runner.cpp)
target_link_libraries(
    rc_m1d_b2b_assign_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_m1d_b2b_assign_conformance
    COMMAND rc_m1d_b2b_assign_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1d_b2b_assign/manifest.tsv
)

add_executable(rc_isa_format_tests isa_tests.cpp)
target_link_libraries(rc_isa_format_tests PRIVATE rc_format)
add_test(NAME rc_isa_format_tests COMMAND rc_isa_format_tests)

add_executable(rc_rcif_format_tests rcif_tests.cpp)
target_link_libraries(rc_rcif_format_tests PRIVATE rc_format)
add_test(NAME rc_rcif_format_tests COMMAND rc_rcif_format_tests)

add_executable(rc_rcs_format_tests rcs_tests.cpp)
target_link_libraries(rc_rcs_format_tests PRIVATE rc_format)
add_test(NAME rc_rcs_format_tests COMMAND rc_rcs_format_tests)

add_executable(rc_rcif_lowering_tests rcif_lowering_tests.cpp)
target_link_libraries(rc_rcif_lowering_tests PRIVATE rc_compiler rc_format)
add_test(NAME rc_rcif_lowering_tests COMMAND rc_rcif_lowering_tests)

add_executable(rc_d37_backend_tests d37_backend_tests.cpp)
target_link_libraries(rc_d37_backend_tests PRIVATE rc_backend rc_compiler)
add_test(NAME rc_d37_backend_tests COMMAND rc_d37_backend_tests)

add_executable(rc_d37_verifier_tests d37_verifier_tests.cpp)
target_link_libraries(rc_d37_verifier_tests PRIVATE rc_backend rc_compiler)
add_test(
    NAME rc_d37_verifier_tests
    COMMAND rc_d37_verifier_tests
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m0/manifest.tsv
)

add_executable(rc_rcs_emitter_tests rcs_emitter_tests.cpp)
target_link_libraries(rc_rcs_emitter_tests PRIVATE rc_backend rc_compiler)
add_test(NAME rc_rcs_emitter_tests COMMAND rc_rcs_emitter_tests $<TARGET_FILE:RunCodeCompiler>)

add_executable(rc_rcs_loader_tests rcs_loader_tests.cpp)
target_link_libraries(rc_rcs_loader_tests PRIVATE rc_backend rc_compiler)
add_test(NAME rc_rcs_loader_tests COMMAND rc_rcs_loader_tests $<TARGET_FILE:RunCodeCLI>)

add_executable(rc_d37_vm_tests d37_vm_tests.cpp)
target_link_libraries(rc_d37_vm_tests PRIVATE RunCodeRunner rc_backend rc_compiler)
add_test(NAME rc_d37_vm_tests COMMAND rc_d37_vm_tests $<TARGET_FILE:RunCodeCLI>)

add_executable(rc_d37_jit_tests d37_jit_tests.cpp)
target_link_libraries(rc_d37_jit_tests PRIVATE RunCodeRunner rc_backend rc_compiler)
add_test(NAME rc_d37_jit_tests COMMAND rc_d37_jit_tests $<TARGET_FILE:RunCodeCLI>)

add_executable(rc_d37_jit_conformance d37_jit_conformance.cpp)
target_link_libraries(rc_d37_jit_conformance PRIVATE RunCodeRunner rc_backend rc_compiler)
add_test(
    NAME rc_d37_jit_conformance
    COMMAND rc_d37_jit_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m0/manifest.tsv
)

add_executable(rc_d37_vm_conformance d37_vm_conformance.cpp)
target_link_libraries(rc_d37_vm_conformance PRIVATE RunCodeRunner rc_backend rc_compiler)
add_test(
    NAME rc_d37_vm_conformance
    COMMAND rc_d37_vm_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m0/manifest.tsv
)

# AOT stage-1 tests.  The test harness links RunCodeRunner only to compare the
# native executable against the D37 VM/JIT and the M0 interpreter; the AOT
# library, RunCodeCompiler and the generated executable never link them.
add_executable(rc_aot_x64_tests aot_x64_tests.cpp)
target_link_libraries(rc_aot_x64_tests PRIVATE rc_aot rc_compiler rc_backend RunCodeRunner)
add_test(
    NAME rc_aot_x64_tests
    COMMAND rc_aot_x64_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m0/manifest.tsv
)

# Builder orchestration tests: RunCodeCompiler emit-aot-obj -> native object,
# RunCodeBuilder link/build -> standalone native exe.  The Builder executable
# stays standalone; the test links rc_compiler/rc_backend/RunCodeRunner only
# to obtain the VM/JIT/M0 reference results for the generated executables.
add_executable(rc_builder_tests builder_tests.cpp)
target_link_libraries(rc_builder_tests PRIVATE rc_compiler rc_backend RunCodeRunner)
add_test(
    NAME rc_builder_tests
    COMMAND rc_builder_tests
            $<TARGET_FILE:RunCodeBuilder>
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
)

# Materialized vtable/typeinfo cross-path suite: virtual dispatch through the
# materialized vtable (D17 -> D37 -> RCS1 -> verifier/VM/JIT and the native AOT
# executable, compared with the AST interpreter), virtual destructors/delete,
# construction/destruction vptr phases, copy/move/assignment target preserve,
# arrays/fields/globals/heap, class-by-value returns, function values, base
# references, typeinfo descriptor inspection and the staged RTTI/inheritance
# rejections.
add_executable(rc_vtable_tests rc_vtable_tests.cpp)
target_link_libraries(
    rc_vtable_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_vtable_tests
    COMMAND rc_vtable_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
)

# RC-DEC-07 / RC-DEC-08 using and alias declarations, cross-path parity:
# transparent type aliases, namespace/member/function using, block/class scope,
# bare whole-overload-set aliases resolved at the use point (including later
# target overloads), signature aliases with const receivers and the rejected
# spellings/diagnostics. Run rows go through the AST interpreter and the D17
# RCIF1 -> D37 -> RCS1 -> verifier/VM/JIT/AOT paths.
add_executable(rc_using_alias_tests m1d_b2b_operator_tests.cpp)
target_link_libraries(
    rc_using_alias_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_using_alias_tests
    COMMAND rc_using_alias_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/using_alias/manifest.tsv
            "RC-DEC-07/RC-DEC-08 using/alias parity tests"
)

add_executable(rc_using_alias_conformance conformance_runner.cpp)
target_link_libraries(rc_using_alias_conformance PRIVATE rc_compiler RunCodeRunner)
add_test(
    NAME rc_using_alias_conformance
    COMMAND rc_using_alias_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/using_alias/manifest.tsv
)

# RC-DEC-01 forward declarations, cross-path parity: class/struct/type/enum
# forward declarations and later completion, repeated forwards, reopened
# namespaces, incomplete pointer/reference/field/global/function-signature/
# using-alias uses, completion resolving later uses, the out-of-order base rule
# and the rejected incomplete-type and redeclaration shapes. Run rows go
# through the AST interpreter and the D17 RCIF1 -> D37 -> RCS1 -> verifier/
# VM/JIT/AOT paths. The in-process AST and D17 record assertions pin the
# parser flags and completed/opaque type record shapes.
add_executable(rc_forward_decl_tests forward_decl_tests.cpp)
target_link_libraries(
    rc_forward_decl_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_forward_decl_tests
    COMMAND rc_forward_decl_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1_forward/manifest.tsv
)

add_executable(rc_forward_decl_conformance conformance_runner.cpp)
target_link_libraries(rc_forward_decl_conformance PRIVATE rc_compiler RunCodeRunner)
add_test(
    NAME rc_forward_decl_conformance
    COMMAND rc_forward_decl_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1_forward/manifest.tsv
)

# RC-DEC-01/RC-CLS-04 declaration-only non-pure class members and qualified
# out-of-line member definitions: methods, const methods, constructors with
# base/field initializer lists, destructors, virtual overrides, member
# operators/conversions, namespaces, private access, undefined declarations and
# the rejected duplicate/mismatch/order/delete/pure/struct forms. Run rows go
# through the AST interpreter and the D17 RCIF1 -> D37 -> RCS1 -> verifier/
# VM/JIT/AOT paths; the in-process assertions pin declaration merging, attached
# bodies and declaration-only lowering behavior.
add_executable(rc_out_of_line_tests out_of_line_tests.cpp)
target_link_libraries(
    rc_out_of_line_tests PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_out_of_line_tests
    COMMAND rc_out_of_line_tests
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1_out_of_line/manifest.tsv
)

add_executable(rc_out_of_line_conformance conformance_runner.cpp)
target_link_libraries(rc_out_of_line_conformance PRIVATE rc_compiler RunCodeRunner)
add_test(
    NAME rc_out_of_line_conformance
    COMMAND rc_out_of_line_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/m1_out_of_line/manifest.tsv
)

# RC-TYP-10 countof/alignof focused suite: checker result types (unsigned
# long), expression/type operand recording, array-bound resolution, the D17
# compile-time const representation and rejected/staged forms, plus the
# cross-path and AST-interpreter conformance over the focused manifest.
add_executable(rc_countof_alignof_tests countof_alignof_tests.cpp)
target_link_libraries(
    rc_countof_alignof_tests PRIVATE rc_compiler rc_format RunCodeRunner
)
add_test(NAME rc_countof_alignof_tests COMMAND rc_countof_alignof_tests)

add_executable(rc_countof_alignof_conformance conformance_runner.cpp)
target_link_libraries(
    rc_countof_alignof_conformance PRIVATE rc_compiler RunCodeRunner
)
add_test(
    NAME rc_countof_alignof_conformance
    COMMAND rc_countof_alignof_conformance
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/countof_alignof/manifest.tsv
)

add_executable(rc_countof_alignof_parity m1d_b2b_operator_tests.cpp)
target_link_libraries(
    rc_countof_alignof_parity PRIVATE rc_compiler rc_backend RunCodeRunner
)
add_test(
    NAME rc_countof_alignof_parity
    COMMAND rc_countof_alignof_parity
            $<TARGET_FILE:RunCodeCompiler>
            ${CMAKE_CXX_COMPILER}
            ${CMAKE_CURRENT_SOURCE_DIR}/conformance/countof_alignof/manifest.tsv
            "RC-TYP-10 countof/alignof parity tests"
)
