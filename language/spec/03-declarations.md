# 3. 声明、函数与模板

## 3.1 声明与定义

**设计意图**：声明只暴露名字和签名；定义提供布局或实现。API 文件只放声明和可见定义，实现文件提供定义。C++ 风格分离使实现源可替换。

**规则 RC-DEC-01**

```text
type/struct/enum 可以前向声明，也可以完整定义
class 可以前向声明，也可以完整定义
class C; / struct S; / type T; / enum E; → 前向声明，不完整类型
函数/方法/构造/析构/运算符：
  有实现体 → 定义
  = delete → 删除定义
  = 0 → 纯虚声明
  无实现体且无上述说明符 → 声明
```

```text
type T underlying        → 定义（type 特例：无 {}）
struct S { ... }          → 定义
class C { ... }           → 定义
enum E { ... }            → 定义
R f(Args...) { ... }      → 定义
R f(Args...);             → 声明
R f(Args...) = 0;         → 纯虚声明
C(const C&) = delete;     → 删除定义

class 数据成员             → 定义（布局，以 ; 结束）
class 方法/构造/析构/运算符：
  有实现体                → 定义（不写 ;）
  = delete                → 删除定义（以 ; 结束）
  = 0                     → 纯虚声明（以 ; 结束）
  其他无实现体            → 声明（以 ; 结束）
```

```text
结尾、空体与位置规则：
  类型定义：
    class/struct/enum 的定义必须有 {}
      class C { ... } / struct S { ... } / enum E { ... }
      class C : Base {} / struct S : Base {} / enum E : BaseEnum {}
    空完整定义也必须写 {}
      无 {} 的 class/struct/enum“完整定义”非法
    type 是唯一无 {} 的类型定义特例
      type T Base
    所有类型定义都不写 ;

  前向声明：
    class C; / struct S; / type T; / enum E;
    必须写 ; 结束

  类型定义与前向声明：
    允许位置：
      顶层
      namespace
      顶层/namespace 上的 template<...> { ... } 组
    不允许：
      函数体/方法体/类型体/块内
      类内方法模板组内（仍禁止嵌套类型）
```

```text
结尾规则适用对象：
  不写 ;：
    类型定义（class/struct/enum/type）
    有实现体的函数/方法/构造/析构/运算符定义

  必须以 ; 结束：
    函数/方法/构造/析构/运算符声明
    变量定义
    数据成员定义
    = delete 删除定义
    = 0 纯虚声明
```

```text
声明/定义顺序：
  同一实体：
    声明可以多次，但必须全部在完整定义之前
    只有一次完整定义
    完整定义之后不得再声明/前向声明
    定义后重复声明 → 错误

  先声明后定义 → 合法
  定义后重复声明 → 错误

  同一个模板的偏特化/显式全特化是独立特化实体
    不算主模板的重复声明
```

```text
不透明/前向类型：
  class C;                   → 合法（前向声明，不完整类型）
  struct S;                  → 合法（前向声明，不完整类型）
  type T;                    → 合法（前向声明，不完整类型）
  enum E;                    → 合法（前向声明，不完整类型）
  class C : Base {}          → 完整空派生定义，不是前向声明
  struct S : Base {}         → 完整空派生定义，不是前向声明
  enum E : BaseEnum {}       → 完整复制定义，不是前向声明
```

```text
不完整类型：
  总原则：
    需要布局、底层、成员或基类信息时，类型必须完整
    仅指针/引用等不要求这些信息的位置可使用不完整类型

  可以：
    作为指针目标
    作为引用目标
    出现在只要求指针/引用的函数声明中
    typeof（返回不完整描述符）
    export 声明
    模板中只以指针/引用方式使用类型参数
    using 别名指向不完整类型

  不可以：
    按值定义对象
    作为字段
    作为数组元素
    作为 class/struct 基类
    作为 type 的 Base
    作为 enum 的 BaseEnum
    按值作为函数参数或返回值
    sizeof / alignof / countof
    new / delete
    typecast
    模板实例化中需要布局/底层/成员/基类

  完成：
    同一作用域可以多次前向声明
    只允许一个完整定义
    完整定义必须与之前的前向声明一致
    type 完成时仍受 type Base 规则限制
    enum 完成时必须与之前的前向声明一致
```

**用法**

```text
api.rc:
  class Counter {
      int value;
      Counter();
      void increment();
      int get();
  }

src.rc:
  import "api.rc"
  Counter::Counter() { value = 0; }
  void Counter::increment() { value = value + 1; }
  int Counter::get() { return value; }
```

```rc
// 四类均可前向声明
class C;
struct S;
type T;
enum E;

// 后续完整定义
class C { int x; }
struct S { int x; }
type T int
enum E { A, B }

// 顶层/namespace 模板组内也允许类型定义
template<T> {
    class Box { T value; }
    struct Pair { T first; }
    type Ptr T*
    enum Kind { A, B }
}

// 只可先作不完整使用
C* pc;
S* ps;
T* pt;
E* pe;
```

**反例**

```rc
struct S;
S s;                    // 非法：按值定义不完整类型
struct X { S s; }      // 非法：字段不能是不完整类型
S[3] arr;              // 非法：数组元素不能是不完整类型
sizeof(S);             // 非法：不完整类型无布局

type T;
type U T              // 非法：type 的 Base 必须完整
enum E;
enum F : E {}         // 非法：enum 的 BaseEnum 必须完整

class C : Base {}     // 完整空定义，不是前向声明
struct S : Base {}    // 完整空定义，不是前向声明
enum E : BaseEnum {}  // 完整复制定义，不是前向声明

class D {}
class D;              // 非法：完整定义后不得再声明
int g() {}
int g();              // 非法：完整定义后不得再声明
```

