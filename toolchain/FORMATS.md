# RunCode Formats

> 格式版本：1。
> 魔数后缀：1。
> 未实现前不得升版。

## 1. 格式表

| 产物 | 角色 | 规范 |
|---|---|---|
| `.rc` | 源码 | `language/` |
| `.rcl` | tar 源码包 | 产品规范 |
| `.rci` | RCIF1 typed IR | 产品规范 |
| `.rcs` | RCS1 JIT 模块容器 | 本文件 |
| `.o` / `.obj` | AOT 目标文件 | 平台 ABI |
| `.exe` / `.dll` / `.so` | AOT 原生产物 | 平台 ABI |
| 磁盘缓存 | RCC1 最终机器码缓存 | 本文件/RUNNER |
| `.lang` | 语言包 JSON | 语言/产品边界 |
| `.builder` | 构建项目 JSON | Builder |

```text
不存在：
  RCS2
  .rcm
  .rcd
  .jcode
  .rco
  .rcir
```

## 2. `.rci` — RCIF1

```text
format: RCIF1
magic: RCIF (4B; format_major at offset 4 carries the version suffix)
format_major: 1
format_minor: 0
64B header
typed IR
```

```text
用途：
  前端输出
  JIT/AOT 后端输入
```

```text
不含：
  DOCS
  身份签名
  可执行入口
  调试运行时状态
```

```text
.gitignore 说明：
  .rci 是编译中间格式
  不作为公共交付 ABI
```

## 3. `.rcl` — 源码包

```text
tar 源码包
根 rcl-package.json
根 payload/
```

```text
.rcl 没有 RCIF1 magic
.rcl 不是 IR
.rcl 不进入运行期
.rcl 只能编译/import
```

## 4. `.rcs` — RCS1

```text
magic: RCS1
format_version: 1
64B header
6 sections
```

### 4.1 文件头

```text
magic[4]           = "RCS1"
u16 format_version = 1
u16 kind           = 1
u16 abi_major
u16 abi_minor
u32 flags
u32 header_size    = 64
u32 section_count  = 6
u32 reserved
u64 file_size
u8  fingerprint[16]
u32 compiler_version
u32 isa_version    = 0x00010000
u32 reserved3
```

### 4.2 六段

```text
0x01 MODULES
0x02 MANIFEST
0x03 TARGETS
0x04 EXTINFO
0x05 EMBED
0x06 DEBUG      最后一段
```

### 4.3 ModuleEntry

```text
u32 module_id
u16 target_id      0 common / 1..4 exact
u16 codec
u64 offset
u64 stored_size
u64 raw_size
u64 checksum
u32 symbol_count
u32 reloc_count
u32 init_rank
u32 flags
```

```text
module blob 独立压缩
未选 module 不解压、不链接、不 JIT
```

### 4.4 Module

```text
magic: RCSM (4B; format_version at offset 4 carries the version suffix)
format_version: 1
64B header
9 sections + 9 × 28B module section table
```

```text
RCSM1 模块头后紧跟与容器段表同形的 9 × 28B ModuleSectionEntry 表：
id 升序、互不重叠、8B 对齐，section hash 为 FNV-1a-64。
该表是 D39 §7 未写明处的实现裁决；DEBUG 仍为最后一段。
```

```text
模块段：
  CODE
  CONST
  TYPES
  GLOBALS
  NAMES
  SYMBOLS
  IMPORTS
  RELOCS
  DEBUG
```

```text
每个 module 只有一份 CODE
module 内函数/类型/常量/全局索引为 module-local
链接器把它们解析为 Program 索引
```

### 4.5 符号与链接

```text
符号种类：
  FUNC / TYPE / GLOBAL / CONST

绑定：
  LOCAL   only module
  WEAK    can be replaced by GLOBAL
  GLOBAL  strong definition
```

```text
解析：
  GLOBAL + GLOBAL → 错误
  GLOBAL + WEAK   → GLOBAL 胜
  WEAK + WEAK     → 错误
  import 先找 GLOBAL，再找 WEAK
```

```text
类型：
  按符号解析
  同 target 只能有一个选中布局
```

```text
重定位：
  FUNC / TYPE / GLOBAL / CONST / IMPORT
  写入最终 Program 索引
  不写机器地址
```

### 4.6 链接阶段

```text
读 RCS1
选 common + exact target modules
校验 module
解析符号
解析类型/布局
初始化顺序
应用重定位
合并函数/调试/展开信息
验证
JIT
```

