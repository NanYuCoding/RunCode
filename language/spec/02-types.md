# 2. 类型系统

## 2.1 设计目标

```text
类型身份由声明决定，不由布局相同决定
标量有固定宽度/对齐
引用是别名；指针是地址
数组定长；无动态数组
支持函数、组、包和模板
转换分级明确；窄化必须显式
```

## 2.2 标量

**设计意图**：标量宽度与 ABI 直接相关，必须在语言层固定；不存在平台相关的 `int` 宽度。

**规则 RC-TYP-01**

```text
宽度/对齐：
  bool 1/1
  char 1/1（有符号）
  short 2/2
  int 4/4
  long 8/8
  float 4/4
  double 8/8

signed/unsigned：
  有符号/无符号变体
  signed 是默认
  unsigned 只能用于整型
```

```text
short/long 是一等类型
short int / long int / int short / int long 非法
long long / unsigned long long 非法
long double 非法
```

**用法**

```rc
bool ok = true;
char c = 'A';
short s = 1;
int i = 2;
long n = 3;
float f = 1.5;
double d = 1.5;
unsigned int u = 4;
```

**反例**

```rc
long int x;        // 非法
long long y;       // 非法
long double z;     // 非法
unsigned float f;  // 非法：unsigned 只能用于整型
```

**检查**

```text
标量宽度不可由实现改变
bool 不可作数组长度/索引
INT_MIN / -1、INT_MIN % -1 是运行期错误
```

## 2.3 数组

**设计意图**：数组是定长连续对象；不提供动态数组，动态容器由标准库提供。数组符必须跟随类型，避免 C 风格声明的歧义。

**规则 RC-TYP-02**

```rc
int[3] a;
int[] b = { 1, 2, 3 };
int[][2] m = { {1, 2}, {3, 4} };
```

```text
数组符写在类型名之后、变量名之前
int a[3] / int b[] 非法
数组是定长对象
只有第一维可用 [] 推断
内层维度必须固定
不存在动态数组
```

```text
数组退化：
  T[N] → T*
  T[N][M] → T[M]*
  只退一层
  sizeof / & / typeof / 数组引用绑定 / 字符串初始化 char[N] 时不退化
```

**用法**

```rc
int[3] a = { 1, 2, 3 };

int[] b = { 1, 2, 3 };          // N = 3
int[] c = { [2] = 1 };          // N = 3

for (int i = 0; i < 3; i++) {
    a[i] = i;
}
```

**反例**

```rc
int a[3];          // 非法：数组符不能跟随变量名
int b[3];          // 非法
```

**检查**

```text
数组长度必须是编译期正整型常量
bool 不可作长度/索引
超出边界 → 未定义行为
```

## 2.4 指针、引用与 `nullptr`

**设计意图**：指针是地址，引用是别名；引用本身不可为空、不可重新绑定。`->` 显式区分指针访问，不自动解引用。

**规则 RC-TYP-03**

```text
T*          普通指针
const T*    指针 → const T
const (T*)  const 指针 → T
T&          引用
T&&         右值引用，只用于参数/返回类型
```

```text
引用折叠：
  T& &    → T&
  T& &&   → T&
  T&& &   → T&
  T&& &&  → T&&

有任一 & → &
全部 && → &&

T&& 变量仍禁止
折叠后仍是单层引用
不存在“引用的引用”对象
T& const 非法
```

```text
成员访问：
  值/引用：obj.member
  指针：p->member
  解引用后：(*p).member

p->m 是指针访问指向类型成员的唯一隐式写法
取消“指针也能用 .”的自动解引用
p.m 编译错误
obj->m 编译错误
(*p).m 合法
this->m 合法
类内裸 m 等价 this->m
-> 只用于对象指针，不用于函数指针
链式：p->next->value
operator-> 必须成员
```

```text
nullptr：
  空指针
  只用于指针

void*：
  指向 void 的对象指针
  不可解引用
  不可参与指针算术
  字节算术使用 unsigned char*

null：
  普通零值
  不能用于指针
```

