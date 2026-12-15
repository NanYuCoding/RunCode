# RunCode Standard Library Partition

> 标准库版本：1。
> 状态：**建议，待确认**。
> 目的：保持标准库扁平、可选择性使用；评估多类型库是否拆成独立标准库。

## 1. 目录约定

```text
所有标准库直接放在标准库根目录下
```

```text
stdlib/
  stdint.rc
  stdfloat.rc
  stdchar.rc
  stdptr.rc
  math.rc
  encode.rc
  string.rc
  text.rc
  pair.rc
  vector.rc
  list.rc
  deque.rc
  queue.rc
  set.rc
  map.rc
  stack.rc
  bitset.rc
  typeinfo.rc
  stdio.rc
  memory.rc
  thread.rc
  network.rc
  file.rc
  time.rc
  window.rc
```

```text
每个标准库 = 一个独立 .rc 文件
```

```text
独立标准库也放在：
  stdlib/<library>.rc
```

```text
不使用：
  stdlib/core/
  stdlib/ext/
  stdlib/platform/
  目录形式的库
```

## 2. 逻辑分层，不是目录分层

```text
core：
  基础类型、容器、内存、类型信息

ext：
  math、encode、text

platform：
  stdio、file、time、thread、network、window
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
| `set` | `Set` `Multiset` `UnorderedSet` | 评估拆 `unordered_set` |
| `map` | `Map` `Multimap` `UnorderedMap` | 评估拆 `unordered_map` |
| `queue` | `Queue` `PriorityQueue` | 评估拆 `priority_queue` |
| `thread` | `Thread` `Atomic` `ThreadPool` | 评估拆 `atomic` / `threadpool` |
| `list` | `List` `ForwardList` | **不拆**（可后评估 `forward_list`） |
| `network` | `TCP` `UDP` | **不拆**（共享地址/网络层） |
| `stdio` | `In` `Out` | **不拆**（成对流） |
| `memory` | `Byte` `Memory` | **不拆** |
| `time` | `Date` `Time` `DateTime` | **不拆**（依赖链） |

## 5. 建议拆出的独立标准库

```text
优先候选：
  priority_queue   从 queue 拆出
  unordered_set    从 set 拆出
  unordered_map    从 map 拆出
```

```text
次选候选：
  atomic           从 thread 拆出
  threadpool       从 thread 拆出
  forward_list     从 list 拆出
```

```text
拆分后：
  queue       只保留 Queue
  set         只保留 Set/Multiset
  map         只保留 Map/Multimap
  thread      只保留 Thread
```

```text
拆分后的库仍放在 stdlib/ 根目录
```

## 6. 不建议拆的原因

### stdint / stdfloat / stdchar / stdptr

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
```

```text
所有标准库都在 stdlib/ 根目录
每个库是一个独立 .rc 文件
```

## 8. 状态

```text
目录/文件扁平：已定
逻辑分层：建议
拆分独立库：建议，待确认
实现：未开始
```

```text
确认拆分后
再更新 stdlib/SCOPE.md / PENDING.md
```
