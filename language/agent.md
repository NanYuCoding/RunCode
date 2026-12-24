# RC Language Agent Guide

> 给 AI 快速上手 RC 语言语法用。
> 规范来源：`language/SPEC.md` 及其 `spec/` 章节。本文是速查，不是新增规范。
> 语言版本：1。
> 不要从 `archive/` 或 `toolchain/` 推导语言语法。
> 标准整型/标准浮点/标准字符/标准指针/typeinfo 属于标准库，不属于语言原生类型。

---

## 0. 先记住

```text
RC 不是 C++ 子集
RC 是独立语言
```

```text
语法冻结：
  不再新增关键字
  不再新增声明形式
  不再新增运算符
```

```text
写代码前先查：
  1. language/SPEC.md
  2. 本速查
  3. 找不到的特性 → 标记待定，不要自行发明
```

```text
禁止把产品概念写进语言代码：
  Runner
  Context
  JIT
  字节码
  ABI
  缓存
```

---

## 1. 源码与注释

```rc
// 行注释
//! @function int add(int, int) > documentation
//! @parameter a > first
//! @parameter b > second
//! @returns > result
int add(int a, int b) {
    return a + b;
}
```

```text
只允许 // 和 //!
禁止 /* ... */ 块注释
```

```text
无 >：只选中，不设置/不覆盖
> 空：清空
> 文本：设置/覆盖

子 tag：@parameter / @returns
  必须在主 tag 之后
  父必须选中单个可调用目标
  裸名重载集不能带子 tag，即使只有一个重载
  @parameter 写形参名，必须存在
  @returns 不写名字
  构造/析构禁止 @returns
```

```rc
//! @function add > 两数相加
//! @operator Vec& Vec::operator+=(const Vec&) > 累加
//! @operator Vec math::operator+(Vec, Vec) > 向量加法
//! @operator int C::operator() > 转换到 int
//! @operator int operator(Temperature) > 从 Temperature 转换到 int
//! @type UserID > 类型
//! @struct Point > 结构体
//! @class Counter > 类
//! @enum Color > 枚举
//! @member value > 成员
//! @constructor Counter::Counter(int) > 初始化
//! @destructor Counter::~Counter() > 释放
```

```text
tag 按功能分类：
  调用目标：@function @method @operator @constructor @destructor
  类型：@type @struct @class @enum
  成员与数据：@member @constant @variable
  命名空间：@namespace
  子 tag：@parameter @returns

tag 名受语言包控制
@ 符号不映射
说明正文不映射
```

```text
类型/成员：
  @type    type 定义
  @struct  struct 定义
  @class   class 定义
  @enum    enum 定义
  @member  struct/class/enum 成员

@object 不是 tag

运算符/析构/构造不能用 @function/@method
必须使用：
  @operator R [namespace::][class/struct::]operator[symbol]([param])
  @constructor [namespace::][class/struct::]Type([param])
  @destructor [namespace::][class/struct::]~Type()

转换运算符：
  class 成员：@operator R C::operator()
  struct 自由：@operator R operator(S)
  调用运算符：@operator R C::operator()()
  返回类型 R 写在签名前

函数/方法：
  @function R [namespace::]name([param])
  @method R [namespace::][class/struct::]name([param])
  @method R C::name(param) const

模板：
  @function R name<T>([param])
  @class C<T>
  @method R name<T>([param])

类型 tag 只挂定义，不挂前向声明
模板主定义/偏特化/全特化按其实参写 @class

  模板外：必须写 <...>
  模板内：可省略 <...>
  <...> 是模板参数列表，不是实例化实参
  只去掉 template 关键字：template<T, U> → name<T, U>
  类模板类体内：不写类模板限定，不写类模板参数
  方法模板自己的 <U> 仍按模板外/内规则

  类模板 + 方法模板：
    @method R C<T>::name<U>([param])   // 模板外
    @method R name<U>([param])         // 类模板内、方法模板外
    @method R name([param])            // 方法模板内

裸名：
  @function name
  @method name
  @operator C::operator+
  @operator C::operator()        // 所有调用运算符重载
  @operator C::operator          // 所有转换重载
  @operator operator             // namespace 内所有自由转换重载
  不写返回/参数列表 → 整个重载集

@operator C::operator() 裸名：
  所有调用运算符重载
  不包括转换函数

@operator C::operator 裸名：
  所有转换重载
  不包括调用运算符

@operator operator 裸名：
  namespace 内所有自由转换重载

成员内（省略 C::）：
  @operator operator             // 所有转换重载
  @operator operator()           // 所有调用重载
  @operator int operator()       // int 转换重载
  @operator int operator()()     // 零参调用重载
  @operator int operator()(int)  // 单参 int 调用重载
  @operator operator+            // 所有 + 重载

operator() 带 R = 特定转换；不带 R = 调用重载集

特定签名：
  必须写返回类型 R + 限定名
  R 必须在 namespace::/class:: 之前
  函数/方法/调用运算符再写参数列表
  @function int name(int)
  @method int name(int)
  @operator int C::operator()      // 转换
  @operator int C::operator()(int) // 调用

只写参数列表不写返回类型不是完整签名
R name() = 零参重载，不是整个集合

在 class/struct 体内：
  可省略当前类型的限定前缀
  裸名 = 当前类型成员
  仍需写 R/operator/类型名/参数列表

在 namespace 内：
  裸名 = 当前 namespace
  ::name = 顶层名字（允许，但不推荐）

跨 namespace/跨作用域：
  必须写限定名
```