```text
名称可见顺序：
  不进行隐式前向提升
  顶层/namespace：
    函数、变量、类型使用前必须有声明
    相互递归/先调用后定义必须写显式前向声明
  class/struct：
    成员名在整个类体内可见
    成员函数体内可见完整类
  局部：
    变量/函数名先声明后使用
  using / import：
    在声明位置生效，不前向、不提升
  类型/函数模板：
    按组内与声明位置解析
  类成员函数定义在类外：
    类内声明先行
```

**检查**

```text
声明和定义的签名必须匹配
同一实体不得有多个定义
同一实体完整定义后不得再声明/前向声明
= delete 是删除定义，以 ; 结束
= 0 是纯虚声明，以 ; 结束
无定义的声明只有在链接时使用才报未定义
前向声明只产生不完整类型
需要布局/底层/成员/基类时必须完整
仅指针/引用等可使用不完整类型
不完整类型不能按值定义对象/字段/数组/基类
不完整类型不能 sizeof/alignof/countof/new/delete/typecast
不完整类型不能作为 type Base 或 enum BaseEnum
模板实例化需要布局/底层/成员/基类时实参必须完整
类型定义与前向声明允许顶层、namespace、顶层/namespace 模板组
类内方法模板组内仍禁止嵌套类型定义
所有类型定义都不写 ;；前向声明必须写 ;
class/struct/enum 完整定义必须有 {}；无 {} 的完整定义非法
```

## 3.2 变量与常量

**设计意图**：`const` 是只读，不是编译期常量；只有初始化器是编译期常量表达式时才可用于数组长度/索引。`static` 只用于局部变量，是执行上下文级存储。

**规则 RC-DEC-02**

```rc
int x = 1;
const int n = 3;
static int counter = 0;
```

```text
const：
  只读
  不自动等于编译期常量

static：
  只用于局部变量
  顶层 static 已移除
  每个执行上下文一份
  零初始化
  带初始化器时首次执行到声明时初始化一次
  生命周期到执行上下文/进程退出
  逆初始化顺序析构
  不能修饰函数/成员/参数/类型
  不能是引用/void
  数组必须定长
  书写顺序：static [const]* <类型表达式> name
```

**用法**

```rc
const int n = 3;
int[n] a;

static int counter = 0;
counter++;
```

**反例**

```rc
const int m = f();   // f() 不是编译期
int[m] b;            // 错误

const static int x;  // static 必须在最前
static void f();     // 不能修饰函数
```

**检查**

```text
const 只读语义不可被破坏
static 初始化只执行一次
顶层 static 应被拒绝
```

## 3.3 `auto`

**设计意图**：只用于局部变量类型推导；函数签名、字段和 ABI 必须显式，避免接口依赖推断规则。

**规则 RC-DEC-03**

```rc
auto x = e;
auto* p = &x;
auto& r = x;
auto[] a = { 1, 2, 3 };
```

```text
auto 只用于局部变量
函数声明必须写完整签名
auto* 要求指针
auto& 保留引用
auto[] 推导固定数组元素类型/长度
auto 不进入 ABI
```

**用法**

```rc
auto x = 1;          // int
auto& r = x;         // int&
auto* p = &x;        // int*
```

**反例**

```rc
auto f();            // 函数返回类型不能 auto
auto* p = 1;         // auto* 要求指针
```

**检查**

```text
auto 必须能推导出唯一具体类型
auto 不得出现在函数/字段/ABI 签名
```

## 3.4 函数

**设计意图**：函数签名显式；函数名作为值是函数值，函数指针必须取址；声明可以有多个，定义只能一个。

**规则 RC-DEC-04**

```rc
int add(int a, int b) {
    return a + b;
}
```

```text
返回类型显式
参数类型显式
函数类型：
  R(Args...)
函数指针：
  R(Args...)*
C 风格无类型变参：
  R(S, ...)
  R(S, ...)*
编译器扩展推荐：
  CONV R(Args...)
  CONV R(Args...)*
  无前缀 = DEFAULT
```

```text
函数值/函数指针：
  FunctionName → 函数值 R(S)（核心）；编译器扩展可写 CONV R(S)
  &FunctionName → 函数指针 R(S)*；编译器扩展可写 CONV R(S)*

  R(S) f = FunctionName;       // 核心默认约定
  STDCALL R(S) f = FunctionName; // 编译器扩展示例
  R(S)* fp = &FunctionName;
  STDCALL R(S)* fp = &FunctionName;

  f(S)            函数值调用
  (*fp)(S)        函数指针调用

  函数指针必须写 &
  函数值不能隐式转成函数指针
  函数指针不能直接用 fp(S) 调用
  函数值/指针的调用约定必须与声明一致
  不同约定的函数值/指针不隐式互转

方法：
  C::m → 非 const 方法值 C::R(S)
  &C::m → 非 const 方法指针 C::R(S)*
  const 方法值：(const C)::R(S)
  const 方法指针：(const C)::R(S)*
  调用：mv(&obj, args...) / (*mp)(&obj, args...)
  非 const 方法首参是 this（C*）
  const 方法首参是 const C*

退化：
  C::R(S)          → R(C*, S)
  C::R(S)*         → R(C*, S)*
  (const C)::R(S)  → R(const C*, S)
  (const C)::R(S)* → R(const C*, S)*
  退化后丢失方法/owner 类型信息
  退化前后对应调用写法相同
  只能单向退化；函数值/函数指针不能转回方法值/方法指针
  变参方法值/指针与变参函数值/指针同形，只在前补 this
  不支持 C++ C::* 成员指针
  不支持 .* / ->*
```

