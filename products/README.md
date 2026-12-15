# RunCode Products

> 产品族版本：1。
> 产品族是 `language/` 的衍生实现。
> 本目录不得重新定义语言语义。

## 产品族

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
标准库不是产品族五成员
标准库见 libraries/
```

```text
产品族不定义标准库 API
Runner/Context 不定义标准库内存
```

## 文档

| 文件 | 内容 |
|---|---|
| `ARCHITECTURE.md` | 产品边界、JIT/AOT、执行模型、模块化 |
| `FORMATS.md` | RCIF1、RCS1、RCL、AOT 产物、缓存 |
| `COMPILER.md` | 编译管线、前端、后端、AOT |
| `RUNNER.md` | Supervisor/Worker、链接、JIT、缓存 |
| `PENDING.md` | 产品族未定项 |

## 依赖

```text
products → language version 1
```

```text
产品可以新增：
  执行策略
  文件格式
  ABI
  工具链
  缓存
  平台支持
```

```text
产品不能新增：
  语言关键字/语法
  类型规则
  重载规则
  语言级语义
```

## 版本锁

```text
产品族版本 = 1
格式版本 = 1
ABI 主版本 = 1
魔数后缀 = 1
```

```text
未实现前不得升版
```