```text
namespace math 内：
  @function add      → math::add
  @function ::add    → 顶层 add（允许，但不推荐）
  @operator operator → math 内所有自由转换重载
  @operator operator+ → math 内所有自由 + 重载
  @operator int operator(S) → math 内 S 转 int 重载

当前 class/struct 内：
  @method get        → 当前类型的方法
  @operator Counter& operator+=(const Counter&) → 当前类型的成员运算符
```

```text
关键字统一 ASCII 小写
语言包控制：
  关键字名
  @ 后的 tag 名
  # 后的预处理命令名
  可选运算符全角/半角折叠
不映射：
  @/# 符号
  说明正文
  宏名/宏体
  命令参数
  标识符/字符串

语言包选择：
  根入口 .rc 第一行 --lang <id>
  .lang 是 UTF-8 JSON
  id / caseSensitive / widthInsensitive / words
  无 --lang → 只用 canonical
  导入文件禁止 --lang
  CLI 不覆盖
```

---

## 2. 关键字

```text
字面量：
  true false null nullptr

流程控制：
  if else while do for switch case default break continue return exit

异常：
  try catch finally throw

类型与类型声明：
  void bool char short int long float double signed unsigned auto
  class struct enum type

声明与作用域：
  const static explicit namespace using alias template

模块与扩展：
  import export embed

访问与对象：
  public private protected this

内存管理：
  new delete

运算符与查询：
  operator sizeof countof typeof typecast alignof
```

```text
上下文说明符，不是关键字：
  main
  pack(N)
  virtual
  override
  final
```

```text
不是关键字，不要当关键字用：
  object
  function
  method
```

```text
错误写法：
  object A { ... }
  function f() { ... }

正确写法：
  class A { ... }
  int f() { ... }
```

### 2.1 导入

```rc
import <stdint>
import <stdptr>
import <vector>
import <network>
import <typeinfo>

import "x.rcl"
```

```text
标准库/系统模块：
  必须用 import <name>
  name 不带扩展名
  name 不是路径
  标准库公共 API 是 .rc 文件
  实现由工具链选择 src 文件

路径/源码包：
  必须用 import "path"
  import 只导入目标文件的 export 声明
  目标未 export 的声明不可见
  只导入，不重导出
  export import "path" 导入并重导出
  import / export import 在声明位置生效
  导入符号只在 import 语句之后可见
  前面的声明不能引用导入符号
  不提升到模块顶部
  import / export import 写单行、不带 ;
  export 是声明修饰符，export 声明仍用 ;
```

```text
embed 注册：
  embed "源" "目标"
  两个字符串字面量，不带括号/逗号
  顶层、不带 ;
  允许跨行
  第二个字符串后结束
  embed 使用表达式仍按普通语法写 ;
```

