# RunCode Standard Library Functional Layers

> 标准库版本：1。
> 状态：建议，待确认。
> 当前规模：45 个模块、68 个类型。
> 约束：所有标准库都是 `stdlib/<name>.rc` 单文件，平铺；本文件只定义逻辑分层。

## 1. 方案

```text
按功能依赖分 5 层：
  F0 基础
  F1 抽象
  F2 数据与算法
  F3 运行服务
  F4 交互
```

```text
层不是目录
不建立：
  stdlib/F0/
  stdlib/F1/
  stdlib/F2/
  stdlib/F3/
  stdlib/F4/
```

```text
所有文件仍是：
  stdlib/<name>.rc
```

## 2. 分层

### F0 基础

```text
stdint
stdfloat
stdchar
stdptr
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

文本：
  string
  format
  encoding

数据：
  math
  random
  hash
  path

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
  字符串与格式化
  文本/二进制编码
  数学与随机
  哈希
  路径
  容器
```

```text
约束：
  只依赖 F0/F1
  不依赖 F3/F4
```

```text
逻辑标签：
  core：algorithm、string、path、容器
  ext：math、random、hash、format、encoding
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
```

```text
约束：
  可依赖 F0/F1/F2
  可依赖系统原生库
  不依赖 F4
```

```text
逻辑标签：
  platform
```

```text
说明：
  time 包含延时/休眠
  network 只到 TCP/UDP 与低层地址/连接
  高层 HTTP/TLS/JSON 等不在本层
```

### F4 交互

```text
window
keyboard
mouse
```

```text
职责：
  窗口
  键盘
  鼠标
```

```text
约束：
  可依赖 F0-F3
  属于平台层
  不进入 core
```

```text
逻辑标签：
  platform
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
 ↓
F4
```

```text
规则：
  F0 只依赖语言与系统原生能力
  F1 只依赖 F0
  F2 只依赖 F0/F1
  F3 可依赖 F0/F1/F2
  F4 可依赖 F0/F1/F2/F3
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
  platform = F3 + F4
```

## 4. 调用形态

```text
纯计算、无状态：
  math
  hash
  encoding
  algorithm
  random
  → 自由函数为主
```

```text
值类型：
  option
  result
  span
  tuple
  any
  pair
  string
  containers
  → 类型/方法为主
```

```text
资源对象：
  file
  thread
  threadpool
  window
  keyboard
  mouse
  → 对象/方法为主
```

```text
通用约定：
  输入连续数据优先用 Span
  二进制输出用 Byte/Memory
  可空值用 Option
  可失败用 Result
  显式 import
  不依赖 Runner/Context
```

```text
平台对象：
  Keyboard/Mouse 是标准库对象
  Window 是平台对象
  不要求所有标准库都提供对象单例
```

## 5. 文件布局

```text
stdlib/
  stdint.rc
  stdfloat.rc
  stdchar.rc
  stdptr.rc
  memory.rc
  typeinfo.rc

  option.rc
  result.rc
  span.rc
  tuple.rc
  any.rc
  functional.rc
  pair.rc

  algorithm.rc
  string.rc
  format.rc
  encoding.rc
  math.rc
  random.rc
  hash.rc
  path.rc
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

  window.rc
  keyboard.rc
  mouse.rc
```

```text
所有库都在 stdlib/ 根目录
没有 package 子目录
没有 core/ext/platform 子目录
```

## 6. 待确认

```text
1. delay 当前在 time
   C++/Java/C#/Rust 放 thread
   Go/Python 放 time

   需要决定：
     保留 time
     还是移到 thread/os

2. platform 依赖越界
   F3/F4 可以依赖 F2
   但必须避免 platform 反向污染 core

3. 未加入模块
   crypto
   url
   unicode
   bigint
   decimal
   logging
   regex
   json
   http
   tls
   compress
   gamepad/touch/clipboard/text_input

4. 待补 API
   hash/encoding 的类型/函数/错误语义
   sync/os/path/random 的 API
```

## 7. 状态

```text
文件布局：已定，平铺
功能分层：建议，待确认
core/ext/platform：已定，逻辑标签
实现：未开始
```

```text
本文件不是新规范
只用于分层讨论和后续 SCOPE 整理
```
