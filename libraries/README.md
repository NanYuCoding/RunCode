# RunCode Libraries

> 标准库/库层。
> 本目录不是语言原生规范。
> 本目录不是 Runner/Context。
> 标准库实现只依赖语言原生能力与系统原生库。

## 1. 层次

```text
language/    语言语法/语义（原生规范）
products/    Compiler/Runner/Builder/Debugger/CLI
libraries/   标准库与外部库
```

```text
标准库不属于 language/SPEC.md
标准库不能改变语言语义
标准库不能依赖 Runner/Context/缓存
```

## 2. 依赖

```text
标准库可以使用：
  语言原生能力
  系统原生库

标准库不得依赖：
  Runner 内部 API
  Context 对象
  代码缓存
  JIT/Worker 内部结构
```

```text
标准库可以有自己的全局状态
该状态属于标准库
不属于语言、Runner 或 Context
```

## 3. 内容

```text
标准库：
  内存
  文本
  数学
  数组/容器
  时间
  I/O
  线程/并发
  系统接口
```

```text
核心语言不内置：
  print
  文件 I/O
  线程
  网络
```

```text
这些能力由库提供
```

## 4. 待定

```text
见 libraries/PENDING.md
```

## 5. 版本

```text
库版本与语言版本分离
未实现前版本锁 1
```

```text
标准库可以随产品发布
但不是产品族五成员之一
```