**用法**

```rc
int x = 1;
int& r = x;
int* p = nullptr;
const int* q = &x;

r = 2;             // x == 2
p = &x;
p->value = 3;
```

**反例**

```rc
int& r;             // 引用必须初始化
int&& r3 = x;       // T&& 变量禁止
int* p = null;      // null 不能用于指针
```

```text
int& & r2 = x;      // 合法：折叠为 int&
int&&& r3 = x;      // 合法：折叠为 int&
```

**检查**

```text
引用的目标必须有效
nullptr 只转换到指针
const 不得隐式丢弃
```

## 2.5 函数类型、组类型、包

**设计意图**：函数是一等类型；组是固定顺序的结构化值；包用于编译期/运行期变参。

**规则 RC-TYP-04**

```text
RC 核心函数类型：
  R(Args...)
  R(Args...)*
  C 风格无类型变参：R(S, ...) / R(S, ...)*

调用约定（编译器扩展，推荐写法）：
  CONV R(Args...)
  CONV R(Args...)*
  CONV R(T...)
  CONV R(T...)*

  CONV = DEFAULT / CDECL / STDCALL / FASTCALL / WIN64 / SYSV64
  无前缀等价 DEFAULT
  DEFAULT 可显式写出
  不是 RC 核心类型
  编译器扩展可定义约定类型身份/兼容性
  不同约定不互转（推荐）
  只用于函数值/函数指针
  方法值/指针没有 convention 前缀
  无前缀 lambda 只能转默认约定
  空捕获 lambda 可带编译器扩展约定前缀
  捕获 lambda 不能带约定

函数值：
  R(Args...)
函数指针：
  R(Args...)*
变参函数值：
  R(T...)
变参函数指针：
  R(T...)*

函数值/函数指针：
  R(S) f = FunctionName;       // 函数值
  f(S)                         // 函数值调用

  R(S)* fp = &FunctionName;    // 函数指针
  (*fp)(S)                     // 函数指针调用

  函数名作为值 → 函数值
  函数指针必须写 &
  函数值不能隐式转成函数指针
  函数指针不能直接 f(S) 调用

方法值：
  C::R(Args...)
方法指针：
  C::R(Args...)*
const 方法值：
  (const C)::R(Args...)
const 方法指针：
  (const C)::R(Args...)*
变参方法值：
  C::R(T...)
变参方法指针：
  C::R(T...)*
变参 const 方法值：
  (const C)::R(T...)
变参 const 方法指针：
  (const C)::R(T...)*

  变参方法值/指针与函数值/指针同形，首参是 this
  方法值/指针的 C 可以是类模板具体实例，如 Box<int>
  模板类的方法模板写 Box<int>::R(S) / Box<int>::R(S)*
  模板函数/方法模板取值见 03 §3.9.1
```

```text
方法值/方法指针：
  C::m → 非 const 方法值
  &C::m → 非 const 方法指针
  const 方法值：(const C)::R(S)
  const 方法指针：(const C)::R(S)*
  调用：mv(&obj, args...) / (*mp)(&obj, args...)
  首参是 this（C*）

  const 方法：
    this 为 const C*
    首参为 const C*
    调用 m(&const_obj, args...)

  退化：
    C::R(S)          → R(C*, S)
    C::R(S)*         → R(C*, S)*
    (const C)::R(S)  → R(const C*, S)
    (const C)::R(S)* → R(const C*, S)*
    变参方法值/指针按同形退化，只在前补 C* / const C*
  退化后丢失方法/owner 类型信息
  退化前后对应调用的写法相同
  退化单向；函数值/函数指针不能转回方法值/方法指针
  不支持 C++ C::* 成员指针
  不支持 .* / ->*
```

