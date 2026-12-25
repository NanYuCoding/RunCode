# RunCode Standard Library Partition

> 标准库版本：1。
> 状态：**已确认**。
> 目的：保持标准库扁平、可选择性使用；记录多类型库拆分成独立标准库的结果。

## 1. 目录约定

```text
所有标准库 API 直接放在标准库根目录下
实现放在 stdlib/src/
```

```text
stdlib/
  <name>.rc        # API
  src/
    <name>.rc      # 实现（可选）
```

```text
stdlib/
  stdint.rc
  stdfloat.rc
  stdchar.rc
  stdptr.rc
  ctype.rc
  stdarg.rc
  option.rc
  result.rc
  error.rc
  span.rc
  range.rc
  iterator.rc
  algorithm.rc
  numeric.rc
  bit.rc
  random.rc
  path.rc
  sync.rc
  os.rc
  math.rc
  bigint.rc
  decimal.rc
  crypto.rc
  hash.rc
  encoding.rc
  string.rc
  unicode.rc
  format.rc
  tuple.rc
  any.rc
  functional.rc
  pair.rc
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
  typeinfo.rc
  stdio.rc
  memory.rc
  allocator.rc
  thread.rc
  atomic.rc
  threadpool.rc
  network.rc
  url.rc
  logging.rc
  file.rc
  time.rc
```

```text
每个标准库 = API 文件 + 可选实现文件
API：stdlib/<library>.rc
实现：stdlib/src/<library>.rc
```

```text
独立标准库也放在：
  stdlib/<library>.rc
  实现：stdlib/src/<library>.rc
```

```text
窗口/键盘/鼠标：
  不属于标准库
  由外部库实现
```

```text
没有 window.rc / keyboard.rc / mouse.rc
```

```text
不使用：
  stdlib/core/
  stdlib/ext/
  stdlib/platform/
  目录形式的库
```

```text
src/ 是实现目录
不是独立标准库
不是用户 import 面
```

```text
功能分层：
  见 stdlib/LAYERS.md
```

## 2. 逻辑分层，不是目录分层

```text
core：
  基础类型、容器、内存、类型信息
  option、result、error、span、algorithm、path、tuple、any、functional
  range、iterator、numeric、bit、allocator

ext：
  math、hash、encoding、format、random
  crypto、unicode、url、bigint、decimal

platform：
  stdio、file、time、thread、network、sync、os、logging
```

```text
core/ext/platform 只是逻辑标签
不是目录
不是仓库
```

```text
core 不依赖 ext/platform
ext 可以依赖 core
platform 可以依赖 core/ext 与系统原生库
```

## 3. 拆分原则

```text
一个标准库按“领域”组织
不按“类型数量”组织
```

```text
不拆：
  同一领域、共享语义
  共享基础类型/算法
  几乎总是一起使用

拆：
  可选/可独立安装
  依赖明显不同
  平台差异明显
  实现规模大
  生命周期/发布独立
```

```text
目标：
  标准库扁平
  可选库可单独链接
  不因为一个库有多个类型就强制拆碎
```

## 4. 多类型库评估

| 库 | 当前类型 | 建议 |
|---|---|---|
| `stdint` | `I8`...`U64` | **不拆** |
| `stdfloat` | `F32` `F64` | **不拆** |
| `stdchar` | `C8`...`C64` | **不拆** |
| `stdptr` | `P32` `P64` `TP32` `TP64` | **不拆** |
| `queue` | `Queue` | 已拆 `priority_queue` |
| `priority_queue` | `PriorityQueue` | 独立 |
| `set` | `Set` `Multiset` | 已拆 `unordered_set` |
| `unordered_set` | `UnorderedSet` | 独立 |
| `map` | `Map` `Multimap` | 已拆 `unordered_map` |
| `unordered_map` | `UnorderedMap` | 独立 |
| `thread` | `Thread` | 已拆 `atomic` / `threadpool` |
| `atomic` | `Atomic` | 独立 |
| `threadpool` | `ThreadPool` | 独立 |
| `list` | `List` | 已拆 `forward_list` |
| `forward_list` | `ForwardList` | 独立 |
| `network` | `TCP` `UDP` | **不拆**（共享地址/网络层） |
| `stdio` | `In` `Out` | **不拆**（成对流） |
| `memory` | `Byte` `Memory` | **不拆** |
| `time` | `Date` `Time` `DateTime` | **不拆**（依赖链） |
| `sync` | `Mutex` `RwLock` `Condition` `Semaphore` `Channel` | **不拆**（同步原语） |
| `os` | `Env` `Process` `Platform` | **不拆**（系统接口） |

## 5. 已拆出的独立标准库

```text
已拆出：
  priority_queue   从 queue
  unordered_set    从 set
  unordered_map    从 map
  atomic           从 thread
  threadpool       从 thread
  forward_list     从 list
```

```text
拆分后：
  queue       只保留 Queue
  set         只保留 Set/Multiset
  map         只保留 Map/Multimap
  thread      只保留 Thread
  list        只保留 List
```

```text
拆分后的库：
  API 仍在 stdlib/ 根目录
  实现放在 stdlib/src/
```

## 6. 不建议拆的原因

### stdint / stdfloat / stdchar / stdptr / ctype

```text
是同一类基础类型族
共享宽度/转换/ABI 语义
拆成每个类型一个库只会增加 import 负担
```

### network

```text
TCP/UDP 共享地址、端点、解析、底层 socket 语义
先保持 network 一个库
未来需要独立协议库再评估
```

### time

```text
Date/Time/DateTime 是依赖链
拆开会导致日期/时间基础类型分裂
```

### stdio

```text
In/Out 是成对流
拆开不增加复用价值
```

## 7. 文件示例

```text
stdlib/
  queue.rc
  priority_queue.rc
  src/
    queue.rc
    priority_queue.rc
```

```text
API 在 stdlib/ 根目录
实现在 stdlib/src/
```

## 8. 状态

```text
API 根目录 + src 实现：已定
逻辑分层：建议
拆分独立库：已拆分
实现：未开始
```

```text
已同步：
  stdlib/SCOPE.md
  stdlib/PENDING.md

C++ 风格：
  API 文件不 import 普通 src 实现
  模板/inline 定义在 API 中可见
  工具链选择 src 实现
```
