# RunCode Standard Library Partition

> 标准库版本：1。
> 状态：**建议，待确认**。
> 目的：避免标准库单体过大；明确哪些是核心、哪些是可选扩展、哪些是平台库。
> 不是语言规范。

## 1. 结论

```text
标准库仍是一条线
但内部拆成三层：
  core      核心标准库
  ext       可选扩展标准库
  platform  平台标准库
```

```text
不是拆成三个仓库
不是拆成三个语言
```

```text
core 不依赖 ext/platform
ext 可以依赖 core
platform 可以依赖 core/ext 与系统原生库
```

## 2. 分层

### core：核心标准库

```text
stdint
stdfloat
stdchar
stdptr
string
pair
vector
list
deque
queue
set
map
stack
bitset
memory
typeinfo
```

```text
理由：
  语言相邻基础类型
  通用容器
  内存基础
  类型信息
  大多数程序都需要的核心能力
```

```text
PriorityQueue 属于 queue
不单独拆库
```

```text
memory 的内存 API 后定
但 memory 归 core 范围
```

### ext：可选扩展标准库

```text
math
encode
text
```

```text
理由：
  属于标准库可提供的能力
  但不是每个程序都需要
  可以独立安装/选择性链接
```

```text
math：
  数学计算

encode：
  编码

text：
  文本处理（非 String 本身）
```

### platform：平台标准库

```text
stdio
file
time
thread
network
window
```

```text
理由：
  依赖目标平台
  依赖 OS 原生能力
  按平台实现
```

```text
stdio：
  In/Out

file：
  File

time：
  Date/Time/DateTime

thread：
  Thread/Atomic/ThreadPool

network：
  TCP/UDP

window：
  Window
```

```text
window 是平台窗口包装
不是完整 GUI/Desktop 框架
```

## 3. 为什么要拆

```text
1. 核心标准库保持小
2. 平台库按目标选择
3. 可选库不强制进入每个程序
4. 网络/窗口/线程等不必进最小运行时
5. 编译器/工具链只按需链接
```

## 4. 各层依赖

```text
core
  → language
  → 系统原生库（有限）

ext
  → core
  → language
  → 系统原生库

platform
  → core
  → ext（可选）
  → language
  → 系统原生库
```

```text
禁止：
  core → platform
  core → ext
  ext → platform
  language → stdlib
```

## 5. 不拆的部分

```text
pair、PriorityQueue 不独立拆
  pair 属 core
  PriorityQueue 属 queue

stdint/stdfloat/stdchar/stdptr 不独立拆
  属于 core 基础类型

typeinfo 不独立拆
  属于 core

memory 不独立拆
  属于 core；API 后定
```

## 6. 独立标准库的候选

```text
建议独立为可选标准库：
  math
  encode
  text
  stdio
  file
  time
  thread
  network
  window
```

```text
不独立：
  stdint/stdfloat/stdchar/stdptr
  string
  pair
  containers
  memory
  typeinfo
```

## 7. 仓库/产品边界

```text
仍是：
  language/   语言原生
  stdlib/     标准库
  toolchain/  工具链
```

```text
不拆仓库
不拆语言
```

```text
如果未来某个平台库需要独立发布
可以再拆成独立库
但当前先保持 stdlib 一条线
```

## 8. 状态

```text
建议：待确认
未实现
```

```text
确认后再在 SCOPE/DESIGN 中固定分层
```
