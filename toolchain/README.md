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
  aot/          D17→Windows x64 原生 AOT stage 2C（系统 gcc 组装/链接；无 JIT/VM）
  runner/       AST 解释器 + D37 VM stage 2（完整 M0 正例集）+ D37 JIT stage 2C（完整 M0 正例集）
  builder/      RunCodeBuilder：AOT object/link/build 编排（系统 gcc 链接；无 JIT/VM）
  debugger/     RunCodeDebugger 占位库
  cli/          RunCodeCLI check/run/load-rcs/verify-rcs/run-rcs/run-jit-rcs
  tests/        M0/M1A 回归、一致性用例、格式库测试
```

```text
M0 范围、命令和限制见 MVP.md
```

```text
当前已实现：
  RunCodeCompiler check
  RunCodeCompiler emit-rcif（M0 当前后端覆盖：标量/控制/全局/struct/enum/nominal/数组/指针/引用/函数值/函数指针/ternary/短接/compound/sizeof/host -> .rci）
  RunCodeCompiler emit-rcs（D17→D37→RCS1 stage 1 -> .rcs）
  RunCodeCompiler emit-aot-obj（D17→Windows x64 COFF .obj；系统 gcc -c；AOT stage 2C）
  RunCodeCompiler emit-aot-asm（D17→Windows x64 汇编；AOT stage 2C）
  RunCodeCompiler aot（D17→Windows x64 原生 exe；系统 gcc 组装/链接；便利路径）
  RunCodeBuilder link / build（AOT object 系统链接、端到端编排）
  RunCodeBuilder --help / --version
  RunCodeCLI load-rcs（RCS1 loader/linker stage 1；目标选择/符号/imports/init 顺序）
  RunCodeCLI verify-rcs（完整 D37 预执行 verifier）
  RunCodeCLI run-rcs（RCS1 loader + D37 VM stage 2；完整 M0 正例集可执行）
  RunCodeCLI run-jit-rcs（RCS1 loader + D37 JIT stage 2C；完整 M0 正例集可执行）
  RunCodeCLI check / run / load-rcs / verify-rcs / run-rcs / run-jit-rcs
  M0 类型检查与 AST 解释执行
  M1A class/object 前端与 AST 解释执行；M1B class 后端 parity；M1C 继承/virtual 前端+AST 解释器；M1D-A 非虚继承后端；M1D-B1 virtual dispatch 后端；M1D-B2a class heap new/delete；M1D-B2b 非 class new/new T[n]/统一 delete、class-object globals by value、fixed class arrays、heap class arrays、module teardown 与 local class copy init/assignment、class-typed fields、class-array fields、class-typed struct fields、class-array fields in structs、global class copy init、class-by-value params/returns、class move construction、class rvalue method calls、return-temporary global init、user copy/move assignment/=delete、M1D-B3 designated initializers、M1D-B4 operator overloading phase 1/phase 2a/phase 2b、M1D-B5 array decay、M1D-B6 pointer arithmetic、M1E string literals、M1F using/alias、M1G struct inheritance、M1H forward declarations、M1I out-of-line definitions、M1J countof/alignof
  M0 测试（456 回归 / 317 conformance；class 拒绝负例已退役至 M1A）
  M1A 测试（86 回归 / 50 conformance；见 M1.md）
  M1B class 后端 parity 测试（656 checks；interpreter/RCIF/D37/RCS1/VM/JIT/AOT）
  M1C 继承/virtual 测试（70 回归 / 54 conformance；前端+解释器）
  M1D-A 非虚继承后端测试（492 checks；19 cross-path cases）
  M1D-B1 virtual dispatch 后端测试（901 checks；36 cross-path cases；class-id dispatcher）
  M1D-B2a class heap new/delete 测试（571 checks；21 cross-path cases；VM/JIT/AOT heap）
  M1D-B2b 非 class heap new/new T[n]/delete 测试（589 checks；interpreter/VM/JIT/AOT parity）
  M1D-B2b class-object globals by value 测试（281 checks；interpreter/VM/JIT/AOT parity）
  M1D-B2b fixed class arrays 测试（358 checks；local/global、构造/析构、virtual）
  M1D-B2b module teardown 测试（465 checks；global class/array destructors、exit/error 跳过）
  M1D-B2b heap class arrays 测试（417 checks；new C[n]、构造/逆序析构、virtual/delete）
  M1D-B2b class fields by value 测试（251 checks；构造/析构、copy、virtual、globals/arrays/heap）
  M1D-B2b class copy 测试（276 checks；copy init/assignment、user copy ctor、字段复制）
  M1D-B2b class-array fields 测试（297 checks；构造/析构、copy、virtual、globals/arrays/heap）
  M1D-B2b global class copy init 测试（443 checks；C g = h/C g(h)、source order、teardown）
  M1D-B2b class-by-value params/returns 测试（700 checks；copy ctor、param/return 生命周期、methods/virtual）
  M1D-B2b class move construction 测试（420 checks；C(C&&)、default move、rvalue selection、return local move）
  M1D-B2b class rvalue method calls / global temp init 测试（466 checks；f().m()、virtual、return-temp global init）
  M1D-B2b assignment operators / =delete 测试（297 checks；operator=、default copy/move assignment、deleted special members）
  M1D-B2b class-typed struct fields 测试（527 checks；implicit struct lifetime、copy/move/assign、aggregate init）
  M1D-B2b class-array struct fields 测试（503 checks；element-wise ctor/dtor/copy/move/assign、aggregate list）
  M1D-B3 designated initializers 测试（552 checks；`.field =`、`[index] =`、mixing/duplicate/range diagnostics）
  M1D-B4 operator overloading phase 1 测试（684 checks；binary/unary/compound/++/--、member/free、virtual、== auto !=）
  M1D-B2b full vtable/typeinfo 测试（744 checks；vptr/vtable、typeinfo descriptor、virtual dispatch/destructor）
  M1D-B4 operator overloading phase 2a 测试（694 checks；operator[]/()/->、member-only、virtual、defaults/arrow chain）
  M1D-B4 operator overloading phase 2b 测试（1701 checks；conversion operators、explicit、constructor conversions）
  M1D-B5 array-to-pointer decay 测试（556 checks；array params、class-array pointer decay、non-decay exceptions）
  M1D-B6 pointer arithmetic / ordering 测试（505 checks；p+n/p-n/p-q、+=/++/--、relational、physical stride）
  M1E native string literals 测试（624 checks；const char[N]、转义/UTF-8、char[] 推断、read-only、decay）
  M1F using/alias 测试（684 checks；using 类型/命名空间/成员、alias 重载集/签名绑定）
  M1G struct inheritance 测试（422 checks；struct 单继承、EBO、flat init、value slicing）
  M1H forward declarations 测试（693 checks；class/struct/type/enum 前向、incomplete 规则）
  M1I declaration-only members / out-of-line definitions 测试（404 checks；成员声明、ctor/dtor/operator、qualified definitions）
  M1J countof/alignof 测试（122 + 259 checks；39 conformance rows；数组/字符串/标量/struct/class、alignof）
  ISA / RCIF1 / RCS1 格式编码与校验库（3 个格式测试）
  RCIF1 lowering 测试（3925 项断言；M0 正例 fixture 161/161 可 emit-rcif）
  D37 后端测试（619 项断言；D17 当前全部发射 opcode 已映射）
  RCS1 发射测试（1345 项断言；D37Function/D37Module → RCSM1 模块/RCS1 容器）
  RCS1 loader/linker 测试（654 项断言；目标选择/符号/imports/init 顺序）
  D37 verifier 测试（641 项断言；161/161 M0 正例真实链路；含 M1D-B2a/B2b class 与 heap 校验）
  AOT stage 2C 测试（4405 项断言；160/160 M0 run 可原生执行）
  D37 VM 测试（1615 项断言；M0 正例 160 run + 1 check 全通过）
  D37 JIT 测试（2954 项断言；x86-64 M0 正例 160/160；含函数值/间接调用与 resolved Func imports）
  D37 JIT conformance（160 run + 1 check，160/160 通过；function-value 33/33）
  Builder 测试（420 项断言；COFF object、link/build、原生 exe、退出码、临时文件清理）

尚未实现：
  用户态 RTTI（typeof/typecast/typeinfo 库/typeid）
  真实 RELOCS/跨模块代码改写、RCS1 debug/异常表
  固定数组越界按 language spec 属 UB；AOT 对静态数组类型做范围诊断，
  VM/JIT 只做 enclosing-cell 范围诊断，raw T* 无 extent 信息
  M1 后续模块/异常/模板
  Debugger 的实际功能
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
| `M1.md` | M1A/M1B/M1C/M1D-A/M1D-B1/M1D-B2a class 前端、解释器与后端 parity |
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
