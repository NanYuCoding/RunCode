# 4. 表达式

## 4.1 表达式模型

**设计意图**：表达式有静态类型；值类别只作为绑定和赋值规则使用，不给用户增加额外的运行期类型系统。

**规则 RC-EXP-01**

```text
表达式必须有静态类型
类型检查在编译期完成
运行期只有 typecast 会检查多态类型关系
```

```text
左值（lvalue）：
  有名字的对象
  解引用结果
  成员访问结果
  可绑定 T&
  可作为赋值目标

右值（rvalue）：
  临时值、表达式结果
  可绑定 T&&（只限参数/返回语境）
  不能取地址后长期保存
```

```text
赋值、++、-- 的目标必须是可修改左值
数组不能整体赋值或按值复制
const 对象不可写
引用不可重新绑定
```

**用法**

```rc
int x = 1;
int& r = x;       // r 绑定 x
int* p = &x;
p->value = 2;     // 左值
```

**反例**

```rc
int& r = 1;       // 引用绑定规则由目标类型检查
int[3] a;
int[3] b = a;     // 数组不能整体复制
```

## 4.2 表达式分类

**规则 RC-EXP-02**

```text
字面量
标识符
函数调用
成员访问
一元运算
二元运算
条件运算
赋值
显式转换
new / delete
sizeof / countof / alignof
typeof / typecast
lambda
包展开
```

```text
每类表达式的类型由语言规则决定
不引入运行期反射或动态名字查找
```

**用法**

```rc
int x = 1 + 2;
int y = sizeof(int);
int* p = new int;
delete p;
```

## 4.3 成员访问

**规则 RC-EXP-03**

```text
值/引用:   obj.member
指针:      p->member
解引用后:  (*p).member
```

```text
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
成员查找先看对象类型，再按单继承链查找
访问控制先过滤候选
```

**用法**

```rc
Node* p = head;
int x = p->value;
int y = p->next->value;
```

**反例**

```rc
p.m                   // p 是指针，应写 p->m
obj->m                // obj 不是指针
```

## 4.4 调用

**设计意图**：调用支持普通函数、方法、构造、运算符、函数值和 `#cmd`；默认参数、空位和重载坚持编译期解析。

**规则 RC-EXP-04**

```text
调用目标：
  函数
  方法
  构造函数
  运算符
  函数值
  函数指针
  方法值
  方法指针
  退化的函数值
  退化的函数指针
  #cmd 导入
```

```text
实参按声明类型检查
默认参数在编译期补齐
空位只对应有默认值的形参
重载决议使用统一候选集
并列最优 → 歧义错误
```

```text
方法调用：
  接收者按引用传递
  非 const 方法：this 是 C*
  const 方法：this 是 const C*
  普通方法体中的裸成员等价 this->成员
  const 方法不能写非 const 字段
  const 对象只能调用 const 方法
  没有 mutable
```

```text
函数值/函数指针调用：
  f(S)            函数值
  (*fp)(S)        函数指针
  f(args...)      变参函数值
  (*fp)(args...)  变参函数指针
  核心函数类型不带调用约定；R(S) / R(S)*
  编译器扩展可写 CONV 前缀；无前缀 = DEFAULT
  STDCALL R(S) f; / STDCALL R(S)* fp;
  调用写法不变；约定兼容由编译器扩展定义
  不同约定的函数值/指针不隐式互转
  函数指针必须带 (*...)
  函数指针不能直接写 fp(S)

C 风格无类型变参调用：
  f(a, x, y)        固定参数 + 额外实参
  (*fp)(a, x, y)    函数指针
  额外实参数量任意；无 args/countof/下标
  额外实参按 C default promotions 传递：
    CChar/CSChar/CUChar/CShort/CUShort/CBool -> CInt 或 CUInt
    CFloat -> CDouble
    数组/函数 -> 指针
  额外实参只允许 C ABI 可表示的标量/指针/函数指针/struct/enum
  C ABI 标量使用 stdint/stdchar/stdfloat 的 C 别名（CInt/CLong/CLongLong/CDouble…）
  class/object/组类型/类型化包/引用 不能作为额外实参
  ... 与 T... / (T1,T2)... 互斥
  不产生动态包

stdarg：
  import stdarg;
  VaList ap;
  va_start(ap, last);        // last 必须是当前函数最后一个固定参数
  T v = va_arg<T>(ap);       // T 必须是提升后的 C ABI 类型
  // T 不能是 CChar/CSChar/CUChar/CShort/CUShort/CBool/CFloat；用 CInt/CDouble 等提升后类型
  C ABI 标量使用 CInt/CLong/CLongLong/CUInt/… 别名，不使用 RC 的 long 冒充 C long
  va_end(ap);
  va_copy(dst, src);         // 需要两次读取时

  VaList 是 ABI 不透明类型；不能复制赋值；由 va_start/va_copy 初始化
  va_start 只能在带裸 ... 的自由函数内调用
  va_start/va_arg/va_end/va_copy 由编译器 intrinsic 降级
  va_arg<T> 顺序读取，不检查实际类型/剩余数量
  类型不符或读取过量属于 FFI 合同破坏
  T 不允许 class/object/组/类型化包/引用；C ABI struct/enum 可用
  没有运行时 count/tag；不是动态包
```

