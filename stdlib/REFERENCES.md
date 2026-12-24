# RunCode Standard Library References

> 调研文档，不是规范。
> 当前 RC 标准库：55 个模块、86 个类型。
> 目的：调研其他语言标准库的范围、功能、调用形态、模块拆分；为 RC 分层提供参考。

## 1. 调研口径

```text
比较维度：
  范围：标准库提供哪些能力
  功能：按领域如何划分
  调用形态：自由函数/方法/接口/泛型/错误模式
  模块拆分：头文件/模块/包/仓库/分层
```

```text
注意：
  比较的是“语言标准库”与“运行时标准库”的边界
  Node.js、浏览器 API、操作系统 API 不等于 ECMAScript 标准库
```

## 2. C

```text
范围：
  基础类型与限制、字符串/内存、stdio、stdlib、数学、时间、信号、
  本地化、线程（C11）、原子（C11）、复数、宽字符
```

```text
提供：
  stdint / limits / float
  string / stdlib / stdio
  math / time / signal / locale
  stdatomic / threads / stdalign / stdarg
```

```text
不提供：
  网络
  文件系统层级
  GUI / 窗口 / 键鼠
  哈希/加密
  JSON / 正则 / 压缩
  容器库（只有数组和基础内存）
```

```text
调用形态：
  自由函数为主
  str* / mem* / printf* 前缀
  返回码 + errno
  malloc/free 手动内存
  无泛型（宏/_Generic）
```

```text
模块拆分：
  一个头文件一个设施
  扁平头文件
  无包目录
```

## 3. C++

```text
范围：
  语言支持、诊断、通用工具、动态内存、容器、迭代器/范围、
  算法、数值、字符串、本地化、文件系统、I/O、正则、随机、时间、并发
```

```text
提供：
  optional / variant / any / tuple / expected
  unique_ptr / shared_ptr / allocator
  vector/list/deque/set/map/unordered_* / stack / bitset
  algorithm / numeric / ranges / iterator
  string / string_view / format / charconv
  filesystem / fstream / iostream
  chrono / random / regex
  thread / atomic / mutex / condition_variable / future
  semaphore / latch / barrier / stop_token
```

```text
不提供（标准库核心）：
  网络（C++20/23 标准核心无网络库）
  GUI / 窗口 / 键鼠
  MD5/SHA 等密码学哈希
  JSON / XML / 压缩
  数据库
```

```text
调用形态：
  std:: 命名空间
  自由函数模板（sort/find/transform）
  容器方法
  运算符重载
  RAII
  异常
  allocator/模板/迭代器/范围
```

```text
时间/延时：
  chrono 提供 duration/clock/time_point
  sleep_for/sleep_until 提供在 <thread> 的 std::this_thread
  chrono 本身不提供睡眠
```

```text
模块拆分：
  头文件按设施拆分
  声明和实现分离
  std:: 下逻辑扁平
  容器与算法分离
  chrono 与 thread 分离
```

## 4. Rust

```text
范围：
  core + alloc + std 三层
```

```text
core：
  Option / Result / Iterator / slice / str / mem / ptr
  cell / sync / atomic / fmt / any / num

alloc：
  Box / Vec / String / Rc / Arc / collections

std：
  env / process / fs / io / net / thread / sync / time / path
  collections / ffi / os / panic / error
```

```text
不提供：
  GUI / 窗口 / 键鼠
  MD5/SHA 等密码学哈希
  正则 / JSON / 压缩
  TLS
```

```text
调用形态：
  方法为主（Vec::push、Iterator 组合）
  trait 抽象（Read/Write/Iterator）
  Option/Result
  所有权/借用
  panic 不是异常
```

```text
模块拆分：
  core / alloc / std 是真正的 crate 分层
  模块树嵌套
  no_std
  feature gate
```

## 5. Zig

```text
范围：
  单一 std 包；显式 allocator
```

```text
提供：
  std.mem / std.heap
  ArrayList / HashMap
  fs / net / Thread / atomic
  time / fmt / math / random
  base64 / hex / hash / crypto
  json / compress
  os / process / testing
```

```text
不提供：
  GUI / 窗口 / 键鼠
  正则
```

```text
调用形态：
  std.* 模块
  结构体方法和自由函数
  显式 allocator 参数
  error union + try
  comptime 泛型
```

```text
模块拆分：
  一个 std 包
  文件/模块按主题拆分
  不隐藏内存分配
  无独立运行时
```

## 6. Go

