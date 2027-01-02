# RunCode M0 Conformance Coverage Audit

Scope: the 69 rule IDs defined by `**规则 RC-...**` headings in
`language/spec/*.md`, audited against `toolchain/MVP.md`,
`toolchain/tests/conformance/m0/manifest.tsv`, the 299 fixture files in
`toolchain/tests/conformance/m0/`, and `toolchain/tests/m0_tests.cpp`.
Implementation claims were checked in `toolchain/compiler/src/lexer.cpp`,
`parser.cpp`, `checker.cpp`, and `toolchain/runner/src/interpreter.cpp`.

Snapshot: this report was originally written against the working tree at audit
time, HEAD `087bc31` plus the then-uncommitted changes (function-value/pointer
implementation, the six defect fixes, the follow-up RC-EXP-10
constant-expression fix, and related doc/grammar updates). At that baseline
`MVP.md`, `manifest.tsv`, fixtures, and `m0_tests.cpp` stated **263**
regression tests and **202** conformance rows, and both test executables passed
(`263 passed, 0 failed`; `202 passed, 0 failed`). That baseline is preserved in
§1.4; current counts are in §1.1 and §5. The audit created/modified only this
report; no source, fixture, manifest, MVP, or design file was edited by that
audit.

M0.1 update (historical): at that point the 263/202 baseline was superseded by
M0.1 tests (299 M0 regressions, 207 conformance rows, 192 fixture files) for
named pointee const, struct/nominal-array rvalue references, nominal-array value
ABI, host print function values, and pointer-to-array indexing. The rule counts
below remain the audit's original 69-rule mapping. Builder AOT object/link/build
is now implemented; Debugger remains a placeholder. Current M1 class work is
tracked in `M1.md` and is outside this M0 mapping.

M1A update: the class/object front end and AST interpreter are now implemented
under M1A (`toolchain/M1.md`); M1B adds D17/D37/RCS1/VM/JIT/AOT class backend
parity, M1C adds inheritance/virtual front end + AST interpreter, and M1D-A adds
non-virtual inheritance/class-pointer backend parity, M1D-B1 adds virtual
dispatch backend parity, and M1D-B2a adds class heap new/delete. Classes are superseded out of the M0 frozen
surface. The M0 `class_unsupported` regression and the `M0-SCOPE
invalid_class.rc` manifest row/fixture were retired. M0 F1 then restored the
MVP §6 fallthrough runtime error: non-void functions that can reach their
implicit end compile, and the reached implicit end raises E_RUNTIME_NO_RETURN.
The current M0 counts are **456** regressions and **317** conformance rows
(299 fixture files; 161 M0 positives: 160 run + 1 check). M0 semantics are
otherwise unchanged; the added rows are H1/H2/H3 namespace/lookup, F2
assignment-expression, M0 F1 fallthrough, and the M0 audit validation
M4-M18 regression fixtures.
M1A class evidence and M1A-only exclusions live in
`toolchain/tests/conformance/m1/`; the rule mapping below is the historical M0
audit and does not include M1A rows.

M0 audit validation update: M4 (incomplete pointer/reference targets accepted;
arrays and by-value uses rejected), M5/M6 (enum comparison type rules, signed
32-bit underlying range, ++/compound assignment), M7 (whole-struct assignment with a const field →
`E_SEMA_ASSIGN_CONST`, including `*p`/reference targets; copying from such a
struct remains valid), M8 (zero-length and void-element arrays rejected
wherever the array type is formed → `E_SEMA_ARRAY_SIZE` /
`E_SEMA_ARRAY_ELEMENT`), M9-M12 (float literal target range, float→int target
range, unsigned long→float conversion, compound-assignment narrowing), M13
(switch case cast/context conversion and duplicate detection), M14 (pointer
`==`/`!=` accepts only compatible object pointers, nullptr, and same-type
function pointers → `E_SEMA_COMPARE_TYPE`), and M17 (explicit `auto[N]`
rejected → `E_SEMA_AUTO_DEDUCTION`) are fixed. M15 (pointer equality compares
canonical object addresses for M0 Array/Struct aggregates after
casts/address formation; Class layouts are not unwrapped), M16 (unsigned long
literals through UINT64_MAX, but only against a direct target — arithmetic and
unary do not propagate that target, and negative large literals are rejected),
M18 (local grouped-type declarations when an initializer follows), and the M4
backend opaque pointer/reference lowering are also fixed. The M4
rvalue-reference return to a never-completed target remains a lowering
rejection. F3/F4/F5 are unchanged engine-level limitations and are recorded in
§3.3.
The current counts are 456 regressions / 317 conformance rows (299 fixture
files; 161 positives: 160 run + 1 check; 156 negatives: 145 compile-error +
11 runtime-error). The rule tables below remain the historical audit mapping
and do not include these rows.

Rule-ID prefixes map to files as follows: `RC-LEX-*` and `RC-PRE-*` →
`language/spec/01-lexical.md`; `RC-TYP-*` → `02-types.md`; `RC-DEC-*` →
`03-declarations.md`; `RC-EXP-*` → `04-expressions.md`; `RC-STM-*` →
`05-statements.md`; `RC-CLS-*` → `06-classes.md`; `RC-MEM-*` →
`07-memory.md`; `RC-PRG-*` and `RC-DIAG-01` → `08-program.md`.
`00-overview.md`, `09-cpp.md`, and `10-appendices.md` define no rule IDs.

## Status vocabulary

- **Mapped**: at least one `manifest.tsv` data row carries the rule ID.
- **Mapped - full**: mapped, and the whole rule (not just the current M0 subset)
  is implemented.
- **Mapped - partial**: mapped, but only part of the rule is implemented.
- **Implemented, unmapped**: not mapped, but the whole rule is implemented.
- **Partial, unmapped**: not mapped, and only part of the rule is implemented.
- **Not implemented**: no part of the rule is implemented.