```text
重载函数取函数值/函数指针/方法值/方法指针的完整选择规则见 3.4.1。
```

```text
函数声明：
  R f(Args...);

调用约定（编译器扩展）：
  STDCALL R f(Args...);
  STDCALL R f(Args...) { ... }
  无前缀 = DEFAULT
  只用于自由函数；方法/构造/析构不加
  约定进入函数类型/目标匹配
  export 时写 export STDCALL R f(Args...)

纯虚声明：
  virtual R f(...) = 0;

函数定义：
  R f(Args...) { ... }

C 风格无类型变参：
  R f(S, ...);
  R f(S, ...) { ... }
  S 至少一个固定参数
  ... 无名、最后、最多一个
  不支持没有固定参数的 R(...)
  只用于自由函数；方法/构造/析构不使用
  与 T... / (T1,T2)... 互斥
  export 可写：export R f(S, ...)
  #cmd 声明可使用同一形式

删除定义：
  C(const C&) = delete;

声明可有多个，必须在完整定义之前
定义只能一个
完整定义后不得再声明
实现必须匹配声明签名
声明/定义/重载的调用约定必须一致
```

```text
C++ 分类参考：
  = delete 是删除定义（deleted definition），以 ; 结束
  = 0 是纯虚声明，不是定义，以 ; 结束
  = default 在 RC 不支持
```

```text
返回类型括号消歧：
  (R)(Args...)
```

**用法**

```rc
int add(int a, int b) { return a + b; }

int main() {
    int(int) f = add;
    return f(1, 2);
}
```

**反例**

```rc
int f();                 // 声明合法，但未定义/未使用时不报错
int f(int) { ... }       // 与上面的 f() 是不同签名
```

**检查**

```text
返回类型/参数类型必须完整
重载按签名区分
声明与定义必须匹配

转换函数例外：
  R operator() const / R operator(S)
  目标 R 属于转换函数身份
```

### 3.4.1 重载选择

**设计意图**：同一个重载集只选择一次；直接调用按实参选，取值/取址按目标函数类型选，显式 cast 提供目标，auto 在没有目标时只接受唯一候选。

**规则 RC-DEC-04.1**

```text
术语：
  重载集 = 同一可见名字下的候选函数/方法
  目标类型 = 上下文要求的函数值/函数指针/方法值/方法指针类型
  函数值 = R(S)
  函数指针 = R(S)*
  方法值 = C::R(S)
  方法指针 = C::R(S)*
  const 方法值 = (const C)::R(S)
  const 方法指针 = (const C)::R(S)*
```

```text
选择入口：
  1 直接调用：name(args) / obj.method(args)
  2 取值/取址：name、&name、C::method、&C::method
  3 显式 cast：把函数名放入函数类型 cast
     #cmd 的任意约定函数都可作为取值目标
     目标函数类型必须带相同约定
```

```text
一、直接调用：
  候选集 = 同名函数/方法/#cmd 导入函数
  按实参选，不按返回类型选
  参与：实参个数、默认参数、空位、转换、模板推断、显式模板实参
  方法另含接收者类型
  C 风格无类型 ... 候选：
    固定参数匹配后，剩余实参进入 ... 尾
    固定参数都不匹配 → ... 候选不可行
    ... 候选比同名的固定参数候选差；仅当没有更优固定候选时选中
    f(int) 与 f(int, ...) 可并存；f(1) 优先 f(int)，f(1,2) 用 f(int, ...)
    ... 候选之间比较固定参数；固定参数并列 → 歧义
  非模板优先于模板
  每个实参不更差且至少一个更好
  唯一最优 → 选中
  并列最优 → 歧义
  无可行 → 未解析
  选中后才补齐默认参数/空位
```

```text
已选定的函数值/函数指针/方法值/方法指针调用：
  按已选函数类型调用
  不再按名字做重载解析
  函数值：f(args)
  函数指针：(*fp)(args)
  方法值：m(&obj, args)
  方法指针：(*mp)(&obj, args)
```

```text
二、取值/取址的目标来源优先级：
  1 显式 cast 目标
  2 上下文唯一目标
  3 无目标

  显式 cast：
    (R(S))Name
    (R(S)*)&Name
    (STDCALL R(S))Name
    (STDCALL R(S)*)&Name
    (C::R(S))C::Method
    (C::R(S)*)&C::Method
    ((const C)::R(S))C::Method
    ((const C)::R(S)*)&C::Method
    cast 目标覆盖外层目标

  上下文目标：
    R(S) v = Name;
    R(S)* v = &Name;
    STDCALL R(S) v = Name;
    STDCALL R(S)* v = &Name;
    C::R(S) v = C::Method;
    C::R(S)* v = &C::Method;
    (const C)::R(S) v = C::Method;
    (const C)::R(S)* v = &C::Method;
    返回、赋值、实参、初始化器位置同理
    目标必须唯一
    实参位置只有形参类型唯一时才提供目标
    候选给出多个目标类型 → 按无目标处理

  无目标：
    auto v = Name;
    auto v = &Name;
    auto v = C::Method;
    auto v = &C::Method;
    只有重载集恰有一个候选才推断
    多个候选 → 歧义
```

