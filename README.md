# RunCode

> 状态：语言规范设计已冻结；工具链 M0 全链路已实现，M1A/M1C 前端+解释器、M1B class 后端 parity、M1D-A 非虚继承后端、M1D-B1 virtual dispatch 后端、M1D-B2a heap 类对象 new/delete 已实现。
> 三条线：语言原生规范 / 标准库设计及实现 / 工具链。
> 版本均为 1。历史设计已归档到 `archive/`，不具规范效力。

## 三条线

```text
language/    RC 语言原生
             完整语言规范（多文件规则卡：设计意图/规则/用法/反例/检查）+ 一致性

stdlib/      标准库设计及实现
             公共 API + src 实现；标准整型、标准浮点、标准字符、标准指针、类型信息、网络、内存、平台层

toolchain/   工具链
             Compiler / Runner / Builder / Debugger / CLI 等
             格式、执行模型、链接、缓存
```

```text
language/  不依赖 stdlib/、toolchain/
stdlib/    只依赖 language/ 与系统原生库
toolchain/ 依赖 language/ 与 stdlib/ 作为库
toolchain/ 不定义语言语义，不定义标准库 API
```

## 目录

| 目录 | 职责 |
|---|---|
| `language/` | 原生语言规范（语法/类型/语义/一致性） |
| `stdlib/` | 标准库设计及实现（内存/文本/数学/容器/IO/线程等） |
| `toolchain/` | 编译器、执行器、构建器、调试器、CLI、格式、缓存 |
| `archive/` | 2026-12-16 以前全部旧文档；只读 |

## 三线边界

```text
语言原生：
  关键字、语法、类型系统、对象模型、值语义、诊断

标准库：
  使用语言原生能力
  使用系统原生库
  不依赖 Runner/Context/缓存/JIT

工具链：
  实现语言
  提供执行/构建/调试/CLI
  使用标准库作为库
```

```text
标准库不是语言原生规范
标准库不是工具链内部实现
标准库有自己的设计及实现线
```

## 版本锁定

```text
.rcs        RCS1
module      RCSM1
.rci        RCIF1
code cache  RCC1
```

```text
不存在 RCS2
不存在 v2 产物
未实现前不得升版本
```

## 权威顺序

```text
1. language/ 语言规范
2. stdlib/ 标准库规范
3. toolchain/ 工具链规范
4. archive/ 历史参考
```

```text
工具链实现与语言规范冲突：以 language/ 为准
标准库 API 与语言规范冲突：以 language/ 为准
工具链不得重新定义标准库 API
```

## 当前状态