"Full" is deliberately conservative against the **whole** rule: facets that
MVP.md §3 explicitly excludes from M0 are still listed as missing, tagged
`out-of-M0`. This separates "not done because outside M0" from "wrong inside
M0".

Evidence is counted per manifest row: `P` = `run` or `check`, `N` =
`compile-error` or `runtime-error`. `m0_tests.cpp` cases have no rule-ID field
and are used only as supplementary evidence.

## 1. Summary

### 1.1 Current summary

The counts below are derived from the current working tree: the 69 rule IDs
defined by the spec, the `manifest.tsv` mapping, the current fixtures, and
`m0_tests.cpp`. They are not the original audit baseline; that snapshot is
preserved in §1.4.

| Metric | Count |
|---|---:|
| Core rules in `language/spec/*.md` | 69 |
| Rules mapped in `manifest.tsv` | 36 |
| Rules not mapped | 33 |
| Manifest rule rows | 317 |
| Manifest `M0-SCOPE` rows | 0 |
| Manifest data rows | 317 |
| Fixture files | 299 |
| M0 regression cases in `m0_tests.cpp` | 456 |
| M0 positives (`run` + `check`) | 161 (160 run + 1 check) |
| M0 negatives (`compile-error` + `runtime-error`) | 156 (145 compile-error + 11 runtime-error) |
| Mapped with both P and N evidence | 20 |
| Mapped with positive-only evidence | 14 |
| Mapped with negative-only evidence | 2 |

Current findings:

1. **20 of the 36 mapped rules have both positive and negative evidence**; 16
   are one-sided (14 positive-only, 2 negative-only). The both-evidence rules
   are `RC-DEC-01`, `RC-DEC-03`, `RC-DEC-04.1`, `RC-DEC-05`, `RC-EXP-04`,
   `RC-EXP-09`, `RC-EXP-10`, `RC-LEX-01`, `RC-LEX-03`, `RC-LEX-06`,
   `RC-STM-04`, `RC-STM-05`, `RC-TYP-02`, `RC-TYP-03`, `RC-TYP-04`,
   `RC-TYP-05`, `RC-TYP-06`, `RC-TYP-08`, `RC-TYP-09`, `RC-TYP-10`. The
   positive-only rules are `RC-DEC-02`, `RC-DEC-04`, `RC-DEC-07`,
   `RC-EXP-01`, `RC-EXP-02`, `RC-EXP-03`, `RC-LEX-05`, `RC-LEX-07`,
   `RC-PRG-01`, `RC-PRG-02`, `RC-STM-03`, `RC-STM-06`, `RC-TYP-01`,
   `RC-TYP-07`; the negative-only rules are `RC-DIAG-01` and `RC-STM-02`.
2. **All 299 fixture files are referenced by at least one manifest row**, and
   no manifest row points to a missing fixture. All 317 rows are RC-rule rows;
   the single original `M0-SCOPE` row was retired under M1A.
3. **156 negative rows:** 90 fixtures carry an expected-code comment whose
   `E_...` code matches the manifest; 66 negative fixtures carry no
   expected-code comment. A matching comment is therefore not a property of
   every negative row (see §5).
4. **456 M0 regression cases:** 454 table cases plus 2 host-signature checks.
5. **Rule-level implementation classifications are historical.** The
   `mapped-full`/`mapped-partial`/`unmapped-partial`/`not implemented` counts
   and the rule notes in §2 come from the original audit baseline (§1.4).
   They were not re-audited after M0.1 or M1; M1 class/object work is tracked
   in `M1.md` and is outside this M0 mapping.

### 1.2 Exact mapped list (36)

| Spec file | Mapped rule IDs |
|---|---|
| `language/spec/01-lexical.md` | `RC-LEX-01`, `RC-LEX-03`, `RC-LEX-05`, `RC-LEX-06`, `RC-LEX-07` |
| `language/spec/02-types.md` | `RC-TYP-01`, `RC-TYP-02`, `RC-TYP-03`, `RC-TYP-04`, `RC-TYP-05`, `RC-TYP-06`, `RC-TYP-07`, `RC-TYP-08`, `RC-TYP-09`, `RC-TYP-10` |
| `language/spec/03-declarations.md` | `RC-DEC-01`, `RC-DEC-02`, `RC-DEC-03`, `RC-DEC-04`, `RC-DEC-04.1`, `RC-DEC-05`, `RC-DEC-07` |
| `language/spec/04-expressions.md` | `RC-EXP-01`, `RC-EXP-02`, `RC-EXP-03`, `RC-EXP-04`, `RC-EXP-09`, `RC-EXP-10` |
| `language/spec/05-statements.md` | `RC-STM-02`, `RC-STM-03`, `RC-STM-04`, `RC-STM-05`, `RC-STM-06` |
| `language/spec/06-classes.md` | none |
| `language/spec/07-memory.md` | none |
| `language/spec/08-program.md` | `RC-PRG-01`, `RC-DIAG-01`, `RC-PRG-02` |
| **Total** | **36** |

`manifest.tsv` historically additionally had one `M0-SCOPE` row (not a core
rule): `M0-SCOPE` / `invalid_class.rc` / `compile-error` /
`E_PARSE_UNSUPPORTED_CLASS`. That row and fixture were retired under M1A; the
current M0 manifest has 317 RC-rule rows and no `M0-SCOPE` rows.

### 1.3 Exact unmapped list (33)

