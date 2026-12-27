# RC grammar files

`m0.ebnf` is the **M0 subset** grammar used by the current compiler MVP. It is
normative for the M0 parser surface, but it is not the complete RC core
grammar.

```text
M0 grammar:
  token surface and parser structure implemented by toolchain/compiler
  canonical keywords only
  no class / template / lambda / type / reference / new / delete / exceptions
  no namespace / import / export / #module / #define
  no C FFI / calling conventions / C varargs / stdarg
```

```text
Full core EBNF:
  still to be produced from language/spec/*.md
  must cover all core constructs, not only the M0 subset
  until then this directory does not claim full core grammar coverage
```

M0 conformance fixtures and rule mapping live in
`toolchain/tests/conformance/m0/`.
