# D14 独立编译与 AOT 后端（目标设计）

> **状态**：目标设计 v1.6（2026-12-10）——Q1–Q10 已定；**未实现**
> **命名说明**：`.rci` = 单文件 IR；`.rcl` = 源码包（D21），不是 IR；AOT 产物为 `.exe/.dll/.so/ELF`。
> **性质**：目标架构，不是施工依据；实现前需用户确认整体目标设计。
> **范围**：独立编译、AOT 后端、Compiler/Builder 与第三方编译器的统一接口。
> **不做**：现阶段不开始实现；本文不改变 L0 语言语义。

## 0. 已定决策

| # | 决策 |
|---|---|
| D14-D1 | 独立编译/AOT 纳入目标，不再作为“预期/可选项” |
| D14-D2 | **Runner = JIT 路线**：`.rcs` 可移植字节码 → 本机 JIT |
| D14-D3 | **Compiler = AOT 代码生成**；Builder 负责构建编排与系统链接 |
| D14-D4 | 平台：**Windows / Linux，x86 / x64** 四目标 |
| D14-D5 | 两条路线共用同一前端与语义；禁止 JIT/AOT 语义分叉 |
| D14-D6 | 两条路线必须通过同一 corpus 的 JIT↔AOT 差分 |
| D14-D7 | 指针宽度：`.rcs` 8B；AOT x86 4B/x64 8B；native C 宽度；AOT 与 `.rcs` 不混合 |
| D14-D8 | TypeId 不含指针宽度；布局按模式计算 |

---

## 1. 目标

```text
1. 允许按编译单元独立编译，再链接
2. Runner 走 JIT，Compiler 走 AOT
3. Builder 通过配置编排后端
4. 第三方可实现后端，但必须遵守统一 ABI
5. 保持 RC 语义由唯一前端定义
```

## 2. 非目标

```text
不引入 C++ ODR/多重定义语义
不允许第三方各自定义 RC 源码方言
不要求第一版就支持跨编译器二进制兼容
不要求第一版就支持模板跨 TU 全功能
```

---

## 3. 候选架构

```text
.rc 源文件
  → Compiler（唯一语义实现）
  → RC IR（.rci）
  → 后端 Provider
      ├─ JIT Provider → .rcs
      └─ AOT Provider → .rci / .o / .obj
  → Builder 调系统链接器
  → .rcl（源码包）/ .rcs（JIT）/ .exe / .dll / .so / ELF
```

原则：

```text
语义只在前端实现一次
后端只负责 IR/目标代码
Compiler 负责编译；Builder 负责依赖、缓存、调度、链接、诊断
```

---

## 4. 独立编译候选模型

### 4.1 编译单元

```text
一个 .rc 源文件 = 一个编译单元
输出一个 .rci（单文件 IR）
```

### 4.2 接口

```text
接口在 .rcl 的 EXPORTS
不再有独立 .rci 接口文件
```

### 4.2a 模板导出边界

```text
.rcl      可导出模板定义
AOT       exe/dll/so 不可导出模板
```

AOT 产物导出面只能包含：

```text
具体函数
具体类型
具体数据
```

模板只能：

```text
留在 .rcl 源码包
或在 AOT 内部实例化
```

AOT 实例不导出。

### 4.2b IR 编码

```text
.rci 的 IR 为二进制格式
.rcl 是源码包
不是文本 IR
版本化编码
不是内存布局直接转储
```

调试器/工具可转储可读 IR，但该转储不是分发格式。

### 4.3 IR 目标

`.rci` 内容：

```text
IR
符号表
类型元数据
依赖
模板 IR
调试信息
```

### 4.4 合并与 AOT 链接

```text
.rci + .rcl → 合并进 Program
  ↓
IR 降为 AOT 机器码/目标文件
  ↓
系统链接器链接系统库/目标文件
  ↓
.exe / .dll / .so
```

