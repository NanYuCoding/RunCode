# RunCode Compiler MVP (M0)

> 状态：M0 前端与语义验证已实现并冻结；M0.1 语义收尾已落地（named pointee const、struct/nominal-array T&&、nominal-array 值 ABI、host print 函数值、AOT local 生命周期与结构化 runtime error）。D37 VM stage 2 与 D37 JIT stage 2C 均可执行完整 M0 正例集；D37 预执行 verifier 已覆盖 161/161 M0 正例；AOT stage 2C 可原生执行 160/160 M0 run。后端格式库（ISA/RCIF1/RCS1）已实现；D17 lowering 已覆盖 M0 全部正例 fixture（161/161）；D37 后端 stage 1、RCS1 容器 stage 1、loader/linker stage 1、D37 verifier、D37 VM stage 2、D37 JIT stage 2C 与 AOT stage 2C 已实现；AOT、JIT、VM 与 verifier 也已支持 M1A-M1D-B2a 的 class/object 后端面（见 `M1.md`）。M1D-B2b 已实现非 class 类型的 `new`/`new T[n]`/统一 `delete`、class-object globals by value、fixed/heap class arrays、module teardown 与 local class copy init/assignment、class-typed fields、class-array fields、class-typed struct fields、class-array fields in structs、global class copy init、class-by-value params/returns、class move construction、class rvalue method calls、return-temporary global init、user copy/move assignment/=delete、M1D-B3 designated initializers、M1D-B4 operator overloading phase 1/phase 2a/phase 2b、M1D-B5 array decay、M1D-B6 pointer arithmetic、M1D-B2b full vtable/typeinfo、M1E string literals、M1F using/alias、M1G struct inheritance、M1H forward declarations、M1I out-of-line definitions、M1J countof/alignof（global class/array destructors）；用户态 RTTI（typeof/typecast/typeinfo 库/typeid）仍未实现。
> 本文件定义 M0 实现范围；不修改 `language/` 标准，也不定义 FFI/ABI。
> 冻结规则见 `M0-FREEZE.md`。
> M1A/M1B/M1C/M1D-A/M1D-B1/M1D-B2a note：class/object 前端、AST 解释器、M1B 后端 parity、M1C 继承/virtual 前端+解释器、M1D-A 非虚继承后端、M1D-B1 virtual dispatch 后端、M1D-B2a class heap new/delete 已由 M1 接管（见 `M1.md`）；M1D-B2b 的非 class `new`/`new T[n]`/统一 `delete`、class-object globals by value、fixed/heap class arrays、module teardown 与 local class copy init/assignment、class-typed fields、class-array fields、class-typed struct fields、class-array fields in structs、global class copy init、class-by-value params/returns、class move construction、class rvalue method calls、return-temporary global init、user copy/move assignment/=delete、M1D-B3 designated initializers、M1D-B4 operator overloading phase 1/phase 2a/phase 2b、M1D-B5 array decay、M1D-B6 pointer arithmetic、M1D-B2b full vtable/typeinfo、M1E string literals、M1F using/alias、M1G struct inheritance、M1H forward declarations、M1I out-of-line definitions、M1J countof/alignof 已实现，用户态 RTTI（typeof/typecast/typeinfo 库/typeid）、模块/异常/模板尚未实现。
> M0 的 class 拒绝负例已退役，M0 回归/conformance 现为 456/317；M0 语义与冻结规则不变（新增 H1/H2/H3、F2、F1 fallthrough 及 M4-M18 审计回归）。
> M0 audit validation：M4（不完整类型：引用/指针目标允许、数组/按值使用拒绝，且 opaque 指针/引用可经 D17/D37/AOT 降级；指向 never-completed 目标的 rvalue-ref return 仍 lowering 拒绝）、M5/M6（枚举比较/底层范围/++/复合赋值）、M7（整结构赋值含 const 字段 → E_SEMA_ASSIGN_CONST）、M8（零长/void 元素数组 → E_SEMA_ARRAY_SIZE/E_SEMA_ARRAY_ELEMENT）、M9-M12（float 字面量/float→int/unsigned long→float/复合赋值收窄）、M13（switch case cast/转换/重复）、M14（指针 ==/!= 类型兼容 → E_SEMA_COMPARE_TYPE）、M15（M0 Array/Struct 聚合的指针相等按规范地址；Class 布局未覆盖）、M16（UINT64_MAX 范围内 unsigned long 字面量，但仅直接目标；算术/一元不传播隐式无符号目标，负大常量为 E_SEMA_INTEGER_RANGE）、M17（auto[N] 显式上界 → E_SEMA_AUTO_DEDUCTION）、M18（局部 grouped type；未初始化的 `(int) x;` 仍为 cast）已修复到上述范围；只补诊断与测试，不新增语言特性。现为 456 回归 / 317 conformance（161 正例：160 run + 1 check）。剩余引擎级限制（F3/F4/F5 等）见 §7。