```text
(R)(Args...) 括号用于返回类型消歧
调用约定前缀放在返回类型括号前：
  CONV (R)(Args...)
  STDCALL (STDCALL int(int)*)(int)
(T) 单类型不是组
(T1, T2) 2 个以上才是组类型
```

```rc
int(int) f;                 // 函数(int) -> int
int(int)* fp;               // 函数指针
(int(int)*)(int) g;         // 函数(int) -> int(int)*
(int(int)*)(int)* gp;       // 指向 g 的指针
(int[3]*)(int) h;           // 函数(int) -> int[3]*

STDCALL int(int) sf;        // STDCALL 函数(int) -> int
STDCALL int(int)* sfp;      // STDCALL 函数指针
STDCALL (STDCALL int(int)*)(int) sfp2; // STDCALL 函数(int) -> STDCALL int(int)*
STDCALL (STDCALL int(int)*)(int)* sfp3; // 指向 sfp2 的指针
```

```text
组类型：
  (T1, T2)
  2 个以上才是组类型
  组是 structural 值类型
  有固定顺序/宽度
  不支持方法/继承/虚函数
  不进 C ABI
  可嵌套
```

```text
组布局：
  成员按声明顺序
  成员自然对齐并插入 padding
  总大小按最大 align 取整
  空组/单成员组非法
  组包 stride 含组 padding
  组包与平坦包是不同类别
```

```text
运行期参数包：
  T... args                     平坦参数包
  (T1, T2, ...)... args         组参数包
  ... 是唯一变参标记
  变参必须是最后一个参数
  一个函数最多一组运行期变参
  函数、方法、构造函数使用同一套语法
  签名只写类型包：R(T...)
  参数声明才带名字：T... args
  变参方法值/指针与函数值/指针同形，首参 this
  虚方法直接变参：按普通方法调用 + 虚分派
  this 是隐式接收者，不写进源码参数表
  析构函数无参数，不能带包
  args[i]                      第 i 个元素
  args[i] 是 T / 第 i 个组值
  args[i][j]                   组值成员；j 必须编译期常量
  countof(args)                元素数/组数；运行期值
  组值调用实参写 (v1, v2)
  组类型可嵌套；组包元素本身可以是组值
  组内禁止再放运行期包
  组值不自动平坦展开
  空包/空变参合法
  不做隐式转换

C 风格无类型变参（stdarg）：
  R(S, ...)
  R(S, ...)*
  S 是至少一个固定参数
  ... 无名字、必须最后、最多一个
  不支持 R(...) 这种没有固定参数的形式
  没有 args / countof / 下标
  只用于自由函数；方法/构造/析构不使用
  与 T... / (T1,T2)... 互斥
  C ABI；x86 Windows 使用 cdecl
  x86 Windows 不能与 STDCALL/FASTCALL 组合
  访问通过 stdarg：VaList / va_start / va_arg<T> / va_end / va_copy

编译期类型包：
  T...                         类型参数包
  T args...                    函数参数包
  args...                      包展开
  countof(args)                编译期数量
```

```text
模板值参数包：
  (T1, T2) P...                成组值参数包
  (T1, T2)... P                平坦值参数包

  组包：P[i] 是组值，countof(P) = 组数
  平坦包：P[i] 是平坦成员，countof(P) = 平坦数
  一个模板参数列表最多一个包，必须最后
  组包/平坦包不互转
  空包合法
```

**用法**

```rc
int add(int a, int b) { return a + b; }

int(int) f = add;
int(int)* fp = &add;

f(1, 2);
(*fp)(1, 2);

using Pair (int, bool);
Pair p = (1, true);
```

**反例**

```rc
int a[3];              // 非法：数组符顺序
int x = (1);           // (1) 不是组值
```

**检查**

```text
函数类型必须完整
组类型不得有方法/继承/虚函数
包必须最后且每列表一包
```

## 2.6 枚举

**设计意图**：枚举是限定作用域、可指定整数底层和基枚举的名义类型；没有 `enum class`/`enum struct`，避免重复模型。