```text
embed：
  vpath 以 / 结尾 = 目录；否则文件
  sourcepath 相对源文件目录
  embed(vpath) → const unsigned char[N]
  embed<T>(vpath) ≡ T(embed(vpath))
  字节+长度来自资源；T 正常构造，运行期执行
  T(const unsigned char*, long)；不是编译期构造 T
  vfile = const char*（运行期）
  embed(vfile, p, n) / embed<T>(vfile, out) → bool
  路径禁止绝对/./../反斜杠/通配符
  不提供目录视图/枚举
```

```text
import <name>：
  导入目标文件的 export 声明，未 export 不可见
  只导入，不重导出
  不允许 export import <name>

export import：
  只用于路径/源码包
  导入并重导出目标文件的 export 声明
```

```text
type 是语言关键字
不能 import <type>
类型信息模块用：
  import <typeinfo>
  TypeInfo

类型信息：
  typeid 不是关键字/不是原生类型
  typeof(T) → const (void*)
  typeof<TypeInfo>(T) = TypeInfo(typeof(T))
  TypeInfo 构造签名：TypeInfo(const (void*))
  vtable[-1] 存 const (void*) 描述符指针
  const (void*) 是只读 void 指针（const 指针）
  const void 非法；因此 const void* 非法
  typeof / TypeInfo / vtable[-1] 都使用 const (void*)
  描述符内容只读由 typeinfo ABI 约束
  typecast<T> 使用描述符指针，不依赖 TypeInfo 库
  描述符字段/布局由 typeinfo ABI 定义
  编译器/运行时/装载器必须生成并归一化
  不完整类型 typeof 返回 INCOMPLETE 描述符
  TypeInfo 布局查询对不完整类型报告不可用
```

### 2.2 预处理与 #cmd

```text
指令按功能分类：
  宏定义：#define
  条件编译：#if #ifdef #ifndef #else #else if #else ifdef #else ifndef #endif
  原生绑定：#cmd

命令名受语言包控制
# 符号不映射
命令参数不映射

宏作用域：
  当前源文件/TU，定义之后生效
  import 不导入宏
  不重复定义
  不支持 #undef/函数宏/token 拼接/字符串化
```

```text
预定义宏（编译器必须提供）：
  DEFAULT
  CDECL
  STDCALL
  FASTCALL
  WIN64
  SYSV64

调用约定（编译器扩展）
  RC 核心不定义 calling convention
  由预定义 token 提供
  不是关键字，不受语言包控制
  推荐用于函数类型前缀
  也用于 #cmd 调用约定位置
  ABI 语义和类型兼容由实际编译器/工具链定义
  RC 作者应避免把这些名称用作标识符
```

```text
#cmd 函数值（编译器扩展）：
  #cmd 声明约定决定类型
  STDCALL R(S) f / STDCALL R(S)* fp
  DEFAULT/CDECL/STDCALL/FASTCALL/WIN64/SYSV64 都可取值
  函数值/指针约定必须与声明一致
  是否支持由编译器扩展/目标 ABI 决定
  #cmd 不可作模板
```

```text
import / export 是声明关键字，不是预处理指令
不支持 #include / #undef / #elif / defined / 函数宏
```

```rc
#define MAX 10

#ifdef MAX
    int n = MAX;
#else ifdef TEST
    int n = 1;
#endif

#cmd "lib.dll" STDCALL int add(int, int);
```

```text
#define 只做对象宏文本替换
符号别名用 alias
类型别名用 using
#cmd 不是 export
#cmd 使用 C ABI
```

---

## 3. 类型写法

```rc
int x;
long n;
double d;
bool ok;
char c;

int* p;
int& r = x;
const int* cp;
const (int*) q;

int[3] a;
int[] b = { 1, 2, 3 };
int[2][3] m;
```

```text
类型在前，变量名在后
数组符写在 {
  类型名之后
  变量名之前
}
```

```text
错误：
  int a[3];

正确：
  int[3] a;
```

```text
sizeof / alignof / countof 单值结果：unsigned long
countof(pack...)：unsigned long[N]
```