## 1. 工具链结构

```text
toolchain/
  CMakeLists.txt
  common/        诊断模型
  compiler/      词法、语法、M0 类型检查、RunCodeCompiler
  runner/        M0 AST 解释器，构建为 RunCodeRunner 库
  builder/       RunCodeBuilder：AOT object/link/build 编排（系统 gcc 链接）
  debugger/      RunCodeDebugger 占位库
  cli/           RunCodeCLI：check / run
  tests/         M0 回归与一致性用例
```

M0 产物：

```text
RunCodeCompiler.exe   check <file.rc> | emit-rcif <file.rc> <out.rci> |
                      emit-aot-obj <file.rc> <out.obj> | emit-aot-asm | aot
RunCodeCLI.exe        check <file.rc> | run <file.rc>
RunCodeBuilder.exe    link <obj>... -o <exe> | build <file.rc> -o <exe>
libRunCodeRunner.a    解释器静态库
libRunCodeDebugger.a  占位静态库
```

## 2. M0 已实现的语言子集

```text
源码：
  单文件；canonical 标识符；// 与 //! 注释

标量：
  bool / char / short / int / long / float / double
  signed / unsigned 变体

类型：
  struct / enum；enum 成员使用 Enum::Member
  type Name Base 的 nominal 类型；与 Base 只能显式转换
  type 的 Base 仅允许完整标量、指针、定长数组或已有 type
  C 风格指针：T*
  左值引用 T& / const T&；引用折叠；局部引用、引用参数、引用返回
  右值引用 T&& 参数/返回；只绑定右值；不能声明 T&& 变量/字段/全局
  左值引用只能绑定左值；不能重新绑定；不能绑定临时值
  定长一维数组：T[N]；未知长度可由初始化列表推断
  函数值 R(P...) / 函数指针 R(P...)*；函数名作值、&f 取指针
  函数值/指针可作为变量、参数、返回、全局和 struct 字段
  全局和局部 const（变量只读）

声明：
  全局/局部变量、常量
  auto / auto* / auto[] / auto& 局部类型推断
  函数声明与定义、前向声明、递归
  函数重载；重载按精确匹配/宽化选择，并列最优算歧义
  默认参数可出现在任意位置；以空位跳过；默认值必须是编译期常量
  namespace 命名空间块：可嵌套、同名块合并；用 :: 限定
  命名空间内可声明函数、全局变量、struct/enum/type
  指针参数；struct 按值传入/返回

表达式：
  算术、比较、逻辑、位运算、位移
  赋值、复合赋值、++/--
  函数调用、下标、成员访问、指针解引用、取址
  显式 cast
  sizeof(type) / sizeof(expr)（结果类型 unsigned long）
  三元表达式
  bool 条件（不把整数隐式当 bool）

语句：
  块、if/else（必须带 {}）、while、do/while、for
  switch/case/default（fallthrough）
  break/continue/return/exit

程序：
  main（int main()；执行到末尾等价 return 0）
  exit(n)
  宿主函数 print(int)（由 CLI 绑定，不是语言内建）
```

```text
print 是宿主符号，不是标准库或语言关键字。
M0 子集不实现标准库、模块导入、类型包、类/模板/lambda/异常（M1 class/object 面见 §3 说明与 M1.md）。
```

## 3. M0 明确不支持

```text
class / object / 方法 / 构造析构 / 继承 / virtual
template / lambda / 闭包
异常 try/catch/throw
using / alias / import / export / #module / #include / #define
static / rvalue reference variables, fields, and globals
多维数组、C 风格数组声明
new / delete
C ABI / #cmd / 调用约定 / C varargs / stdarg / VaList
ctype / 任何标准库 API
语言包关键字别名（M0 只识别 canonical）
```

未支持项必须由 parser/checker 明确报错，不能静默降级。

> 以上是 **M0 冻结语言面** 的排除项，不代表当前工具链的全部能力。M1A-M1D-B2a
> 已另行实现 class/object 前端与 AST 解释器、方法/构造析构/`this`、单继承、
> virtual dispatch、class-object heap `new`/`delete` 以及 D17/D37/RCS1/VM/JIT/AOT
> 的对应后端面；这些不属于 M0 冻结面。M1D-B2b 的非 class `new`/`new T[n]`/统一
> `delete`、class-object globals by value、fixed/heap class arrays、module teardown 与 local class copy init/assignment、class-typed fields、class-array fields、class-typed struct fields、class-array fields in structs、global class copy init
> 已实现；class 按值
> 参数/返回/字段/拷贝与用户态 RTTI（typeof/typecast/typeinfo 库/typeid）仍未实现。当前状态见 `M1.md`。

