# RunCode M0 Feature Freeze

> 冻结基线：`38b61aa`（`Add M0 function values and fix conformance defects`）。
> 目的：在开始 RCIF1 / RCS1 / Runner 装载与执行后端前，明确 M0 的语言与验证边界，避免继续无界扩语法。

## 1. 冻结状态

```text
M0 语言前端：已实现并冻结
M0 类型检查：已实现并冻结
M0 AST 解释器：已实现；作为后端落地前的验证路径
M0 回归：264 passed（含 empty-struct layout 回归）
M0 conformance：202 passed
M0 core EBNF：language/grammar/core.ebnf（review artifact）
M0 子集 EBNF：language/grammar/m0.ebnf
M1A 子集 EBNF：language/grammar/m1.ebnf（M0 + class/object 前端）
```

> M0.1 note：上述 264/202 是冻结基线计数。M0.1 只补前端/IR/执行边界与测试
> （named pointee const、struct/nominal-array T&&、nominal-array 值 ABI、host
> print 函数值、AOT lifetime/runtime error），M0.1 结束时为 299 回归 / 207 conformance；
> 不改变 M0 冻结的语言规则。

> M1A/M1B/M1C/M1D-A/M1D-B1/M1D-B2a note：M1 接管 class/object 前端、AST 解释器、M1B 后端 parity、M1C 继承/virtual 前端/解释器、M1D-A 非虚继承后端、M1D-B1 virtual dispatch 后端与 M1D-B2a class heap new/delete（见 `M1.md`），因此退役了
> M0 的 `class_unsupported` 负例与 `M0-SCOPE invalid_class.rc` 行/夹具。M0 现为
> 456 回归 / 317 conformance；M0 语义与其余冻结规则不变（新增 H1/H2/H3、F2、F1 fallthrough 及 M4-M18 审计回归）。
> M0 F1 修复：非 void 函数可落到函数末尾时按 MVP §6 编译并在执行到达隐式末尾时报
> `E_RUNTIME_NO_RETURN`；main 的隐式 0 与 void 函数不变。仍未新增语言特性，也不放宽
> 其他 M0 语义。
>
> M0 audit validation note：M4（不完整类型的引用/指针目标允许，数组/按值使用拒绝）、
> M5/M6（枚举比较、底层 int 范围、++/复合赋值）、M7（整结构赋值目标含 const 字段 → `E_SEMA_ASSIGN_CONST`，从
> const 字段结构体复制仍合法）、M8（零长数组与 void 元素数组在所有成形态 → 
> `E_SEMA_ARRAY_SIZE` / `E_SEMA_ARRAY_ELEMENT`）、M9-M12（float 字面量目标范围、float→int 目标范围、
> unsigned long→float、复合赋值收窄）、M14（指针 `==`/`!=` 只接受兼容对象指针、
> nullptr 与同类型函数指针 → `E_SEMA_COMPARE_TYPE`）、M17（`auto[N]` 显式上界 →
> `E_SEMA_AUTO_DEDUCTION`）已修复；只补诊断与回归，M0 仍为 456 回归 / 317 conformance。
>
> M0 audit validation note 2：M15（指针 `==`/`!=` 对 M0 Array/Struct 聚合的对象指针 cast /
> 数组首元素地址按规范地址比较；Class 布局未覆盖）、
> M16（`0..UINT64_MAX` 范围内 unsigned long 字面量及无符号常量折叠，但仅直接目标；
> 算术/一元不传播隐式无符号目标，负数大常量拒绝）、M18（局部 grouped type，
> 需初始化器；`(int) x;` 仍为 cast）
> 已修复到上述范围；M4 后端已支持 never-completed struct/enum/type 的指针/引用 opaque 降级
> （rvalue-ref return 到 never-completed 目标仍拒绝，incomplete class 目标不在 M4 范围）。
> F3/F4/F5 等剩余限制见 MVP §7 / M0-COVERAGE §3.3。M0 仍为 456 回归 / 317 conformance。

```text
冻结后允许：
  后端正交实现（RCIF1 / RCS1 / loader / verifier / JIT / AOT）
  诊断、错误恢复、性能与重构
  一致性补测、文档修正、明确 bug 修复
  不改变 M0 语言可观察语义的实现细节

冻结后不允许（除非用户明确解除冻结并列出新清单）：
  新增 M0 语言特性
  放宽 M0 已有语义限制
  用“后端需要”为理由改变前端语言表面
  把尚未实现的完整核心特性伪装成 M0
```

## 2. 冻结的 M0 语言面

以 `toolchain/MVP.md` §2 为准，包括：