```text
AOT 一律使用系统链接器
link.exe / ld / lld
Builder 不内置 PE/ELF 链接器
```

`.rcl` 不进入原生链接器；它先在 IR 层合并。

---

## 5. Builder Backend ABI（候选）

版本化 C ABI，名字与字段均未定：

```c
RCBackendV1 {
    abi_version;
    struct_size;
    id;
    capabilities;      /* jit / aot / targets / object formats */
    compile(request, result);
    link(request, result);   /* 可选 */
    destroy();
}
```

请求候选字段：

```text
输入：源文件或 .rci
目标：arch / os / abi
模式：jit / aot
优化级别
输出种类
依赖 .rci
诊断回调
```

约束：

```text
后端不拥有语言语义
后端不得改变布局/重载/异常规则
后端失败返回稳定错误码
后端不跨 C ABI 抛异常
```

---

## 6. AOT 配置候选

```toml
[builder]
mode = "aot"
backend = "vendor-llvm"
target = "x86_64-windows-msvc"
```

```toml
[builder]
mode = "jit"
backend = "builtin-jit"
```

Builder 行为：

```text
读取配置
选择 Provider
转发编译请求
收集诊断/产物
链接
```

---

## 7. 第三方编译器规则（候选）

```text
必须实现 RCBackendV1
必须通过语义一致性测试
必须输出规范 `.rci`/`.rcl`
必须遵守 RC ABI/布局/类型身份
不得引入私有源码方言
不得要求 Builder 依赖其私有运行时
```

允许两种形态：

```text
A. 后端：消费 RC IR/.rci，输出目标代码
B. 全编译器：自己解析 .rc，但必须通过同一套一致性测试
```

优先 A；B 只作为兼容形态。

---

## 8. 关键难点

| # | 问题 | 裁决/候选 | 状态 |
|---|---|---|---|
| Q1 | 独立编译在哪一层 | `.rci` IR 层，不在源码语义层 | **已定** |
| Q2 | 类型身份跨 TU | TypeId canonical bytes | **已定** |
| Q3 | 模板实例跨 TU | COMDAT/弱符号去重；目标必须支持 | **已定** |
| Q4 | inline 函数 | 每 TU 发射 + 链接去重 | **已定** |
| Q5 | typeid/vtable | 规范 TypeId + 每类型唯一 vtable | **已定** |
| Q6 | 全局初始化顺序 | 链接顺序 + init 段，确定性顺序 | **已定** |
| Q7 | 异常/展开 | 每对象 unwind 表，遵循目标 ABI | **已定** |
| Q8 | 调试信息 | 统一映射到 DWARF/CodeView | **已定** |
| Q9 | ABI 兼容 | 同编译器/同版本；跨版本不保证 | **已定** |
| Q10 | 标准库 | STL 源码随 AOT 构建；生态库 `.rcl` | **已定** |

---

## 9. 影响文档

```text
D02 类型系统：类型身份/布局
D05 编译器管线：IR/目标文件/链接
D06 模块与装载：无 TU 结论需重开
D07 库ABI：原生库/对象 ABI
D13 模板裁决：跨 TU 实例化
L0：独立编译不改变语言语义
```

---

## 10. 实现分期（内部阶段，外部零偏离）

```text
阶段 1：AOT Provider，整程序编译（内部）
阶段 2：.rci/.rci + 链接器，IR 级独立编译
阶段 3：开放第三方 Backend
```

以上只是实现顺序，不是最终能力裁剪；最终目标包含独立编译。

首版不要做：

```text
跨编译器二进制兼容
模板跨 TU 全功能
源码级多前端
```

---

## 11. 结论

```text
独立编译/AOT 已纳入目标
Runner = JIT
Builder = AOT
Windows/Linux x86/x64
两条路线共用前端与语义
第三方只实现 Backend ABI
接口放 IR/对象层
```

Q1–Q10 已闭合；未实现。