```text
链接一次
不是每次执行
```

## 5. AOT 产物

```text
Compiler 输出 .o/.obj
Builder 调系统链接器
系统链接器输出 PE/ELF
机器码内不含 JIT/VM
```

```text
AOT 不使用 .rcs
AOT 不依赖 Runner
```

## 6. RCC1 缓存

```text
magic: RCC1
```

```text
内容：
  final machine code
  relocations
  imports
  function table
  unwind
  debug map
  checksums
```

```text
键：
  module graph
  target
  ISA
  JIT
  ABI
  flags
  CPU features
  link plan
```

```text
缓存是派生数据
损坏可重建
```

## 7. 签名

```text
未定项：
  .rcl detached signature format
  .rcs signature block format
```

```text
当前：
  RCS1 flags.bit0 仅保留
  签名块未定义
  不实现未定义签名格式
```

## 8. 版本锁

```text
.rci      RCIF1
.rcs      RCS1
module    RCSM1
cache     RCC1
```

```text
format_version = 1
ABI major = 1
magic suffix = 1
```

```text
不得出现 v2 / RCS2
```

## 9. 本轮后端格式实现状态

```text
实现位置：
  toolchain/format/include/rc/format/{binary,isa,rcif,rcs}.hpp
  toolchain/format/src/{isa,rcif,rcs}.cpp
  toolchain/backend/include/rc/backend/{d37_backend,rcs_emitter}.hpp
  toolchain/backend/src/{d37_backend,rcs_emitter}.cpp
  toolchain/tests/{isa,rcif,rcs,rcif_lowering,d37_backend,rcs_emitter}_tests.cpp

未实现：
  M1D-B2b 
  用户态 RTTI（typeof/typecast/typeinfo 库/typeid）
  异常/static/checked/TLS；签名块、缓存布局
  RCS1 真实 RELOCS/跨模块代码改写、Debug/异常表
```

```text
D37 ISA：
  12B 指令编码/解码、0..69 连续数值注册表（0..67 = D37 §5 v1.1，
  68 = M0 F1 附加的 UNREACHABLE 运行期陷阱，69 = M1D-B2b 附加 ARRAY_LENGTH）、基础结构验证
  数值表唯一来源：format/include/rc/format/isa.hpp
  UNREACHABLE 的 a=b=0、无 flags、无栈效果、无后继；VM/JIT/AOT 到该点
  时报告 E_RUNTIME_NO_RETURN。D37 §5 原有编号与格式不变，isa_version 不变
  （0x00010000）；旧正例的 RCS1 字节与执行语义不变。
  未做类型/栈/调用签名的完整验证（由 D37 verifier 承担）；结构验证不做 JIT 映射
```

