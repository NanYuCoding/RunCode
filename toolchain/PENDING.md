# RunCode Toolchain Pending

> 工具链版本：1。
> 只列工具链未定项；语言层见 `language/PENDING.md`。

## 1. 签名格式

```text
.rcl detached signature
.rcs signature block
```

```text
未定：
  覆盖范围
  内嵌/分离
  算法
  密钥来源
  验证失败行为
```

```text
当前 RCS1 flags.bit0 仅保留
不实现未定义签名块
```

## 2. 代码缓存细节

```text
RCC1 entry/index 精确字节布局
默认容量
LRU 写回策略
锁协议
tombstone 生命周期
tmp sweep 时机
```

```text
已定：
  最终机器码 + 重定位
  index
  原子写
  checksum
  LRU
```

## 3. ISA 数值注册表

```text
已冻结：
  数值编号 0..67，连续编号，按 D37 §5 分组/书写顺序
  0..67 冻结；M0 F1 在末尾附加 68 = UNREACHABLE（不重排、不改变原语义）
  注册表唯一位置：
    toolchain/format/include/rc/format/isa.hpp
  名称表：
    toolchain/format/src/isa.cpp
```

```text
冻结后不重排
任何重排序 = ISA 主版本升级
版本锁 1（M0 F1 只追加 68，不升 isa_version）
```

```text
已实现（不再待定）：
  D37 verifier 对 M0/M1D 可发射代码的类型/栈/调用签名验证
  D37 VM/JIT/AOT 对 M0/M1D 可发射代码的映射
仍然未定/未实现：
  未实现 opcode（checked、异常、static/TLS 等）的语义与映射
  异常/边界行为
  完整 ISA 覆盖
```

## 4. 宿主 API 迁移

```text
旧上下文编译/装载 API → Environment 模型
```

```text
需要统一：
  Environment
  Program
  Context
```

```text
语言规范不定义 API
```

## 5. 库线程模型

```text
Runner 不实现线程
线程由库实现
```

```text
未定：
  库线程如何进入一次调用上下文
  跨线程内存可见性
  主线程保活
  数据竞争责任
```

## 6. Builder Backend ABI

```text
目标机器码后端如何接入 Builder
系统链接器如何被调用
后端版本/能力声明
```

```text
未定：
  Backend ABI 名称/字段
  请求/结果形状
  link/destroy
```

## 7. 实现限制

```text
组类型嵌套深度
模板多级展开深度
AST/表达式深度
同文件多错误上限/去重
```

```text
这些限制不改变语言语义
但需要实现前确定
```

## 8. 标准库

```text
标准库不是语言原生规范
也不是工具链五成员
```

```text
标准库待定项见：
  stdlib/PENDING.md
```

```text
本文件不重复标准库设计
```

### 8.1 标准库 API/实现分离

```text
API：
  stdlib/<name>.rc

实现：
  stdlib/src/<name>.rc
```

```text
未定：
  import <name> 如何选择实现源
  默认实现与目标实现的选择规则
  API 声明与实现定义的匹配检查
  私有符号隔离
  接口/实现 ABI 检查
  模板/ inline 定义的链接规则
  普通项目源清单/项目配置格式
  项目内 API 与实现源映射规则
```

```text
已定：
  API 文件不 import 普通实现
  实现文件单向 import API
  标准库仍是源码编译，不是运行期装载
```

## 9. 编译器调用约定扩展与语言包部署

```text
RC 语言核心不定义 calling convention / ABI
编译器必须提供 token：
  DEFAULT / CDECL / STDCALL / FASTCALL / WIN64 / SYSV64
推荐位置：
  函数类型前缀
  #cmd 调用约定位置
语义：
  ABI、类型兼容、符号修饰、支持范围由编译器/工具链定义
```

```text
#cmd 非默认函数值：
  #cmd 声明约定决定函数值/指针类型
  属于编译器扩展，不属于语言核心保证
```

```text
RC 自写非默认约定函数/导出（回调声明侧）：
  已定扩展语法：
    STDCALL int callback(int a) { ... }
    STDCALL int callback(int a);
    export STDCALL int callback(int a);
    STDCALL []int(int a) { ... }   // 仅捕获列表 [] 空时
  函数类型：STDCALL int(int) / STDCALL int(int)*
  已定：
    调用约定固定在函数/模板定义；不能按实例化改变
    不能只按调用约定区分重载
    alias 签名不含约定；alias 继承目标约定
    C 风格变参回调只能是 cdecl；STDCALL 变参不成立
    上下文回调采用 (entry, void* context) 手工 thunk
    不自动生成捕获闭包/方法 this 的编译器 thunk
    回调异常不得跨 C ABI
  仍需工具链确认：
    native 导出符号名与 x86 stdcall @N 等修饰
    函数 ABI/codegen、栈清理、寄存器/返回约定
    x86/x64/ARM 支持范围
    平台 token 扩展：THISCALL / VECTORCALL / AAPCS 系列
    回调 ABI 的跨模块/跨语言一致性
```