| Spec file | Not-mapped rule IDs |
|---|---|
| `language/spec/01-lexical.md` | `RC-LEX-02`, `RC-LEX-04`, `RC-LEX-08`, `RC-PRE-01`, `RC-PRE-02`, `RC-PRE-03` |
| `language/spec/02-types.md` | `RC-TYP-11` |
| `language/spec/03-declarations.md` | `RC-DEC-06`, `RC-DEC-08`, `RC-DEC-09`, `RC-DEC-09.1`, `RC-DEC-10`, `RC-DEC-11` |
| `language/spec/04-expressions.md` | `RC-EXP-05`, `RC-EXP-06`, `RC-EXP-07`, `RC-EXP-08` |
| `language/spec/05-statements.md` | `RC-STM-01`, `RC-STM-07` |
| `language/spec/06-classes.md` | `RC-CLS-01`, `RC-CLS-02`, `RC-CLS-03`, `RC-CLS-04`, `RC-CLS-05`, `RC-CLS-06`, `RC-CLS-07`, `RC-CLS-08`, `RC-CLS-09` |
| `language/spec/07-memory.md` | `RC-MEM-01`, `RC-MEM-02`, `RC-MEM-03`, `RC-MEM-04`, `RC-MEM-05` |
| `language/spec/08-program.md` | none |
| **Total** | **33** |

### 1.4 Historical audit baseline (preserved)

The original audit (HEAD `087bc31` plus the then-uncommitted changes) reported:

| Metric | Count |
|---|---:|
| Core rules in `language/spec/*.md` | 69 |
| Rules mapped in `manifest.tsv` | 36 |
| Rules not mapped | 33 |
| Mapped - full | 11 |
| Mapped - partial | 25 |
| Implemented fully, but unmapped | 0 |
| Partial, unmapped | 8 |
| Not implemented | 25 |
| Mapped with both P and N evidence | 14 |
| Mapped with positive-only evidence | 19 |
| Mapped with negative-only evidence | 3 |
| Manifest rule rows | 201 |
| Manifest `M0-SCOPE` rows | 1 |
| Manifest data rows | 202 |
| Fixture files | 187 |
| M0 regression cases in `m0_tests.cpp` | 263 |

This is the frame in which the 69-rule status classifications and the rule
notes in §2 were produced. It is preserved for traceability; do not read its
row, fixture, evidence or regression counts as current.

## 2. Rule-by-rule status

> Historical audit snapshot. The P/N counts, implementation classifications and
> missing-facet notes in §2.1-§2.3 are the original audit's (201-row baseline).
> They are not updated for the current 317-row manifest or for M1 class/object
> work. Current manifest evidence counts are in §1.1.

### 2.1 Mapped rules (36)

The evidence counts below are the baseline audit's `P/N` manifest-row counts.
"Full" is against the whole rule; `out-of-M0` marks facets outside MVP §3.