```text
目标匹配：
  核心函数值：R(S) / 变参 R(T...)
  核心函数指针：R(S)* / 变参 R(T...)*
  C 变参：R(S, ...) / R(S, ...)*
  编译器扩展：CONV R(S) / CONV R(S)* / CONV R(T...) / CONV R(T...)*
  方法值：C::R(S)
  方法指针：C::R(S)*
  const 方法值：(const C)::R(S)
  const 方法指针：(const C)::R(S)*
  变参方法值：C::R(T...)
  变参方法指针：C::R(T...)*
  变参 const 方法值：(const C)::R(T...)
  变参 const 方法指针：(const C)::R(T...)*
  返回 R、参数 S 都必须匹配
  核心语言不定义调用约定
  编译器扩展可把 CONV 纳入类型身份/匹配
  无前缀 = DEFAULT
  不同调用约定不隐式互转（扩展推荐）
  变参方法值/指针与函数值/指针同形，只在前补 this
  默认参数不改变函数类型
  不做函数类型间隐式转换
  不做函数值 ↔ 函数指针转换
  不做方法值/指针 ↔ 函数值/指针反向转换
  目标匹配 0 个 → 错误
  目标匹配多个 → 非模板优先；仍并列 → 歧义
```

```text
#cmd 函数值（编译器扩展）：
  #cmd 声明的调用约定决定函数值/指针类型
  DEFAULT → R(S) / DEFAULT R(S)
  CDECL → CDECL R(S)
  STDCALL → STDCALL R(S)
  FASTCALL → FASTCALL R(S)
  WIN64 → WIN64 R(S)
  SYSV64 → SYSV64 R(S)
  所有约定均可作为函数值/指针
  #cmd 函数指针类型必须带相同约定
  是否支持由编译器扩展/目标 ABI 决定

#cmd C 风格变参：
  #cmd "libc" CInt printf(const CChar*, ...);
  printf → CInt(const CChar*, ...)
  &printf → CInt(const CChar*, ...)*
  C 变参函数值和指针按 C ABI 匹配；x86 Windows 为 cdecl
  #cmd 的 C 原型使用 ctype 的 C ABI 别名（CInt/CLong/CLongLong/CDouble…）
  不把 RC 的 8 字节 long 直接当 C long

#cmd VaList：
  #cmd "libc" CInt vprintf(const CChar*, VaList);
  VaList 按目标 C ABI 作为 C va_list 参数传递
  用于 vprintf/vsnprintf 等接受 va_list 的 C 函数

上下文回调（C ABI 模式）：
  Native API 必须接收一对参数：
    entry: R(S, void*)*
    context: void*
  RC 侧写一个自由函数 thunk，最后一个参数是 void* context
  context 携带对象/捕获状态；native 调用时原样回传
  捕获 lambda 或方法 this 必须由用户打包为 context + thunk
  RC 不自动把捕获 lambda/方法转换成裸函数指针
  不提供 compiler-generated closure thunk
  C++ 参考同样是 void* + static thunk；不是自动闭包转换
```

```text
auto：
  auto / auto* / auto& 本身不提供目标
  auto 无目标：
    只有单个候选时可推断
    多个候选 → 歧义
  auto + 显式 cast：
    cast 提供目标；auto 只省略左侧类型
  未特化函数模板不能由 auto 推断
  具体模板实例可用 Name<T...>
```

```text
函数模板：
  直接调用：按 3.9 推断，返回类型不参与调用推断
  取值/取址：
    目标函数类型可参与类型参数推断
    目标返回类型参与目标匹配/模板推断
    显式模板实参优先
    值参数/参数包不推断
    模板实例化失败 → 候选不可行
    非模板优先于模板
    多个模板并列 → 歧义；不做函数模板偏序
  无目标 auto：
    只有具体模板实例 Name<T...> 才可推断
    未特化 Name 不能作为值
  方法模板具体实例见 3.9.1
  #cmd 不能是模板
```

```text
方法：
  普通方法调用：obj.method(args)，按接收者与实参选
  非 const 方法值：C::R(S) m = C::Method;
  非 const 方法指针：C::R(S)* mp = &C::Method;
  const 方法值：(const C)::R(S) m = C::Method;
  const 方法指针：(const C)::R(S)* mp = &C::Method;
  调用：m(&obj, args...) / (*mp)(&obj, args...)
  非 const 方法首参是 this（C*）
  const 方法首参是 const C*
  目标包含所属类 C 与方法签名
  方法模板具体实例见 3.9.1

  允许：
    public 方法
    非构造/析构方法
    非 static 方法
    const 方法
    virtual 方法
    纯虚方法
    方法模板的具体实例

  禁止：
    构造函数取方法值/指针
    析构函数取方法值/指针
    运算符/转换函数取方法值/指针
    private/protected 方法从类外取方法值/指针

  virtual 方法：
    允许取方法值/方法指针
    调用时按对象动态分派
    不要求把 virtual 写进方法值类型
    纯虚方法也可取值；调用必须落到实现该纯虚的派生对象

  访问控制：
    先过滤方法候选，再按目标类型选择
    类外只能取可访问方法

  继承：
    基类可访问方法可用派生类 C::m 取名
    目标 owner 类型写派生 C / (const C)
    调用时按派生/实际对象动态分派虚方法

  变参方法值/指针：
    与变参函数值/指针相同
    只在首参补 this
    调用 m(&obj, args...) / (*mp)(&obj, args...)
    变参方法值/指针的目标类型按 02 §2.5 同形
  虚方法直接变参：
    直接调用按普通方法解析 + 虚分派
    override 必须同签名，含包形状/类型/const
    纯虚变参方法允许
    默认参数按静态调用点类型绑定，不进签名
```

