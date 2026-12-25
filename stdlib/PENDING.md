# RunCode Standard Library Pending

> 标准库版本：1。
> 本文件不是语言规范。
> 本文件不是 Runner/Context 设计。

## 1. 标准类型 / 初版模块 API

```text
已定名称：
  stdint  : I8 I16 I32 I64 U8 U16 U32 U64
  stdfloat: F32 F64
  stdchar : C8 C16 C32 C64
  ctype   : CChar CSChar CUChar CShort CUShort CInt CUInt CLong CULong CLongLong CULongLong CBool CFloat CDouble
  stdptr  : P32 P64 TP32 TP64
  stdarg  : VaList
  option  : Option
  result  : Result
  error   : Error
  span    : Span
  range   : Range
  iterator: Iterator
  algorithm: 排序/查找/变换/比较
  numeric : 数值算法
  bit     : 位操作
  random  : Random
  path    : Path
  sync    : Mutex RwLock Condition Semaphore Channel
  os      : Env Process Platform
  math    : 数学计算
  bigint  : BigInt
  decimal : Decimal
  crypto  : HMAC KDF AEAD 安全随机
  unicode : Unicode 规范化/字素/大小写
  url     : URL
  logging : Logger
  hash    : MD5 SHA1 SHA256 SHA512 CRC32
  encoding: Base64 Hex UTF-8 UTF-16 UTF-32
  string  : String + 文本处理
  format  : 格式化
  tuple   : Tuple
  any     : Any
  functional: 函数对象/组合/适配器
  pair    : Pair
  list    : List
  forward_list: ForwardList
  queue   : Queue
  priority_queue: PriorityQueue
  set     : Set Multiset
  unordered_set: UnorderedSet
  map     : Map Multimap
  unordered_map: UnorderedMap
  thread  : Thread
  atomic  : Atomic
  threadpool: ThreadPool
  time    : Date Time DateTime
  typeinfo: TypeInfo
  network : TCP UDP
  allocator: Allocator

已定范围：
  标准指针、类型信息、初版模块清单见 stdlib/SCOPE.md
  stdarg API/调用形态见 stdlib/DESIGN.md §4.4
  stdarg 的 VaList/va_* 编译器 intrinsic 见 toolchain/PENDING.md

未定：
  stdint API
  stdfloat API
  stdchar API
  stdptr API
  option API
  result API
  error API
  span API
  range API
  iterator API
  algorithm API
  numeric API
  bit API
  random API
  path API
  sync API
  os API
  math API
  bigint API
  decimal API
  crypto API
  unicode API
  url API
  logging API
  hash API
  encoding API
  format API
  tuple API
  any API
  functional API
  pair API
  time API
  queue API
  priority_queue API
  set/map ordered API
  unordered_set/unordered_map API
  thread/atomic/threadpool API
  typeinfo 公开 API（描述符 ABI v1 已定，见 DESIGN §4.3.1）
  allocator API
  各容器/线程/文件/时间/网络模块 API
```

```text
语言原生标量/裸指针保持：
  char/short/int/long/float/double
  bool
  T*
  T&
```

## 2. 标准库内存

```text
未定：
  内存标准库 API
  分配器策略
  标准库自有全局分配状态
```

```text
边界：
  不属于语言核心语法
  不属于工具链五成员
  不属于 Runner/Context/缓存
```

```text
状态：后置
```

## 3. 标准库目标层

```text
L 模块化目标变体已定
标准库平台层的模块拆分/粒度未定
```

```text
目标层由库层决定
Runner 只选择/链接
```

## 4. 不在库层待定项内

```text
语言语法/语义
RCS1 L 模块/链接
Runner Supervisor/Worker
Worker 退出 OS 回收
版本/魔数锁 1
```

```text
这些已固定
```

## 5. 拆分独立标准库

```text
状态：已拆分
```

```text
不属于标准库：
  window
  keyboard
  mouse

由外部库实现
```

```text
已拆出：
  priority_queue
  unordered_set
  unordered_map
  atomic
  threadpool
  forward_list
```

```text
父库保留：
  queue        Queue
  set          Set/Multiset
  map          Map/Multimap
  thread       Thread
  list         List
```

```text
拆分后的标准库：
  API 位于 stdlib/ 根目录
  实现位于 stdlib/src/
```

## 6. 实现前必须关闭

```text
标准类型 API
标准库内存 API
分配器策略
标准库全局分配状态
标准库目标层粒度
接口/实现选择规则
```

```text
当前未实现
```