| Rule | P/N | Impl | Missing facets / notes |
|---|---:|---|---|
| `RC-LEX-01` | 1/2 | full | UTF-8 validation added (`E_LEX_UTF8`); valid/invalid/truncated fixtures. BOM at file start is still rejected, but BOM acceptance is optional in the rule. Source is still read path-independently. |
| `RC-LEX-03` | 1/1 | partial | `//` and `//!` are accepted; `/* */` is rejected. `//!` tag parsing/validation and doc collection are not implemented (doc tool beyond M0). |
| `RC-LEX-05` | 1/0 | partial | Canonical keyword table is complete; `object/function/method` stay identifiers. Language-pack keyword aliases are absent (`out-of-M0`, `RC-LEX-08`). `basic.rc` exercises only `int`, `main`, `print`, `return`. |
| `RC-LEX-06` | 8/8 | partial | Suffix rejection, `null`/`nullptr` separation, `null` for scalar/bool/struct/array, and direct negative minima are now implemented and evidenced. String literals and the full escape set (`\x`, octal, `\u`, `\U`) were added by M1E; numeric separators remain outside M0. |
| `RC-LEX-07` | 1/0 | partial | C++20 precedence/associativity for supported operators; `->`, `::`, all assignment and bitwise operators. `...` is absent (`out-of-M0` varargs); unary `new/delete/typeof/typecast` are rejected. `declarations.rc` exercises no precedence or punctuation. |
| `RC-TYP-01` | 1/0 | full | Widths/alignment, signed/unsigned variants, and illegal spellings are enforced. `declarations.rc` tests only `int`/`const`; `m0_tests.cpp` adds `float_value`, `unsigned_value`, `sizeof_unsigned`. |
| `RC-TYP-02` | 1/0 | partial | One-dimensional fixed arrays and `[]` length inference work. Multi-dimensional arrays remain staged; array parameters/decay were added later by M1D-B5. |
| `RC-TYP-03` | 16/16 | partial | Pointer/reference model, folding, rvalue-reference parameters/returns, function pointer/reference fixtures. The null/nullptr and const-drop defects are fixed. `operator->`/`this->` and pointer arithmetic/ordering were added later (M1D-B4/B6); `const (T*)` pointer-const form remains missing. |
| `RC-TYP-04` | 18/16 | partial | Function types, function values, function pointers, calls, target selection, and function values as variables/parameters/returns/globals/struct fields are implemented and evidenced (34 rows). Missing C varargs `R(S, ...)`, calling-convention prefixes, and method pointers (classes absent). |
| `RC-TYP-05` | 1/0 | partial | Basic enum, `Enum::Member`, `enum E;` forward. No underlying integer, base enum, or base-member copy (`out-of-M0`). |
| `RC-TYP-06` | 4/3 | partial | `type` over scalar, pointer, fixed array, or existing type; forward; nominal-only explicit conversion; function-pointer `type` base. No method-pointer base (`out-of-M0`). |
| `RC-TYP-07` | 1/0 | partial | struct/enum/type/class forward declarations and complete definitions; class/struct/type/enum lifecycle and incomplete-use rules were added by M1H (inheritance by M1C/M1G). `struct_enum.rc` tests complete struct/enum only, not forwards. |
| `RC-TYP-08` | 1/2 | partial | Const-drop rejection and `const void` rejection are fixed and evidenced. Still no `const (T*)` pointer-const form and no const methods/`this` (`out-of-M0`). |
| `RC-TYP-09` | 1/3 | partial | Implicit narrowing, pointer-`0`, and const-drop rejections are fixed; function pointer conversions and comparisons exist. No user-defined conversions, class/value slicing, or array decay (`out-of-M0`). |
| `RC-TYP-10` | 2/2 | partial | `sizeof(type)`/`sizeof(expr)`, function-pointer `sizeof`, and rejection of `sizeof` on function values. `countof`/`alignof` were added by M1J; no positive `sizeof(expr)` fixture. |
| `RC-DEC-01` | 1/0 | partial | Function declaration/definition, type/struct/enum forwards and definitions. No class, methods, constructors/destructors, operators, `= delete`, or `= 0` (`out-of-M0`). |
| `RC-DEC-02` | 1/0 | partial | `const` variables/references work. `static` is rejected entirely (`out-of-M0`); no static-local persistence, init-once, or reverse destruction. |
| `RC-DEC-03` | 5/7 | full | `auto`, `auto*`, `auto&`, `auto[]`, including `auto` from function values; illegal contexts rejected. 12 fixtures. |
| `RC-DEC-04` | 1/0 | partial | Function declarations/definitions/recursion. Function types are now implemented but their fixtures are mapped under `RC-TYP-04` / `RC-DEC-04.1`; C varargs, calling conventions, and `#cmd` remain absent. |
| `RC-DEC-04.1` | 13/8 | partial | Function overload sets, function-value/pointer selection, and target function types are now evidenced. No methods, method values, or method pointers (`out-of-M0`). |
| `RC-DEC-05` | 7/5 | partial | Defaults in any position, empty slots, compile-time constants, missing-argument errors, zero-arg priority, all-default ambiguity. Reference-parameter defaults rejected as an M0 simplification; C varargs absent. |
| `RC-DEC-07` | 9/0 | full | Nested/merged namespaces, `::`, ASCII canonical names; function fixtures in namespaces added. `using` belongs to `RC-DEC-08`. |
| `RC-EXP-01` | 1/0 | full | Static types, compile-time checking, lvalue/rvalue model. No runtime polymorphic typecast (unsupported). |
| `RC-EXP-02` | 1/0 | partial | Literals, names, calls, members, unary/binary, ternary, assignment, cast, `sizeof`. `countof`/`alignof` were added by M1J; missing `new/delete`, `typeof/typecast`, lambda, pack expansion. |
| `RC-EXP-03` | 1/0 | partial | `.`, `->`, and `(*p).` are implemented. No `operator->` or `this->`, no class bare members. `struct_enum.rc` only exercises `p.a`; no arrow/deref. |
| `RC-EXP-04` | 4/5 | partial | Direct calls, function-value calls, and function-pointer calls are implemented and evidenced. No methods, constructors, operators, method values, or `#cmd` (`out-of-M0`). |
| `RC-EXP-09` | 1/0 | full | Left-to-right operands, bool short-circuit, one-branch `?:`, RHS-before-LHS assignment, LHS evaluated once. `eval_order.rc` tests only short-circuit. |
| `RC-EXP-10` | 2/9 | partial | Width-specific `INT_MIN / -1` and `INT_MIN % -1` are runtime errors; constant-expression `/0`, `%0`, `INT_MIN / -1`, and `INT_MIN % -1` are now compile-time errors (`E_SEMA_CONST_DIV_ZERO` / `E_SEMA_CONST_OVERFLOW`); int/long/short and constant-expression fixtures added. Pointer arithmetic/order was added by M1D-B6; class/struct/user comparisons exist through M1D-B4 operators. |
| `RC-STM-02` | 0/1 | full | bool-only conditions; implicit integer-to-bool rejected; `!`, `&&`, `||`, `?:` require bool. |
| `RC-STM-03` | 1/0 | full | while/do/for, omitted clauses, for-init scope, break/continue. Manifest covers for/while but not do-while or `for(;;)`; `m0_tests.cpp` `do_while` covers do-while. |
| `RC-STM-04` | 1/0 | full | Integer/enum condition, constant/unique case labels, at most one default, fallthrough. Duplicate-case negative fixture exists but is mapped to `RC-DIAG-01`; `RC-STM-04` itself has no negative row. |
| `RC-STM-05` | 1/2 | full | break/continue/return, void/non-void and reference-return rules. Constructor/destructor return clauses are vacuous in M0. M0 F1 adds the uncalled-fallthrough positive row and the called-fallthrough runtime-error row (`E_RUNTIME_NO_RETURN`). |
| `RC-STM-06` | 1/0 | full | Integer `exit(expr)`, exit code modulo 256, terminates the execution. No destructors/catch exist in M0. |
| `RC-PRG-01` | 2/0 | partial | Top-level declarations only, one main, int main, no parameters, implicit return 0, library/no-main. No `int main((const char*) args...)` (`out-of-M0`). |
| `RC-PRG-02` | 1/0 | partial | Global zero initialization and declaration-order dynamic initialization. No import DAG, static locals, global destructors, or init-failure rules (`out-of-M0`). `declarations.rc` only constant globals. |
| `RC-DIAG-01` | 0/1 | partial | Stable `E_*` codes and error categories; compile-time errors. No structured `err_id + args` / untranslated-template split; no language-pack normalization. |

### 2.2 Unmapped rules with partial implementation (8)

These are the counterexamples to "unmapped means unimplemented". Their
implemented facets have no manifest row.

