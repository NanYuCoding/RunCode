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
  (const C)::R(S) cm = C::Method;

方法指针：
  C::R(S)* mp = &C::Method;
  (const C)::R(S)* cmp = &C::Method;
  (*mp)(&obj, args...);
  (*cmp)(&const_obj, args...);

显式选择 + auto：
  auto f = (R(S))FunctionName;
  auto fp = (R(S)*)&FunctionName;
  auto m = (C::R(S))C::Method;
  auto mp = (C::R(S)*)&C::Method;
  auto cm = ((const C)::R(S))C::Method;
```

```text
RC 的差异：
  C++ 函数名 → 函数指针；& 可省略
  RC 函数名 → 函数值；函数指针必须写 &
  C++ 函数指针可写 p(1) 或 (*p)(1)
  RC 函数指针只写 (*fp)(S)

  C++ 成员指针：R (C::*mp)(S) / R (C::*mp)(S) const
  RC 方法指针：C::R(S)* / (const C)::R(S)*，调用 (*mp)(&obj / &const_obj, S)

  C++ 允许对虚方法取成员指针，调用时虚分派
  RC 允许对虚方法取方法值/指针，调用时虚分派
  RC 不允许对构造/析构/运算符/转换函数取方法值或方法指针

  调用约定：
    RC 核心语言不定义 calling convention
    编译器扩展推荐位置：STDCALL R(S) / STDCALL R(S)*
    RC 返回函数指针需括号：STDCALL (STDCALL int(int)*)(int)
    C++/MSVC 成员/函数指针：R (__stdcall *)(S)
    C++ 标准不定义 calling convention；MSVC 扩展
    编译器扩展可把约定纳入类型；RC 核心不定义其类型身份
    编译器扩展回调声明：STDCALL int f(int) / export STDCALL
    编译器扩展无捕获 lambda：STDCALL []int(int)
    C++ 标准 lambda 不表达调用约定；MSVC 以函数声明/指针为主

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

## 9.4 数值、入口、lambda 与其他差异

```text
数值：
  RC 采用 C++ 的整数提升和通常算术转换
  但不采用 C++ 的 signed overflow / divide by zero / invalid shift UB
  RC 的 signed overflow 规定为补码回绕；除零和非法移位是错误
  C++ 默认浮点字面量类型；RC 按目标类型化，无目标 double
  C++ 整数常量类型由字面量/后缀决定；RC 无后缀并支持目标范围检查
  C++ 条件允许标量真值；RC 只允许语境 bool
  RC 参数求值左到右；C++ 实参求值顺序未指定

指针：
  C++ 和 RC 的 T* 都按元素步长算术
  C++ 标准不支持 void* 算术；RC 也不支持，字节算术使用 unsigned char*
  C++ public 继承的 D*→B* 可隐式；RC 的 class/struct 指针/引用转换必须显式
  RC 仍支持 T*→const T*、非 const T*→void*、nullptr→指针、数组退化的隐式转换
  RC 不支持 const void*（const void 非法）；const (void*) 是只读 void 指针
  RC 不做隐式函数值/函数指针互换

入口：
  C++ 无源码级 script/module 种类；RC 也采用同一翻译单元/链接模型
  C++ main 由标准定义；RC 使用 int main() / int main((const char*) args...)
  C++ 顶层只允许声明/定义；RC 也不允许顶层可执行语句

lambda：
  C++ 无捕获 lambda 直接转函数指针
  RC 无捕获 lambda 转函数值 R(S)；只有 &lambda 转函数指针 R(S)*
  C++ 的 mutable/默认捕获 RC 不支持
  RC 的闭包对象没有普通 Closure* 指针

模板：
  C++ 类模板和函数模板都有偏序
  RC 只做类模板偏序；函数模板不做偏序

C 风格无类型变参：
  C++：int f(int a, ...); + va_list / va_start / va_arg(ap,T) / va_end
  RC：int f(int a, ...); + stdarg 的 VaList / va_start / va_arg<T>(ap) / va_end
  C++ 的 va_arg 是宏，RC 的 va_arg 是泛型调用语法
  C++ 的隐式 this 也允许在成员函数里用 ...；RC 只允许自由函数
  C++ 的函数模板/重载/默认参数/alias 都可用于 C 风格变参；RC 采用同一选择规则
  C++ 默认实参提升与 RC 相同：CChar/CSChar/CUChar/CShort/CUShort/CBool→CInt，CFloat→CDouble
  RC 的 C ABI 标量使用 CInt/CLong/CLongLong/CDouble 别名；C++ 直接用 C 类型，platform long 宽度不同
  x86 Windows 的 C++ 变参函数使用 cdecl；RC 裸 ... 使用同一 ABI
  C++ 的 va_arg 错类型是 UB；RC 没有运行时检查，错类型/多读是 FFI 合同破坏
  C++ 的 va_list 布局由目标 ABI 决定；RC 的 VaList 与之对齐
  C++ 的捕获 lambda/方法回调用 void* context + static thunk；RC 同样采用手工上下文回调
  编译器不自动生成捕获闭包 thunk；不存在隐式捕获 lambda/方法到裸函数指针的转换

虚方法变参：
  C++ 允许 virtual 函数带 C 风格 ...
  RC 的 T... 是类型化运行期包，不等同于 C 风格无类型 ...
  C++ override 要求参数类型列表匹配；RC 同样要求包类型/形状匹配
  C++ 默认参数不进函数类型并按静态调用点绑定；RC 采用同规则
  C++ 成员函数模板不能 virtual；RC 的 T... 不是模板

new：
  C++ new T(args...) 和 RC 相同
  C++ 分配失败抛异常；RC 是运行期错误
  C++ 有 placement new / delete[]；RC 不支持

语言包 / embed / 运行期组包 / #cmd：
  这些没有 C++ 对应物，使用 RC 自己的规则
```

```text
static：
  C++ 有顶层 static、static 成员函数和数据成员
  RC v1 不提供这三者；用 namespace/自由函数/未 export 符号替代
```

## 9.5 兼容性声明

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