```text
stdarg 编译器/ABI 实现：
  VaList 布局按目标 C va_list
  va_start/va_arg/va_end/va_copy 为编译器 intrinsic
  x86 Windows C 变参使用 cdecl
  Win64 的 varargs 浮点寄存器复制规则
  SysV x64 的 AL/寄存器保存区规则
  裸 ... 至少一个固定参数；只用于自由函数
  va_arg<T> 不提供运行时类型/数量检查
```

```text
语言包 .lang 搜索与部署：
  JSON 语义已定
  需要定：目录、查找顺序、缺失/版本错误、安装位置
```

## 10. 不在待定项内

```text
语言语法/语义：已固定为 language/SPEC.md
RCS1 L 模块/链接：已固定
Runner Supervisor/Worker：已固定
Worker 退出 OS 回收：已固定
版本/魔数锁 1：已固定
标准库：不属语言原生规范，见 stdlib/
```

## 11. 结论

```text
ISA 数值表：已冻结（见 §3）

产品继续实现前仍需关闭：
  签名
  缓存字节布局
  宿主 API
  库线程
  Builder ABI
  实现限制
```

```text
标准库另见 stdlib/PENDING.md
M0 前端、类型检查与 AST 解释器已实现并冻结（见 MVP.md、M0-FREEZE.md）；
RCIF1/RCS1 格式库、D17 lowering、D37 backend、RCS1 loader/linker stage 1、
D37 verifier、D37 VM/JIT、AOT、Builder object/link/build 与 M1A-M1D-B2a
class/object 后端面均已实现。M1D-B2b 已实现非 class new/new T[n]/统一 delete、
class-object globals by value、fixed/heap class arrays、module teardown 与 local class copy init/assignment、class-typed fields、class-array fields、class-typed struct fields、class-array fields in structs、global class copy init、class-by-value params/returns、class move construction、class rvalue method calls、return-temporary global init、user copy/move assignment/=delete、M1D-B3 designated initializers、M1D-B4 operator overloading phase 1/phase 2a/phase 2b、M1D-B5 array decay、M1D-B6 pointer arithmetic、M1D-B2b full vtable/typeinfo、M1E string literals、M1F using/alias、M1G struct inheritance、M1H forward declarations、M1I out-of-line definitions、M1J countof/alignof；仍未实现：
用户态 RTTI（typeof/typecast/typeinfo 库/typeid）、
真实 RELOCS/跨模块代码改写、Debug/异常表与真实 Debugger。
```

## 12. RCIF1 类型/IR 剩余缺口