**规则 RC-TYP-05**

```rc
enum Name {
  A,
  B
}

enum Name(int) {
  A,
  B
}

enum Name : BaseEnum {
  C
}

enum Name(int) : BaseEnum {
  C
}
```

```text
唯一形式：
  enum Name [(整型)] [: BaseEnum] { ... }
  enum Name : BaseEnum {}
  enum Name;                    // 前向声明，不完整类型

空体（带 : BaseEnum）= 复制基枚举成员，无新增
enum Name; = 前向声明，不完整类型
前向声明没有成员/值/底层布局
前向 enum 的底层在完整定义时确定
BaseEnum 必须完整
完整定义必须补上
没有 enum class / enum struct
没有匿名 enum
完整定义中 (整型) 可省略，默认 int
(整型) 只能是整型标量
: BaseEnum 继承成员与底层
```

```text
成员只能 Name::A 访问
不能 using Name::A
派生与基枚举互转必须显式
枚举可隐式退化为底层整型
整数 → 枚举必须显式
位运算按整数转换，结果是整数
派生枚举与基枚举的类型描述符不同
BaseEnum 必须完整
前向 enum 没有底层布局；底层在完整定义时确定
sizeof(enum) = sizeof(底层)
```

**用法**

```rc
enum Color {
    Red,
    Green,
    Blue
}

Color c = Color::Red;
int x = c;                 // 退化为底层整数
Color d = (Color)x;        // 显式转回
```

**反例**

```rc
enum class E { A }        // 不支持
enum E : int* {}          // 基不是 enum
enum E(float) { A }       // 非整型底层
```

**检查**

```text
枚举值必须由底层类型表示
未知/重复成员 → 编译错误
成员不得注入外层
```

## 2.7 `type` nominal 定义

**设计意图**：`type` 创建一个新的名义类型，但继承底层类型的布局/ABI；它不同于 `struct`/`class`，不引入成员、方法、构造、析构。

**规则 RC-TYP-06**

```rc
type UserID int
type UserID2 UserID
type Handle void*
type Callback int(int)*
type Buffer char[16]
type Matrix int[4][4]
```

```text
type Name;          // 前向声明，不完整类型
type Name Base     // 完整定义
```

```text
Base 允许：
  标量
  指针
  函数指针
  方法指针
  定长数组（元素递归满足）
  已有 type

Base 必须完整：前向 type 不能作为 Base

Base 禁止：
  struct
  enum
  class
  引用
  void
  含 struct/enum/class 元素的数组
  非定长数组
```

```text
Name：
  是新 nominal 类型
  布局/对齐继承 Base
  与 Base 必须显式转换
  不新增构造/析构/方法/运算符
  不自动转发 Base 的特殊成员
```

**用法**

```rc
type UserID int

UserID id = (UserID)42;
int n = (int)id;
```

**反例**

```rc
type BadStruct Point       // struct 不能作 Base
type BadEnum E             // enum 不能作 Base
type BadClass C            // class 不能作 Base
type BadRef int&           // 引用不能作 Base
type BadVoid void          // void 不能作 Base
```

**检查**

```text
type 只能出现在类型/声明位置
Base 规则递归检查
Base 必须完整
type 不产生成员/方法
```

## 2.8 `struct` 与 `class` 的类型身份

**设计意图**：struct 是纯数据，class 是带行为对象；两者都是 nominal 类型。class、struct、type、enum 都可以前向声明为不完整类型。

**规则 RC-TYP-07**

```rc
struct Point {
    int x;
    int y;
}

class Worker {
    int id;
    public {
        Worker(int id);
        ~Worker();
        int run(int a);
    }
}
```

```text
class C;                 // 前向声明，不完整类型
struct S;                // 前向声明，不完整类型
type T;                  // 前向声明，不完整类型
enum E;                  // 前向声明，不完整类型
class C : Base {}        // 完整空派生定义
struct S : Base {}       // 完整空派生定义
enum E : BaseEnum {}     // 完整复制定义
```