```text
默认参数：
  直接调用可省略/空位
  函数类型仍然包含全部形参
  默认参数不进入函数类型/重载签名
  R(int) 目标不会选择 R(int,int=0)
  函数值/函数指针/方法值/方法指针调用必须提供完整参数
```

```text
返回类型：
  直接调用不能用返回类型选重载
  取值/取址的目标类型包含返回类型
  重载签名不包含返回类型
  不能仅按返回类型重载
```

```text
上下文目标不传播：
  只由声明/赋值/返回/实参/初始化器/cast 的直接目标提供
  不穿过条件表达式/算术表达式等
  不唯一时按无目标处理
```

```text
禁止：
  f(int) 作为签名后缀
  R(S)* fp = Overloaded;        // 缺 &
  R(S) f = &Overloaded;         // 函数值不带 &
  auto v = Overloaded;          // 多候选无目标
  auto v = TemplateName;        // 未特化模板
  auto v = C::Method;           // 多候选无目标
```

```text
示例：
  void f(int); void f(double);
  int(int) fv = f;              // 目标选择 f(int)
  int(int)* fp = &f;            // 目标选择 f(int)
  auto bad = f;                 // 歧义
  auto afv = (int(int))f;       // cast 选择 f(int)
  auto afp = (int(int)*)&f;

  C::int(int) m = C::OverloadedMethod;
  C::int(int)* mp = &C::OverloadedMethod;
  auto badm = C::OverloadedMethod;  // 多候选歧义

  template<T> { T id(T x); }
  int(int) tf = id;             // 目标推断 T = int
  auto tbad = id;               // 未特化模板，无目标 → 错误
  auto tok = id<int>;           // 具体实例
  auto tfp = &id<int>;          // 具体实例指针

  template<T> { T zero(); }
  int() z = zero;               // 目标返回类型推断 T = int

  int g(int, int = 0);
  int(int, int) gv = g;         // 目标包含全部形参
  int(int) gv2 = g;             // 不匹配：默认参数不缩短函数类型
  gv(1);                        // 错误：函数值调用必须给全参数
  g(1);                         // 直接调用可用默认参数
```

## 3.5 默认参数

**设计意图**：默认值在编译期补齐；默认参数可以出现在任意位置；空位调用、重载和 `#cmd` 使用同一套规则。

**规则 RC-DEC-05**

```rc
int f(int a = 0, int b = 1);
f(, 5);
```

```text
默认可出现在任意形参位置
跳过实参用空位
空位对应形参必须有默认值
否则报 missing required argument
补齐在编译期完成
运行期 argc 完整
默认值必须编译期常量
默认值不进入函数签名/导出名
C 风格无类型 ... 函数的默认参数只能出现在固定参数上
... 尾部没有默认值
```

```text
重载选择：
  先匹配零参重载
  否则匹配唯一的全默认候选
  多个全默认候选 → 歧义错误
```

**用法**

```rc
int f(int a = 0, int b = 1) {
    return a + b;
}

f();       // 0 + 1
f(, 5);    // 跳过 a，b = 5
```

**反例**

```rc
int g(int a, int b = 0);
g(, 1);    // a 无默认值，空位不合法
```

**检查**

```text
空位必须对应有默认值的参数
默认参数不得改变运行期调用约定
默认参数不得被转发继承
```

## 3.6 `explicit`

**设计意图**：构造函数和转换函数默认参与转换；`explicit` 只允许直接初始化/显式转换/语境 bool，关闭隐式转换。

**规则 RC-DEC-06**

```rc
explicit C(int);
explicit R operator() const;
explicit R operator(T);
```

```text
explicit 关闭隐式转换
只允许：
  直接初始化
  显式转换
  语境 bool

拷贝初始化/隐式实参排除 explicit
不引入 implicit 关键字
```

**用法**

```rc
C c(1);          // 直接初始化，合法
C c2 = 1;        // 非法：explicit 关闭隐式
```

**检查**

```text
explicit 只能在构造/转换函数声明上
explicit 不得改变直接初始化可用性
```

## 3.7 命名空间

**设计意图**：命名空间用于组织名字；可嵌套，同名块可合并；限定符使用 `::`，成员访问使用 `.`。

**规则 RC-DEC-07**

```rc
namespace math {
    int add(int a, int b) { return a + b; }
}

using math::add;

int x = math::add(1, 2);
```

```text
命名空间可嵌套
同名块可合并
限定符用 ::
成员访问用 .
```

```text
namespace 不能嵌套在 struct/class 体内
命名空间名必须是 ASCII canonical
```

**用法**

```rc
namespace A {
    int x = 1;
}

namespace A {
    int y = 2;
}

using A::x;
```

**使用**

```rc
using A;
using A::x;
```

**反例**

```rc
namespace A.B { ... }   // 限定符不是 .
```

## 3.8 别名、`static`、`export`

**设计意图**：类型透明别名、符号别名、命名空间导入分开表达；`static` 表示存储期，`export` 表示导出面；三者和 `#define` 文本宏不可混用。