## 4. 构建与验证

```bash
export PATH=/c/Users/NanYu/AppData/Local/tools/w64devkit/bin:$PATH
cmake -S toolchain -B toolchain/build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build toolchain/build
ctest --test-dir toolchain/build --output-on-failure
```

```bash
./toolchain/build/RunCodeCLI.exe run toolchain/tests/conformance/m0/basic.rc
./toolchain/build/RunCodeCompiler.exe check toolchain/tests/conformance/m0/basic.rc
./toolchain/build/RunCodeCompiler.exe emit-rcif <直线标量 .rc> <out.rci>
./toolchain/build/RunCodeCompiler.exe emit-rcs <源文件 .rc> <out.rcs>
./toolchain/build/RunCodeCLI.exe load-rcs <file.rcs>
./toolchain/build/RunCodeCLI.exe run-rcs <file.rcs>
./toolchain/build/RunCodeCLI.exe verify-rcs <file.rcs>
./toolchain/build/RunCodeCLI.exe run-jit-rcs <file.rcs>
./toolchain/build/RunCodeCompiler.exe emit-aot-asm <file.rc> <out.s>
./toolchain/build/RunCodeCompiler.exe aot <file.rc> <out.exe>
```

## 5. 当前实现边界

```text
已实现：
  词法/语法解析
  声明、名称解析、类型检查
  AST 解释执行
  RCIF1 lowering（全部 M0 正例 fixture 161/161；emit-rcif）
  D37 后端 stage 1（D17→D37Function；619 项断言）
  RCS1 容器 stage 1（D37→RCSM1/RCS1；1345 项断言；emit-rcs）
  RCS1 loader/linker stage 1（654 项断言；load-rcs）
  D37 verifier（641 项断言；161/161 M0 正例；verify-rcs；含 M1D-B2a class-object 校验）
  AOT stage 2C（4405 项断言；160/160 M0 run；emit-aot-obj/emit-aot-asm/aot；Builder link/build；M1D-B2a class surface）
  D37 VM stage 2（1615 项断言；run-rcs；M0 正例 160 run + 1 check 全通过；M1D-B2a class surface）
  D37 JIT stage 2C（2954 项断言；run-jit-rcs；M0 正例 160 run + 1 check 全通过；resolved Func imports；M1D-B2a class surface）
  M1A-M1D-B2a class/object 前端、AST 解释器、继承/virtual、class heap new/delete
    与 D17/D37/RCS1/VM/JIT/AOT 后端 parity（见 M1.md）
  Builder 测试（420 项断言；AOT COFF object、link/build、原生 exe、退出码/临时清理）
  宿主 print(int)
  M0.1：named pointee const、struct/nominal-array T&&、nominal-array 值 ABI、
    host print 函数值、AOT 地址可逃逸 local 生命周期、结构化 runtime error
  456 个 M0 回归测试
  317 个 M0 conformance 条目（rule → fixture 映射）
  3925 项 RCIF1 lowering 测试

M0 语法子集：language/grammar/m0.ebnf
完整核心 EBNF 见 language/grammar/core.ebnf；M0 EBNF 只是其子集。

尚未实现：
  M1D-B2b：用户态 RTTI（typeof/typecast/typeinfo 库/typeid）
  真实 RELOCS/跨模块代码改写；RCS1 debug/异常表
  固定数组越界按 language spec 是 UB；AOT 对静态数组类型做范围诊断，
  VM/JIT 只做 enclosing-cell 范围诊断，raw T* 无 extent/pointer provenance
  数组 of nominal arrays（Buf[2]）按多维数组边界拒绝；plain array 仍无值 ABI
  host reference returns 明确排除；host aggregate 参数/返回值不在 M0 host 面
  Builder 已实现 AOT object 系统链接和 build 编排；尚未做模块/包输出、RCS1 链接
  Debugger 仍为占位
  C ABI 扩展和标准库
```

M0 只验证 M0 子集一致性，不宣称完整语言版本 1 一致性。

## 6. M0 已知简化

