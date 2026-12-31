# RC grammar files

## Files

```text
core.ebnf   Full v1 core surface EBNF.
m0.ebnf     M0 subset grammar used by the M0 compiler MVP.
m1.ebnf     M1A subset grammar (M0 surface plus the class/object front end).
```

`core.ebnf` is derived from `language/SPEC.md` and
`language/spec/01-lexical.md` through `08-program.md`. It is the complete core
syntax reference for v1; the "full core EBNF" is no longer missing. It is a
review artifact, not parser-generator input, and no generation step is required.

`m1.ebnf` is the normative grammar for the current M1A parser surface. M1A
supersedes M0's class rejection: it adds top-level/namespace class
declarations, braced `public`/`private`/`protected` access blocks, fields,
inline methods (optional trailing `const`), inline overloaded constructors with
a direct-field member initializer list, inline destructors, `this`, and local
class-object declarations (`Counter c(1);`, `Counter c;`). It remains a subset of
`core.ebnf`; inheritance, virtual/override/final, operators, templates, static
members, new/delete, exceptions, out-of-line definitions and the other M1B/M1C/
M1D features listed in `toolchain/M1.md` are not productions here.

`m0.ebnf` is retained as the historical M0 parser surface. Its class rejection
has been retired from the test suite because M1A now accepts classes; M0
positives and the rest of the M0 surface are unchanged.

```text
M0 subset (m0.ebnf):
  functions, overloads/defaults, globals, struct/enum/type, namespaces
  references, function values/function pointers
  canonical keywords only
  no class / template / lambda / new / delete / exceptions
  no import / export / using / alias / #module / #define
  no C FFI / calling conventions / C varargs / stdarg

M1A subset (m1.ebnf):
  M0 plus classes: fields, braced access blocks, inline methods with const,
  inline overloaded constructors with direct-field member initializers,
  inline destructors, this, local class objects
  still no inheritance / virtual / operators / templates / static members
  still no new/delete / exceptions / modules / out-of-line definitions
  no class copy/assignment, class-typed fields/params/returns/globals

Full core (core.ebnf):
  all of the above plus inheritance, virtual/override/final, member operators,
  templates, lambdas, new/delete, exceptions, out-of-line class definitions,
  import/export, using/alias, typed packs/folds, #define/conditional
  preprocessing and the other core syntax derived from specs 01-08
```

`object`, `function`, and `method` are not v1 keywords; the class construct is
spelled `class`, and functions/methods are declared by their return type and
name. Do not look for legacy `object`/`function`/`method` syntax in any of
these grammars.

## What `core.ebnf` covers

```text
01 lexical/preprocessor   identifiers/qualified names, literals, comments,
                          precedence, #define, #if/#ifdef/#ifndef, #else if variants,
                          #else, #endif, embed, import/export
02 types                  scalars, const, arrays, pointers/references, function
                          types, method value/pointer types, groups, typed packs,
                          enum/type/struct/class, function/type packs
03 declarations           declarations/definitions/forwarding, functions, default
                          arguments, explicit, namespaces, using, alias, static,
                          export, templates, template values, import
04 expressions            full precedence strata, calls, member access, casts,
                          sizeof/countof/alignof/typeof/typecast, new/delete,
                          lambdas/closures, group values, packs/folds
05 statements             blocks, if/while/do/for/switch, break/continue/return,
                          exit, throw/try/catch/finally
06 classes                struct/class, access blocks, constructors/destructors,
                          inheritance, virtual/override/final, member operators,
                          conversions, field packs, out-of-line definitions
07 memory                 new/delete forms and constructor initialization surface
08 program                entry/global-init constraints are stated in comments;
                          main is an ordinary identifier, not a keyword
```

## Deliberately excluded from core

The following are compiler/FFI extensions or lexical configuration, not v1 core
syntax. They appear only in the clearly marked NON-CORE section at the end of
`core.ebnf`, or are described but not given productions:

```text
#cmd directives
calling-convention-prefixed function types/declarations/lambda
C-style untyped varargs (bare ...)
C ABI details
language-pack alias mapping and the --lang first-line prelude
```

`#include` and `#module` are **not merely non-core**: the normative spec explicitly
does not support `#include` (00 §0.2, 01 §1.9, 09 §9.2) and has no `#module` entry
metadata (08 §8.5). Neither has a production, not even in the extension section.
The task brief's mention of them is recorded as a brief-versus-spec conflict in
the review notes at the top of `core.ebnf`.

## Review notes and known gaps

`core.ebnf` starts with a short review section recording spec gaps/ambiguities
rather than inventing syntax. Current items include:

```text
- task brief vs spec on #module/#include
- pack(N) has no specified attachment point (omitted)
- leading :: in qualified names has examples but no lexer rule
- template <...> versus comparison has no disambiguator keyword; nested >>
  splitting is also unspecified
- group-pack inner ellipsis is inconsistent between 02 §2.5 and 04 §4.8
- "T args..." for a function parameter pack appears once in 02 §2.5; examples and
  04 §4.8 use "T... args", which the grammar follows
- typed catch only; no catch-all production
- = delete scope differs between 03 §3.1 and 07 §7.2
- Appendix C omits countof/alignof from precedence
- enumerator initializers exist only in M0
- & is both allowed and forbidden as an overloadable operator in 04 §4.6
- class method-template group membership is unclear in 06 §6.8 vs 03 §3.9; the
  grammar restricts such groups to ordinary methods
- template groups may contain using/alias (03 §3.9), but template aliases are
  said not to be supported; parameter-dependent using aliases are ambiguous
- out-of-line member conversions and out-of-line constructor/destructor
  definitions that need class-template parameter scope are not described by the
  specs and are omitted rather than guessed
- export before template versus export cannot apply to a template group
- direct initialization Foo f(1) is included; Foo f() collides with a function
  declaration (and with an empty argument slot), and no resolution is specified
```

Additional semantic restrictions cited by specs (overload resolution, incomplete
types, access control, value conditions, layout, initialization order, etc.) are
not expressible in EBNF; the producing rule comments state where they apply.

M0 conformance fixtures and rule mapping live in
`toolchain/tests/conformance/m0/`. M1A class/object fixtures, the M1A exclusion
rows, and the M1A rule mapping live in `toolchain/tests/conformance/m1/`; the
M1A status and acceptance record is `toolchain/M1.md`.