| Rule | Implemented facets | Missing facets | Extra evidence |
|---|---|---|---|
| `RC-LEX-02` | Whitespace/newline separation; several statements per line; newline does not end declarations/expressions. | Single-line `import` / `export import` and multi-line `embed` termination (`out-of-M0`). | No manifest row; used by every fixture. |
| `RC-LEX-04` | ASCII identifiers; `::` qualified names (merged in parser); `$` rejected. UTF-8 source validation is now present via `RC-LEX-01`, but identifiers remain ASCII. | Unicode `XID_Start` / `XID_Continue`; lexical `::` merge (`out-of-M0`). | No manifest row; `ns_*.rc` and `m0_tests.cpp` `namespace_*`. |
| `RC-EXP-05` | Exact/widening/explicit narrowing; literal-range narrowing; implicit narrowing and pointer-const-drop rejections; pointer-zero rejection; function conversions. | User-defined conversions, class/value slicing, array/function conversions beyond M0, strict full conversion graph (`out-of-M0`). | No manifest row; `invalid_narrowing.rc` is mapped to `RC-TYP-09`. |
| `RC-STM-01` | block, declaration, expression, if/else, while, do/while, for, switch, break, continue, return, exit, empty. | throw, try/catch/finally (`out-of-M0`). | No manifest row; many fixtures and `m0_tests.cpp` cover the forms. |
| `RC-CLS-01` | struct as pure data (fields only), layout, value semantics, aggregate initialization, pass/return by value. | Inheritance, base-fields-first layout, implicit public inheritance (`out-of-M0`). | No manifest row; `m0_tests.cpp` `struct`, `struct_value`. |
| `RC-CLS-08` | Top-level/namespace-only declarations; local type declarations rejected; struct body only fields. | class bodies and class/struct member nesting rules (`out-of-M0`). | No manifest row. |
| `RC-MEM-01` | Struct value copy by fields, pointer/reference address semantics, arrays by value. | Class custom copy constructor/assignment (`out-of-M0`). | No manifest row; `m0_tests.cpp` `struct_value`. |
| `RC-MEM-05` | Runtime bounds checks, divide-by-zero, null/invalid pointer diagnostics where present; `shared_ptr` lifetime (MVP §6). | Use-after-delete, data races, full UB taxonomy; the rule itself permits partial diagnosis. | No manifest row; `m0_tests.cpp` `division_zero`. |

### 2.3 Unmapped rules not implemented (25)

| Rule | Current M0 behavior / rejection |
|---|---|
| `RC-LEX-08` | Canonical keywords only; no language-pack JSON, alias lookup, or normalization. |
| `RC-PRE-01` | No preprocessor. `#define`, `#if`, `#ifdef`, `#ifndef`, `#else`, `#else if`, `#endif` all fail at the parser (`#` is not a declaration). |
| `RC-PRE-02` | No `#cmd`, C ABI, calling conventions, or FFI declarations. |
| `RC-PRE-03` | No `embed` registration or `embed(...)` expression; parser reports `E_PARSE_UNSUPPORTED_MODULE`. |
| `RC-TYP-11` | `typeof` and `typecast` are explicitly rejected (`E_PARSE_UNSUPPORTED_OPERATOR`). |
| `RC-DEC-06` | No classes/constructors/conversion functions; `explicit` has no grammar path. |
| `RC-DEC-08` | `using` / `alias` are explicitly rejected (`E_PARSE_UNSUPPORTED_ALIAS`). |
| `RC-DEC-09` | `template` is explicitly rejected (`E_PARSE_UNSUPPORTED_TEMPLATE`). |
| `RC-DEC-09.1` | No function/method templates (same rejection). |
| `RC-DEC-10` | No function forwarding (`: target`); parser fails after the parameter list. |
| `RC-DEC-11` | `import` / `export` are explicitly rejected (`E_PARSE_UNSUPPORTED_MODULE`). |
| `RC-EXP-06` | No operator overloading; `operator` has no grammar path. |
| `RC-EXP-07` | No lambdas; `[...]` has no expression grammar. |
| `RC-EXP-08` | No templates or packs, therefore no pack expansion. |
| `RC-STM-07` | `try` / `catch` / `throw` / `finally` are explicitly rejected (`E_PARSE_UNSUPPORTED_EXCEPTION`). |
| `RC-CLS-02` | `class` is explicitly rejected (`E_PARSE_UNSUPPORTED_CLASS`). |
| `RC-CLS-03` | No constructors or constructor initializer lists. |
| `RC-CLS-04` | `this` is explicitly rejected (`E_PARSE_UNSUPPORTED_THIS`). |
| `RC-CLS-05` | No inheritance; `struct S : Base` fails the parser. |
| `RC-CLS-06` | No `virtual`, `override`, `final`, or pure-virtual declarations. |
| `RC-CLS-07` | No vptr/vtable, virtual dispatch, or type descriptors. |
| `RC-CLS-09` | No templates or field packs. |
| `RC-MEM-02` | Class move construction/assignment and user special-member syntax were outside the M0 surface; M1D-B2b now implements same-type local class copy initialization/assignment, user copy constructors, class fields, class-array fields, class-typed struct fields, class-array fields in structs, class-by-value parameters/returns, class move construction (user `C(C&&)` and default move), class rvalue method calls, module-scope global class copy initialization, return-temporary global initialization, member copy/move assignment operators and `= delete` special members, while general operator overloads other than `operator=` remain missing; `= default` is intentionally unsupported by RC. |
| `RC-MEM-03` | `new` / `delete` are explicitly rejected (`E_PARSE_UNSUPPORTED_OPERATOR`). |
| `RC-MEM-04` | No destructors; M0 uses `shared_ptr` lifetimes (MVP §6). |

## 3. True implementation gaps versus manifest gaps

### 3.1 Former M0-scope defects: re-verified fixed

At the audit baseline the then-current source and fixtures were re-checked with
the existing `toolchain/build/RunCodeCLI.exe` and `RunCodeCompiler.exe` on
scratch sources outside the repository. Both test executables passed at that
baseline (263/263 and 202/202); current counts are 456/317 (see §5).