```text
函数类型：
  int(int)
函数指针：
  int(int)*
函数值/函数指针：
  FunctionName → 函数值
  &FunctionName → 函数指针
  f(S) / (*fp)(S)
  函数指针必须写 &
  函数值不能隐式转成函数指针

重载选择（完整见 03 §3.4.1）：
  直接调用：按实参、默认参数、模板推断选
  取值/取址：cast 目标 > 上下文目标 > 无目标
  auto 无目标：只在单候选可推断；多候选歧义
  显式选择：
    auto f = (R(S))FunctionName
    auto fp = (R(S)*)&FunctionName
    auto m = (C::R(S))C::Method
    auto mp = (C::R(S)*)&C::Method
  函数值 cast 不带 &；函数/方法指针取址必须带 &
  目标包含返回类型；默认参数不缩短函数类型
  目标不穿过条件/算术表达式；实参位置需唯一形参类型
  模板值：目标可推断类型参数；无目标需具体实例 Name<T...>
  模板值书写：
    函数模板：id<int>
    方法模板：C::map<int>
    类模板的方法模板：Box<int>::map<double>
    指针加 &：&id<int> / &C::map<int> / &Box<int>::map<double>
    类模板实参必须显式；方法模板实参可显式或由目标推断
    类模板参数不能由目标推断
    方法模板具体实例可取值/取址，不再禁止
方法值：
  C::R(Args...)
方法指针：
  C::R(Args...)*

方法值/方法指针：
  C::method → 方法值
  &C::method → 方法指针
  调用：mv(&obj, args...) / (*mp)(&obj, args...)
  首参是 this（C*）
  C::R(Args...) → R(C*, Args...)       方法值 → 函数值
  C::R(Args...)* → R(C*, Args...)*     方法指针 → 函数指针
  退化后丢失方法/owner 类型信息
  退化前后对应调用写法相同
  反向禁止
  不支持 C::* / .* / ->*
组类型：
  (int, bool)
```

```text
const 修饰其后的完整类型表达式
单个 (T) 只是消歧
(T1, T2) 两个以上才是组类型
```

### 3.1 声明与定义

```text
class C; / struct S; / type T; / enum E; 合法（不完整类型）
class C : Base {} / struct S : Base {} 是完整空定义
enum E : BaseEnum {} 是完整复制定义

结尾：
  前向声明（无 {}）：以 ; 结尾
  所有类型定义：不写 ;
  class/struct/enum 定义必须有 {}；无 {} 的完整定义非法
  type 定义（type T Base）无 {}，是唯一无 {} 类型定义
  空完整定义也必须写 {}

位置：
  类型定义与前向声明允许顶层、namespace、顶层/namespace 模板组
  类内方法模板组内仍禁止嵌套类型

结尾适用范围：
  不写 ;：类型定义、带实现体的函数/方法定义
  以 ; 结束：变量定义、数据成员定义、函数声明
  = delete 是删除定义，以 ; 结束
  = 0 是纯虚声明，以 ; 结束

定义顺序：
  同一实体声明必须在完整定义之前
  完整定义后不得再声明/前向声明
  模板特化是独立实体，不算主模板重复声明

名称可见：
  不进行隐式前向提升
  顶层/namespace 先用后声明不合法
  显式前向声明后可互相引用
  类成员名在整个类体内可见，成员函数体可见完整类
  using/import 在声明位置生效，不前向

不完整类型：
  仅指针/引用等不要求布局/底层/成员/基类的位置可用
  需要 layout/底层/成员/基类时必须完整

不完整类型只能：
  指针/引用
  指针/引用函数声明
  typeof
  export
  using 别名
  模板中仅以指针/引用使用类型参数

不完整类型不能：
  按值对象/字段/数组/基类
  type Base / enum BaseEnum
  按值参数/返回值
  sizeof/alignof/countof
  new/delete/typecast
  模板实例化需要布局/底层/成员/基类
```

```rc
int f(int x);          // 函数声明
int f(int x) { ... }   // 函数定义

class C {
    int x;             // 数据成员定义
    void g();          // 方法声明
    void h() { ... }   // 方法定义
}

void C::g() { ... }    // 类外定义
```

```text
class 数据成员 = 定义（布局，以 ; 结束）
函数/方法/构造/析构/运算符：
  有实现体 = 定义（不写 ;）
  = delete = 删除定义（以 ; 结束）
  = 0 = 纯虚声明（以 ; 结束）
  其他无实现体 = 声明（以 ; 结束）
```

