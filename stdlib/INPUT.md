# RunCode Input Standard Library

> 标准库版本：1。
> 模块：`input`。
> 实现文件：`stdlib/input.rc`。
> 状态：设计，未实现。
> 本文件定义键盘/鼠标输入标准库；不是语言原生规范。

## 1. 定位

```text
标准库线：
  stdlib/input.rc

模块：
  input

范围：
  键盘键值枚举
  鼠标键值枚举
  输入状态查询自由函数
```

```text
依赖：
  语言原生能力
  系统原生库
  平台输入层
```

```text
不依赖：
  Runner
  Context
  代码缓存
  JIT/Worker
  工具链内部结构
```

## 2. 类型

### 2.1 `Key`

```text
enum Key
```

```text
未知：
  Unknown

字母：
  A B C D E F G H I J K L M N O P Q R S T U V W X Y Z

数字行：
  Num0 Num1 Num2 Num3 Num4 Num5 Num6 Num7 Num8 Num9

功能键：
  F1 F2 F3 F4 F5 F6 F7 F8 F9 F10 F11 F12

修饰键：
  LeftShift RightShift
  LeftControl RightControl
  LeftAlt RightAlt
  LeftSuper RightSuper

导航/编辑：
  Up Down Left Right
  Home End PageUp PageDown
  Insert Delete
  Escape Tab Backspace Enter Space

锁定/系统：
  CapsLock NumLock ScrollLock
  Pause PrintScreen Menu

符号：
  Grave Minus Equal
  LeftBracket RightBracket Backslash
  Semicolon Apostrophe
  Comma Period Slash

小键盘：
  Numpad0 Numpad1 Numpad2 Numpad3 Numpad4
  Numpad5 Numpad6 Numpad7 Numpad8 Numpad9
  NumpadAdd NumpadSubtract NumpadMultiply NumpadDivide
  NumpadDecimal NumpadEnter
```

```text
Key 是标准库枚举
不是语言原生类型
键值数值映射由平台层负责
```

### 2.2 `MouseButton`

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

## 3. 自由函数

```text
bool is_key_down(Key key);
bool was_key_pressed(Key key);
bool was_key_released(Key key);
```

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
is_key_down：
  当前是否按住

was_key_pressed：
  当前输入帧内是否刚按下

was_key_released：
  当前输入帧内是否刚释放

is_mouse_button_down：
  当前是否按住

was_mouse_button_pressed：
  当前输入帧内是否刚按下

was_mouse_button_released：
  当前输入帧内是否刚释放

mouse_x/mouse_y：
  当前鼠标位置

mouse_delta_x/mouse_delta_y：
  当前帧鼠标位移

mouse_wheel_x/mouse_wheel_y：
  当前帧滚轮增量

begin_frame/end_frame：
  输入帧边界
```

```text
鼠标坐标/位移单位：
  由平台输入层定义
  不在语言规范中固定
```

```text
输入状态属于标准库
不属于语言、Runner 或 Context
```

## 5. 平台层

```text
input 是平台标准库
```

```text
平台实现负责：
  键值映射
  鼠标键映射
  状态查询
  位移/滚轮
  输入帧边界
```

```text
平台实现不得：
  依赖 Runner Runtime API
  依赖 Context
  改变语言语义
```

## 6. 与 window 的关系

```text
Window：
  窗口创建/显示/焦点/关闭

input：
  键鼠状态查询

两者是独立标准库
```

```text
input 可以读取当前窗口的输入状态
不要求语言原生支持窗口
```

## 7. 状态

```text
模块名：input
类型名：Key/MouseButton
自由函数：已列
API 细节：待定
实现：未开始
```

```text
范围未封闭
后续可添加游戏手柄、触摸、文本输入等
```

```text
见 stdlib/SCOPE.md
```
