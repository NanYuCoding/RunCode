# RunCode Keyboard Standard Library

> 标准库版本：1。
> 模块：`keyboard`。
> 实现文件：`stdlib/keyboard.rc`。
> 状态：设计，未实现。
> 本文件定义键盘输入标准库；不是语言原生规范。

## 1. 定位

```text
标准库：
  stdlib/keyboard.rc

模块：
  keyboard

负责：
  键盘键值枚举
  Keyboard 对象
  键盘输入状态
```

```text
键盘是独立标准库
```

```text
不依赖：
  Runner
  Context
  代码缓存
  JIT/Worker
  工具链内部结构
```

## 2. `KeyboardCode` 枚举

```text
enum KeyboardCode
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
KeyboardCode 是标准库枚举
不是语言原生类型
键值数值映射由平台层负责
```

## 2.1 `Keyboard` 对象

```text
Keyboard 是标准库对象（单例）
```

```rc
void press(KeyboardCode key);
void release(KeyboardCode key);
void click(KeyboardCode key);
bool is_pressed(KeyboardCode key);
```

```text
press：
  将按键置为按下

release：
  将按键置为弹起

click：
  press + release

is_pressed：
  当前是否被按下
```

```text
Keyboard 对象操作标准库键盘输入状态
平台层向该对象注入物理键盘事件
应用也可以调用 press/release/click 模拟输入
```

```text
Keyboard 对象不是语言原生对象
不依赖 Runner/Context
```

```text
键盘不提供自由函数
输入操作只经 Keyboard 对象方法
```

## 3. 平台层

```text
keyboard 是平台标准库
```

```text
平台实现负责：
  键值映射
  键盘输入状态
```

```text
平台实现不得：
  依赖 Runner Runtime API
  依赖 Context
  改变语言语义
```

## 4. 状态

```text
模块名：keyboard
类型名：KeyboardCode
对象名：Keyboard
自由函数：无
API 细节：待定
实现：未开始
```

```text
范围未封闭
后续可添加文本输入、输入法、快捷键等
```

```text
见 stdlib/SCOPE.md
```
