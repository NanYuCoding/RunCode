# M0 conformance fixtures

These files are smoke fixtures for the M0 compiler and interpreter.

```bash
./toolchain/build/RunCodeCLI.exe run toolchain/tests/conformance/m0/basic.rc
./toolchain/build/RunCodeCompiler.exe check toolchain/tests/conformance/m0/invalid_narrowing.rc
```

`manifest.tsv` maps each M0-visible rule to a fixture/mode/expected result:

```bash
./toolchain/build/tests/rc_m0_conformance.exe toolchain/tests/conformance/m0/manifest.tsv
```

The manifest is an **M0 subset** map, not full core-rule coverage. The M0
grammar is [language/grammar/m0.ebnf](../../../../language/grammar/m0.ebnf).