```text
语言规范：
  核心规范已冻结
  M0 子集 EBNF、M1A/M1C class 子集 EBNF 与完整核心 EBNF 已落地；编译器 M0 全链路 + M1A/M1B class 全链路 + M1C 继承/virtual 前端/解释器

工具链：
  M0 前端/类型检查/AST 解释器已实现并冻结；M1A class/object 前端 + 解释器已实现；M1B class 后端 parity 已实现（D17/D37/RCS1/VM/JIT/AOT）；M1C 继承/virtual 前端 + AST 解释器已实现
  RCIF1 / RCS1 后端格式库已实现（toolchain/format）
  编译器可把 M0 正例全集（161/161）降为 RCIF1 并产出 .rci；D37 后端 stage 1、RCS1 容器 stage 1、RCS1 loader/linker stage 1、完整 D37 预执行 verifier 与 D37 VM stage 2 已实现，D37 JIT stage 2C（函数值/间接调用）已完成 M0 正例全集；AOT stage 2C（D17→Windows x64，函数值/间接调用）也已完成 M0 正例全集
  RCS1 stage 1、loader/linker、D37 verifier、D37 VM stage 2 与 D37 JIT stage 2C（M0 正例 160 run + 1 check）已实现；AOT stage 2C（160/160 M0 run，函数值/间接调用）已实现
  M0.1 语义收尾：named pointee const、struct/nominal-array T&&、nominal-array 值 ABI、host print 函数值、AOT 地址可逃逸 local 生命周期与结构化 runtime error 已落地；固定数组越界按 M0 规范属 UB，仅提供部分诊断
  M0 F1：非 void 函数的可达末尾（含引用返回）编译为运行时 E_RUNTIME_NO_RETURN，仅在执行到达隐式末尾时触发；main 隐式 0 与 void 函数不变
  M1A/M1B：class 字段/访问块/方法/this/构造析构/const 方法已实现，并已通过 D17→D37→RCS1→verifier→VM/JIT/AOT 全链路
  M1C：单继承、基类布局/构造析构链、类指针/引用、访问控制的基类转换、virtual/override/final/纯虚/抽象类、动态派发已在前端+解释器实现；M1D-A 非虚继承后端、M1D-B1 virtual dispatch 后端、M1D-B2a heap class new/delete 已实现；M1D-B2b 的非 class new/new T[n]/统一 delete、class-object globals by value、fixed/heap class arrays、module teardown 与 local class copy init/assignment、class-typed fields、class-array fields、class-typed struct fields、class-array fields in structs、global class copy init、class-by-value params/returns、class move construction、class rvalue method calls、return-temporary global init、user copy/move assignment/=delete、M1D-B3 designated initializers、M1D-B4 operator overloading phase 1/phase 2a/phase 2b、M1D-B5 array decay、M1D-B6 pointer arithmetic、M1D-B2b full vtable/typeinfo、M1E string literals、M1F using/alias、M1G struct inheritance、M1H forward declarations、M1I out-of-line definitions、M1J countof/alignof 已实现；用户态 RTTI（typeof/typecast/typeinfo 库/typeid）尚未实现
  D37 JIT 已支持 loader-resolved 跨模块 Func import（CALL_EXT）；完整 RCS1 RELOCS/Program 与 M1 模块系统一起做
  Builder 已实现 AOT object 生成编排/系统链接；Debugger 仍为占位
  ctest 76/76；M0 456 回归 / 317 conformance；M1A 86 回归 / 50 conformance；M1B 656 checks；M1C 70 回归 / 54 conformance；M1D-A 492 checks；M1D-B1 901 checks；M1D-B2a 571 checks；M1D-B2b heap 589 checks；M1D-B2b globals 281 checks；M1D-B2b arrays 358 checks；M1D-B2b teardown 465 checks；M1D-B2b newclassarr 417 checks；M1D-B2b copy 276 checks；M1D-B2b classfield 251 checks；M1D-B2b classfieldarray 297 checks；M1D-B2b globalcopy 443 checks；M1D-B2b classparam 700 checks；M1D-B2b move 420 checks；M1D-B2b rvalue 466 checks；M1D-B2b assign 297 checks；M1D-B2b structclass 527 checks；M1D-B2b structarray 503 checks；M1D-B2b vtable 744 checks；M1D-B3 designated 552 checks；M1D-B4 operator phase1 684 checks；M1D-B4 operator phase2a 694 checks；M1D-B4 operator phase2b 1701 checks；M1D-B5 array decay 556 checks；M1D-B6 pointer arithmetic 505 checks；M1E string literals 624 checks；M1F using/alias 684 checks；M1G struct inheritance 422 checks；M1H forward declarations 693 checks；M1I out-of-line definitions 404 checks；M1J countof/alignof 381 checks

标准库：
  ctype / stdarg 设计已定
  其余 API 与全部实现未开始
```

```text
M0 构建与范围见 toolchain/MVP.md
```

```text
待定项：
  language/PENDING.md
  stdlib/PENDING.md
  toolchain/PENDING.md
```

## 历史

```text
原 design/、audit/phase0、reference/ 已归档到 archive/
原 README 归档到 archive/README-2026-12-15.md
```