```text
范围：
  广泛；包按主题拆分
```

```text
提供：
  fmt / log / errors / sort / slices / maps / math / time
  sync / context
  os / io / bufio / bytes / strings / strconv
  path / path/filepath
  net / net/http / net/url
  encoding（json/xml/binary/base64/hex/csv/gob）
  crypto（sha256/hmac/tls/x509/cipher）
  compress（gzip/zlib/flate/bzip2/lzw）
  regexp / text/template / html/template
  image / database/sql / testing / reflect / runtime / flag
```

```text
不提供：
  GUI / 窗口 / 键鼠
  泛型容器库（主要用 slice/map）
```

```text
调用形态：
  package 自由函数
  方法/接口
  error 返回值（不是异常）
  goroutine/channel
  GC
  context
```

```text
模块拆分：
  一个主题一个 package
  目录 = package
  internal 包
  net/http 下再分包
  标准库范围广
```

## 7. Java

```text
范围：
  JDK 模块 + 包；范围广
```

```text
java.base：
  lang / util / collections
  io / nio / net
  time / concurrency
  charset / regex / zip / logging
  security / crypto
  math / text

java.desktop：
  AWT / Swing / Java2D / 打印 / 声音
  java.awt.Robot（输入模拟）

其他：
  java.net.http
  java.sql
  java.xml
  java.logging
```

```text
不提供（java.base）：
  GUI / 窗口（在 java.desktop）
  完整数据库实现（JDBC 接口 + 驱动）
```

```text
调用形态：
  类/对象/接口
  泛型
  static 方法
  异常
  Stream API
  不可变时间对象
  AutoCloseable
  GC
```

```text
模块拆分：
  JPMS module（java.base、java.desktop、java.net.http…）
  package 目录
  一个 module 下多个 package
```

## 8. C# / .NET

```text
范围：
  BCL / System.* 命名空间
```

```text
提供：
  System（DateTime/TimeSpan/Math/Random/Environment/Console）
  Collections.Generic
  IO / FileSystem
  Net / Net.Http
  Threading（Thread/Tasks/Semaphore）
  Diagnostics（Stopwatch/Process）
  Text（Encoding/StringBuilder/Regex）
  Text.Json / Xml
  Linq / Reflection
  Span / Memory
  Compression
  Security.Cryptography
```

```text
不提供（核心）：
  GUI / 窗口 / 键鼠（WinForms/WPF 等独立）
  GUI 事件循环
```

```text
调用形态：
  类/对象/属性
  static 方法
  LINQ
  async/await
  Task
  异常
  IDisposable
  泛型
  GC
```

```text
模块拆分：
  命名空间 + 程序集
  按 System.* 组织
  BCL 规模大
```

## 9. Python

```text
范围：
  builtins + stdlib；库规模大
```

```text
提供：
  collections / itertools / functools / operator / dataclasses / enum
  os / sys / pathlib / io
  socket / http / urllib / json / re / ssl
  time / datetime / zoneinfo
  threading / multiprocessing / concurrent.futures / asyncio
  logging / hashlib / hmac / base64 / codecs
  struct / subprocess / argparse / unittest / sqlite3
  math / random / statistics / decimal / fractions / uuid
  gzip / zipfile / tarfile / csv / configparser / email / xml
```

```text
不提供（核心）：
  GUI（tkinter 属于可选模块）
  窗口 / 键鼠 / 显示设备
```

```text
调用形态：
  自由函数 + 方法
  duck typing
  异常
  with 上下文管理器
  装饰器
  生成器/迭代器
  GC
```

```text
模块拆分：
  package/module 层级
  标准库包含纯 Python 与 C 扩展
  不扁平
```

## 10. D

```text
范围：
  Phobos；范围较广
```

```text
提供：
  std.algorithm / std.range / std.container
  std.typecons（Tuple/Nullable）
  std.variant / std.functional
  std.string / std.uni / std.ascii / std.utf
  std.encoding / std.digest
  std.format / std.conv
  std.json / std.regex
  std.datetime
  std.socket / std.net.curl（外部绑定）
  std.parallelism / std.concurrency
  std.process / std.file / std.path / std.stdio
  std.math / std.random / std.bigint
  std.zip / std.bitmanip
```

```text
不提供：
  GUI / 窗口 / 键鼠
```

```text
调用形态：
  自由函数 + 模板
  UFCS（统一函数调用语法）
  range 接口
  异常
  GC
```