```text
标量、signed/unsigned 变体
struct / enum / nominal type / type alias
指针、左值引用、右值引用参数与返回、引用折叠
定长一维数组、const
auto / auto* / auto[] / auto&
函数声明/定义/前向声明、递归
函数重载、默认参数、空参数位
函数值 / 函数指针、&f、fv(args)、(*fp)(args)、目标函数类型重载选择
namespace 块、:: 限定名、namespace 内声明
全局/局部变量、结构体字段、初始化
算术/比较/逻辑/位运算/移位、显式 cast、sizeof、三元
块、if/else、while、do/while、for、switch、break/continue/return/exit
main、exit、宿主 print(int)
```

```text
M0 明确不包含：
  class/object/方法/构造析构/继承/virtual
  template/lambda/闭包/异常
  using/alias/import/export/#define/#cmd
  static、引用字段、全局引用、T&& 变量/字段/全局
  多维数组（数组退化/数组传参/指针算术已由后续 M1D-B5/B6 实现）
  new/delete、C ABI、C varargs、stdarg、标准库
  语言包关键字别名
```

> 以上是 **M0 冻结面**，不是当前工具链的全部能力。M1A-M1D-B2a 已在 M0 之外实现
> class/object 前端与 AST 解释器、方法/构造析构/`this`、单继承、virtual dispatch、
> class-object heap `new`/`delete` 以及 D17/D37/RCS1/VM/JIT/AOT 后端面（见 `M1.md`）；
> 这些不改变 M0 冻结规则。M1D-B2b 已实现非 class `new`/`new T[n]`/统一 `delete`、
> class-object globals by value、fixed/heap class arrays、module teardown 与 local class copy init/assignment、class-typed fields、class-array fields、class-typed struct fields、class-array fields in structs、global class copy init、class-by-value params/returns、class move construction、class rvalue method calls、return-temporary global init、user copy/move assignment/=delete、M1D-B3 designated initializers、M1D-B4 operator overloading phase 1/phase 2a/phase 2b、M1D-B5 array decay、M1D-B6 pointer arithmetic、M1D-B2b full vtable/typeinfo、M1E string literals、M1F using/alias、M1G struct inheritance、M1H forward declarations、M1I out-of-line definitions、M1J countof/alignof；
> 用户态 RTTI（typeof/typecast/typeinfo 库/typeid）仍未实现。

## 3. 后端阶段的约束

```text
后端不得重新定义语言语义
前端语义只实现一次，JIT/AOT 共用
RCIF1 是 JIT/AOT 共同输入，不直接交给 Runner
RCS1 是模块容器；Runner 选 common/exact target 模块
Runner 的装载/链接/JIT/缓存路径不得违反 ARCHITECTURE.md / RUNNER.md
私有临时实现不得写入语言规范；临时限制必须写明并可在后续替换
```

```text
冻结时的原文（历史，不是当前状态）：
  还没有 RCIF1 产物
  还没有 RCS1 容器产物
  还没有 loader/linker/verifier/JIT/AOT
  Builder 已实现 AOT object/link/build；Debugger 仍为占位（原文如此）

当前状态（见 MVP.md、M1.md）：
  RCIF1/RCS1 格式与 lowering、loader/linker stage 1、D37 verifier、D37 VM/JIT、
  AOT stage 2C 与 Builder object/link/build 均已实现；
  M1A-M1D-B2a class/object 面已接入各后端；M1D-B2b 已接入非 class new/new T[n]/
  统一 delete、class-object globals、fixed/heap class arrays、module teardown 与 local class copy init/assignment、class-typed fields、class-array fields、class-typed struct fields、class-array fields in structs、global class copy init、class-by-value params/returns、class move construction、class rvalue method calls、return-temporary global init、user copy/move assignment/=delete、M1D-B3 designated initializers、M1D-B4 operator overloading phase 1/phase 2a/phase 2b、M1D-B5 array decay、M1D-B6 pointer arithmetic、M1D-B2b full vtable/typeinfo、M1E string literals、M1F using/alias、M1G struct inheritance、M1H forward declarations、M1I out-of-line definitions、M1J countof/alignof。
  仍未实现：
  用户态 RTTI（typeof/typecast/typeinfo 库/typeid）、真实 RELOCS/跨模块代码改写、Debug/异常表；Debugger 仍为占位。
```

## 4. 解除冻结

解除冻结需要用户显式确认。解除时应列出：

```text
要新增/改变的词法或语法
新的语义规则或诊断
需要同步更新的 language/、m0.ebnf、MVP.md、测试与 conformance
是否保持冻结基线兼容
```
