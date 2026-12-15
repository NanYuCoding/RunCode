# RunCode Standard Library Pending

> 标准库版本：1。
> 本文件不是语言规范。
> 本文件不是 Runner/Context 设计。

## 1. 标准库内存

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

## 2. 标准库目标层

```text
L 模块化目标变体已定
标准库平台层的模块拆分/粒度未定
```

```text
目标层由库层决定
Runner 只选择/链接
```

## 3. 不在库层待定项内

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

## 4. 实现前必须关闭

```text
标准库内存 API
分配器策略
标准库全局分配状态
标准库目标层粒度
```

```text
当前未实现
```