```text
模块拆分：
  std 包下的模块树
  range/algorithm/container 分离
  typecons/variant/functional 分离
```

## 11. 横向对比

### 基础与工具

```text
所有标准库都提供：
  整数/浮点基础类型
  字符串/内存
  容器/基础算法
  时间/IO

但提供方式不同：
  C：自由函数 + 手动内存
  C++：模板容器/算法 + RAII
  Rust：trait + Result/Option
  Zig：显式 allocator
  Go：package + error
  Java/C#：对象/接口 + GC
  Python：动态类型 + GC
  D：range/模板 + GC
```

### 错误模型

```text
C：返回码 + errno
C++：异常（标准库也会返回/设置错误）
Rust：Result/Option
Zig：error union
Go：error 返回值
Java/C#：异常
Python：异常
D：异常
```

### 内存模型

```text
C/C++：手动/RAII + allocator
Rust：所有权 + alloc
Zig：显式 allocator
Go/Java/C#/Python/D：GC
```

### 网络与系统

```text
网络：
  C++ 标准核心：无
  Rust/Zig/Go/Java/Python/D：有网络/系统模块
  Java/C#/Go/Python/Zig/D：系统/进程/文件系统较完整

TLS/加密：
  Go/Java/Python/D/Zig：标准库包含部分密码学
  C++/Rust：核心不含密码学算法
```

### 高层协议与格式

```text
JSON：
  Go/Java/C#/Python/Zig/D：有
  C++/Rust：核心不含

正则：
  C++/Java/C#/Python/Go/D：有
  Rust：核心不含
  Zig：核心不含

压缩：
  Go/Java/C#/Python/D/Zig：有
  C++/Rust：核心不含
```

### GUI/窗口/输入

```text
C/C++/Rust/Zig/Go/Python/D：标准库不含窗口/键鼠

Java：
  java.desktop 提供 AWT/Swing/Robot

C#：
  WinForms/WPF 独立于 BCL 核心
```

```text
结论：
  窗口/键鼠属于平台层或桌面库
  不是通用语言标准库核心
```

### 模块拆分形态

```text
C：头文件按设施拆分
C++：头文件/实现分离；std 逻辑扁平
Rust：core/alloc/std crate 分层
Zig：单一 std 包，显式 allocator
Go：package 目录 + internal
Java：JPMS module + package
C#：namespace + assembly
Python：package/module 层级
D：std 模块树
```

## 12. 对 RC 的启示

```text
RC 应保留：
  扁平单文件 .rc
  逻辑分层而非目录包
  显式 import
  标准库不依赖 Runner/Context
  平台库可选
```

```text
RC 应避免：
  直接复制 Java/C# 的 BCL 规模
  复制 Rust 所有权/借用
  复制 Go 的 GC/goroutine 语义
  复制 C++ ABI/iostream
  复制 Python 动态语义
```

```text
RC 应参考：
  C++：容器、算法、chrono、filesystem、format、span
  Rust：core/alloc/std 分层、Option/Result、sync
  Zig：显式 allocator、不隐藏分配
  Go：网络/IO/OS 模块划分
  D：range/algorithm、typecons/variant/functional
  Java/C#：集合/时间/并发的 API 形态
  Python：pathlib/io/encoding 的易用性
```

```text
当前 RC 与调研一致的决定：
  hash 与 encoding 分开
  Option/Result 独立
  Span 独立
  algorithm 独立
  sync/os/path/random 独立
  window/keyboard/mouse 由外部库实现
  crypto 作为可选 ext 已加入
  JSON/HTTP/TLS/compress 不进入核心
```

## 13. C++ STL 的实现边界

```text
C++ 标准：
  规定 API、类型、语义、行为要求
  不提供具体实现
  不规定统一二进制 ABI
```

```text
标准库实现：
  libstdc++
  libc++
  MSVC STL
```

```text
模板部分：
  vector/map/sort 等
  头文件模板实现
  在用户编译单元实例化

运行时部分：
  iostream/filesystem/thread 等
  标准库运行时库/实现库
```

```text
编译器提供：
  语言支持
  ABI
  intrinsics
  优化

编译器不提供：
  整套 STL 语义
```

```text
调用形态：
  API 层约定
  不是二进制 ABI 约定
  不能替代实现
```

```text
对 RC：
  stdlib/<name>.rc 是公共 API
  stdlib/src/<name>.rc 是实现
  不是只写调用形态等编译器内置
  编译器可提供 intrinsic/ABI 支持
  工具链不提供标准库语义
```