```text
class / struct / type / enum：
  可以前向声明
  前向声明是不完整类型
  完整定义可以后补
  同一作用域只允许一个完整定义
```

```text
struct：
  纯数据
  仅字段
  无方法/构造/析构
  无成员运算符
  单继承，基类必须是 struct
  值语义

class：
  字段、方法、构造、析构、运算符
  单继承
  无 vptr 要求时仍是值类型
  virtual 引入 vptr/vtable
```

**用法**

```rc
struct Point {
    int x;
    int y;
}

Point p = { 1, 2 };
```

```rc
class Counter {
    int value;
    public {
        Counter(int initial);
        void increment();
        int get();
    }
}

Counter::Counter(int initial) { value = initial; }
void Counter::increment() { value = value + 1; }
int Counter::get() { return value; }
```

**反例**

```rc
struct S {
    S();                // 非法：struct 不有构造
    void m();           // 非法：struct 不有方法
}
```

**检查**

```text
struct/type 不得有成员运算符
struct 不得有方法/构造/析构
class/struct/type/enum 前向声明只能作为不完整类型使用
不完整类型不能按值定义对象、字段、数组、基类
class/struct 基类必须完整
```

## 2.9 `const`

**设计意图**：`const` 修饰紧随其后的完整类型表达式；位置决定 const 作用于指针还是指向对象。禁止尾随 `const`，避免 C++ 风格歧义。

**规则 RC-TYP-08**

```rc
const char* p;          // 指针 → const char
const (char*) q;        // const 指针 → char
const (const char*) r;  // const 指针 → const char
```

```text
const 修饰其后的完整类型表达式
const 重复 → 错误
const 不自动等于编译期常量
只有初始化器是编译期常量时，const 才可用于长度/索引

非法：
  char* const p;          // 末尾 const
  char const* p;          // const 夹在中间
  const const char* p;    // 同层重复 const
  const (const char)* p;  // 同层重复 const（不是 const 指针）
  const void;             // void 没有可读对象，不能 const
  const void*;            // 指向 const void；const void 非法

方法 const 写在参数表后
不属于类型后缀
```

```text
void 本身不可读：
  void 不能作对象、不能 const
  void* 合法（指向 void 的指针）
  const (void*) 合法（只读 void 指针）
```

**用法**

```rc
const int n = 3;
int[n] a;
```

**反例**

```rc
char* const p;        // 非法
char const* p;        // 非法
```

**检查**

```text
重复 const 必须诊断
const 不得隐式丢弃
const 字段不可写
```

## 2.10 转换与重载

**设计意图**：所有转换有明确等级；窄化必须显式；重载候选必须唯一最优。允许的等级是精确、宽化、值切片、用户定义转换。

**规则 RC-TYP-09**

```text
允许：
  宽化
  显式窄化
  值切片
  指针/引用显式转换
  类层次转换
  运算符重载转换
  用户定义构造/转换

禁止：
  隐式窄化
  隐式丢弃 const
  隐式 class → struct 切片
  隐式不相关指针转换
  隐式组转换
```

```text
隐式指针转换：
  nullptr → 任意指针类型
  T* → const T*
  非 const T* → void*
  T[N] → T*         数组退化
  函数名 → 函数值，&函数名 → 函数指针
  class 派生* → 基* 不做隐式转换（06 要求显式）

显式指针转换：
  void* → T*
  const T* → T*
  不相关对象指针
  class 基/派生指针
  整数 ↔ 对象指针
  函数值/函数指针 → void*
  void* → 函数指针
  不隐式做函数值↔函数指针转换
  不隐式做方法指针转换
```

