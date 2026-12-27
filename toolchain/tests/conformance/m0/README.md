# M0 conformance fixtures

These files are manual smoke fixtures for the M0 compiler and interpreter.

```bash
./toolchain/build/RunCodeCLI.exe run toolchain/tests/conformance/m0/basic.rc
./toolchain/build/RunCodeCompiler.exe check toolchain/tests/conformance/m0/invalid_narrowing.rc
```

`invalid_*.rc` files are expected to be rejected by the compiler.
M0 scope is defined in [toolchain/MVP.md](../../../MVP.md).