```text
已裁决并实现：
  TypeKind 0..20：标量块 0..7 连续（Void/Bool/Char/Short/Int/Long/Float/
  Double）；8..11 Struct/Class/Enum/Nominal；12..14 Pointer/Reference/
  RvalueReference；15..17 Array/Function/Method；18..20 TypeParam/Group/Pack
  kind 8 = Struct（D17 旧称 record）
  Type.flags bit7 unsigned（仅 Char/Short/Int/Long）
  TypeId semantic_flags bit5 unsigned
  const 语义：const int* / const (int*) / const int& 的 base 与 flags 规则
  TYPES 的 TypeRecord/TypeItem 结构化编解码（D17 公共头保留）
  SYMBOLS / IMPORTS / DEPENDS / GLOBALS 编解码与结构校验
  IR 块必须非空且以 RET/BR/COND_BR/SWITCH/UNREACHABLE/THROW 结尾
  UNREACHABLE 既用于不可达块/EXIT 后的结构项，也用于 M0 F1 非 void 函数
  隐式末尾的运行期陷阱（D37 映射为 68，报告 E_RUNTIME_NO_RETURN）
  TypeRef canonical（0x00 none / 0x01 nominal / 0x02 structural）
  canonical TypeId（domain/kind/semantic_flags + 各 kind payload）
  GroupItem=11 / PackItem=12；TypeItem canonical 与命名聚合排序
  Array 维度、TypeParam index、命名类型全限定名 owner/name 拆分
  M0 直线标量 lowering（函数/局部/算术/调用/赋值/return；emit-rcif）
  M0 标量控制流 lowering（if/else、while、do/while、for、switch、break/continue）
  M0 标量全局变量（只读/赋值、ZERO/Const 初值、GLOBALS 表）
  M0 struct/enum/nominal-scalar 与显式标量 CAST
  M0 1D 定长数组（局部零/init-list、元素地址/读写、结构体数组成员、全局零数组）
  M0 指针（nullptr、&/*/->、p[i]、转换/比较、struct/数组/void/递归指针、指针字段）
  M0 lvalue 引用（T& 局部/参数/返回、引用返回调用、const/auto&、引用链/重载）
  M0 rvalue 引用（T&& 参数临时物化/返回按值；scalar/enum/nominal-scalar/pointer/struct/
  nominal-array target；plain array target 由 checker 拒绝）
  M0 ternary/短接 &&||、compound/++--、sizeof、标量 null、exit
  M0 host CALL_NATIVE/IMPORTS（direct host print；host print 也可作函数值/&print；Import.kind=0）
  M0 函数值/函数指针（LoadFunc=0x3E、CALL_INDIRECT、函数值/指针类型与调用）
  M0 运行时全局初始化（隐藏 module init Function；GlobalInitKind::Function）
  M0 struct 按值 ABI（直接/间接调用、参数/返回、函数值签名、rvalue struct 成员）
  M0 nominal array/nominal pointer base；空 struct size=align=1
  M0.1 named pointee const（checker const-lvalue + D17 const TypeRecord）
  M0.1 nominal-over-array 值 ABI（copy/赋值/参数/返回/cast/T&&；Buf[2] 多维拒绝）
  M0.1 host print 函数值 wrapper；AOT addressable local heap 生命周期与结构化 runtime error
  M0 audit validation：M4 不完整类型（含 opaque 后端降级；rvalue-ref return 到 never-completed 目标仍 lowering 拒绝）、M5/M6 枚举比较/范围/++/复合赋值、M7 整结构赋值 const 字段、M8 零长/void 元素数组、M9-M12 float/整数转换与复合赋值、M13 switch case 转换、M14 指针 ==/!= 类型兼容、M15 指针规范地址相等（M0 Array/Struct；Class 布局未覆盖）、M16 大 unsigned long 字面量（仅直接目标；算术/一元不传播隐式无符号目标，负数大常量拒绝）、M17 auto[N] 显式上界、M18 局部 grouped type（需初始化器；`(int) x;` 仍为 cast）（E_SEMA_* 诊断；456 回归/317 conformance；F3/F4/F5 见 M0-COVERAGE §3.3）
  M1A-M1D-B2a class/object 前端与 D17/D37/RCS1/VM/JIT/AOT 后端面（class/struct records、隐藏成员函数、class-id dispatch、class-object heap new/delete；见 M1.md）
  D17 lowering 已覆盖 M0 全部正例 fixture 161/161
  M0 F1：非 void 函数隐式末尾 → 可达 D17 UNREACHABLE → D37 UNREACHABLE(68)
    → VM/JIT/AOT E_RUNTIME_NO_RETURN；main 隐式 0 与 void RET 不变
  D37 后端 stage 1：D17→D37Function（619 checks）
  RCS1 容器 stage 1：D37→RCSM1/RCS1（1345 checks；emit-rcs）
  RCS1 loader/linker stage 1：目标选择/符号/imports/init 顺序（654 checks；load-rcs）
  D37 VM stage 2：M0 正例全集（aggregate/指针/引用/函数值/全局初始化；1615 checks；run-rcs）
  D37 JIT stage 2C：函数值/间接调用；完整 M0 正例 160 run + 1 check（2954 checks；run-jit-rcs）；resolved Func imports
  D37 verifier：完整预执行验证（641 checks；161/161 M0 正例；verify-rcs；含 M1D-B2a class-object 校验）
  AOT stage 2C：D17→Windows x64 原生 exe（4405 checks；160/160 M0 run；函数值/间接调用；M0.1 lifetime/error；M1D-B2a class surface）
  D17 IR 伪指令 Pop=0x3C、Exit=0x3D、LoadFunc=0x3E
```

```text
仍需实现：
  M0.1 之外/工程剩余：
    plain-array 值 ABI/整数组拷贝（M0 数组不传参；仍无）；Buf[2] 等数组 of nominal array 按多维数组拒绝
    固定数组越界按语言规范是 UB；AOT 只对静态数组类型做范围诊断，VM/JIT 只做
    enclosing-cell/负索引诊断，raw T* 无 extent/pointer provenance
    host reference returns 明确排除；host aggregate 参数/返回值不在 M0 host 面
    RCS1 真实重定位/跨模块代码改写、debug/异常表；
    用户态 RTTI（typeof/typecast/typeinfo 库/typeid）；
    真实 RELOCS/跨模块代码改写；
    Debugger；
    named TypeRecord 的其余 flags/visibility 语义；TypeSymbol 等 TYPES 元数据未完成
  未使用的不可表示命名类型会被跳过、使用时才拒绝
  TYPES/跨表引用的解析/校验
  CONST kind 5 payload 与 type_ref 的确认
  TypeItem flags/visibility/default_kind/param_kind 的最终语义
  名称以 "::" 开头/模板括号不配对的诊断边界
  TEMPLATES / EMBED / EXTINFO / TARGETS / ALIASES / DEBUG payload
```

```text
这些是 RCIF1 设计/实现缺口，不是语言语义缺口；
不得用类型名字符串或指针类型悄悄替代引用/位宽语义。
```