**规则 RC-DEC-08**

```text
alias 别名 标识符 [签名];
using 别名 目标;
```

```text
alias：
  只接受标识符/限定标识符/模板名/成员名
  目标不能是类型表达式
  裸名覆盖整个重载集
  带签名只绑定一个重载
  同一别名名只能声明一次
  不用于构造/析构/运算符
  alias 不新增符号/id/ABI 导出
  不扩大/缩小目标可见性

alias 重载选择：
  裸名 alias 是透明重定向：
    指向目标整个当前可见重载集
    引用时按使用点的目标可见重载集解析
    不冻结声明快照
  带签名 alias：
    alias A f(T);
    alias A f(S, ...);
    alias A C::m(T) const;
    只允许函数/方法重载集
    签名只含参数类型 + 方法 const + 尾部 C 风格 ...
    不含返回类型、调用约定
    必须恰好 1 个匹配
    0 个匹配 → 错误
    多个匹配 → 错误
    目标 C 变参函数可带 ... 签名匹配；alias 继承目标 C ABI/stdarg 契约

  alias 名本身不可重载：
    同一 alias 名只能声明一次
    不能用多个 alias 声明拆分目标重载集

  调用约定：
    不进 alias 签名
    alias 继承命中目标的调用约定
    不能只按调用约定区分重载
    同一参数/const 但不同约定 → 重定义错误

  不可重载目标（变量/类型/常量/成员字段等）：
    只允许裸名 alias
    带签名 → 错误

using：
  当前作用域的透明别名
  不产生新类型/符号
  不写 =
  不前向、不提升
  可用于类型表达式、命名空间、成员
  不能用于引入枚举成员
```

```text
不推荐用 #define 做别名
#define 只做文本替换，不参与类型检查
```

```text
export：
  顶层/命名空间声明第一个 token
  可用于声明或定义
  可放在前向声明上
  同一实体任一 export 即导出
  重复 export 不报错
  不能用于成员、局部、#cmd、模板组本身
  与 static 互斥
  必须位于 const/static/类型/template/调用约定之前
  export STDCALL R f(...) 合法

native 导出名：
  export 只控制 RC 模块导出面
  export 不改写 native 符号名
  Native 符号名必须由工具链显式配置
  x86 stdcall @N 等修饰归工具链
  不承诺源码名或未修饰名

无 export：
  对外不可见
  不进入导入方的名字空间
  实现源中的辅助符号可以由工具链保持私有
```

```text
export import：
  是注册语句
  只用于路径/源码包
  只用于顶层
  单行
  不写 ;
  换行结束
  不允许 export import <name>
  导入并重导出目标文件的 export 声明
```

```text
export 是声明修饰符，不是注册语句
  export 声明仍用 ;
  export import 是注册语句，不用 ;
```

**用法**

```rc
using MyInt int;
alias show print;
alias print_all print;            // 整个重载集
alias print_int print(int);       // 恰好一个匹配
export int api(int x);
```

**反例**

```rc
alias 整数 int;          // 类型表达式不能作 alias 目标
using A = T;              // using 不写 =
alias show print(int);
alias show print(double); // 错误：alias 名不可重载/只能声明一次
alias value x(int);       // 错误：非函数/方法目标不能带签名
static export int x;      // static 与 export 互斥
export static int y;      // 顺序错误
```

## 3.9 模板

**设计意图**：模板是编译期声明组；类模板显式实参，函数模板可推断；不使用概念、模板别名、CTAD 和显式实例化。

**规则 RC-DEC-09**

```rc
template<R, T> {
    R id(R x) { return x; }
}
```

```text
模板组：
  模板参数列表后跟整个声明组
  组内只允许声明
  参数不泄漏到组外
  空组非法
```

```text
模板参数：
  裸标识符 = 类型参数
  不写 class / typename
  类型 名字 = 值参数
  值参数必须编译期常量
  类型参数包：T...
  值参数包：long... N
  组值参数包：(T1, T2) P...
  平坦值参数包：(T1, T2)... P
  参数不泄漏到组外
  一个模板参数列表最多一个顶层包，必须最后
  组包/平坦包是不同类别，不互换
  空包合法
  不允许空位/尾逗号/重复参数名
  空参数列表只允许 template<>，用于显式全特化
```

```text
类型参数与值参数可混排
不支持默认模板参数
不支持模板模板参数（非包）
函数模板可推断类型参数
类模板实参必须显式给出
```

```text
函数模板推断：
  T
  T&
  const T&
  T*
  const T*

C 风格无类型 ... 与调用约定：
  函数模板可以使用裸 ...
  ... 属于模板函数签名，所有实例化共享同一 C varargs ABI
  调用约定固定在模板定义上；所有实例化同约定
  不提供实例化级调用约定
  不能按实例化改变 ... 形状/固定参数/C ABI

只推断类型参数
推断阶段不做隐式转换
同一 T 多处出现必须一致
返回类型不参与推断
显式实参优先
值参数/参数包不推断
数组不退化
推断失败 → 该候选不可行
非模板优先于模板
并列最优 → 歧义
```

```text
函数模板作为函数值/指针：
  目标选择见 3.4.1
  目标函数类型（含返回类型）可参与类型参数推断
  未特化模板在无目标 auto 下不能作为值
  具体实例可写 Name<T...>
  方法模板具体实例见 3.9.1
  #cmd 不能是模板
  C 风格变参函数模板的实例类型为 R(S, ...) / R(S, ...)*
```