```text
透明别名：
  using 别名 目标;
type 是 nominal 类型定义，不是透明别名
```

```text
alias：
  alias A f;             整个重载集
  alias A f(int);        恰好一个匹配
  alias A C::m(int) const; const 方法
  alias 名本身不可重载
  无匹配 / 多匹配 → 错误
  不可重载目标不能带签名
  签名不含返回类型
```

---

## 4. 变量与常量

```rc
int x = 1;
const int n = 3;
static int counter = 0;
```

```text
const：
  只读
  初始化器是编译期常量时，可用于数组长度/索引

static：
  只用于局部变量
  不控制可见性
```

```text
const int n = 3;
int[n] a;

const int m = f();   // f() 不是编译期
int[m] b;            // 错误
```

```text
null：
  标量/bool/struct/定长数组的零值
  不能用于 class/引用/指针

nullptr：
  只用于指针

int x = null;       ✅
int x = nullptr;    ❌
T* p = nullptr;     ✅
T* p = null;        ❌
```

---

## 5. 函数

```rc
int add(int a, int b) {
    return a + b;
}

void hello() {
}
```

```text
返回类型必须写
参数类型必须写
核心函数类型：返回值(参数列表)
C 风格无类型变参：R(S, ...) / R(S, ...)*
编译器扩展推荐：调用约定 返回值(参数列表)
无前缀 = DEFAULT
STDCALL int(int) / STDCALL int(int)*
STDCALL (STDCALL int(int)*)(int)
约定类型身份/兼容由编译器扩展定义
回调声明（编译器扩展）：
  STDCALL int callback(int a) { ... }
  STDCALL []int(int a) { ... }   // 仅空捕获列表
  export STDCALL int callback(int a);
```

```text
函数名作为值 → 函数值
函数指针必须写 &FunctionName
& 不能省略
```

```text
程序入口：
  每个 .rc 是模块/TU
  无源码级 script/module 标记
  唯一的 main 定义 → 程序
  无 main → 库
  main：
    int main()
    int main((const char*) args...)
  main 必须默认约定；不能写 STDCALL / export / static；不能用 C 风格无类型 ...
  args[0] = 程序名；args[1..] = 用户参数
  顶层只允许声明/定义
```

```text
全局初始化：
  先零初始化
  模块内按声明顺序动态初始化
  依赖模块先于导入方
  初始化环 → 编译错误
  全部动态初始化完成后进入 main
  全局析构逆序
  初始化异常/错误 → 启动失败；已完成对象不保证析构
  exit / 运行期错误不跑用户析构
```

```text
函数值调用：
  f(S)
函数指针调用：
  (*fp)(S)
变参函数值/指针：
  R(T...) / R(T...)*
  f(args...) / (*fp)(args...)

C 风格无类型变参（stdarg）：
  R(S, ...) / R(S, ...)*
  S 至少一个固定参数
  ... 无名、最后、最多一个
  没有 args/countof/下标
  只用于自由函数；方法/构造/析构不用
  C ABI；x86 Windows 为 cdecl
  import stdarg;
  VaList ap;
  va_start(ap, last);
  T v = va_arg<T>(ap);
  va_end(ap);
  va_copy(dst, src);
  VaList 是 ABI 不透明类型；不能复制赋值；由 va_start/va_copy 初始化
  va_arg 不检查实际类型/剩余数量
  C ABI 标量用 CInt/CLong/CLongLong/CDouble 等 C 别名
  函数模板可以带 ...；所有实例化同一 C varargs ABI
  函数模板的调用约定固定在定义，不能按实例化改变
  alias/重载不能用调用约定区分；alias 继承目标约定
  f(int) 与 f(int, ...) 可并存；... 候选优先度最低
  默认参数只在固定参数上
  alias 签名可带尾部 ...；alias 继承目标 C ABI
  #cmd 变参函数值和函数指针为 R(S, ...) / R(S, ...)*
  #cmd 可声明接受 VaList 的 C v* 函数
  方法/构造/析构不用裸 ...；不提供 C varargs lambda
  上下文回调：native 接收 (R(S, void*)* entry, void* context)
  捕获 lambda/方法 this 需用户写 thunk + context；不自动转裸函数指针
  native 导出名必须由工具链显式配置；export 不改写 native 符号名

方法值调用：
  mv(&obj, args...)
方法指针调用：
  (*mp)(&obj, args...)
  变参方法值/指针与函数值/指针同形，首参 this
  方法指针必须写 &C::method
  方法值写 C::method

const 方法：
  this 是 const C*
  (const C)::R(S) m = C::method
  (const C)::R(S)* mp = &C::method
  方法值/指针退化为：
    C::R(Args...)          → R(C*, Args...)
    C::R(Args...)*         → R(C*, Args...)*
    (const C)::R(Args...)  → R(const C*, Args...)
    (const C)::R(Args...)* → R(const C*, Args...)*
  退化前对应调用写法相同
  丢失方法/owner 类型信息
  反向禁止
```

