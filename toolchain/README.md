# RunCode Toolchain

> 工具链线版本：1。
> 工具链包含 Compiler / Runner / Builder / Debugger / CLI，不是只有 Compiler。
> 工具链是 `language/` 与 `stdlib/` 的衍生实现。
> 本目录不得重新定义语言语义或标准库 API。

## 三条线

```text
language/   语言原生规范
stdlib/     标准库设计及实现
toolchain/  工具链
```

## 工具链产品

```text
RunCodeCompiler
RunCodeRunner
RunCodeBuilder
RunCodeDebugger
RunCodeCLI
```

```text
没有 Core 聚合可执行体
没有 Helper
没有 Desktop/Reader/Installer
没有公共 .lib（M0 的 Runner/Debugger 静态库仅内部链接，不是发布 ABI）
```

## 标准库

```text
标准库不是语言原生规范
标准库不是工具链五成员
标准库见 stdlib/
```

```text
工具链不定义标准库 API
工具链可以消费标准库作为库
Runner/Context 不定义标准库内存
```

## 工具链实现目录（M0）

```text
toolchain/
  CMakeLists.txt
  common/       诊断模型
  compiler/     词法/语法/类型检查 + RunCodeCompiler（含标量 RCIF1 lowering）
  runner/       M0 AST 解释器（RunCodeRunner 库）
  format/       D37 ISA / D17 RCIF1 / D39 RCS1 格式库（产物/装载 stage 1 已接入）
  backend/      D17→D37 stage 1 + RCS1 stage 1 + loader/linker stage 1 + D37 verifier
  aot/          D17→Windows x64 原生 AOT stage 1（系统 gcc 组装/链接；无 JIT/VM）
  runner/       AST 解释器 + D37 VM stage 2（完整 M0 正例集）+ D37 JIT stage 2C（完整 M0 正例集）
  builder/      RunCodeBuilder 占位
  debugger/     RunCodeDebugger 占位库
  cli/          RunCodeCLI check/run/load-rcs/verify-rcs/run-rcs/run-jit-rcs
  tests/        M0 回归、一致性用例、格式库测试
```

```text
M0 范围、命令和限制见 MVP.md
```

```text
当前已实现：
  RunCodeCompiler check
  RunCodeCompiler emit-rcif（M0 当前后端覆盖：标量/控制/全局/struct/enum/nominal/数组/指针/引用/函数值/函数指针/ternary/短接/compound/sizeof/host -> .rci）
  RunCodeCompiler emit-rcs（D17→D37→RCS1 stage 1 -> .rcs）
  RunCodeCompiler emit-aot-asm（D17→Windows x64 汇编；AOT stage 1）
  RunCodeCompiler aot（D17→Windows x64 原生 exe；系统 gcc 组装/链接；AOT stage 1）
  RunCodeCLI load-rcs（RCS1 loader/linker stage 1；目标选择/符号/imports/init 顺序）
  RunCodeCLI verify-rcs（完整 D37 预执行 verifier）
  RunCodeCLI run-rcs（RCS1 loader + D37 VM stage 2；完整 M0 正例集可执行）
  RunCodeCLI run-jit-rcs（RCS1 loader + D37 JIT stage 2C；完整 M0 正例集可执行）
  RunCodeCLI check / run / load-rcs / verify-rcs / run-rcs / run-jit-rcs
  M0 类型检查与 AST 解释执行
  M0 测试（264 回归 / 202 conformance）
  ISA / RCIF1 / RCS1 格式编码与校验库（3 个格式测试）
  RCIF1 lowering 测试（3653 项断言；M0 唯一正例 fixture 96/96 可 emit-rcif）
  D37 后端测试（604 项断言；D17 当前全部发射 opcode 已映射）
  RCS1 发射测试（1345 项断言；D37Function/D37Module → RCSM1 模块/RCS1 容器）
  RCS1 loader/linker 测试（654 项断言；目标选择/符号/imports/init 顺序）
  D37 verifier 测试（596 项断言；111/111 M0 正例真实链路）
  AOT stage 1 测试（1855 项断言；47/110 M0 run 可原生执行）
  D37 verifier 测试（596 项断言；111/111 M0 正例真实链路）
  D37 VM 测试（1516 项断言；M0 正例 110 run + 1 check 全通过）
  D37 JIT 测试（2769 项断言；x86-64 M0 正例 110/110；含函数值/间接调用）
  D37 JIT conformance（110 run + 1 check，110/110 通过；function-value 33/33）

尚未实现：
  其余 M0 执行后端（AOT stage 2：float/aggregate/指针/函数值等）；真实 RELOCS/跨模块代码改写；数组边界等运行时语义已在 VM/JIT 中处理
  真实 RELOCS/跨模块代码改写；JIT 剩余非 M0 功能
  Runner 的 AOT stage 2
  Builder / Debugger 的实际功能
  C ABI / #cmd / 标准库
```

## 文档

| 文件 | 内容 |
|---|---|
| `ARCHITECTURE.md` | 工具链、JIT/AOT、执行模型、模块化 |
| `FORMATS.md` | RCIF1、RCS1、RCL、AOT 产物、缓存 |
| `COMPILER.md` | 编译管线、前端、后端、AOT |
| `RUNNER.md` | Supervisor/Worker、链接、JIT、缓存 |
| `MVP.md` | M0 实现范围、命令、界限 |
| `M0-FREEZE.md` | M0 语言/验证面冻结与解冻规则 |
| `M0-COVERAGE.md` | M0 规则覆盖审计 |
| `PENDING.md` | 工具链未定项 |

## 依赖

```text
toolchain → language version 1
toolchain → stdlib（作为库）
```

```text
工具链可以新增：
  执行策略
  文件格式
  ABI
  缓存
  平台支持
```

```text
工具链不能新增：
  语言关键字/语法
  类型规则
  重载规则
  语言级语义
  标准库 API
```

## 版本锁

```text
工具链版本 = 1
格式版本 = 1
ABI 主版本 = 1
魔数后缀 = 1
```

```text
未实现前不得升版
```
