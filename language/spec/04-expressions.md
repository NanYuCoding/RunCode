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
  this 是当前 class 的指针
  普通方法体中的裸成员等价 this->成员
```

```text
函数值/函数指针调用：
  f(S)            函数值
  (*fp)(S)        函数指针
  函数指针必须带 (*...)
  函数指针不能直接写 fp(S)

方法值/方法指针调用：
  mv(&obj, args...)       方法值
  (*mp)(&obj, args...)    方法指针
  首参是 this（C*）
  退化后：
    方法值 → 函数值：f(&obj, args...)
    方法指针 → 函数指针：(*fp)(&obj, args...)
  退化后丢失方法/owner 类型信息
  不能从函数值/函数指针转回方法
  不支持 .* / ->*
```

```text
函数值/函数指针/方法值/方法指针的重载：
  赋值给带目标类型的变量时，按目标函数类型选择重载
  auto 无目标：只有单个候选时推断；多个 → 歧义
  cast 目标函数类型显式选择重载：
    (R(S))OverloadedFunction
    (R(S)*)&OverloadedFunction
    (C::R(S))C::OverloadedMethod
    (C::R(S)*)&C::OverloadedMethod
  auto 可与显式 cast 组合，节省左侧类型书写
  调用已选定的函数值/指针时，不再按名字重载解析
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
  语言检查不保证逃逸安全

重复捕获同一名字 → 错误
```

```text
lambda 不携带调用约定
调用约定不是 lambda 语法
调用约定只由 #cmd 的预定义宏位置使用
```

**用法**

```rc
int base = 1;
auto add = [base]int(int x) {
    return base + x;
};
```

**反例**

```rc
auto f = [=]int(int x) { return x; };   // 默认捕获不支持
auto g = []int(int x) mutable { return x; }; // mutable 不支持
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

## 4.9 求值顺序

**规则 RC-EXP-09**

```text
实参/操作数从左到右求值
&& / || 只接受 bool
左侧决定结果时右侧完全不求值
?: 只求一个分支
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

## 4.10 常见错误

```text
p.m / obj->m 混用
把 null 当 nullptr
用数字后缀表达类型
把 narrow 转换写隐式
把 struct 当带行为对象
在常量上下文使用 const 非编译期值
```

---

