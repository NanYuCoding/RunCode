# RunCode Standard Library Scope

> 标准库版本：1。
> 初版范围，不是最终封闭清单；后续可添加其他模块/类型/API。
> 本文件定义范围，不定义具体 API。
> 标准库不是语言原生规范，不是工具链内部实现。

## 1. 三条线

```text
language/    语言原生规范
stdlib/      标准库设计及实现
toolchain/   工具链
```

```text
标准库只依赖：
  language 原生能力
  系统原生库

例外：
  stdarg 的 VaList/va_* 使用编译器 ABI intrinsic
```

```text
标准库不依赖：
  Runner
  Context
  代码缓存
  JIT/Worker
  工具链内部结构
```

## 2. 初版模块

```text
56 个模块
86 个类型
```

| 模块 | 类型 | 初版内容 |
|---|---|---|
| `stdint` | 标准整型 | `I8` `I16` `I32` `I64` `U8` `U16` `U32` `U64` |
| `stdfloat` | 标准浮点 | `F32` `F64` |
| `stdchar` | 标准字符 | `C8` `C16` `C32` `C64` |
| `stdptr` | 标准指针 | `P32` `P64` `TP32` `TP64` |
| `ctype` | C ABI 标量 | `CChar` `CSChar` `CUChar` `CShort` `CUShort` `CInt` `CUInt` `CLong` `CULong` `CLongLong` `CULongLong` `CBool` `CFloat` `CDouble` |
| `stdarg` | 无类型变参 | `VaList` |
| `option` | 可选 | `Option` |
| `result` | 结果 | `Result` |
| `error` | 错误 | `Error` |
| `span` | 视图 | `Span` |
| `range` | 范围 | `Range` |
| `iterator` | 迭代器 | `Iterator` |
| `algorithm` | 算法 | 排序/查找/变换/比较 |
| `numeric` | 数值算法 | 数值算法 |
| `bit` | 位操作 | 位操作 |
| `random` | 随机 | `Random` |
| `path` | 路径 | `Path` |
| `sync` | 同步 | `Mutex` `RwLock` `Condition` `Semaphore` `Channel` |
| `os` | 系统接口 | `Env` `Process` `Platform` |
| `math` | 数学计算 | 数学计算标准库 |
| `bigint` | 大整数 | `BigInt` |
| `decimal` | 十进制小数 | `Decimal` |
| `crypto` | 密码学 | HMAC/KDF/AEAD/安全随机 |
| `unicode` | Unicode | Unicode 规范化/字素/大小写 |
| `url` | URL | `URL` |
| `logging` | 日志 | `Logger` |
| `hash` | 哈希 | MD5/SHA1/SHA256/SHA512/CRC32 |
| `encoding` | 文本编码 | Base64/Hex/UTF-8/UTF-16/UTF-32 转换 |
| `string` | 文本 | `String` + 文本处理 |
| `format` | 格式化 | 格式化文本 |
| `tuple` | 容器 | `Tuple` |
| `any` | 类型擦除 | `Any` |
| `functional` | 函数工具 | 函数对象/组合/适配器 |
| `pair` | 容器 | `Pair` |
| `vector` | 容器 | `Vector` |
| `list` | 容器 | `List` |
| `forward_list` | 容器 | `ForwardList` |
| `deque` | 容器 | `Deque` |
| `queue` | 容器 | `Queue` |
| `priority_queue` | 容器 | `PriorityQueue` |
| `set` | 容器 | `Set` `Multiset` |
| `unordered_set` | 容器 | `UnorderedSet` |
| `map` | 容器 | `Map` `Multimap` |
| `unordered_map` | 容器 | `UnorderedMap` |
| `stack` | 容器 | `Stack` |
| `bitset` | 容器 | `Bitset` |
| `typeinfo` | 类型信息 | `TypeInfo` |
| `stdio` | I/O | `In` `Out` |
| `memory` | 内存 | `Byte` `Memory` |
| `allocator` | 分配器 | `Allocator` |
| `thread` | 线程/并发 | `Thread` |
| `atomic` | 线程/并发 | `Atomic` |
| `threadpool` | 线程/并发 | `ThreadPool` |
| `network` | 网络 | `TCP` `UDP` |
| `file` | I/O | `File` |
| `time` | 时间 | `Date` `Time` `DateTime` |