```text
D17 RCIF1：
  已实现 64B header、segments、STRINGS、IR（Function/Block/Instruction/Operand）、
  CONST（kind 0..6）、TYPES（TypeRecord/TypeItem）、SYMBOLS、IMPORTS、
  DEPENDS、GLOBALS，以及不可解析段的 opaque 往返
  IR 块必须非空，最后一条指令必须为 RET/BR/COND_BR/SWITCH/UNREACHABLE/THROW
  TypeKind 0..20，按类别连续：0..7 Void/Bool/Char/Short/Int/Long/Float/Double
  （标量块）；8..11 Struct/Class/Enum/Nominal；12..14 Pointer/Reference/
  RvalueReference；15..17 Array/Function/Method；18..20 TypeParam/Group/Pack
  kind 8 = Struct（D17 旧称 record，不是语言关键字）
  Type.flags bit7 = unsigned（仅 Char/Short/Int/Long）；TypeId semantic_flags
  bit5 = unsigned
  const 作用于其直接修饰的类型节点：const int* = Pointer(base=const int)；
  const (int*) = const Pointer；const int& = Reference(base=const int)
  TypeRef 标签：0x00 none / 0x01 nominal(owner,string) / 0x02 structural(len+TypeId)
  命名类型（Struct/Class/Enum/Nominal）在嵌套引用中写 nominal；其他类型写 structural
  TypeId 头：domain "RCIF-TYPE-v1\0" + kind u8 + semantic_flags u16；未落盘
  semantic flags：const/virtual/override/final/vtable/unsigned；不含 std_origin、
  thread_local、局部 type_id
  TypeId payload：scalar 空；pointer/reference/rvalue=目标 TypeRef；array=元素
  TypeRef+rank+bounds；named aggregate=owner+name+base TypeRef+canonical items；
  group/pack=count+成员 TypeRef；type_param=index+name；function/method=返回
  TypeRef+参数 TypeRef[]（参数名/默认值不入 TypeId；method const 使用 semantic flag）
  TypeItem canonical：role+flags+role 字段；GroupItem=11/PackItem=12；命名聚合
  items 按 role 稳定排序，method 按 slot/name，constructor/destructor/operator
  按 signature TypeRef，nested_type 按 name；不写 symbol_id/默认值/局部 id
  IR/CONST/TYPES 中的 type_ref/signature_ref 仍是本地 varuint；tagged TypeRef
  只属于 canonical TypeId 语义，不混入线格式
  TypeItem 保留 D17 公共头 role+flags；visibility/default_kind/param_kind 为
  u8，value_bits 为 u64，slot 为 u16（D17 未给宽度，已记录为当前实现口径）
  Array 记录：base_type_id=元素类型，array_bounds 按外→内保存维度；TypeParam
  记录保存 type_param_index；非对应 kind 必须为空/0
  命名聚合 name_ref 存全限定名；canonical TypeId 按最后一个（模板参数之外）
  :: 拆 owner/name
  当前实现仍未做：TYPES/跨表引用解析；TEMPLATES/EMBED/EXTINFO/TARGETS/ALIASES/
  DEBUG payload 语义
  CONST payload 采用：i64/u64/f64 8B LE；string/bytes varuint+bytes；
  type_ref 单 varuint；null 无 payload
  M0 lowering 已覆盖全部正例 fixture（161/161）：函数/局部/全局、控制流、struct/enum/
  nominal、1D 定长数组、指针、lvalue/rvalue 引用、函数值与函数指针、ternary/短接、
  compound/++--、sizeof、null、exit、host CALL_NATIVE/IMPORTS、运行时全局初始化、
  struct 按值 ABI、nominal array/pointer base、nominal-over-array 值 ABI、空 struct size=align=1；
  M0.1 已补 named pointee const、struct/nominal-array T&&、host print 函数值；
  plain array still no value ABI；数组 of nominal arrays 按多维数组边界拒绝；
  固定数组越界按语言规范是 UB，只有部分诊断（AOT 静态数组类型、VM/JIT cell/负索引）；
  M1A-M1D-B2a 的 class/object 前端与后端 surface 已接入（class/struct 聚合、隐藏
  成员函数、class-id dispatch、class-object heap new/delete；见 M1.md）
  运行时执行链 D37 VM stage 2 与 D37 JIT stage 2C 均可执行完整 M0 正例集；D37 预执行 verifier 已覆盖 161/161 M0 正例；AOT stage 2C 已覆盖 160/160 M0 run；M1D-B2b 的非 class new/new T[n]/统一 delete、class-object globals by value、fixed/heap class arrays、module teardown 与 local class copy init/assignment、class-typed fields、class-array fields、class-typed struct fields、class-array fields in structs、global class copy init、class-by-value params/returns、class move construction、class rvalue method calls、return-temporary global init、user copy/move assignment/=delete、M1D-B3 designated initializers、M1D-B4 operator overloading phase 1/phase 2a/phase 2b、M1D-B5 array decay、M1D-B6 pointer arithmetic、M1D-B2b full vtable/typeinfo、M1E string literals、M1F using/alias、M1G struct inheritance、M1H forward declarations、M1I out-of-line definitions、M1J countof/alignof 已实现；用户态 RTTI（typeof/typecast/typeinfo 库/typeid）尚未实现
  D37 backend stage 1：D17→D37Function 已实现（619 checks；JMP/JZ/JNZ target 放 a、
  CALL_INDIRECT a=求值栈函数值槽，均选 D37 §6；可达 D17 UNREACHABLE 且前一条不是
  EXIT 时发射 D37 UNREACHABLE=68，前一条是 EXIT 的结构项仍丢弃）；RCS1 stage 1 已把
  D37Function/D37Module 编码为 RCSM1 模块与 RCS1 容器（1345 checks；emit-rcs）；RCS1 loader/
  linker stage 1 已实现（654 checks；load-rcs；目标选择/符号/imports/init 顺序）；
  D37 VM stage 2 已实现（1615 checks；run-rcs；M0 正例 160 run + 1 check 全通过）；
  D37 JIT stage 2C（2954 checks；run-jit-rcs；M0 正例 160 run + 1 check 全通过；resolved Func imports）；
  D37 verifier 已实现（641 checks；161/161 M0 正例；verify-rcs；含 M1D-B2a/B2b class 与 heap 校验）；
  AOT stage 2C 已实现（4405 checks；emit-aot-asm/aot；160/160 M0 run 原生；含 M1D-B2a/B2b）；
  AOT/JIT/VM/verifier 的 用户态 RTTI（typeof/typecast/typeinfo 库/typeid） 与异常/static/checked 仍未实现
  D17 IR 伪指令 Pop=0x3C、Exit=0x3D、LoadFunc=0x3E（D05 允许；NewArray=0x3F 为
  M1D-B2b 附加指令，count 在栈上、type_ref 为结果指针类型；ArrayLength=0x40 为
  M1D-B2b 附加指令，弹指针、压 long 分配元素数；EXIT 后补
  UNREACHABLE，非 void 函数隐式末尾也用可达 UNREACHABLE 表示 M0 F1 陷阱；
  CALL_INDIRECT 栈序 [func, args...] + Immediate argc；
  D17 Function.flags bit2=0x0004 表示隐藏 module teardown，function id=Nf+2、
  symbol_id=0、无参数、void 返回；隐藏全局 init Function symbol_id=0、函数 id=Nf+1）；
  RCS1 CODE FunctionHeader flags bit0=0x00000001 持久化 hidden teardown；
  CFG/stack 约定见 rcif_lowering.hpp
```