```text
整数提升：
  char / short / unsigned char / unsigned short → int
  int / unsigned int / long / unsigned long 保持
  enum 先退化为底层整型，再提升
  bool 不参与算术，不提升为 int
  type 不参与隐式算术转换

通常算术转换：
  一侧 double → double
  否则一侧 float → float
  否则对整数做整数提升
  同符号性：rank 高者胜
  不同符号性：
    unsigned rank ≥ signed rank → unsigned
    signed rank 更高且能表示全部 unsigned 值 → signed
    否则 → signed 的无符号对应类型
  不允许 uint 与整数混合时静默按 signed 处理

显式数值转换：
  浮点 → 整数：向零截断；NaN/越界 → 运行期错误
  整数 → 浮点：按目标 IEEE 舍入
  窄化整数：按目标宽度截断后解释
  溢出/误差规则见 04 §4.10
```

```text
浮点字面量：
  无固有宽度
  唯一目标类型上下文按目标 float/double 检查/舍入
  无目标 → double
  auto → double
  目标类型化不是隐式窄化
  目标推断只作用于字面量本身
```

```text
组类型转换：
  目标组类型显式转换：(T1,T2)src
  也可逐成员显式转换构造
  必须保持组数/组宽/顺序
  逐成员递归转换
  对应成员位宽不一致合法但不建议
  不支持 (bool)[0] 简写
```

```text
转换函数：
  class 成员：R operator() const
  struct 自由：R operator(S)
  目标 R 属于转换函数身份
  多个转换函数可以有不同目标 R
  相同 source/target 只能有一个
  一个转换序列最多一次用户定义转换
  不得 A → B → C 链式
  explicit 不参与签名
  不能同时声明 explicit 与隐式版本
```

```text
重载选择：
  精确匹配
  宽化
  值切片
  用户定义转换

最优候选唯一才可调用
并列最优 → 歧义
无可行候选 → 未解析
模板与非模板：非模板优先；模板按普通候选排序
```

**用法**

```rc
int x = (int)someLong;      // 显式窄化
int y = 1;                  // 常量范围检查
Base b = derived;           // 值切片
```

**反例**

```rc
char c = 300;               // 窄化，运行期常量超范围
bool b = 1 && true;         // 逻辑运算前必须转 bool
```

**检查**

```text
窄化必须显式
const 丢弃必须显式
重载歧义必须拒绝
```

## 2.11 `sizeof`、`countof`、`alignof`

**设计意图**：把类型大小、元素数量和布局对齐统一为编译期查询；`countof` 不展开包，避免把“包”误当作数组。

**规则 RC-TYP-10**

```text
sizeof(T)     → 类型布局字节数，编译期常量
sizeof(expr)  → 值/对象字节数
countof(x)    → 数量，编译期常量或运行期值
alignof(T)    → 对齐，编译期常量
alignof(expr) → 对齐，编译期常量
```

```text
sizeof：
  标量按类型宽度
  指针/引用按目标指针
  数组 = 元素数 × 元素宽度
  struct/class 按布局
  void/函数/不完整类型非法

countof：
  数组 = 最外层元素数
  字符串字面量 = 含 NUL 的 char[N]
  组 = 组宽
  包 = 元素数
  标量/struct/class = 1
  只数当前层
  不展开包
  编译期类型包：编译期值
  运行期参数包：运行期值
  组包：countof(P) = 组数
  平坦包：countof(P) = 平坦成员数

sizeof/alignof：
  标量按自然对齐
  指针/引用按目标指针
  数组按元素
  struct/class 取最大成员
  空 struct = 1
  enum/type 按底层
  void/函数/不完整类型非法

sizeof(T...) → unsigned long[N]   // 仅类型参数包
countof(pack...) → unsigned long[N] // 逐成员数量
```

```text
sizeof/alignof 结果是 unsigned long 编译期常量
countof 单值结果是 unsigned long
countof(pack...) 的逐成员结果元素类型是 unsigned long
sizeof/countof 可作为数组长度
```

**用法**

```rc
unsigned long x = sizeof(int);       // 4
int[3] arr = { 1, 2, 3 };
unsigned long n = countof(arr);      // 3
unsigned long a = alignof(double);   // 8
```

