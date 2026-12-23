# RC Language Pending

> 语言版本：1。
> 只列语言原生规范未定项。
> 标准库不属于语言原生规范，见 `stdlib/PENDING.md`。

## 1. C++ 风格接口/实现分离

```text
已定：
  函数/方法/构造/析构/运算符：
    有实现体 = 定义
    = delete = 删除定义
    = 0 = 纯虚声明
    其他无实现体 = 声明
  类外定义
  声明与实现定义合并
  模板/inline 定义在 API 中可见
  type/struct/enum 可前向声明，也可完整定义
  class 可前向声明，也可完整定义
  class C; / struct S; / type T; / enum E; 可作前向声明
  class C : Base {} / struct S : Base {} 是空定义
  enum E : BaseEnum {} 是完整复制定义
  类型定义与前向声明允许顶层、namespace、顶层/namespace 模板组
  前向声明以 ; 结尾；所有类型定义不写 ;
  class/struct/enum 完整定义必须有 {}；无 {} 完整定义非法
```

```text
已定：
  class 数据成员 = 定义（布局），以 ; 结束
  变量定义以 ; 结束
  方法有实现体 = 定义，不写 ;
  方法无实现体 = 声明，以 ; 结束
  = delete = 删除定义，以 ; 结束
  = 0 = 纯虚声明，以 ; 结束
  完整定义后不得再声明/前向声明
```

```text
已定：
  无 export = 对外不可见
  实现源辅助符号的私有化由工具链保证
  语言层不再有单独 private symbol 关键字
```

## 2. 语言语法/语义

```text
语言核心没有未决语法/语义项。
```

```text
已定且见正文：
  表达式/整数常量/指针转换/方法 const/alias/参数包/lambda/embed 路径规则
  embed<T> 为 T(embed(...)) 普通构造，无编译期 T 求值
  核心函数类型 R(S) / R(S)*
  调用约定不是语言核心；编译器扩展推荐位置见 01/02
  变参函数值/指针、变参方法值/指针（首参 this）
  C 风格无类型变参 R(S, ...) / R(S, ...)*；stdarg 的 VaList/va_* 已定
  虚方法直接变参按普通调用 + 虚分派；override 同签名；纯虚/默认参数规则见 06
  main/global init/name order/language pack/static 取舍/@type 标签/宏作用域
```

```text
编译器扩展（不是语言核心）：
  STDCALL 函数声明/定义、export STDCALL、STDCALL []... 已定
  工具链仍需实现 ABI/符号修饰/平台等细节
  stdarg 的 VaList/va_* 编译器 intrinsic 与各目标 ABI
  语言包 .lang 部署/搜索路径
  见 toolchain/PENDING.md
```

## 3. 不在语言规范内的项

```text
标准库/内存库        → stdlib/
执行器/JIT/AOT       → toolchain/
文件格式/ABI         → toolchain/
实现限制             → toolchain/
缓存                 → toolchain/
命令行/构建工具      → toolchain/
```

```text
语言规范不定义：
  标准库 API
  分配器
  标准库全局状态
  Runner/Context
```

## 4. 待定结论

```text
语言核心没有待定项。
调用约定扩展（含 RC 自写回调/导出）与语言包部署路径移至 toolchain/PENDING.md。
```

```text
标准库待定项不属于语言原生规范
实现限制待定项不属于语言语义
```
