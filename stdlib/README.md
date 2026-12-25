# RunCode Standard Library

> 标准库线：设计及实现。
> 本目录不是语言原生规范。
> 本目录不是工具链。
> 标准库只依赖语言原生能力与系统原生库。

## 1. 三条线

```text
language/     RC 语言原生规范
stdlib/       标准库设计及实现
toolchain/    工具链
```

```text
标准库不属于 language/SPEC.md
标准库不属于 toolchain/ 的内部实现
标准库不能依赖 Runner/Context/缓存/JIT
```

## 2. 边界

```text
标准库可以使用：
  语言原生能力
  系统原生库

例外：
  stdarg 的 VaList/va_* 使用编译器 ABI intrinsic

标准库不得依赖：
  Runner 内部 API
  Context 对象
  代码缓存
  JIT/Worker 内部结构
```

```text
标准库可以有自己的全局状态
该状态属于标准库
不属于语言、Runner 或 Context
```

## 2.1 形式

```text
每个标准库 = API 文件 + 可选实现文件
API：stdlib/<name>.rc
实现：stdlib/src/<name>.rc
```

```text
C++ 风格：
  API 文件 ⇒ 头文件
  非模板实现 ⇒ src
  模板/inline ⇒ 可见 API 定义
  工具链选择实现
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
实现文件：
  stdlib/src/<name>.rc

API 文件不 import 普通实现
由工具链选择实现源
```

```text
标准库不是：
  二进制库
  预编译库
  DLL/SO
  独立运行时

标准库随用户程序在编译期导入并编译
```

## 3. 设计及实现

```text
标准库线包含：
  API 设计
  调用形态
  类型/模块/平台层
  内存模型
  .rc 实现
  一致性测试
```

```text
标准库不只是调用形态约定
也不是让编译器内置实现

API 由 stdlib/<name>.rc 提供
非模板实现由 stdlib/src/<name>.rc 提供
模板/inline 定义在 API 中可见
API 的公开类型必须是完整定义；class 可前向声明
```

```text
设计先行
未实现
```

```text
实现前必须先关闭 stdlib/PENDING.md
```

## 4. 内容

```text
标准库：
  标准整型
  标准浮点
  标准字符
  标准指针
  可选/结果
  错误
  视图
  范围/迭代器
  算法
  数值算法
  位操作
  随机
  路径
  同步
  系统接口（os）
  类型信息
  内存/分配器
  文本
  Unicode
  格式化
  数学
  大整数/十进制小数
  哈希
  加密
  文本编码
  数组/容器
  类型擦除
  函数工具
  时间
  I/O
  网络
  URL
  日志
  线程/并发
```

```text
初版模块清单见 stdlib/SCOPE.md
范围未封闭，后续可添加
```

```text
核心语言不内置：
  print
  文件 I/O
  线程
  网络
```

```text
窗口/键盘/鼠标：
  不属于标准库
  由外部库实现
```

```text
标准库/外部库提供
```

## 5. 文档

```text
README.md    本文件
SCOPE.md     标准库范围
DESIGN.md    标准库设计及实现边界
PARTITION.md 分层/独立库建议
REFERENCES.md 其他语言标准库调研
LAYERS.md    标准库功能分层方案
PENDING.md   标准库待定项
```

## 6. 版本

```text
标准库版本 = 1
语言版本 = 1
未实现前不得升版
```

```text
标准库可以随工具链发布
但不是工具链五产品之一
```