```text
D39 RCS1/RCSM1：
  已实现 header、6 段容器、9×28B 模块段表、module header、checksum、
  SYMBOLS/IMPORTS/RELOCS 记录表与结构校验
  裁决：4B magic "RCSM" + format_version=1；模块段表为 D39 §7 省略处的实现补充；
  checksum 计算时校验和字段置零；isa_version=0x00010000；
  writer 只写 codec 0，reader 对 codec 1/2 仅结构接受、不解压
  未做 JIT/重定位应用（loader stage 1 已做 target 选择、符号解析、imports 解析、
  init 顺序；非空 RELOCS 拒绝）
```

```text
RCS1 stage 1（编译器产物链，中间阶段）：
  RunCodeCompiler emit-rcs <src> <out.rcs>：compile -> lower_to_rcif ->
  lower_to_d37 -> emit_rcs_container。
  产物：单个 common 模块（target_id 0/module_id 1/init_rank 0），ABI 1.0，
  compiler_version 1，isa_version 0x00010000；TARGETS 仅 common/pointer8；
  MANIFEST 无依赖；RELOCS/DEBUG 为空。
  CODE 段为本阶段约定：u32 version=1 + u32 function_count；16B FunctionTableEntry
  {func_id,header_offset,code_offset,instruction_count}；48B FunctionHeader
  {func_id,symbol_id,return_type_id,parameter_count,max_locals,max_stack,
  target_id,instruction_count,code_offset,exception_count=0,flags=0,reserved=0}；
  指令流 12B 对齐、rcs_encode_stream，偏移相对 CODE 起点。
  CONST/TYPES/GLOBALS 复用 D17 编码；NAMES 为 D17 strings 原样拼接 + 限定 import
  名；SYMBOLS 为 D39 SymbolEntry（函数 def_offset 指向函数头；global/type/const
  def_offset 暂为 0）；IMPORTS 名 provider::name；D39 模块/容器由格式库重校验。
  该 stage 1 范围不含 JIT/AOT；它们已由 D37 JIT stage 2C 与 AOT stage 2C 另行实现。
  仍未实现：debug、异常表、真实 RELOCS/跨模块代码改写。
```

```text
RCS1 loader/linker stage 1：
  RunCodeCLI load-rcs <file.rcs>：decodeRcsContainer -> target 选择（common +
  指定 exact）-> decodeRcsModule -> 解析 CODE/NAMES/SYMBOLS/IMPORTS/CONST/TYPES/
  GLOBALS -> 全局符号表 -> import 按名解析 -> 模块 init 拓扑排序 → LoadedProgram。
  CODE 解析严格匹配 stage 1 布局；D37 流 decode+verify；函数 def_offset 校验。
  host 未解析 import 可由 LoaderOptions.allow_unresolved_host_imports 放过并记录；
  其他未解析 import 报错；重复强符号/循环依赖报错；非空 RELOCS 拒绝。
  初始化顺序：manifest 依赖拓扑，ready 时按 (init_rank, module_id) 稳定选择；
  每个模块收集 GLOBALS init_kind=Function 的 init_ref（D37 函数 id）。
  该 stage 1 不做 JIT/代码执行（D37 VM/JIT stage 2C 另行实现）；未做：真实
  relocs/跨模块 CALL_EXT 改写、类型布局/ABI 运行时、debug/异常表。
```

