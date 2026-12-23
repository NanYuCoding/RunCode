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
待定：
  1. RC 自写非默认约定函数/导出
     #cmd 函数值已由 CONV 函数类型解决
     RC 函数声明/定义/export 尚无调用约定前缀
     因此还不能把 RC 自写函数作为非默认约定回调

  2. 语言包文件搜索与部署
     .lang 的 JSON 语义已定；找包路径/安装位置属于工具链
```

```text
已定且见正文：
  表达式/整数常量/指针转换/方法 const/alias/参数包/lambda/embed 路径规则
  embed<T> 为 T(embed(...)) 普通构造，无编译期 T 求值
  函数类型前缀 CONV R(S) / CONV R(S)*；#cmd 非默认函数值已支持
  变参函数值/指针、变参方法值/指针（首参 this）
  虚方法直接变参按普通调用 + 虚分派；override 同签名；纯虚/默认参数规则见 06
  main/global init/name order/language pack/static 取舍/@type 标签/宏作用域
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
语言层尚有 2 项待定：RC 自写非默认约定函数/导出、语言包部署路径。
其余 v1 语言语法/语义已按正文固定；embed<T> 已降为普通构造，虚方法直接变参已允许，
#cmd 非默认函数值已由 CONV 函数类型支持。
```

```text
标准库待定项不属于语言原生规范
实现限制待定项不属于语言语义
```