---

## 6. 结构体

```rc
struct Point {
    int x;
    int y;
}
```

```text
struct：
  纯数据
  只有字段
  无方法
  无构造/析构
  无成员运算符
  值语义
  单继承
  基类只能是 struct
  隐式 public 继承
```

```text
顺序初始化：
  Point p = { 1, 2 };

指定初始化：
  Point q = { .x = 0, .y = 1 };

不可：
  中间空位
  重复字段
  未知字段
```

```text
数组指定初始化：
  int[3] arr = { [0] = 1, [2] = 3 };

不可与顺序混写
不可重复/越界
```

```text
struct 派生 → 基：
  值切片允许
  只复制基类子对象
  B& / B* 仍需显式
```

---

## 7. 类

```rc
class Worker {
    public {
        Worker();
        ~Worker();
        int run(int a);
    }
    private {
        int state;
    }
}
```

```text
class：
  字段/方法/构造/析构/运算符
  单继承
  public/private/protected 访问块
  无基类时写 class C { ... }
```

```text
访问块写法：
  public { ... }
  private { ... }
  protected { ... }

不是：
  public:
```

```text
构造：
  Foo f(1);
  Foo g = Foo(1);

不支持：
  Foo f = { ... }
  .field = ...
```

```text
构造初始化列表：
  Foo f(1) : Base(2), x(3) {
  }
```

```text
class 值切片：
  class → class 允许
  class → struct 禁止
```

```text
this：
  非 const 方法：C*
  const 方法：const C*
  不可赋值/取址

const 方法：
  const 进入重载签名
  const 对象只调用 const 方法
  const 方法不能写非 const 字段
  没有 mutable
  方法值：(const C)::R(S)
  方法指针：(const C)::R(S)*
  虚方法可取值/取址，调用时虚分派
  纯虚方法也可取值
  构造/析构/运算符/转换函数不可取方法值/指针
  继承方法可用派生 C::m 取名
```

---

## 8. 虚函数

```rc
class Base {
    public {
        virtual void run(int x);
        virtual ~Base();
    }
}

class Derived final : public Base {
    public {
        void run(int x) override;
        ~Derived() override;
    }
}
```

```text
virtual / override / final 是上下文说明符
不是关键字
```

```text
final 类：
  class Derived final : Base { }

final 方法：
  void run() final;
```

```text
override：
  参数表后
  必须匹配基类 virtual
```

```text
变参虚方法：
  virtual R f(T...);
  直接调用走普通解析 + 虚分派
  override 必须同包形状/类型/const/返回
  纯虚允许
  默认参数静态绑定，不进签名
```

```text
纯虚：
  virtual void run() = 0;
```

```text
class 有纯虚方法 → 抽象类
抽象类不能值实例化
派生必须实现全部纯虚
```

---

## 9. 命名空间

```rc
namespace math {
    int add(int a, int b) {
        return a + b;
    }
}

using math::add;

int x = math::add(1, 2);
```

```text
限定符：::
成员访问：.
```

```text
命名空间可合并
同名块合并
```

---

## 10. 模板

```rc
template<T> {
    T id(T x) {
        return x;
    }
}
```

```text
模板组：
  template<...> { ... }

组内：
  只允许声明
  参数不泄漏到组外
  空组非法

不支持：
  默认模板参数
  模板模板参数（非包）
  类模板实参省略
```

```rc
template<T> {
    class Box;
}

template<T> {
    class Box { T value; }
}

template<T> {
    class Box<T*> { T* value; }
}

template<> {
    class Box<int> { int value; }
}
```