```text
D37 VM stage 2：
  RunCodeCLI run-rcs <file.rcs>：load_and_link_rcs -> D37VM -> ExecutionResult。
  支持 M0 正例集：标量/aggregate/struct ABI、数组/指针/引用、函数值/
  LOAD_FUNC/CALL_INDIRECT、Address TABLE/字段/元素、模块运行时隐藏初始化、
  host::print 与已解析跨模块 Func import、EXIT、CONVERT、边界/空指针错误。
  运行时以 cell id + offset 的 8B address handle 表示指针；函数 handle 为
  module+function；cells 在 run 内按 M0 shared_ptr 语义保留。
  已支持 M1D-B2a/B2b：NEW_OBJECT/DELETE、NEW_ARRAY/ARRAY_LENGTH、隐藏成员函数调用与
  class-id virtual dispatch（由 lowering 生成的隐藏函数完成；CALL_METHOD/
  CALL_VIRTUAL 仍拒绝）。
  仍不实现：CALL_METHOD/CALL_VIRTUAL、异常/static/checked、Type/Const/
  Global imports、debug/真实 RELOCS 跨模块代码改写。JIT stage 2 与 AOT 是独立执行链，
  不属于 VM 的组成部分。
```

```text
D37 JIT stage 2C：
  RunCodeCLI run-jit-rcs <file.rcs>：load_and_link_rcs -> D37JIT -> ExecutionResult。
  自研 x86-64 代码生成（无 LLVM/外部 JIT/无 g++ 运行时）；Windows VirtualAlloc
  RW→RX（POSIX mmap/mprotect 路径已写）；自定义 ABI：
  fn(runtime, argv, argc, retbuf)；标量/地址 1 个 8B slot，aggregate 参数按
  ceil(size/8) 个 little-endian TypeTable slots，aggregate 返回值写 retbuf，
  标量返回值在 RAX；Windows 64 shadow/16B alignment，RBP/RBX callee-save。
  支持：整数/布尔/float/double、struct/class/array（嵌套）、指针/引用/rvalue-ref、
  函数值/函数指针（native code address，LOAD_FUNC/CALL_INDIRECT）、locals/params/
  returns/globals、FIELD_ADDR/ELEM_ADDR + cell/negative bounds、聚合/函数值 ABI、host::print、
  隐藏 init、EXIT；指向 local/global 的地址为 run 内保留的 cell；未取址 local
  用帧内缓冲。
  已支持 M1D-B2a/B2b：NEW_OBJECT/DELETE、NEW_ARRAY/ARRAY_LENGTH、隐藏成员函数、class-id
  virtual dispatch（lowering 不发射 CALL_METHOD/CALL_VIRTUAL）。
  仍拒绝：CALL_METHOD/CALL_VIRTUAL、COPY/MOVE/DESTROY/CHECK_NULL/SIZE_OF、
  static/TLS、checked、异常、非 print host、resolved cross-module Global/Type/Const
  imports 等。整程序任一函数超范围则拒绝（不回退 VM）。
```

```text
D37 预执行 verifier：
  RunCodeCLI verify-rcs <file.rcs>：load_and_link_rcs -> verify_loaded_program。
  API：verify_loaded_program(LoadedProgram&, Diagnostics&)，错误码 E_D37_VERIFY。
  覆盖：全选模块/函数、TypeTable 布局、常量/global/init、完整 CFG/类型/栈
  dataflow、locals/globals/address、aggregate field/elem/stride、CALL/CALL_EXT/
  CALL_INDIRECT/LOAD_FUNC/function values、入口候选、flags/aux；不执行代码。
  已支持 M1D-B2a/B2b：NEW_OBJECT/DELETE（struct/class/对象）、NEW_ARRAY/ARRAY_LENGTH、
  隐藏成员函数调用与 class-id dispatch 产生的普通指令。
  仍拒绝：CALL_METHOD/CALL_VIRTUAL、struct/class 的 method/nested 类型项、
  D17 base_type_id 继承记录、virtual/override/vtable 类型标志、static、checked、
  未实现 opcode、非 M0 类型/常量；动态索引 bounds 仍由 VM/JIT 运行时检查。
```