```text
模板组：
  只在顶层/namespace
  类内只允许方法模板组
  顶层/namespace 模板组内允许类型定义与前向声明
  类内方法模板组内仍禁止嵌套类型定义
  组内只允许声明
  组内可 export/using/alias
  组内禁止 import/全局变量
```

```text
模板实例化与完整类型：
  模板定义本身不要求类型参数完整
  仅以指针/引用使用类型参数 → 可用不完整实参
  需要布局/底层/成员/基类 → 实参必须完整
```

```rc
// 主模板前向
template<T> {
    class Box;
}

// 主模板定义
template<T> {
    class Box { T value; }
}

// 偏特化
template<T> {
    class Box<T*> { T* value; }
}

// 显式全特化
template<> {
    class Box<int> { int value; }
}
```

```text
类模板声明/定义语法：
  template<T> { class Box; }              → 主模板前向，以 ; 结束
  template<T> { class Box { ... } }       → 主模板定义，不写 ;
  template<T> { class Box<T*> { ... } }   → 偏特化定义，不写 ;
  template<> { class Box<int> { ... } }   → 显式全特化定义，不写 ;
  特化定义的类名必须带 <...> 模式
  偏特化模式可含类型、具体类型、值参数、最后一个包
  template<> 空参数列表只用于显式全特化
  空模板实参列表 X<> 合法
  偏特化/显式全特化是独立特化实体，不算主模板的重复声明
```

```text
类模板偏序：
  候选按模式匹配目标实参
  双向可推导 → 两模式等价 → 歧义
  只有一个方向可推导 → 更特化者胜
  两个方向都不可 → 不可比较 → 歧义
  组包与平坦包是不同类别，不互比
  包长度不参与 tie-break
  空包按零个或多个匹配，不设特殊优先级
  偏序只看模式形状，不看实际长度
  值参数模式只允许字面量/模板值参数/枚举常量
  禁止算术、函数调用、依赖表达式
  多个偏特化无法偏序 → 歧义
  无 SFINAE/Concepts
```

```text
模板特化：
  类模板支持主模板/偏特化/显式全特化
  函数模板不支持偏特化，改用重载
  函数模板不做偏序
  偏特化模式可含类型、具体类型、值参数、最后一个包
  全特化优先于偏特化
  不可比较 → 歧义
  无 SFINAE/Concepts
  不做显式实例化（template class X<int>; 非法）
  不导出模板实例
```

```text
折叠表达式必须带括号：
  (T op ...)
  (... op T)
  (init op ... + T)
  (T op ... + init)

一个折叠只能一个包
<> 不作折叠符号
左/右折叠保留方向
包必须列表最后
一列表一包
同形转发
包展开只允许：
  调用实参
  模板实参
  初始化列表
  字段包声明
  折叠操作数
  countof
禁止：
  return
  基类包
  多包
  包后普通参数
```

**用法**

```rc
template<T> {
    T id(T x) { return x; }
}

id(1);        // T = int
id<int>(1);   // 显式
```

```rc
template<T...> {
    unsigned long count() { return countof(T); }
}
```

**反例**

```rc
template<T = int> { ... }                  // 默认模板参数不支持
template<template<T> class C> { ... }      // 模板模板参数不支持
Box b(1);                                  // CTAD 不支持
```

```text
模板声明的结构化注释：
  @function R name<T>([Param])
  @class C<T>
  @method R C<T>::name<U>([Param])

  模板外写 <...>
  模板内可省略 <...>
  详见 01 §1.3
```

### 3.9.1 模板值

**设计意图**：函数模板、方法模板、模板类中的方法模板，在给出具体模板实参后都可作为函数值/方法值；类模板实参必须显式，方法模板实参可由目标类型推断，也可显式给出。

**规则 RC-DEC-09.1**

```text
函数模板：
  id<int>        函数值
  &id<int>       函数指针
  id             未特化，不能作为无目标 auto 值
  auto f = id<int>
  int(int) f = id;             // 目标类型推断模板实参

方法模板：
  C::map<int>    方法值（目标类型决定 const / 非 const）
  &C::map<int>   方法指针
  C::map         未特化，无目标 auto 不能取
  auto m = C::map<int>
  C::int(int) m = C::map;             // 目标选择非 const 方法模板
  (const C)::int(int) m = C::map;     // 目标选择 const 方法模板

模板类的方法模板：
  Box<int>::map<double>        方法值
  &Box<int>::map<double>       方法指针
  Box<int>::map                未特化，无目标 auto 不能取
  auto bm = Box<int>::map<double>
  Box<int>::double(double) bm = Box<int>::map;         // 非 const 目标
  (const Box<int>)::double(double) bm = Box<int>::map; // const 目标
```

```text
书写规则：
  函数模板实例：Name<T...>
  非模板类方法模板实例：C::Method<T...>
  类模板方法模板实例：C<A...>::Method<U...>
  模板实参顺序：类模板实参在前，方法模板实参在后
  类模板实参必须显式
  方法模板实参可显式，也可由目标函数类型推断
  无目标 auto 必须显式模板实参
  类模板实参不能从目标类型推断
  不使用 C++ 的 template 消歧关键字
  方法模板具体实例可取值/取址
```