| # | Rules | Former defect | Current verification |
|---|---|---|---|
| 1 | `RC-LEX-06`, `RC-TYP-03`, `RC-TYP-09` | `null`/`nullptr` conflation; `null` accepted for pointers; `0` accepted for pointers; `null` rejected for scalar/struct/array. | `null_zero.rc`, `null_bool_context.rc`, `invalid_null_pointer.rc`, `invalid_nullptr_scalar.rc`, `invalid_pointer_zero.rc`. Probes: `int x = null`, `bool b = null`, `int[3] a = null`, `S s = null` run; `int* p = null` and `int* p = 0` are compile errors; `int* p = nullptr` runs. |
| 2 | `RC-TYP-08`, `RC-TYP-03`, `RC-TYP-09` | Const-drop accepted; `const void*` accepted. | `const_pointer_add.rc`, `const_pointer_compare.rc`, `invalid_const_pointer_drop.rc`, `invalid_const_void.rc`. Probes: `const int*` → `int*` and `const void*` are compile errors. |
| 3 | `RC-LEX-06` | Numeric suffixes (`1u`, `1.5f`) accepted. | `number_no_suffix.rc`, `invalid_suffix_u.rc`, `invalid_suffix_float.rc`, `invalid_suffix_long.rc`. Probes: `1u`, `1.5f`, `1L` are `E_LEX_BAD_NUMBER`. |
| 4 | `RC-LEX-06` | `int x = -2147483648;` rejected. | `negative_min.rc`, `negative_long_min.rc`, `positive_min_literal.rc`, `invalid_negative_min_parenthesized.rc`, `invalid_positive_int64_min_magnitude.rc`, `invalid_parenthesized_long_min.rc`. Probe: `int x = -2147483648;` compiles and runs. |
| 5 | `RC-EXP-10` | Width-specific `INT_MIN / -1` and `INT_MIN % -1` not diagnosed. | `runtime_int_min_div.rc`, `runtime_int_min_mod.rc`, `runtime_long_min_div.rc`, `runtime_long_min_mod.rc`, `width_short_min_div.rc`. Probes: `int` division/modulo by `-1` at `INT_MIN` now raise `E_RUNTIME_OVERFLOW`; the short-width case is handled. |
| 6 | `RC-LEX-01` | Invalid UTF-8 accepted in comments. | `utf8_comment.rc`, `invalid_utf8_comment.rc`, `invalid_utf8_truncated.rc`. Probe: invalid bytes in a comment raise `E_LEX_UTF8`; valid UTF-8 comments run. |

Follow-up: the `RC-EXP-10` constant-expression gap from the prior revision is
also fixed.
`const_div_zero.rc`, `const_mod_zero.rc`, `const_int_min_div.rc`, and
`const_long_min_div.rc` now fail compilation with `E_SEMA_CONST_DIV_ZERO` or
`E_SEMA_CONST_OVERFLOW`; `const_division_ok.rc` is the positive control.
`RunCodeCompiler.exe check` probes confirm `1 / 0`, `1 % 0`, `INT_MIN / -1`,
and `INT_MIN % -1` are all compile-time errors. The five rows are all mapped to
`RC-EXP-10` (P/N was then 2/9; that per-rule baseline count is preserved in
§2.1). No open item remained at that baseline from the six prior defects or
this follow-up; the remaining engine-level limitations are in §3.3.

### 3.2 Manifest / evidence gaps

1. **One-sided evidence (16 rules at the current 317-row manifest).** 14
   mapped rules have only positive fixtures (`RC-DEC-02`, `RC-DEC-04`,
   `RC-DEC-07`, `RC-EXP-01`, `RC-EXP-02`, `RC-EXP-03`, `RC-LEX-05`,
   `RC-LEX-07`, `RC-PRG-01`, `RC-PRG-02`, `RC-STM-03`, `RC-STM-06`,
   `RC-TYP-01`, `RC-TYP-07`); 2 have only negative fixtures (`RC-DIAG-01`,
   `RC-STM-02`). (The original audit's baseline had 22 one-sided rules; see
   §1.4.)
2. **Rows that leave core clauses unexercised.** At least these nine mapped
   rules have fixture rows that exercise only a sliver of the rule:

   | Rule | Manifest row(s) | What it does not exercise |
   |---|---|---|
   | `RC-LEX-05` | `basic.rc` | keyword table; only `int/main/print/return` used |
   | `RC-LEX-07` | `declarations.rc` | operator precedence and punctuation |
   | `RC-TYP-01` | `declarations.rc` | widths, alignment, signed/unsigned, illegal spellings |
   | `RC-TYP-07` | `struct_enum.rc` | forward declarations; no forwards in the file |
   | `RC-TYP-10` | `expressions.rc`, `fn_sizeof_pointer.rc` | positive `sizeof(expr)`; only `sizeof(type)` and rejection rows |
   | `RC-DEC-01` | `declarations.rc` | type/struct/enum forwards; only a function forward |
   | `RC-DEC-02` | `declarations.rc` | `static`; only `const` |
   | `RC-EXP-03` | `struct_enum.rc` | `->`, `(*p).`; only `p.a` |
   | `RC-PRG-02` | `declarations.rc` | dynamic initialization order, imports, static locals, destructors |

3. **Evidence assigned to another rule.** The manifest is one-rule-per-row, so
   some evidence exists but is attributed elsewhere. The clearest cases are
   `invalid_switch_case.rc` (`E_SEMA_CASE_DUPLICATE`), mapped to `RC-DIAG-01`
   although it is negative evidence for `RC-STM-04`; and the new function-type
   fixtures, mapped to `RC-TYP-04` / `RC-DEC-04.1` / `RC-EXP-04`, so
   `RC-DEC-04` still has only `functions.rc`.
