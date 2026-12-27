# RC Language Specification

> 版本：1
> 状态：规范性设计文档；M0 子集已实现，完整核心尚未实现。
> 本文件是语言规范的**入口与总览**；规范正文按章放在 `spec/`。
> `language/` 是语言层唯一规范源。

## 如何阅读本规范

本规范参考 [C++ Core Guidelines](https://github.com/isocpp/CppCoreGuidelines) 的表达方式：每个主题先说明**为什么这样设计**，再给出**语法、语义、用法、反例和检查方式**。C++ Core Guidelines 只是表达方式的参考；RC 的合法性始终以 RC 语言规范为准，不把 C++ 标准当作 RC 的语义来源。

每个主题使用以下结构：

```text
设计意图  Why：这个语法解决什么问题，为什么不是另一种形式
规则      What：必须/不得/应当/可以；具体语义
用法      How：可运行或可类型检查的示例
反例      Don't：常见错误或禁止的写法
检查      Check：编译器必须拒绝什么，或一致性测试应覆盖什么
```

规则编号形如 `RC-LEX-01`。规则编号用于引用和测试定位，不是错误码；错误分类见 [程序、诊断与版本](spec/08-program.md)。

## 规范组成

```text
SPEC.md              入口、阅读方式、规则卡格式、总览
spec/00-overview.md  设计目标、语言取舍、与 C++ 的关系
spec/01-lexical.md   源码、词法、结构化注释、字面量、预处理、#cmd、embed
spec/02-types.md     标量、数组、指针/引用、枚举、type、const、转换、查询
spec/03-declarations.md  声明、函数、默认参数、命名空间、别名、模板、转发、导入
spec/04-expressions.md   表达式模型、调用、转换、运算符、lambda、包、求值顺序
spec/05-statements.md    条件、循环、switch、return、exit、异常
spec/06-classes.md    struct、class、构造/析构、继承、virtual、对象布局
spec/07-memory.md     值语义、拷贝/移动、new/delete、析构、未定义行为
spec/08-program.md    入口、诊断、实现定义、版本与扩展
spec/09-cpp.md        与 C++ 的差异与兼容性
spec/10-appendices.md 关键字、预处理、优先级、语法速查
```

```text
本文件与 spec/ 全部文件共同构成语言规范
规范正文以各章规则卡为准
索引和阅读说明不替代正文
```

```text
MVP 实现使用的子集文法：
  grammar/m0.ebnf
它不是完整核心文法；完整核心 EBNF 见 grammar/core.ebnf。
```

## 目录

| 章节 | 文件 |
|---|---|
| 0. 总则 | [00-overview.md](spec/00-overview.md) |
| 1. 源码与词法 | [01-lexical.md](spec/01-lexical.md) |
| 2. 类型系统 | [02-types.md](spec/02-types.md) |
| 3. 声明、函数与模板 | [03-declarations.md](spec/03-declarations.md) |
| 4. 表达式 | [04-expressions.md](spec/04-expressions.md) |
| 5. 语句 | [05-statements.md](spec/05-statements.md) |
| 6. 类与对象模型 | [06-classes.md](spec/06-classes.md) |
| 7. 值、内存与生命周期 | [07-memory.md](spec/07-memory.md) |
| 8. 程序、诊断与版本 | [08-program.md](spec/08-program.md) |
| 9. 与 C++ 的关系 | [09-cpp.md](spec/09-cpp.md) |
| 附录 A–D | [10-appendices.md](spec/10-appendices.md) |

## 规范用词

```text
必须 / 必须不：违反即不是合法 RC 程序或不是合法实现
应当：规范期望；实现若偏离必须在实现文档中说明
可以：实现可选择
未指定：规范不规定；实现可以自选，但不得改变语言可观察结果
```

## 本规范不定义

```text
执行方式（字节码、JIT、AOT、解释器）
文件格式与魔数
二进制 ABI
工具链命令与构建配置
上下文、线程、进程模型
标准库 API 与实现
```

这些内容由 `toolchain/` 和 `stdlib/` 分别定义。标准库不是语言原生规范的一部分。

## 阅读顺序

```text
初读：
  00-overview
  01-lexical
  02-types
  03-declarations

实现时：
  04-expressions
  05-statements
  06-classes
  07-memory
  08-program

查语法：
  10-appendices
```

## 参考

- [C++ Core Guidelines](https://github.com/isocpp/CppCoreGuidelines)
- [C++ Core Guidelines — rendered](https://isocpp.github.io/CppCoreGuidelines/)
- [isocpp.org](https://isocpp.org/)

> RC 语言规范版本 1。未实现。语言规范不定义执行器、文件格式、ABI、标准库 API 或工具链命令。
