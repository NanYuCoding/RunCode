# RunCode Mouse Standard Library

> 标准库版本：1。
> 模块：`mouse`。
> 实现文件：`stdlib/mouse.rc`。
> 状态：设计，未实现。
> 本文件定义鼠标输入标准库；不是语言原生规范。

## 1. 定位

```text
标准库：
  stdlib/mouse.rc

模块：
  mouse

负责：
  鼠标键值枚举
  Mouse 对象
  鼠标输入状态
```

```text
鼠标是独立标准库
```

```text
不依赖：
  Runner
  Context
  代码缓存
  JIT/Worker
  工具链内部结构
```

## 2. `MouseCode` 枚举

```text
enum MouseCode
```

```text
Left
Right
Middle
X1
X2
```

```text
MouseCode 是标准库枚举
不是语言原生类型
```

## 2.1 `Mouse` 对象

```text
Mouse 是标准库对象（单例）
```

```rc
void press(MouseCode button);
void release(MouseCode button);
void click(MouseCode button);
void click(MouseCode button, long x, long y);
void move(long x, long y);
void scroll(long delta);
bool is_pressed(MouseCode button);
```

```text
press：
  将鼠标键置为按下

release：
  将鼠标键置为弹起

click：
  当前点击一次

click(button, x, y)：
  移动到 (x, y) 后点击一次

move：
  移动到 (x, y)

scroll：
  增加滚轮步进 delta
  正负方向由平台定义

is_pressed：
  当前是否被按下
```

```text
Mouse 对象操作标准库鼠标输入状态
平台层向该对象注入物理鼠标事件
应用也可以调用 press/release/click/scroll 模拟输入
```

```text
Mouse 对象不是语言原生对象
不依赖 Runner/Context
```

```text
鼠标不提供自由函数
输入操作只经 Mouse 对象方法
```

## 3. 平台层

```text
mouse 是平台标准库
```

```text
平台实现负责：
  鼠标键映射
  鼠标输入状态
  位置/位移/滚轮
```

```text
平台实现不得：
  依赖 Runner Runtime API
  依赖 Context
  改变语言语义
```

## 4. 状态

```text
模块名：mouse
类型名：MouseCode
对象名：Mouse
自由函数：无
API 细节：待定
实现：未开始
```

```text
范围未封闭
后续可添加光标捕获、指针锁定、原始输入等
```

```text
见 stdlib/SCOPE.md
```
