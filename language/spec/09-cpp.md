# 9. 与 C++ 的关系

## 9.1 参考项目

本规范采用 [C++ Core Guidelines](https://github.com/isocpp/CppCoreGuidelines)（[渲染版](https://isocpp.github.io/CppCoreGuidelines/)）的规则卡表达方式：**设计理由、示例、反例、检查**。这不意味着 RC 继承 C++ 标准；RC 的语义以本规范为准。

```text
参考的是：
  规则的写法
  设计理由优先于语法罗列
  示例/反例成对
  检查方式可执行

不参考的是：
  C++ 标准的具体语义
  C++ 的标准库
  C++ 的实现定义行为
  C++ 的 ABI
```

## 9.2 关键差异

```text
RC 的 struct 不是 C++ 的“默认 public 的 class”
  struct 纯数据；class 有行为
  struct 无构造/析构/方法/成员运算符

RC 的 class 不要求 vptr
  不写 virtual 是值类型
  virtual 才引入 vptr/vtable

RC 的 enum 没有 enum class/struct
  只有 enum Name [(整型)] [: BaseEnum]

RC 的数组类型前置
  int[3] a; 合法
  int a[3]; 非法

RC 的数字字面量无后缀
  1.0f / 1UL 非法
  需要宽度时写声明类型或显式转换

RC 没有 #include / #elif / defined
  import 是声明关键字
  条件指令写 #else if

RC 的 null 与 nullptr 不互换
  null 是普通零值
  nullptr 只用于指针

RC 的默认参数可以出现在任意形参位置
  空位用 f(, x) 表达
  C++ 只允许尾随默认参数

RC 的 T&& 只用于参数/返回
  不支持 T&& 变量/std::forward

RC 没有：
  多继承/虚继承
  friend
  嵌套类型
  模板概念/CTAD/模板别名
  template 显式实例化
  enum class
  long double / long long / short int / long int
  块注释
  delete[]
```

## 9.3 兼容性声明

```text
RC 不承诺 C++ 源码兼容
符合 C++ 的写法不一定是合法 RC
合法 RC 不一定是合法 C++
```

```text
RC 的 ABI/格式/目标代码由 toolchain 定义
本语言规范不定义 ABI/格式
```

---