```text
...
后续新增模块/类型/API 不改变本条线的边界
```

```text
模块名/类型名是初版固定名
具体 API/成员签名尚未定
```

```text
公共 API 位于：
  stdlib/<module>.rc

实现位于：
  stdlib/src/<module>.rc

每个标准库 = API 文件 + 可选实现文件
不是目录形式的库
不是二进制库
不是预编译库

不建立：
  stdlib/core/
  stdlib/ext/
  stdlib/platform/

src/ 是实现目录，不是独立库

分层只是逻辑标签
```

```text
拆分独立标准库的评估：
  见 stdlib/PARTITION.md

功能分层：
  见 stdlib/LAYERS.md
```

## 3. 范围内分类

| 范围 | 内容 |
|---|---|
| 标准整型 | `stdint` |
| 标准浮点 | `stdfloat` |
| 标准字符 | `stdchar` |
| 标准指针 | `stdptr` |
| 可选/结果/错误 | `option` `result` `error` |
| 视图 | `span` |
| 迭代 | `range` `iterator` |
| 算法 | `algorithm` `numeric` `bit` |
| 随机 | `random` |
| 路径 | `path` |
| 数学 | `math` `bigint` `decimal` |
| 哈希 | `hash` |
| 密码学 | `crypto` |
| 文本编码 | `encoding` |
| 文本 | `string` `unicode` |
| 格式化 | `format` |
| 容器 | `pair` `tuple` `vector` `list` `forward_list` `deque` `queue` `priority_queue` `set` `unordered_set` `map` `unordered_map` `stack` `bitset` |
| 类型擦除 | `any` |
| 函数工具 | `functional` |
| 类型信息 | `typeinfo` |
| I/O | `stdio` `file` |
| 网络 | `network` `url` |
| 日志 | `logging` |
| 内存 | `memory` `allocator` |
| 线程/并发 | `thread` `atomic` `threadpool` `sync` |
| 时间 | `time` |
| 系统接口 | `os` |
| 平台层 | 标准库内部按目标拆分的实现层 |

```text
标准库 API 以各库规范为准
上表是初版范围，不是最终 API 清单
```

## 4. 范围外

```text
语言语法/类型/语义/关键字/诊断
Compiler/Runner/Builder/Debugger/CLI
RCS1/RCIF1/RCC1 等格式
JIT/AOT/Context/Worker
宿主 C ABI/工具链内部 API
第三方生态库
完整 GUI/Desktop 应用框架
Window/键盘/鼠标输入（外部库）
高层网络协议/应用协议
数据库
序列化格式
领域框架
```

```text
这些属于：
  language/
  toolchain/
  外部库
```

## 5. 与语言的关系

```text
标准库可以使用语言原生的：
  类型
  函数
  对象
  数组
  new/delete
  异常
```

```text
标准库可以有自己的：
  全局状态
  模块
  平台层
```

```text
标准库不能：
  改变语言语义
  增加语言关键字
  依赖工具链内部状态
```

```text
语言原生标量/裸指针仍是：
  char short int long float double
  bool
  T*
  T&
  void*
```

```text
标准整型/标准浮点/标准指针是库层类型
不是语言原生类型
```

## 6. 与工具链的关系

```text
工具链可以：
  编译标准库
  装载标准库
  运行标准库测试
```

```text
工具链不能：
  定义标准库 API
  把 Runner/Context 注入标准库
  把标准库内存设计变成语言规则
```

## 7. 状态

```text
范围：初版，未封闭
模块/类型名：初版固定
API：未定
内存设计：后置
实现：未开始
```

```text
后续添加其他标准库内容
不改变语言/标准库/工具链三线边界
```

```text
是否拆分为独立库：
  见 stdlib/PARTITION.md
```

```text
见 stdlib/PENDING.md
```