```text
类型写法：
  函数值：int(int)
  函数指针：int(int)*
  方法值：C::int(int)
  方法指针：C::int(int)*
  const 方法值：(const C)::int(int)
  const 方法指针：(const C)::int(int)*
  类模板方法值：Box<int>::double(double)
  类模板方法指针：Box<int>::double(double)*
  const 类模板方法值：(const Box<int>)::double(double)
  const 类模板方法指针：(const Box<int>)::double(double)*

  C 为类模板时写具体实例 Box<int>，不写 Box<T>
```

```text
取值与调用：
  函数值 f = id<int>; f(...)
  函数指针 fp = &id<int>; (*fp)(...)
  方法值 m = C::map<int>; m(&obj, ...)
  方法指针 mp = &C::map<int>; (*mp)(&obj, ...)
  类模板方法值 bm = Box<int>::map<double>; bm(&box, ...)
  类模板方法指针 bmp = &Box<int>::map<double>; (*bmp)(&box, ...)
```

```text
显式 cast：
  (int(int))id
  (int(int)*)&id
  (C::int(int))C::map
  (C::int(int)*)&C::map
  (Box<int>::double(double))Box<int>::map
  (Box<int>::double(double)*)&Box<int>::map
```

```text
函数模板/方法模板重载：
  目标函数类型选择具体实例
  显式模板实参优先
  非模板优先于模板
  不做函数模板/方法模板偏序
  多个模板并列 → 歧义
  无目标 auto 且未特化 → 错误
```

```text
禁止：
  Box::map<double>             // 类模板实参未给
  C::map                       // 无目标 auto 时未特化
  auto m = C::map;             // 未特化
  auto mp = &C::map;           // 未特化
  类模板实参从方法模板实参推断
```

## 3.10 函数/方法转发

**设计意图**：转发声明创建一个新符号，目标可以是一个已有函数、基类方法、命名空间自由函数或 `#cmd`。转发是直接调用，不是虚分派，也不同于 `alias`。

**规则 RC-DEC-10**

```rc
int g(int x);
int f(int x) : g;              // 新符号，转发 g

#cmd "mylib" int native_fn(int);
export int api(int x) : native_fn;

class C {
    public {
        int f(int x) : g;
        int h(int x) : C::g;
        int k(int x) : Base::g;
        int m(int x) : ns::g;
        int n(int x) : ::g;
    }
}
```

```text
f 是新符号、新 ABI
alias 仍是同一符号
只在顶层/namespace（函数转发）
方法转发可在 class 内
f 与目标都是自由函数或 #cmd（自由函数转发）
```

```text
签名必须精确匹配
默认参数不继承
this 不参与（自由函数）
#cmd 目标只允许 C ABI 兼容类型
#cmd 本身仍不可 export
f 可以 export
```

```text
方法转发：
  裸名分层：当前类方法 → 基类方法 → 自由函数
  某层有可行候选即停，不再向下回退
  C::g 只查当前类
  Base::g 只查基类
  ns::g 只查命名空间自由函数
  ::g 只查顶层自由函数
  同类/基类目标隐式转发 this
  自由函数/#cmd 目标不转发 this
  访问控制先过滤
  转发调用为直接调用，不做虚分派
  禁止构造/析构/运算符转发
  禁止循环
  不支持 this.g / this.Base::g 作为转发目标
```

```text
模板目标必须显式写 g<T>
不从 f 的签名反推模板参数
g<T> 是实例，不是模板模式
签名 = 模板实参替换后的签名
```

**用法**

```rc
int add(int a, int b);
int plus(int a, int b) : add;
```

**反例**

```rc
int g<T>(int);         // 不能写成这样
int f(int x) : g;     // 模板目标必须显式写 g<T>
```

## 3.11 导入

**设计意图**：标准库/系统模块用 `<name>`，路径/源码包用 `"path"`。导入只导入 API，不导入实现源；`import` 只让目标的 export 声明可见，`export import` 导入并加入当前模块导出面。

**规则 RC-DEC-11**

```rc
import <stdint>
import <vector>
import <network>
import <typeinfo>

import "x.rcl"
export import "x.rcl"
```

```text
标准库/系统模块：
  必须使用 <name>
  name 不带扩展名
  name 不是文件路径

公共 API：
  stdlib/<name>.rc
实现：
  stdlib/src/<name>.rc

import <name> 导入公共 API
实现由工具链选择
公共 API 不 import 普通实现
实现单向 import 公共 API
模板/inline 定义在公共 API 中可见
```

```text
导入语义：
  import：
    导入目标文件的 export 声明
    未 export 的声明不可见
    只导入，不重导出
    导入在声明位置生效
    导入符号只在该 import 语句之后可见
    之前的声明不能引用导入符号
    不提升到模块顶部

  export import：
    导入目标文件的 export 声明
    并把它们加入当前模块导出面
    导入并重导出
    同样在声明位置生效
```

```text
import <name>：
  只导入，不重导出
  不允许 export import <name>
  只用于顶层
  不进入函数体/类型体
  单行
  不写 ;
  换行结束

export import：
  只用于路径/源码包
  只用于顶层
  单行
  不写 ;
  换行结束
  不允许 export import <name>
```

**用法**

```rc
import <vector>
import "my_module.rcl"
```

**反例**

```rc
import "vector"          // 标准库不能用路径
export import <vector>   // 不允许
```

```text
注册语句写 ; 或跨行 → 错误
export 声明不写 ; → 错误
```

**检查**

```text
模块名是 canonical 小写
name 不带扩展名
不存在 import <type>
类型信息模块使用 typeinfo
import / export import 只在声明位置之后可见
不提升到模块顶部
```

---