方法值/方法指针调用：
  mv(&obj, args...)             非 const 方法值
  (*mp)(&obj, args...)          非 const 方法指针
  (const C)::R(S) m = C::m;     const 方法值
  (const C)::R(S)* mp = &C::m;  const 方法指针
  变参方法值：C::R(T...)
  变参方法指针：C::R(T...)*
  变参 const 方法值：(const C)::R(T...)
  变参 const 方法指针：(const C)::R(T...)*
  变参方法调用同样写 m(&obj, args...)
  变参方法值/指针与函数值/指针同形，首参是 this
  const 方法调用首参是 const C*
  首参是 this（C* / const C*）
  虚方法调用按对象动态分派
  退化后：
    方法值 → 函数值：f(&obj, args...)
    方法指针 → 函数指针：(*fp)(&obj, args...)
  退化后丢失方法/owner 类型信息
  不能从函数值/函数指针转回方法
  不支持 .* / ->*
```

```text
函数值/函数指针/方法值/方法指针的完整重载选择规则见 03 §3.4.1。
调用已选定的函数值/指针时，不再按名字重载解析。
```

**用法**

```rc
int x = add(1, 2);
Counter c(1);
c.increment();

int(int) fv = add;           // 函数值
int(int)* fp = &add;         // 函数指针
fv(1, 2);
(*fp)(1, 2);

auto afv = (int(int))add;    // 显式 cast + auto
auto afp = (int(int)*)&add;
afv(1, 2);
(*afp)(1, 2);

C::int(int) mv = C::m;       // 方法值
C::int(int)* mp = &C::m;     // 方法指针
int(C*, int) mfv = mv;       // 方法值 → 函数值
int(C*, int)* mfp = mp;      // 方法指针 → 函数指针
mv(&c, 5);
(*mp)(&c, 5);
mfv(&c, 5);
(*mfp)(&c, 5);

auto amv = (C::int(int))C::m;         // 显式 cast + auto
auto amp = (C::int(int)*)&C::m;
amv(&c, 5);
(*amp)(&c, 5);

(const C)::int(int) cmv = C::m;       // const 方法值
(const C)::int(int)* cmp = &C::m;
int(const C*, int) cmfv = cmv;
cmv(&c, 5);
(*cmp)(&c, 5);
cmfv(&c, 5);
```

**反例**

```rc
int x = f(, 1);       // 无默认值的空位
int y = f();          // 零参/全默认规则检查
```

## 4.5 转换

**设计意图**：转换规则集中在类型系统；表达式位置只负责寻找转换路径，不在局部重新定义等级。

**规则 RC-EXP-05**

```text
允许的转换等级：
  精确匹配
  宽化
  显式窄化
  值切片
  用户定义转换

禁止：
  隐式窄化
  隐式丢弃 const
  隐式 class → struct 切片
  隐式不相关指针转换
  隐式组转换
```

```text
显式转换：
  (类型)表达式
  typecast<T>(p)   // 仅多态指针
  T(表达式)        // 显式构造
```

**用法**

```rc
int x = (int)someLong;
Derived* d = typecast<Derived>(base);
```

**反例**

```rc
double d = 1;
char c = d;          // 窄化必须显式
```

## 4.6 运算符重载

**设计意图**：运算符优先级固定；重载只改变调用目标，不改变优先级。成员/非成员都进入同一个候选集，必须避免重复定义。

**规则 RC-EXP-06**

```text
成员二元:   R operator@(Arg);
非成员二元: R operator@(L, R);
成员一元:   R operator@();
非成员一元: R operator@(Arg);
```

```text
struct/type：
  无成员运算符
  只能定义非成员运算符

class：
  成员或非成员运算符
  按访问控制决定成员可见性
```

```text
必须成员：
  operator=
  operator[]
  operator()
  operator->

可成员或非成员：
  + - * / %
  == != < <= > >=
  & | ^ ~ !
  << >>
  ++ --
  += -= *= /= %= ...