**反例**

```rc
sizeof(void);           // 非法
sizeof(function);       // 非法
countof(T...);          // 结果规则由包形式决定，不误解为展开
```

**检查**

```text
sizeof/alignof 必须为编译期常量
countof(string) 包含 NUL
countof 本身不展开包
countof(pack...) 的元素类型必须是 unsigned long，不是 int
countof 单值结果也必须是 unsigned long
```

## 2.12 `typeof` 与 `typecast`

**设计意图**：`typeof` 只返回运行期类型描述符指针；`TypeInfo` 由 `typeinfo` 标准库封装；`typecast` 做运行期安全转型。`typeid` 不再是原生类型或关键字。

**规则 RC-TYP-11**

```text
typeof(类型) → const (void*)
  返回该类型的运行期类型描述符指针
  合法类型的结果非空
  描述符数据结构由 typeinfo 标准库定义
  语言不读取、不定义描述符内部布局

typeof<TypeInfo>(类型) = TypeInfo(typeof(类型))
  运行期构造 TypeInfo
  构造签名：TypeInfo(const (void*))
  需要 import <typeinfo> 且 TypeInfo 可见

不提供其它 typeof<T> 形式
typeid 不是关键字
typeid 不是内建类型
```

```text
typeinfo 标准库定义：
  TypeInfo(const (void*))
  TypeInfo* TypeInfo::From(const (void*))

  名称、基类、字段等数据结构属于 typeinfo 库
  描述符字段与布局由 typeinfo ABI 定义
  编译器/运行时/装载器必须生成并归一化符合该 ABI 的描述符
  语言层只提供 const (void*) 描述符指针
```

```text
不完整类型：
  typeof(不完整类型) 返回不完整描述符
  描述符带 INCOMPLETE 标记
  TypeInfo 构造可以成功
  size/align/字段/基类等查询必须报告不可用
  完整定义加载后由装载器合并为完整描述符
```

```text
typecast<T>(p)：
  p 必须是完整的多态 class 指针
  T 是完整 class 或 void
  返回 T*，失败返回 nullptr
  只做指针，不做值/引用
  使用 vtable 的类型描述符指针检查
  不依赖 TypeInfo 标准库类型
  空源返回 nullptr
```

```text
描述符指针类型：
  const (void*) = 只读 void 指针（const 指针）
  const void*   = 指向 const void 的指针；非法（const void 非法）

  typeof / TypeInfo 使用 const (void*)
  vtable[-1] 使用 const (void*)
  描述符内容只读由 typeinfo ABI 约束，不由 const (void*) 类型表达
```

```text
typeof 只取静态类型
不自动改变多态分派
```

**用法**

```rc
import <typeinfo>

const (void*) desc = typeof(Point);
TypeInfo* ti = TypeInfo::From(typeof(Point));
TypeInfo value = typeof<TypeInfo>(Point);

Derived* d = typecast<Derived>(base);
void* most = typecast<void>(base);
```

**反例**

```rc
TypeInfo* ti = typeof(Point);           // void* 不能隐式转 TypeInfo*
Derived* d = typecast<Derived>(value);  // 源必须是指针
```

```rc
typeid id = 0;                          // typeid 不是关键字/类型
```

**检查**

```text
typeof(类型) 的结果类型是 const (void*)
typeof<TypeInfo>(类型) = TypeInfo(typeof(类型))
typeof<TypeInfo>(类型) 使用 TypeInfo(const (void*)) 构造函数
typeof<TypeInfo> 需要 TypeInfo 可见
不提供 typeof<T> 的通用形式
typeof(不完整类型) 返回 INCOMPLETE 描述符
TypeInfo 对不完整类型布局查询必须报告不可用
typecast 源必须是完整的多态 class；目标 class 必须完整；目标可为 void
typecast 失败返回 nullptr
typeid 不再是关键字或内建类型
描述符在跨模块装载时必须归一化
```

