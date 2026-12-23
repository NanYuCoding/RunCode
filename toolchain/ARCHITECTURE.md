# RunCode Toolchain Architecture

> 工具链版本：1。
> 遵守 `language/` 语言规范版本 1。

## 1. 工具链成员

| 成员 | 形态 | 职责 |
|---|---|---|
| `RunCodeCompiler` | 可执行程序 | 语言前端、IR、JIT 字节码、AOT 机器码 |
| `RunCodeRunner` | 库 | JIT 执行、模块链接、代码缓存、宿主 C ABI |
| `RunCodeBuilder` | 可执行程序 | 依赖、构建、系统链接、打包 |
| `RunCodeDebugger` | 库 | 加载 Runner，调试 RCS1 程序 |
| `RunCodeCLI` | 可执行程序 | 统一入口 |

```text
工具链包含：
  Compiler
  Runner
  Builder
  Debugger
  CLI

不是只有 Compiler
```

```text
工具链成员不重新定义语言
工具链成员不提供语言级内置能力
```

## 1a. 标准库

```text
标准库：
  API：stdlib/<name>.rc
  实现：stdlib/src/<name>.rc
```

```text
工具链：
  import <name> → 解析 stdlib/<name>.rc 公共 API
  选择 stdlib/src/<name>.rc 实现
  编译期编译并链接

工具链不：
  在运行期装载标准库
  把标准库做成预编译二进制
  定义标准库 API
  提供标准库语义的编译器内置实现
```

```text
编译器可提供：
  语言 intrinsic
  ABI 支持
  目标代码生成

标准库实现由：
  stdlib/src/<name>.rc 提供
```

```text
stdarg 例外：
  va_start/va_arg/va_end/va_copy 与 VaList 表示是 ABI intrinsic
  由编译器/ABI 提供降级
  API、调用形态与使用约束仍由 stdlib/stdarg 定义
  编译器不因此提供其他标准库语义
```

```text
普通项目：
  API 文件提供声明
  src 实现文件由 Builder 源清单给出
  Compiler 编译 API 导入与实现源码
  Linker 按声明/定义匹配
  import 不负责选择实现
```

## 2. 两条执行路线

```text
JIT 路线：
  源码 → 前端 → RCIF1 → RCS1 → Runner 链接 → JIT → Worker 执行

AOT 路线：
  源码 → 前端 → RCIF1 → 目标机器码 → 系统链接器 → PE/ELF
```

```text
两条路线语义必须相同
AOT 不使用 RCS1
JIT 不使用系统链接器
```

## 3. 模块与链接

```text
RCS1 是模块容器
Runner 按目标选择模块
模块独立编译
Runner 进行符号解析、重定位、链接
链接一次，JIT 一次
```

```text
不是：
  fat target
  overlay
  运行期链接
  机器码插入
```

```text
程序/库：
  每个 .rc 是模块/TU
  没有源码级 script/module 标记
  链接集合恰有一个 main → 程序
  没有 main → 库
  没有脚本产物；.rcs 始终是 RCS1 模块
  程序/库由构建与链接结果决定
```

```text
链接只发生在装载/预热阶段
链接结果只在内存
```

## 4. 执行器

```text
Runner：
  Supervisor 长期存活
  Worker 每次执行一个
```

```text
Supervisor：
  选模块
  链接
  JIT
  代码缓存
  调度 Worker

Worker：
  映射机器码
  执行
  退出
```

```text
Worker 退出由 OS 回收全部执行资源
Supervisor 保留代码缓存
```

```text
机器码不调用 Runner Runtime API
机器码只调用 RCS1 代码与系统原生库
```

## 5. 上下文

```text
一次顶层调用 = 一个执行上下文
```

```text
每个上下文独立：
  globals
  statics
  heap
  native 模块实例
  native static
  JIT 实例
```

```text
上下文结束：
  执行资源释放
  下一次调用使用新上下文
```

```text
只读程序数据可共享
可写状态不可跨上下文共享
```

```text
AOT：一个进程一个程序一个上下文
```

## 6. 目标平台

```text
Windows/Linux x86/x64
```

```text
目标差异：
  common 模块
  exact 目标模块
  TARGETS 描述
```

```text
不存在：
  运行期 target 分派
  跨 target 执行
  跨位数代理
```

## 7. 原生库

```text
原生库是普通平台原生库
调用经 C ABI
原生库内部资源归原生库所有
Runner 不扫描/释放原生库内部堆
```

```text
JIT 机器码调用原生库
不调用 Runner Runtime API
```

## 8. 代码缓存

```text
缓存最终机器码
不是 .rcs
不是字节码
不是真相
```

```text
键包含：
  模块图
  target
  ISA
  JIT
  ABI
  flags
  CPU 特性
  link plan
```

```text
命中：
  映射 + 重定位 + 上下文初始化

未命中：
  链接 + JIT + 写缓存
```

```text
缓存失败不阻断执行
```

## 9. 不变量

```text
1. 语言规范唯一
2. 产品为语言衍生
3. JIT/AOT 语义一致
4. 模块独立编译
5. 链接一次
6. 无 Runtime API 暴露给机器码
7. Worker 退出 OS 回收
8. 缓存派生、可重建
9. 版本锁 1
10. 设计未闭合前不实现
```