```

```text
转换函数：
  class 成员：R operator() const       // 转换到 R
  struct 自由：R operator(S)           // 从 S 转换到 R
  explicit 可选
```

```text
转换函数的目标类型 R 属于转换函数的身份：
  可以有多个转换函数，目标 R 不同
  相同 source/target 只能有一个
  目标 R 是普通函数“返回类型不参与签名”的例外
  explicit 不属于签名
  不能同时声明 explicit 与隐式版本
```

```text
区分：
  R operator() const        → 成员转换到 R
  R operator()(Args...)     → 调用运算符
  R operator()()            → 零参调用运算符
  R operator(S)             → struct 自由转换
  R operator-(S)            → 一元运算符
```

```text
语言源码不采用：
  R operator(R)(S)
  R operator(R)()

目标 R 已经由返回类型确定
语言源码再写 operator(R) 会重复目标类型
```

```text
文档 tag 签名包含返回类型 R：
  class 成员转换：@operator R C::operator()
  struct 自由转换：@operator R operator(S)
  零参调用：      @operator R C::operator()()
  带参调用：      @operator R C::operator()(Arg)

  裸名：@operator C::operator()      // 所有调用运算符重载
  裸名：@operator C::operator        // 所有转换重载
  裸名：@operator operator           // namespace 内所有自由转换重载
  裸名不指定返回/参数
```

```text
@operator C::operator() 裸名：
  选中 C 中所有调用运算符重载
  不包括转换函数

@operator C::operator 裸名：
  选中 C 中所有转换重载
  不包括调用运算符

@operator operator 裸名：
  选中 namespace 内所有自由转换重载
```

```text
调用运算符：
  R operator()()
  R operator()(Args...)

转换函数：
  R operator() const
  R operator(S)
```

```text
构造函数转换：
  Target(Source) 非 explicit → 参与隐式转换
  Target(Source) explicit    → 只参与直接初始化/显式转换
```

```text
用户定义转换序列：
  source 的标准转换
  → 一个用户定义转换（构造或转换函数）
  → 结果的标准转换

一个序列最多一次用户定义转换
不得 A → B → C 链式
```

```text
候选与排名：
  源类型的转换函数
  目标类型的单参数构造
  成员/非成员共用一个转换等级
  成员不优先
  标准转换优先于用户定义转换
  两个不同用户定义转换同时可行 → 歧义
  同一转换再比较结果的标准转换
```

```text
explicit：
  拷贝初始化/隐式实参/返回值排除
  直接初始化/显式转换允许
  语境 bool 允许 explicit operator bool
  bool b = value 不允许 explicit
```

```text
禁止：
  同一 source/target 成员转换与自由转换重复
  转换函数带普通参数或默认参数
  转换函数链式调用另一个用户定义转换
```

```text
禁止：
  && || , & 的重载
  operator new / operator delete
  同一签名同时成员和非成员
  成员与非成员重复转换
  同一 source/target 同时成员转换与自由转换
```

```text
规则：
  成员/非成员共用一个转换等级
  成员不优先
  并列最优 → 歧义
  operator++() 前缀
  operator++(int) 后缀
  operator== 可自动生成 != 取反
  < 等不自动生成
  不引入 friend
```

**用法**

```rc
class Vec {
    public {
        Vec& operator+=(const Vec& other);
        Vec operator-() const;
    }
}

Vec operator+(const Vec& a, const Vec& b);
bool operator==(const Vec& a, const Vec& b);
```

```rc
class Celsius {
    public {
        int operator() const;       // 转换到 int
        double operator() const;    // 转换到 double
    }
}

Celsius c;
int n = c;              // 选中 int 转换
double d = c;           // 选中 double 转换
```

```rc
struct Temperature {
    int value;
}

int operator(Temperature t);       // 从 Temperature 转到 int
double operator(Temperature t);    // 从 Temperature 转到 double
```

```rc
class Flag {
    public {
        explicit bool operator() const;
    }
}

Flag f;
bool b = f;             // 非法：explicit 不参与隐式转换
if (f) {                // 合法：语境 bool 允许 explicit
}
```

```rc
class Target {
    public {
        Target(Source);
    }
}
```

**反例**

```rc
struct Point {
    Vec operator+(const Vec& other);   // 非法：struct 不允许成员运算符
}

Point operator+(Point a, Point b);      // 合法：非成员运算符
```

## 4.7 Lambda

**设计意图**：lambda 是显式返回类型、显式参数、显式捕获的闭包；不提供默认捕获和 `mutable`，避免隐式捕获和状态修改。

**规则 RC-EXP-07**

```rc
auto fn = [base]int(int x) {
    return base + x;
};
```

```text
lambda 必写：
  捕获列表 []
  返回类型
  参数列表
  函数体