4. **Implemented facets of unmapped rules.** The 8 partially implemented
   unmapped rules in §2.2 have no manifest rows at all (e.g. whitespace in
   `RC-LEX-02`, `RC-EXP-05` conversion levels, statement forms in `RC-STM-01`,
   struct value copy in `RC-MEM-01`).
5. **`m0_tests.cpp` is not rule-traceable.** Its 456 cases are valuable
   supplementary evidence (e.g. new `fn_*` cases, `type_forward`,
   `main_overload`, `namespace_using`, `division_zero`) but carry no rule ID,
   so they cannot substitute for a manifest row without a manual mapping.
6. **`M0-SCOPE` is not a rule (historical).** The original manifest had 201
   RC-rule rows plus one `M0-SCOPE` row; the "202 entries" is a row count, not
   202 covered rules. Under M1A the single `M0-SCOPE` class row was retired, so
   the current manifest has 317 RC-rule rows and no `M0-SCOPE` row.

### 3.3 Remaining M0 audit limitations (not features)

These are remaining engine-level limitations found while validating M4-M18.
They describe the current behavior accurately; none is a feature claim.

1. **F3 (forward-declared function with no definition).** The M0 checker
   accepts a call to a function that has only a forward declaration. The AST
   interpreter then fails at run time with `E_RUNTIME_UNDEFINED_FUNCTION`
   (`undefined function '<name>'`), while D17 lowering rejects the same program
   with `call to '<name>' does not resolve to a function defined in this
   Program`. The rejection is engine-specific; it is not a checker diagnostic.
2. **F4 (null function pointer).** Calling a null function pointer makes the AST
   interpreter fail at the null dereference with `E_RUNTIME_NULL`. The AOT
   treats the same 0 value as an empty function value and reports
   `E_RUNTIME_NULL_FUNCTION`; the interpreter reports that code for an
   uninitialized function value. The diagnostic code and text are therefore
   engine-specific for the same source program; no unified code is claimed.
3. **F5 (AOT local-lifetime memory growth).** To match M0 shared-cell lifetime,
   the AOT allocates each activation's addressable and aggregate locals in a
   heap block at function entry and never frees it. Escaped pointers and
   references stay valid, but memory grows with the number of activations until
   the process exits. This is the deliberate M0.1 lifetime rule, not
   reclamation or leak detection.
4. **M4 (rvalue-reference return to a never-completed target).** Pointer and
   lvalue-reference targets may be never-completed named types and lower as
   opaque 8-byte addresses; an rvalue-reference return to such a target is
   still rejected by D17 lowering because it is returned by value in the
   backend ABI and no layout exists.
5. **M15 (Class-layout pointer canonicalization).** The AST interpreter's
   pointer-equality helper unwraps only M0 Array/Struct aggregate subobjects.
   M1 Class objects compare by cell identity; a virtual Class layout carries a
   class-id slot at offset 0, so canonicalization is not applied to that Class
   layout. A materialized vtable is still outside the implemented surface.
6. **M16 (unsigned long literals beyond `INT64_MAX`).** An unsuffixed literal in
   `[2^63, 2^64-1]` is accepted only when the literal itself is checked against
   a direct unsigned-long-compatible target. Arithmetic and unary expressions do
   not propagate an implicit unsigned target to the literal, and a negative
   large literal such as `-18446744073709551615` is rejected with
   `E_SEMA_INTEGER_RANGE` rather than wrapped or accepted. The special
   `-9223372036854775808` long-minimum spelling remains accepted.
7. **M18 (grouped-type declaration).** A grouped-type local declaration is
   recognized only when an initializer follows: `(int) x = 3;` declares `x`,
   but `(int) x;` remains a cast expression, not an uninitialized
   grouped-type declaration. The initialized array, pointer, reference and
   function-value forms follow the same declaration-with-initializer rule.

## 4. Highest-value missing work

> These are the original audit's recommendations, retained for traceability.
> M1 has since implemented the class/object front end and M1D-B2a class heap
> `new`/`delete`; see `M1.md`. Evidence counts below are current unless marked
> as the baseline.

### 4.1 For M0 now

1. **Close the remaining evidence gaps.** Add the missing positive or negative
   side for the 16 currently one-sided mapped rules; replace the nine nominal
   rows above with fixtures that exercise the cited clauses; add manifest rows
   for the implemented facets of the eight partially implemented unmapped
   rules. (At the original baseline 22 rules were one-sided.)
2. **Add explicit rejection fixtures for the still-unimplemented M0 rules.**
   Add negative fixtures for template, lambda, `new`/`delete`, `try`/`throw`,
   `import`/`export`, `#cmd`/`#include`, `static`,
   `typeof`/`typecast`, `this`, inheritance, and C varargs. MVP §3 requires
   explicit errors, not silent fallback. (Function types/pointers are no longer
   in this list; M1 class/`new`/`delete` work is separate and outside this M0
   mapping.)
3. **Make cross-rule evidence explicit in the manifest.** Either add rows or
   document the cross-reference for `RC-STM-04` / `RC-DIAG-01`, and for
   function-type evidence that currently sits under `RC-TYP-04` rather than
   `RC-DEC-04`.

### 4.2 For the next milestone

> Historical ranking from the original audit. M1 has since delivered the
> class/object model (methods, `this`, constructors/destructors, single
> inheritance, virtual dispatch) but not operator overloading; the table is
> kept as the audit's ranking.

Ranked by rule coverage and dependency value, not by implementation order:

