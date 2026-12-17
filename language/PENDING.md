# RC Language Pending

> 语言版本：1。
> 只列语言原生规范未定项。
> 标准库不属于语言原生规范，见 `stdlib/PENDING.md`。

## 1. C++ 风格接口/实现分离

```text
已定：
  函数无实现体 = 声明
  方法/构造/析构/运算符无实现体 = 声明
  类外定义
  声明与实现定义合并
  模板/inline 定义在 API 中可见
  type/struct 声明即定义
  class 定义即定义；class C; 可作无基类前向声明
  class C : Base; / struct S : Base; 是空定义
  type T; / struct S; 不能作前向声明
```

```text
已定：
  class 数据成员 = 定义（布局）
  方法有实现体 = 定义
  方法无实现体 = 声明
```

```text
仍待定：
  实现源私有符号的语言规则
```

## 2. 语言语法/语义

```text
除第 1 节“仍待定”外：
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
  实现源私有符号规则
```

```text
标准库待定项不属于语言原生规范
实现限制待定项不属于语言语义
```