```text
AOT stage 2C：
  RunCodeCompiler emit-aot-obj <src> <out.obj>：D17→汇编→系统 gcc -c 输出 COFF 对象。
  RunCodeCompiler emit-aot-asm <src> <out.s>：D17 RCIF1 -> Windows x64 汇编。
  RunCodeCompiler aot <src> <out.exe>：D17 -> 汇编 -> 系统 gcc 驱动组装/链接（便利路径）。
  RunCodeBuilder link <obj>... -o <exe> / build <src> -o <exe>：系统链接/端到端编排。
  自研 D17→x64 代码生成；生成 exe 无 JIT/VM/字节码；只依赖 libc
  printf/exit/write/calloc/free；C main 包装运行隐藏 init 后调用用户 main。
  支持 M0 正例全集：整数/布尔/float/double、struct/class/array、指针/引用/
  rvalue-ref、函数值/函数指针/LOAD_FUNC/CALL_INDIRECT、aggregate/float/ref 签名、
  locals/params/returns/globals、字段/元素布局、直接/间接 CALL/递归、host::print、
  EXIT、隐藏 init。
  函数值是 native code address；LOAD_FUNC 解析函数符号并 lea code label；
  CALL_INDIRECT 由函数值静态签名校验 argc/参数/返回，复用内部 ABI；运行时
  校验函数目标（null/数据/内部地址 trap）。
  AOT M0.1：ADDR_LOCAL/aggregate local 在调用入口 calloc 到进程保留的稳定堆块，
  逃逸指针/引用不会随帧弹出失效；这些堆块到进程退出才释放，内存随 activation
  次数增长（审计限制 F5，见 MVP §7）。runtime error 写 stderr 的
  `runtime error[CODE]: message` 并以 1 退出（DIV_ZERO/OVERFLOW/SHIFT/
  FLOAT_TO_INT/NULL/BOUNDS/NULL_FUNCTION/BAD_FUNCTION/NO_RETURN/BAD_DELETE/INTERNAL/OUT_OF_MEMORY）。
  固定数组越界按 M0 是 UB；AOT 只对静态数组类型做检查，raw T* 无 extent。
  已支持 M1D-B2a/B2b：class/struct 聚合与由 lowering 展平的继承布局、隐藏成员函数、
  class-id virtual dispatch、NEW_OBJECT/DELETE、NEW_ARRAY/ARRAY_LENGTH、fixed class arrays
  （live-heap registry + libc free）。
  仍拒绝：CALL_METHOD（D17 无 CALL_VIRTUAL）、Method 类型记录、D17 base_type_id
  继承记录、virtual/override/final/vtable 类型标志、CONSTRUCT/DESTRUCT、异常、
  static/TLS、checked、非 print imports 等；构造/析构由 lowering 的隐藏函数调用完成，
  不发射 CONSTRUCT/DESTRUCT opcode；
  按值/拷贝与用户态 RTTI（typeof/typecast/typeinfo 库/typeid） 仍由 checker 拒绝或为已记录限制；arrays of nominal arrays
  按多维数组拒绝。
```

```text
当前完整链路：format -> D17 lowerer -> D37 backend -> RCS1 emitter ->
RCS1 loader/linker stage 1 -> D37 verifier -> D37 VM stage 2 / D37 JIT stage 2C；
另有 D17 -> AOT stage 2C 原生 x64 exe。可产 .rci/.rcs、load/verify/run-rcs、
run-jit-rcs 执行完整 M0 正例集；AOT 也可原生执行 160/160 M0 run。上述执行链也
适用于 M1A-M1D-B2a 的 class/object 后端面以及 M1D-B2b 的非 class heap/new[]、class-object globals、fixed/heap class arrays、module teardown 与 local class copy init/assignment、class-typed fields、class-array fields、class-typed struct fields、class-array fields in structs、global class copy init、class-by-value params/returns、class move construction、class rvalue method calls、return-temporary global init、user copy/move assignment/=delete、M1D-B3 designated initializers、M1D-B4 operator overloading phase 1/phase 2a/phase 2b、M1D-B5 array decay、M1D-B6 pointer arithmetic、M1D-B2b full vtable/typeinfo、M1E string literals、M1F using/alias、M1G struct inheritance、M1H forward declarations、M1I out-of-line definitions、M1J countof/alignof（见 M1.md）；用户态 RTTI（typeof/typecast/typeinfo 库/typeid）仍拒绝或受限制。M0 默认
run 仍走 AST 解释器。
```
