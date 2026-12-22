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

## 9.3 函数值、函数指针与重载

C++ 中的普通函数名在值语境退化为函数指针；C++ 没有 RC 这种独立的内建函数值对象类型 `R(S)`。函数引用和 `std::function` 是不同的东西：

```cpp
void f(int);
void f(double);

void (*p)(int) = &f;          // 选择 f(int)
void (*q)(double) = &f;       // 选择 f(double)
auto bad = &f;                // 错误：重载集无法推断

auto explicit_q = static_cast<void(*)(int)>(&f);  // 显式目标类型

p(1);                         // C++ 允许
(*p)(1);                      // C++ 也允许

void (&ref)(int) = f;         // 函数引用，不是函数值对象
ref(1);                       // 选择 f(int)

// void(int) fv = f;          // C++ 非法：函数类型不能作为对象变量
// std::function<void(int)> fn = f; // 库层函数对象，不是语言内建函数值
```

C++ 成员指针：

```cpp
struct C {
    void m(int);
    void m(double);
};

void (C::*mp)(int) = &C::m;   // 选择 C::m(int)
C c;
(c.*mp)(1);
C* p = &c;
(p->*mp)(1);

auto bad = &C::m;             // 错误：重载集无法推断
auto explicit_mp = static_cast<void (C::*)(int)>(&C::m);
```

C++ 方法模板仍然通过成员指针取值：

```cpp
struct C {
    template<class U>
    U map(U x);
};

int (C::*mp)(int) = &C::map<int>;

template<class T>
struct Box {
    template<class U>
    U map(U x);
};

int (Box<int>::*bmp)(int) = &Box<int>::map<int>;
```

C++ 没有“方法值”对象；RC 的方法模板值直接写：

```rc
auto m = C::map<int>;
auto mp = &C::map<int>;
auto bm = Box<int>::map<double>;
auto bmp = &Box<int>::map<double>;
```

C++ 通过目标函数指针或成员指针类型选择重载；`auto` 在重载集上不能推断。C++ 没有 `C::R(S)` 这种“方法值类型”，也没有把 `C*` 作为首参的内建方法指针调用形式。

RC 的对应语法：

```text
函数值：
  R(S) f = FunctionName;       // 目标类型选择重载
  f(S);
  auto f = FunctionName;       // 只有一个候选时推断

函数指针：
  R(S)* fp = &FunctionName;    // 目标类型选择重载
  (*fp)(S);
  auto fp = &FunctionName;     // 只有一个候选时推断

方法值：
  C::R(S) m = C::Method;
  m(&obj, args...);

方法指针：
  C::R(S)* mp = &C::Method;
  (*mp)(&obj, args...);

显式选择 + auto：
  auto f = (R(S))FunctionName;
  auto fp = (R(S)*)&FunctionName;
  auto m = (C::R(S))C::Method;
  auto mp = (C::R(S)*)&C::Method;
```

```text
RC 的差异：
  C++ 函数名 → 函数指针；& 可省略
  RC 函数名 → 函数值；函数指针必须写 &
  C++ 函数指针可写 p(1) 或 (*p)(1)
  RC 函数指针只写 (*fp)(S)

  C++ 成员指针：R (C::*mp)(S)，调用 (obj.*mp)(S)
  RC 方法指针：C::R(S)*，首参 C*，调用 (*mp)(&obj, S)

C++ 与 RC 的共同点：
  目标函数类型用于选择重载
  auto 在多个重载候选中不能推断
  无目标且有多个重载 → 歧义

显式选择的差异：
  C++ 用 static_cast 到函数指针/成员指针类型
  RC 用 (R(S)) / (R(S)*) 函数类型 cast
  RC 的 cast 可配合 auto 省略左侧类型

函数模板：
  C++ 目标函数指针类型可参与模板实参推断
  RC 目标函数类型也参与；RC 目标返回类型也参与
  C++ 有函数模板偏序
  RC 不做函数模板偏序；多个模板并列 → 歧义
  默认参数不进入函数类型：函数指针调用必须给全参数（C++/RC 相同）
```

## 9.4 兼容性声明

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