```text
类模板：
  主模板前向：template<T> { class Box; }（;）
  主模板定义：template<T> { class Box { ... } }（无 ;）
  偏特化：template<T> { class Box<T*> { ... } }（无 ;）
  全特化：template<> { class Box<int> { ... } }（无 ;）

  特化是独立实体，不算主模板重复声明
  template<> 空参数列表只用于显式全特化
```

```text
函数模板可推断类型参数
值参数/参数包不推断
```

```text
类模板偏序：
  双向推导相等 → 歧义
  单向更特化 → 选它
  组包/平坦包不互比
  包长度不 tie-break
  函数模板不做偏序

模板值：
  id<int> / C::map<int> / Box<int>::map<double>
  &id<int> / &C::map<int> / &Box<int>::map<double>
  const 方法模板目标：(const C)::R(S)
  类模板实参必须显式
  方法模板实参可显式或目标推断
```

```text
运行期参数包：
  void f(int... args)
  void g((int, bool)... args)
  函数、方法、构造函数同一套语法
  变参方法值/指针与变参函数值/指针同形，首参 this
  虚方法直接变参：普通方法解析 + 虚分派
  override 同包形状；纯虚允许；默认参数静态绑定
  args[i] / args[i][j]
  countof(args)
  组值实参写 (v1, v2)
  包必须最后
```

---

## 11. 语句

```rc
if (x > 0) {
    return 1;
} else {
    return 0;
}

while (x > 0) {
    x--;
}

do {
    x++;
} while (x < 10);

for (int i = 0; i < 10; i++) {
}

switch (x) {
case 1:
    break;
default:
    break;
}
```

```text
if/else/for/while 分支必须用 {}
不接受单语句分支
```

```text
exit(expr);
  expr 必须是整数
  退出码 0–255，超出取模
  终止当前执行
  不跑析构
  不能被 catch
```

```text
异常：
  try { } catch (...) { } finally { }
  throw e;
```

---

## 12. 指针与引用

```rc
int x = 1;

int* p = &x;
int& r = x;

*p = 2;
r = 3;
```

```text
指针/引用是地址语义
空指针使用 nullptr
```

```text
指针运算：
  T* + n / n + T* / T* - n：按 sizeof(T) 步长
  T* - T*：同一数组/对象，结果为 long
  p[i] = *(p + i)
  a[i] = *(a + i)
  &array → T[N]*
  &function / &method / &lambda 按取值规则

不允许：
  void* 算术（字节操作用 unsigned char*）
  函数指针/方法指针算术
  nullptr 解引用/算术
  跨对象指针比较/相减
  简写 i[a]
```

```text
隐式指针转换：
  nullptr → 任意指针
  T* → const T*
  非 const T* → void*
  数组 → 指针
  函数名 → 函数值；&函数名 → 函数指针
  class 基/派生指针转换不隐式

显式转换才允许：
  void* → T*
  去 const
  不相关指针
  继承层次指针
  class/struct 之间
  整数 ↔ 指针
  函数 ↔ void*
```

```text
new / delete：
  new T
  new T(args...)
  new T[n]
  delete p
  delete nullptr
  没有 delete[]
  没有 placement new
  没有 new T{}
  分配失败 → 运行期错误
```

```text
引用写的是被引用对象的值
不是地址
```

---

## 13. lambda

```rc
auto f = [base]int(int x) {
    return base + x;
};
```

```text
语法：
  [捕获] 返回类型(参数) { 体 }

必须写：
  捕获列表
  返回类型
  参数列表
  函数体

捕获：
  [] 无捕获
  [x] 值
  [&x] 引用
  [this]
  [x, &y] 混合

不支持：
  [=]
  [&]
  mutable
```

```text
闭包：
  唯一类型，不可命名
  operator() 为 const
  按值捕获随闭包复制/移动/析构
  没有普通 Closure* 指针

无捕获 lambda：
  R(S) f = lambda;
  R(S)* fp = &lambda;
  不写 & 不能转函数指针

捕获 lambda：
  不能转函数值/函数指针
  保存使用 Function 库
```

