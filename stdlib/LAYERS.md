# RunCode Standard Library Functional Layers

> 标准库版本：1。
> 状态：分层建议，待确认；调用形态已定。
> 当前规模：56 个模块、86 个类型。
> 约束：API 为 `stdlib/<name>.rc`，实现为 `stdlib/src/<name>.rc`；本文件只定义逻辑分层。

## 1. 方案

```text
按功能依赖分 4 层：
  F0 基础
  F1 抽象
  F2 数据与算法
  F3 运行服务
```

```text
层不是目录
不建立：
  stdlib/F0/
  stdlib/F1/
  stdlib/F2/
  stdlib/F3/
```

```text
API 文件：
  stdlib/<name>.rc

实现文件：
  stdlib/src/<name>.rc

模板/inline 定义在 API 中可见
API 不 import 普通 src 实现
工具链选择实现源
```

## 2. 分层

### F0 基础

```text
stdint
stdfloat
stdchar
stdptr
ctype
stdarg
error
memory
typeinfo
```

```text
职责：
  基础数值/字符/指针
  原始内存
  类型信息

约束：
  只依赖语言与系统原生能力
  不依赖其他标准库
```

### F1 抽象

```text
option
result
span
range
iterator
allocator
tuple
any
functional
pair
```

```text
职责：
  可选值
  成功/失败结果
  非拥有视图
  异构值组合
  类型擦除
  函数对象/组合
  二元值

约束：
  只依赖 F0
```

### F2 数据与算法

```text
算法：
  algorithm
  numeric
  bit

文本：
  string
  unicode
  format
  encoding

数据：
  math
  bigint
  decimal
  crypto
  random
  hash
  path
  url

容器：
  vector
  list
  forward_list
  deque
  queue
  priority_queue
  set
  unordered_set
  map
  unordered_map
  stack
  bitset
```

```text
职责：
  通用算法
  数值算法/位操作
  字符串与格式化
  Unicode
  文本/二进制编码
  数学/大整数/十进制
  密码学
  哈希
  路径/URL
  容器
```

```text
约束：
  只依赖 F0/F1
  不依赖 F3
```

```text
逻辑标签：
  core：algorithm、numeric、bit、string、unicode、path、url、容器
  ext：math、bigint、decimal、crypto、random、hash、format、encoding
```

### F3 运行服务

```text
stdio
file
time
os
thread
atomic
threadpool
sync
network
logging
```

```text
职责：
  标准 I/O
  文件系统
  时间
  OS 接口
  线程
  原子
  线程池
  同步
  网络
  日志
```

```text
约束：
  可依赖 F0/F1/F2
  可依赖系统原生库
```

```text
逻辑标签：
  platform
```

```text
说明：
  time 只提供 Date/Time/DateTime
  network 只到 TCP/UDP 与低层地址/连接
  高层 HTTP/TLS/JSON 等不在本层
```

## 3. 依赖方向

```text
F0
 ↓
F1
 ↓
F2
 ↓
F3
```

```text
规则：
  F0 只依赖语言与系统原生能力
  F1 只依赖 F0
  F2 只依赖 F0/F1
  F3 可依赖 F0/F1/F2
```

```text
禁止：
  反向依赖
  循环依赖
  core 依赖 platform
```

```text
对应的逻辑标签：
  core     = F0 + F1 + F2 的 core 部分
  ext      = F2 的 ext 部分
  platform = F3
```

## 4. 调用形态（已定）

```text
纯计算、无状态：
  math
  hash
  encoding
  algorithm
  numeric
  bit
  format
  crypto
  unicode
  → 自由函数为主
```

```text
基础/值类型：
  stdint
  stdfloat
  stdchar
  stdptr
  memory
  typeinfo
  option
  result
  error
  span
  range
  iterator
  tuple
  any
  pair
  string
  unicode
  path
  url
  bigint
  decimal
  time
  containers
  → 类型 + 方法/构造
```

```text
资源/状态对象：
  stdio
  file
  os
  thread
  atomic
  threadpool
  sync
  network
  random
  logging
  allocator
  → 对象 + 方法
```

```text
通用约定：
  输入连续数据优先用 Span
  二进制输出用 Byte/Memory
  可空值用 Option
  可失败用 Result
  显式 import
  不依赖 Runner/Context
  不隐藏 Runner/Context 生命周期
  分配行为由 memory 设计决定
```

```text
对象与自由函数的分界：
  有状态、有生命周期、有资源：对象 + 方法
  纯输入到输出、无状态：自由函数
  不要求每个库都提供单例
```

```text
调用形态：
  是 API 层约定
  不是二进制 ABI 约定
  ABI 由工具链/平台决定
```

```text
调用形态不等于实现：
  标准库有实际 .rc 实现
  不是编译器内置实现
  编译器可提供语言 intrinsic，但不提供标准库语义
```

```text
stdarg 例外：
  stdarg 是 ABI intrinsic 标准库
  VaList 表示与 va_* 降级由编译器/ABI 提供
  API/调用形态/约束仍由 stdlib/stdarg 定义
  编译器不实现其他标准库语义
```

## 5. 文件布局

```text
stdlib/
  stdint.rc
  stdfloat.rc
  stdchar.rc
  stdptr.rc
  error.rc
  memory.rc
  typeinfo.rc

  option.rc
  result.rc
  span.rc
  range.rc
  iterator.rc
  allocator.rc
  tuple.rc
  any.rc
  functional.rc
  pair.rc

  algorithm.rc
  numeric.rc
  bit.rc
  string.rc
  unicode.rc
  format.rc
  encoding.rc
  math.rc
  bigint.rc
  decimal.rc
  crypto.rc
  random.rc
  hash.rc
  path.rc
  url.rc
  vector.rc
  list.rc
  forward_list.rc
  deque.rc
  queue.rc
  priority_queue.rc
  set.rc
  unordered_set.rc
  map.rc
  unordered_map.rc
  stack.rc
  bitset.rc

  stdio.rc
  file.rc
  time.rc
  os.rc
  thread.rc
  atomic.rc
  threadpool.rc
  sync.rc
  network.rc
  logging.rc

```

```text
API 都在 stdlib/ 根目录
实现在 stdlib/src/
没有 core/ext/platform 子目录
src/ 是实现目录，不是独立库
```

## 6. 待确认

```text
1. platform 依赖越界
   F3 可以依赖 F2
   但必须避免 platform 反向污染 core

2. 未加入模块
   regex
   json
   http
   tls
   compress

3. 实现选择
   默认 stdlib/src/<name>.rc
   目标/平台实现选择规则待定

4. 待补 API
   hash/encoding/crypto/unicode/url/logging 的 API
   bigint/decimal/range/iterator/numeric/bit 的 API
   sync/os/path/random 的 API
```

## 7. 状态

```text
文件布局：已定，平铺
调用形态：已定
功能分层：建议，待确认
core/ext/platform：已定，逻辑标签
实现：未开始
```

```text
本文件不是新规范
只用于分层讨论和后续 SCOPE 整理
```
