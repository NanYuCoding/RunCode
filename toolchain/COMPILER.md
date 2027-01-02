# RunCode Compiler

> 工具链版本：1。
> 遵守 `language/` 语言规范版本 1。
>
> M0 实现注记：当前实现前端（词法/语法/M0 类型检查）、临时 AST 解释执行，
> 以及标量/struct/enum/nominal-scalar/1D数组/指针/lvalue引用/rvalue引用 M0 子集的 RCIF1 lowering（RunCodeCompiler emit-rcif），
> 以及会生成 if/else、while、do/while、for、switch、break/continue 的 CFG，
> 标量全局变量的 GLOBAL / ADDR_GLOBAL + STORE 与 GLOBALS 表，
> struct/enum/nominal、1D 定长数组、指针、lvalue/rvalue 引用、
> ternary/&&/|| 短接、compound/++--、sizeof、标量 null、exit、host print
> CALL_NATIVE/IMPORTS、函数值/函数指针、运行时全局初始化、struct 按值 ABI、
> nominal array/pointer base；M0 正例 fixture 161/161 已可 emit-rcif。
> D37 后端 stage 1（D17→D37Function，619 checks）、RCS1 容器 stage 1
> （D37→RCSM1/RCS1，1345 checks，emit-rcs）、RCS1 loader/linker stage 1
> （654 checks，load-rcs）、D37 VM stage 2（1615 checks，run-rcs；M0 正例 160 run + 1 check）
> 与 D37 JIT stage 2C（2954 checks，run-jit-rcs；M0 正例 160 run + 1 check；resolved Func imports）、
> D37 verifier（641 checks，verify-rcs；161/161；含 M1D-B2a class-object 校验）与
> AOT stage 2C（4405 checks，emit-aot-obj/emit-aot-asm/aot；160/160 M0 run 原生；
> 含 M1D-B2a class surface）与 Builder AOT object/link/build 已实现。
> M1D-B2b 的非 class new/new T[n]/统一 delete、class-object globals by value、
> fixed/heap class arrays、module teardown 与 local class copy init/assignment、class-typed fields、class-array fields、class-typed struct fields、class-array fields in structs、global class copy init、class-by-value params/returns、class move construction、class rvalue method calls、return-temporary global init、user copy/move assignment/=delete、M1D-B3 designated initializers、M1D-B4 operator overloading phase 1/phase 2a/phase 2b、M1D-B5 array decay、M1D-B6 pointer arithmetic、M1D-B2b full vtable/typeinfo、M1E string literals、M1F using/alias、M1G struct inheritance、M1H forward declarations、M1I out-of-line definitions、M1J countof/alignof 已实现；/
> 用户态 RTTI（typeof/typecast/typeinfo 库/typeid）尚未实现；AOT/JIT/VM/verifier 的 M1A-M1D-B2a 后端面已实现，不再作为“非 M0 功能
> 未实现”的整体缺口。
> M0.1 已补齐 named pointee const、struct/nominal-array T&&、nominal-array 值 ABI、
> host print 函数值、AOT local 生命周期与结构化 runtime error。
> M0 F1：非 void 函数（含引用返回）的隐式末尾 lowering 为可达 D17 UNREACHABLE，
> D37 通过新增的 UNREACHABLE opcode（68，附加在 D37 §5 之后）映射为
> E_RUNTIME_NO_RETURN；main 的隐式 0 与 void 函数的 RET 保持不变。
> 固定数组越界按语言规范是 UB，只有部分诊断；数组 of nominal arrays 按多维边界拒绝。
> RCS1 真实重定位/跨模块代码改写尚未实现。
> 后端格式库（D37 ISA / D17 RCIF1 / D39 RCS1 的编码与校验）已实现；
> D17 lowering、D37 后端、RCS1 容器 stage 1、loader/linker stage 1 与
> D37 verifier、D37 VM stage 2、D37 JIT stage 2C 与 AOT stage 2C 已串通；这些
> 路径同时支持 M1A-M1D-B2a 的 class/object 后端面（隐藏成员函数、class-id
> dispatch、class-object heap new/delete）。M0 范围见 `MVP.md`，冻结规则见
> `M0-FREEZE.md`，M1 当前边界见 `M1.md`。

## 1. 职责

```text
RunCodeCompiler：
  读取源码/源码包
  语言前端
  类型检查
  RCIF1 生成
  RCS1 生成
  AOT 机器码生成

不负责：
  执行
  Runner 调度
  系统链接编排
  代码缓存
```

## 2. 编译管线

```text
源文件 / .rcl / 标准库 .rc
  → 预处理
  → 词法
  → 语法
  → 名称解析
  → 类型检查
  → 重载决议
  → 常量求值
  → RCIF1
      ├─ JIT 后端 → RCS1 模块
      └─ AOT 后端 → 目标机器码
```

```text
import <name>;
  → 解析 stdlib/<name>.rc（公共 API）
  → 选择 stdlib/src/<name>.rc（实现）
```

```text
标准库：
  API 文件与实现文件分离
  编译期编译并链接
  不是运行期装载的二进制库
  API 不 import 普通实现
```

```text
普通项目：
  编译器输入 = Builder 给出的源清单
  import 只解析 API
  实现源单独编译
  链接器匹配声明/定义
```

```text
语义只做一次
JIT/AOT 共用同一前端和同一语义结论
```

```text
JIT/AOT 不得各自实现一套语言规则
```

## 3. 前端

```text
输入：
  源码
  .rcl 源码包（编译期展开）
  import <name> → stdlib/<name>.rc API
  import <name> 的实现 → stdlib/src/<name>.rc
  语言包（只做关键字归一化）

输出：
  AST
  类型/符号/常量
  RCIF1
  诊断
```

```text
语言包不改变：
  标识符
  字符串
  注释
  产物字节
  指纹
```

```text
前端不做：
  JIT 机器码
  运行期调度
  缓存
  模块链接
```

## 4. RCIF1

```text
前端输出 RCIF1
RCIF1 是 JIT/AOT 共同输入
RCIF1 不保留 DOCS
RCIF1 不带身份签名
```

```text
RCIF1 不是可执行文件
RCIF1 不直接交给 Runner
```

## 5. JIT 后端

```text
RCIF1
  → RCS1 模块
  → target_id
```

```text
每个 target 模块独立编译
common 模块只放 target 无关内容
exact 模块只放对应 target 内容
```

```text
不生成完整 fat target
```

```text
目标差异：
  common 模块
  exact 模块
  TARGETS
```

## 6. AOT 后端

```text
RCIF1
  → 目标机器码
  → .o/.obj
  → Builder 调系统链接器
  → .exe/.dll/.so
```

```text
AOT 不依赖：
  .rcs
  Runner
  JIT
  字节码分派
```

```text
AOT 产物不内嵌：
  .rcs
  .rcl
  解释器
  JIT/VM
```

## 7. 错误

```text
编译错误：
  语言错误
  类型错误
  名称错误
  重载错误
  常量错误
  目标/ABI 不支持
```

```text
不允许：
  把编译错误推迟为运行期错误
  静默生成错误产物
  JIT 失败回退解释器
```

## 8. 版本

```text
语言版本：1
工具链版本：1
RCS1/RCIF1 格式版本：1
```

```text
前端必须声明支持的语言版本
```

## 9. 待定

```text
.sign 格式
实现限制（深度/数量/诊断上限）
Builder Backend ABI
```

```text
见 toolchain/PENDING.md
```