```text
lambda 调用约定（编译器扩展）：
  空捕获 lambda 可写 STDCALL []int(int){...}
  带约定后可转同约定函数值/指针
  捕获 lambda 不能带约定
```

---

## 14. 重载与转换

```text
匹配等级：
  精确
  宽化
  值切片
  用户定义转换
```

```text
唯一最优 → 调用
并列最优 → 歧义
无可行 → 未解析
```

```text
隐式窄化禁止
隐式丢弃 const 禁止
class → struct 隐式切片禁止
```

```text
转换函数：
  class 成员：R operator() const
  struct 自由：R operator(S)
  explicit 可选

目标 R 属于转换函数身份：
  多个转换函数可有不同 R
  相同 source/target 只能有一个
  一个序列最多一次用户定义转换
  不得 A → B → C 链式
  explicit 不属于签名
  不能同时声明 explicit 与隐式版本
```

```text
区分：
  R operator() const     转换到 R
  R operator()(Args...)  调用运算符
  R operator()()         零参调用运算符
  R operator(S)          struct 自由转换
  R operator-(S)         一元运算符
```

```text
语言源码不采用：
  R operator(R)(S)
  R operator(R)()
目标 R 已由返回类型确定

文档 tag 签名包含 R：
  @operator R C::operator()      // class 成员转换
  @operator R operator(S)        // struct 自由转换
  @operator R C::operator()()    // 零参调用
```

---

## 15. 不要这样写

```text
错误：
  object A { ... }
  function f() { ... }
  method m() { ... }

错误：
  int a[3];

错误：
  Foo f = { ... };

错误：
  /* block comment */

错误：
  内建 print/printf/length

错误：
  public:

错误：
  [=] / [&] 捕获

错误：
  从 archive/ 抄旧语法
```

```text
RC 的核心语言不内置 I/O/打印/线程
这些属于标准库/外部库
```

---

## 16. AI 生成代码前检查

```text
[ ] 关键字是 canonical ASCII 小写
[ ] 没有把 object/function/method 当关键字
[ ] 函数有返回类型
[ ] 数组类型写在变量名前
[ ] const 作用域明确
[ ] struct 初始化用 .field，不是 名: 值
[ ] class 只能构造初始化
[ ] 访问控制用 public { }，不是 public:
[ ] 分支都有 {}
[ ] 没有 /* */
[ ] null 与 nullptr 不混用
[ ] 数字字面量没有后缀；整数常量按目标范围检查；无目标 int→long
[ ] 字符/字符串转义只使用 C++ 字符字面量转义
[ ] 浮点字面量唯一目标类型化；无目标 → double
[ ] import 只在声明位置之后可见，不提升到模块顶部
[ ] 没有隐式前向提升；函数/变量先声明后使用
[ ] main 只能是 int main() / int main((const char*) args...)
[ ] 无源码级 script/module 标记；程序由唯一 main 决定
[ ] const 方法 this 是 const C*；const 方法值类型是 (const C)::R(S)
[ ] 方法值/方法指针调用首参是 this；退化后丢失类型信息
[ ] lambda：无捕获转函数值，&lambda 转函数指针
[ ] new T(args...) / new T[n]；没有 new T{} / placement / delete[]
[ ] alias 裸名整个重载集；带签名恰好一个；alias 名不可重载
[ ] void* 不可算术；字节算术用 unsigned char*
[ ] struct 没有方法/构造/析构/成员运算符
[ ] 没有内建 print/I/O
[ ] 没有把 Runner/Context/ABI/格式写进语言语义
```

---

## 17. 不确定时

```text
1. 查 language/SPEC.md
2. 查本速查
3. 查 language/CONFORMANCE.md
4. 仍不确定 → 标为待定
```

```text
不要：
 用 C++ 推断
 用 Java 推断
 用旧 archive 推断
 自己发明语法
```

---

## 18. 待定

```text
语言语法/语义待定：
  语言核心没有待定项。
  调用约定扩展语法已定（STDCALL 函数/导出、STDCALL []...）；
  工具链实现细节与 .lang 部署见 toolchain/PENDING.md。
标准库：不属于语言原生规范 → stdlib/PENDING.md
实现限制：不属于语言语义 → toolchain/PENDING.md
```

```text
不要因为标准库未定
就修改语言规范
```
