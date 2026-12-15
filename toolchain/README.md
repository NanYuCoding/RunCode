# RunCode Compiler Toolchain

> 工具链线版本：1。
> 编译器工具链包含 Compiler / Runner / Builder / Debugger / CLI，不是只有 Compiler。
> 工具链是 `language/` 与 `stdlib/` 的衍生实现。
> 本目录不得重新定义语言语义或标准库 API。

## 三条线

```text
language/   语言原生规范
stdlib/     标准库设计及实现
toolchain/  编译器工具链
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
没有公共 .lib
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

## 文档

| 文件 | 内容 |
|---|---|
| `ARCHITECTURE.md` | 工具链、JIT/AOT、执行模型、模块化 |
| `FORMATS.md` | RCIF1、RCS1、RCL、AOT 产物、缓存 |
| `COMPILER.md` | 编译管线、前端、后端、AOT |
| `RUNNER.md` | Supervisor/Worker、链接、JIT、缓存 |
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
