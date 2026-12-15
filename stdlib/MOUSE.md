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
  鼠标状态查询
  鼠标位置/位移/滚轮
  鼠标输入帧边界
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

## 2. `MouseButton` 枚举

```text
enum MouseButton
```

```text
Left
Right
Middle
X1
X2
```

```text
MouseButton 是标准库枚举
不是语言原生类型
```

## 2.1 `Mouse` 对象

```text
Mouse 是标准库对象（单例）
```

```rc
void press(MouseButton button);
void release(MouseButton button);
void click(MouseButton button);
void scroll(long dx, long dy);
bool is_pressed(MouseButton button);
```

```text
press：
  将鼠标键置为按下

release：
  将鼠标键置为弹起

click：
  press + release

scroll：
  增加滚轮位移 dx/dy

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

## 3. 自由函数

```text
bool is_mouse_button_down(MouseButton button);
bool was_mouse_button_pressed(MouseButton button);
bool was_mouse_button_released(MouseButton button);
```

```text
long mouse_x();
long mouse_y();
long mouse_delta_x();
long mouse_delta_y();
long mouse_wheel_x();
long mouse_wheel_y();
```

```text
void begin_frame();
void end_frame();
```

```text
以上都是自由函数
不是方法
不需要 Runner/Context
```

## 4. 语义

```text
is_mouse_button_down：
  当前是否按住

was_mouse_button_pressed：
  当前鼠标输入帧内是否刚按下

was_mouse_button_released：
  当前鼠标输入帧内是否刚释放

mouse_x/mouse_y：
  当前鼠标位置

mouse_delta_x/mouse_delta_y：
  当前帧鼠标位移

mouse_wheel_x/mouse_wheel_y：
  当前帧滚轮增量

begin_frame/end_frame：
  鼠标输入帧边界
```

```text
鼠标坐标/位移单位：
  由平台输入层定义
  不在语言规范中固定
```

```text
mouse 的帧状态属于 mouse
keyboard 的帧状态属于 keyboard
两者各自独立
```

```text
如果同时使用 mouse 和 keyboard：
  各自调用自己的 begin_frame/end_frame
```

## 5. 平台层

```text
mouse 是平台标准库
```

```text
平台实现负责：
  鼠标键映射
  状态查询
  位置/位移/滚轮
  输入帧边界
```

```text
平台实现不得：
  依赖 Runner Runtime API
  依赖 Context
  改变语言语义
```

## 6. 状态

```text
模块名：mouse
类型名：MouseButton
对象名：Mouse
自由函数：已列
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