捕获：
  [] 无捕获
  [x] 按值
  [&x] 按引用
  [this]
  [x, &y] 混合

不支持：
  [=]
  [&]
  mutable
```

```text
按值捕获 class：
  拷贝构造 + 析构
  不可拷贝 → 错误

引用/this 捕获：
  this 捕获保持接收者的 const 性
  const 方法中的 [this] 捕获 const C*
  语言检查不保证逃逸安全

重复捕获同一名字 → 错误
```

```text
闭包：
  lambda 产生唯一闭包类型，类型不可命名
  operator() 为 const
  按值捕获：闭包持有副本，随闭包复制/移动/析构
  引用/this 捕获：仍引用同一对象
  不提供指向闭包对象的普通指针

无捕获 lambda：
  可转函数值 R(S)          // 默认约定
  &lambda 可转函数指针 R(S)* // 默认约定
  可在 [] 前写编译器扩展约定：STDCALL []int(int a) { ... }
  带约定的无捕获 lambda 转同约定函数值/指针
  带约定 lambda 的直接闭包调用仍按 RC 闭包调用规则
  转换到函数值/指针时使用该约定的函数入口
  转换到函数指针必须写 &
  不写 & 不能隐式转函数指针

捕获 lambda：
  只能作为闭包对象
  不能转函数值
  不能转函数指针
  &lambda 也不能产生函数指针
  不能带调用约定前缀

C 风格无类型变参 lambda：
  不提供 C 风格裸 ... 的 lambda
  C varargs 回调写成具名自由函数
  捕获 lambda/方法回调使用 context + 手写 thunk，不自动转裸函数指针

保存捕获闭包使用 Function 库
```

```text
lambda 调用约定（编译器扩展）：
  空捕获 lambda 可在 [] 前写 STDCALL 等 token
  带约定后可转同约定函数值/函数指针
  捕获 lambda 不能带约定
  约定不是 RC 核心语义
  约定 token 由编译器提供
```

**用法**

```rc
int base = 1;
auto add = [base]int(int x) {
    return base + x;
};

auto plain = []int(int x) {
    return x;
};
int(int) fv = plain;       // 无捕获 → 函数值
int(int)* fp = &plain;     // 无捕获 → 函数指针
fv(1);
(*fp)(1);
```

**反例**

```rc
auto f = [=]int(int x) { return x; };   // 默认捕获不支持
auto g = []int(int x) mutable { return x; }; // mutable 不支持
int(int)* p = []int(int x) { return x; }; // 错误：缺少 &
int base = 1;
auto cap = [base]int(int x) { return base + x; };
int(int) h = cap;          // 错误：捕获 lambda 不可转函数值
```

## 4.8 包与折叠

**设计意图**：包展开只出现在安全位置；折叠表达式必须带括号，方向明确；不提供可变参数模板的复杂元编程入口。

**规则 RC-EXP-08**

```text
包展开只允许：
  调用实参
  模板实参
  初始化列表
  字段包声明
  折叠操作数
  countof

包必须列表最后
一列表一包
同形转发
```

```text
禁止：
  return 包
  基类包
  多包
  包后普通参数
```

```text
折叠必须带括号：
  (T op ...)
  (... op T)
  (init op ... + T)
  (T op ... + init)
```

**用法**

```rc
template<T...> {
    unsigned long count() {
        return countof(T);
    }
}

void f(int... args) {
    g(args...);
}
```

```text
运行期参数包：
  T... args                      平坦参数包
  (T1, T2, ...)... args          组参数包
  函数、方法、构造函数使用同一套语法
  变参方法值/指针与函数值/指针同形，首参 this
  虚方法直接变参：按普通方法调用 + 虚分派
  析构函数无参数，不能带包
  args[i]                        第 i 个元素/第 i 个组值
  args[i][j]                     组内成员；j 必须编译期常量
  countof(args)                  运行期数量
  越界索引 → 运行期错误
  组值实参写 (v1, v2)
  组类型可嵌套；组包元素本身可以是组值
  组内禁止再放运行期包
  组包不自动平坦展开
  空包/空变参合法
  不做隐式转换
  参数包只属于当前调用
```

**用法**

```rc
void flat(int... args) {
    for (int i = 0; i < countof(args); i++) {
        use(args[i]);
    }
}

void grouped((int, bool)... args) {
    for (int i = 0; i < countof(args); i++) {
        int x = args[i][0];
        bool b = args[i][1];
    }
}