```text
M0 是标准核心的语言子集，不是完整语言版本 1：
  局部变量无初始化器时按零值创建（M0 选择；完整规范需再确认）
  指针使用 shared_ptr 保持生命周期，不检测返回后的悬空指针
  引用返回目标也由 Cell 生命周期保持，不检测悬空引用
  指针只支持解引用、成员访问和下标；不支持指针加减运算
  结构体类型使用裸名（Pair）；enum 成员使用 Color::Red 形式
  非 void 函数执行到末尾且未 return 时报运行期错误（main 例外）
  数组不支持退化、传参、整体赋值和多维；nominal-over-array 作为 nominal 值支持
  copy/参数/返回/cast/T&&；数组 of nominal arrays 仍按多维边界拒绝
  引用支持局部引用、引用参数、const 引用、引用返回、auto& 与引用折叠；
  支持 T&& 参数/返回（struct 与 nominal-array target），plain-array T&& 由 checker 拒绝；
  T&& 变量、引用字段、全局引用变量仍拒绝；
  const T& 仍只绑定左值，不绑定临时值
  默认参数必须是编译期常量，且 M0 暂不支持引用形参的默认值
  namespace 支持嵌套/同名合并/限定查找；using/alias 已实现
  函数值/函数指针已支持值/指针调用、目标函数类型重载选择、
  函数值/指针参数/返回/struct 字段；host print 可作为函数值/&print；
  host print 函数值为 direct host wrapper；
  不支持方法值/方法指针、calling convention、C varargs、
  返回数组的函数类型、显式函数值转 void*、nominal 函数指针调用
  class 后端已支持 M1A surface、M1D-A 非虚继承/类指针引用、M1D-B1 virtual dispatch 与
  M1D-B2a class heap new/delete；M1D-B2b non-class new/new[]/delete、class globals、fixed/heap class arrays、module teardown、local class copy init/assignment、class-typed fields、class-array fields、class-typed struct fields、class-array fields in structs、global class copy init、class-by-value params/returns、class move construction、class rvalue method calls、return-temporary global init、user copy/move assignment/=delete、M1D-B3 designated initializers、M1D-B4 operator overloading phase 1/phase 2a/phase 2b、M1D-B5 array decay、M1D-B6 pointer arithmetic、M1D-B2b full vtable/typeinfo、M1E string literals、M1F using/alias、M1G struct inheritance、M1H forward declarations、M1I out-of-line definitions、M1J countof/alignof；模板/lambda/异常仍未实现
  RCIF1 与 RCS1 stage 1 产物链、loader/linker stage 1、D37 verifier、D37 VM stage 2、D37 JIT stage 2C 与 AOT stage 2C 已存在（emit-rcif / emit-rcs / load-rcs / verify-rcs / run-rcs / run-jit-rcs / aot）；M0 正例集可由 VM、JIT、AOT 执行
  print(int) 是宿主符号，不是标准库
```

```text
这些简化不得被后续实现当作语言规范定义；
补齐时以 language/ 规范和一致性测试为准。
```

## 7. M0 审计遗留限制（不是功能声明）

以下限制在 M0 审计中仍然存在；不得把它们当作已实现功能或语言规范：

- **F3（前向声明但未定义的函数）**：M0 检查器接受对只有前向声明的函数的调用。
  AST 解释器接受该程序并在运行期报 `E_RUNTIME_UNDEFINED_FUNCTION`；D17 lowering 则在
  编译期以 `call to '<name>' does not resolve to a function defined in this Program`
  拒绝。拒绝阶段的差异是引擎相关限制，不是检查器诊断。
- **F4（空函数指针）**：调用空函数指针时，AST 解释器在空指针解引用处报
  `E_RUNTIME_NULL`；AOT 把同一个 0 当作空函数值并报 `E_RUNTIME_NULL_FUNCTION`
  （解释器对未初始化函数值也报后者）。同一源程序的诊断码/文本因此随引擎不同，
  未声明统一。
- **F5（AOT 局部生命周期与内存增长）**：为匹配 M0 的共享 cell 生命周期，AOT 在
  函数入口为每个 activation 的取址 local 与聚合 local 分配堆块且不释放；逃逸的
  指针/引用保持有效，但内存随 activation 次数增长到进程退出。这是 M0.1 的既定
  生命周期规则，不是回收或泄漏检测。
- **M4**：指向 never-completed 类型的指针/左值引用可按 opaque 8 字节地址降级；
  指向 never-completed 类型的右值引用返回仍被 D17 lowering 拒绝。
- **M15**：AST 解释器的指针相等规范化只展开 M0 Array/Struct 聚合子对象；M1 Class
  对象按 cell 身份比较（virtual Class 布局在 offset 0 有 class-id slot），Class 布局
  不套用该规范化；用户态 RTTI（typeof/typecast/typeinfo 库/typeid）仍未实现。
- **M16**：`[2^63, 2^64-1]` 的无后缀字面量只在直接 unsigned long 目标下接受；
  算术/一元表达式不把隐式无符号目标传给字面量，`-18446744073709551615` 之类的
  负大常量报 `E_SEMA_INTEGER_RANGE`，不做回绕；`-9223372036854775808` 的 long
  最小值拼写仍接受。
- **M18**：grouped type 声明只在后跟初始化器时成立（`(int) x = 3;` 声明 x）；
  `(int) x;` 仍按 cast 表达式解析，不是未初始化的 grouped type 声明。
