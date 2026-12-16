# RC Language Pending

> 语言版本：1。
> 只列语言原生规范未定项。
> 标准库不属于语言原生规范，见 `stdlib/PENDING.md`。

## 1. C++ 风格接口/实现分离

```text
待定：
  声明-only 函数
  声明-only 方法/构造/析构/运算符
  类外定义
  声明与实现定义的合并
  模板/inline 定义在 API 中可见
  实现源私有符号
```

```text
约束：
  API 文件不 import 普通实现
  实现文件单向 import API
  不引入新的 import 环
```

```text
这些是标准库 API/实现分离所需的语言支持
不属于标准库 API 定义
```

## 2. 语言语法/语义

```text
除第 1 节所列项外：
  当前无未决的语言语法/语义项
```

```text
语法、关键字、类型、对象模型、值语义、诊断类别
已按 language/SPEC.md 固定
```

## 3. 不在语言规范内的项

```text
标准库/内存库        → stdlib/
执行器/JIT/AOT       → toolchain/
文件格式/ABI         → toolchain/
实现限制             → toolchain/
缓存                 → toolchain/
命令行/构建工具      → toolchain/
```

```text
语言规范不定义：
  标准库 API
  分配器
  标准库全局状态
  Runner/Context
```

## 4. 待定结论

```text
语言层待定：
  C++ 风格接口/实现分离所需的声明/定义语义
```

```text
标准库待定项不属于语言原生规范
实现限制待定项不属于语言语义
```