grouped((1, true), (2, false));
```

## 4.9 求值顺序

**规则 RC-EXP-09**

```text
实参/操作数从左到右求值
&& / || 只接受 bool
左侧决定结果时右侧完全不求值
?: 只求一个分支
赋值/复合赋值：右侧先于左侧求值；左侧只求值一次
```

```text
不依赖求值顺序的写法优先
有副作用时显式拆分表达式
```

**用法**

```rc
bool ok = p != nullptr && p->value > 0;
```

**反例**

```rc
bool b = 1 && true;     // 逻辑运算前必须转 bool
```

## 4.10 内建运算

**设计意图**：内建运算必须有明确结果与错误；转换规则参考 C++，但不继承 C++ 的未定义行为。

**规则 RC-EXP-10**

```text
数值类型：
  bool 不参与算术
  enum 先退化为底层整型
  type 只能显式转换
  float / double 遵循 IEEE 754 目标宽度
  整数提升与通常算术转换见 02 §2.10
  常量表达式使用同一规则
```

```text
整数运算：
  + - * 有符号补码回绕，无符号按 2^宽度取模
  一元 - 同样回绕
  /：向零截断
  %：符号随被除数
  /0、%0、INT_MIN/-1、INT_MIN%-1 → 运行期错误
  常量表达式中的同类错误 → 编译错误
  >>：有符号算术右移，无符号逻辑右移
  <<：按目标宽度回绕
  移位计数必须在 [0, 宽度-1]；否则错误
  位运算 & | ^ ~ 按整数逐位
```

```text
浮点：
  float 运算按 f32，double 按 f64
  float + double → double
  溢出 → ±inf
  无效操作/0/0 → NaN
  非零/0 → ±inf
  比较按 IEEE：NaN 与任何值 == / < / > 为 false，!= 为 true
  浮点字面量编译期溢出/非零下溢仍为错误（01）
  浮点 → 整数必须显式；NaN/越界 → 运行期错误；否则向零截断
  整数 → 浮点舍入到目标格式
```

```text
比较：
  数值：先按通常算术转换，再比较
  bool：只做 == / !=，不能与数值比较
  enum：同枚举比较；与整数的比较必须显式转到整数
  指针：
    同类型、可隐式转换到公共对象指针类型、nullptr 可做 == / !=
    < <= > >= 只在同一数组/对象内定义，否则 UB
  函数指针/方法指针：只做 == / !=；不能做大小比较
  class/struct：使用 operator== / operator<
```

```text
指针与数组：
  对象指针（T* / const T*）：
    T* + n / n + T* / T* - n / T* - T*
    按 sizeof(T) 步长
    const T* 也可参与算术；不因此获得写权限
    T* - T* 只对同一数组/对象，结果 long
  p += n、p -= n、++p、--p
  p[i] == *(p + i)
  a[i] == *(a + i)
  &lvalue → T*
  &reference → 指向被引用对象的 T* / const T*
  &array → T[N]*
  &function / &method / &lambda 按取值规则
  *T* → T lvalue
  *函数指针 → 函数值
  *方法指针 → 方法值
  *void* → 错误
  void* 不可算术
  函数指针/方法指针不可算术
  nullptr 不可解引用/算术
  越界/跨对象指针运算 → UB
  不为 i[a] 提供简写
```

```text
赋值与条件：
  赋值：右侧转换为左侧类型；左侧必须可修改 lvalue
  复合赋值：a op= b 等价于 a = a op b，但 a 只求值一次
  ++/--：前置/后置，按目标类型运算
  ?:：条件语境 bool；只求一个分支；结果类型按 C++ 条件运算规则
  条件不传播目标类型
```

```text
逻辑：
  && / || 只接受 bool
  短路；右侧不求值
  ! 只接受 bool
  bool 与数值不隐式互转
```

```text
对象/类：
  用户定义运算符先走运算符重载
  无重载时按内建规则
  operator= 等必须成员
  struct 无成员运算符
  class 可有成员/非成员
```

```text
错误：
  运行期算术错误必须报告
  常量表达式中的同类错误在编译期拒绝
  除内存安全 UB 外，不引入新的未定义行为
```

**用法**

```rc
int a = 1 + 2 * 3;
unsigned int u = 0xFFFF;
int* p = &a;
int* q = p + 1;
long d = q - p;
```

**反例**

```rc
int x = 1 / 0;              // 常量除零
int* p = nullptr;
int y = *p;                // 空指针解引用
void* v = p;
v = v + 1;                 // void* 不可算术
```

## 4.11 常见错误

```text
p.m / obj->m 混用
把 null 当 nullptr
用数字后缀表达类型
把 narrow 转换写隐式
把 struct 当带行为对象
在常量上下文使用 const 非编译期值
```

---