| Rank | Work | Rules unlocked |
|---:|---|---|
| 1 | Class/object model: methods, `this`, constructors/destructors, single inheritance, virtual dispatch; then operator overloading | `RC-CLS-02`–`RC-CLS-07`, `RC-CLS-09`, `RC-EXP-06`, `RC-MEM-02`, `RC-MEM-04`; completes the partial `RC-CLS-01`, `RC-CLS-08`, `RC-MEM-01` |
| 2 | Preprocessor, `#cmd`, `embed`, imports/exports, language packs | `RC-PRE-01`–`RC-PRE-03`, `RC-DEC-11`, `RC-LEX-08`; completes the partial `RC-LEX-02` |
| 3 | Templates, packs, pack expansion, field packs | `RC-DEC-09`, `RC-DEC-09.1`, `RC-CLS-09`, `RC-EXP-08` |
| 4 | Remaining function/pointer/array surface: C varargs, calling conventions, method values/pointers (after classes), lambdas, multi-dimensional arrays, `const (T*)` forms | `RC-TYP-04`, `RC-EXP-07`, `RC-TYP-02`, `RC-TYP-03`, `RC-TYP-08`, `RC-EXP-10`; fills `RC-DEC-04`, `RC-EXP-04`, `RC-DEC-04.1` |
| 5 | `new`/`delete`, exceptions, `static` locals, `typeof`/`typecast`, alias/using, explicit, function forwarding | `RC-MEM-03`, `RC-STM-07`, `RC-DEC-02`, `RC-TYP-11`, `RC-DEC-08`, `RC-DEC-06`, `RC-DEC-10` |
| 6 | Language-level literal completion: strings, full escapes, separators | completes `RC-LEX-06`, `RC-TYP-09` |

Function values/pointers are no longer a next-milestone item; the base feature
is implemented. Method values/pointers and C varargs remain.

Outside the 69-rule audit, the original report called out RCIF1/RCS1/JIT/AOT,
module loading/linking, and real Builder/Debugger functionality as missing.
Since that baseline, RCIF1/RCS1, the loader/linker, verifier, D37 VM/JIT, AOT,
Builder object/link/build, and the M1A-M1D-B2a class backend surface have been
implemented (see `MVP.md` and `M1.md`). M1D-B2b has implemented non-class
new/new T[n]/unified delete, class-object globals by value, fixed local/global
class arrays, heap `new C[n]` class arrays, module teardown and local class copy
initialization/assignment, class-typed struct fields and class-array fields in
structs, class-by-value parameters/returns and class move construction. Still
outside the current implemented surface: ,
general operator overloads other than `operator=`, a
user-facing RTTI/typeinfo library surface, real RELOCS/cross-module rewriting, debug/exception
tables, and real Debugger functionality. This report measures only rule coverage,
not those pipeline gaps.

## 5. Count and document consistency

- `toolchain/MVP.md` §5 and `toolchain/README.md` state "456 M0 regression
  tests": `m0_tests.cpp` contains 454 table cases plus 2 host-signature checks,
  and `toolchain/build/tests/rc_m0_tests.exe` reports `456 passed, 0 failed`
  after the M1A retirement of the `class_unsupported` negative, the added
  H1/H2/H3, F2, and M0 F1 fallthrough regression cases, and the M4/M5/M6/M7/M8/M9-M14/M17
  audit validation cases.
- `toolchain/MVP.md` §5 and `toolchain/README.md` state "317 M0 conformance
  entries": `manifest.tsv` contains 317 data rows, and
  `toolchain/build/tests/rc_m0_conformance.exe` reports `317 passed, 0 failed`.
- `toolchain/tests/CMakeLists.txt` registers the M0 tests
  (`rc_m0_tests`, `rc_m0_conformance`) plus the M1A/M1C tests,
  M1B backend parity, and the format/backend suites;
  `ctest --test-dir toolchain/build` reports 76/76 passed.
- Those 317 rows are all RC-rule rows: the single original `M0-SCOPE`
  `invalid_class.rc` row was retired under M1A (classes now belong to the M1A
  surface). The 317 rows cover **36 distinct rule IDs** (299 fixture files).
- All 299 fixture files are referenced by at least one manifest row, and no
  manifest row points to a missing fixture. A matching expected-code comment is
  not universal: of the 156 negative manifest rows, 90 fixtures have an
  expected `E_...` comment that matches the manifest and 66 have no such
  comment. The `E_...` value in `manifest.tsv` is the authoritative expectation.
- The manifest has 161 positives (160 `run` + 1 `check`) and 156 negatives
  (145 `compile-error` + 11 `runtime-error`); all 317 rows are RC-rule rows.
- Counts are consistent across `MVP.md`, `README.md`, the M0 manifest and
  `m0_tests.cpp`; the M1A/M1D counts live in `M1.md`.
- Backend test counts at this revision: RCIF1 lowering 3925, D37 backend 619,
  D37 verifier 641 (161/161 M0 positives), D37 VM 1615 (160 run + 1 check),
  D37 JIT 2954 (160 run + 1 check), AOT 4405 (160/160), `ctest` 76/76.
- `toolchain/PENDING.md` §11 is current: M0 frontend/type-check/interpreter,
  RCIF1/RCS1 lowering and formats, loader/linker stage 1, D37
  backend/verifier/VM/JIT, AOT, Builder object/link/build, and the
  M1A-M1D-B2a class backend surface and M1D-B2b non-class new/new[]/delete,
  class-object globals, fixed/heap class arrays, module teardown and local class copy init/assignment、class-typed fields、class-array fields、class-typed struct fields、class-array fields in structs、global class copy init、class-by-value params/returns、class move construction、class rvalue method calls、return-temporary global init、user copy/move assignment/=delete、M1D-B3 designated initializers、M1D-B4 operator overloading phase 1/phase 2a/phase 2b、M1D-B5 array decay、M1D-B6 pointer arithmetic、M1D-B2b full vtable/typeinfo、M1E string literals、M1F using/alias、M1G struct inheritance、M1H forward declarations、M1I out-of-line definitions、M1J countof/alignof are implemented;
  , general operator overloads other than `operator=`, full
  user-facing RTTI/typeinfo library, real RELOCS/cross-module rewriting, and real Debugger
  functionality remain pending.
