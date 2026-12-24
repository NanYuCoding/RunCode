# 1. 源码与词法

## 1.1 源文件

**设计意图**：源文件是 UTF-8 字节流；语言不依赖路径、文件系统或构建系统。

**规则 RC-LEX-01**

```text
源文件按 UTF-8 读取
语言本身不依赖文件路径
源文件扩展名由实现定义
产品约定使用 .rc
实现可以接受文件开头的 BOM，但 BOM 不属于任何标记
```

**用法**

```rc
// hello.rc
int main() {
    return 0;
}
```

**检查**

```text
非法 UTF-8 → 词法错误
源文件字节内容不因文件路径或语言包改变
```

## 1.2 空白与换行

**设计意图**：空白只用于分隔标记。换行不强制结束语句，避免 C++ 风格之外隐藏的行语义。

**规则 RC-LEX-02**

```text
空格、Tab、CR、LF 用于分隔标记
连续语句可以写在同一行
换行不自动结束声明或表达式
语句结束由 ; 或语法结构决定

例外：
  注册语句 import / export import：
    不写 ;
    必须保持单行
    换行结束

  embed 注册语句：
    不写 ;
    embed "vpath" "sourcepath"
    允许跨行
    第二个字符串字面量后结束
```

**用法**

```rc
int x = 1; int y = 2;
```

```rc
import <typeinfo>
```

```text
注册语句：
  import / export import：
    一行一条
    不写 ;
    不允许跨行
    尾随 // 注释仍按行注释处理

  embed "vpath" "sourcepath"：
    不写 ;
    允许跨行
    第二个字符串字面量后结束
```

## 1.3 注释

**设计意图**：只保留行注释和文档注释；文档注释只供文档工具收集，不参与执行。块注释容易嵌套并隐藏代码，因此不支持。

**规则 RC-LEX-03**

```text
只允许：
  // 行注释
  //! 结构化注释

禁止：
  /* ... */
```

```text
// 行注释到行尾结束
//! 结构化注释到行尾结束
//! 不影响执行语义，只供文档工具收集
//! 不进中间产物
```

结构化文档注释的写入方式：

```text
//! @tag [名字] [> 说明]
```

```text
tag 必须是 ASCII canonical 小写
名字可以省略；省略时回落到所挂声明的名字
> 之后是说明文本
一组连续 //! 组成一个文档块
文档块挂到下一行最近的声明

@operator / @constructor / @destructor：
  必须写名字/签名，不适用“名字省略”
  在 class/struct 体内可省略当前类型的限定前缀
  当前 namespace 内裸名 = 当前 namespace
  ::name = 顶层（允许，但不推荐）
```

```text
支持的 tag（按功能分类）：

调用目标：
  @function     自由函数；裸名选定整个重载集
  @method       方法；裸名选定整个重载集
  @operator     运算符（成员或非成员）
  @constructor  构造
  @destructor   析构

类型：
  @type         type 定义
  @struct       struct 定义
  @class        class 定义
  @enum         enum 定义

成员与数据：
  @member       成员（struct/class/enum 成员）
  @constant     常量
  @variable     变量

命名空间：
  @namespace    命名空间

子 tag：
  @parameter    参数
  @returns      返回值
```

```text
tag 名受语言包控制
@ 符号不映射
说明正文不映射
```

```text
说明文本与选择：
  不带 >：
    只选中目标
    不设置、不覆盖已有说明
  带 > 且后面有文本：
    设置/覆盖该目标的说明
  > 后为空：
    清空该目标的说明

无 > 与 > 空不同：
  无 >  = 只选中
  > 空  = 清空
```

```text
主 tag：
  @function @method @operator @constructor @destructor
  @member @type @struct @class @enum @constant @variable @namespace

子 tag：
  @parameter @returns

子 tag 只用于函数/方法/运算符/构造函数：
  必须出现在同一文档块内、主 tag 之后
  归属于它前面最近的主 tag 选中的目标
  主 tag 必须选中单个可调用目标
  裸名选中的整个重载集不能作为子 tag 的父目标
  即使只有一个重载，也要写特定签名

@parameter：
  写参数名，不写类型
  参数名必须存在于父声明
  同名重复 → 错误

@returns：
  不写名字
  只用于有返回值的函数/方法/运算符/转换函数
  构造函数/析构函数 → 错误
  重复 @returns → 错误
```

```text
@object 不是 tag
类型声明使用：
  @type    type 定义
  @struct  struct 定义
  @class   class 定义
  @enum    enum 定义

类型 tag 只挂完整定义：
  class C; / struct S; / type T; / enum E; 是前向声明，不是文档目标
  前向声明前不能挂类型 tag
  模板主定义：@class Box<T>
  偏特化定义：@class Box<T*>
  显式全特化定义：@class Box<int>
  特化 tag 的实参按该特化书写

方法签名：
  @method R C::m(S)
  @method R C::m(S) const
  const 方法 tag 在参数表后写 const

@member 用于：
  struct 成员
  class 成员
  enum 成员
```

```text
@member / @method / @operator / @constructor / @destructor
都是主 tag，不是子 tag
```

```text
运算符/析构/构造不得用 @method 或 @function 表示
必须使用各自的专用 tag
```

```text
@function / @method 的文档目标：
  //! @function R [namespace::]name([param]) > ...
  //! @method R [namespace::][class/struct::]name([param]) > ...

裸名（不写 R、不写参数列表）：
  选定该名字的整个重载集
  文档块可放在集合中任一重载前
  文档归属于整个重载集

特定签名：
  必须包含返回类型 R、名字、参数列表
  只写参数列表不写返回类型不是完整签名
  文档归属于参数类型匹配的单个重载

R name()：
  选定零参数重载；不是整个重载集
```

```text
函数/方法名在作用域内解析
当前 namespace 内裸名 = 当前 namespace 内的名字
当前 class/struct 体内裸名 = 当前 class/struct 的成员
::name = 顶层名字（允许，但不推荐）
跨 namespace/跨作用域必须写限定名
参数列表使用参数类型，不使用形参名
```

```text
namespace math 内：
  //! @function add > math::add
  //! @function ::add > 顶层 add（允许，但不推荐）

当前 class/struct 内：
  //! @method get > 当前类型的方法
  //! @operator Counter& operator+=(const Counter&) > 当前类型的成员运算符
```

```text
@function R [namespace::]name([param]) > ...
@method   R [namespace::][class/struct::]name([param]) > ...

@operator R [namespace::][class/struct::]operator[symbol]([param]) > ...
@operator R [namespace::][class/struct::]operator()([param]) > ...
@operator R [namespace::][class/struct::]operator() > ...
@operator R [namespace::]operator([param]) > ...

@constructor [namespace::][class/struct::]Type([param]) > ...
@destructor  [namespace::][class/struct::]~Type() > ...
```

```text
R 必须在限定名之前
  正确：@function int math::add(int, int)
  正确：@method int C::get(int)
  正确：@operator Vec& C::operator+=(const Vec&)
  正确：@operator int math::C::operator()
  正确：@operator int math::operator(S)
  错误：@function math::int add(int, int)
```

```text
模板 tag：
  @function R name<T>([Param])
  @class C<T>
  @method R name<T>([Param])
  @method R [namespace::]C<T>::name<U>([Param])

类模板 + 方法模板：
  C<T>   类模板参数列表
  name<U> 方法模板参数列表
  R 仍必须在限定名之前
  实际 tag 必须写 R：@method R C<T>::name<U>(...)

  模板外：
    @method R C<T>::name<U>([Param])
  类模板内、方法模板外：
    @method R name<U>([Param])
  方法模板内：
    @method R name([Param])

  非模板方法：
    @method R C<T>::name([Param])
  非模板类的方法模板：
    @method R C::name<U>([Param])

<T>：
  模板参数列表，按声明写
  只去掉 template 关键字
  不是实例化实参
  例子：template<T, U> → name<T, U>
        template<T...>  → name<T...>
        template<long N> → name<long N>

模板外：
  必须写 <...>
  写在 template<...> { ... } 之前
  用名字选中组内声明
模板内：
  可省略 <...>
  模板内 = 引入这些参数的 template<...> { ... } 作用域内

模板外例子：
  @function R id<T>(T x)
  @class Box<T>
  @method R map<T>(T x)

模板内例子：
  @function R id(T x)
  @class Box
  @method R map(T x)
```

```text
类模板的成员：
  类体内用 @member / @method / @operator
  不写类模板限定，不写类模板参数 <T>
  类外仍按限定名规则
  方法模板自己的 <U> 仍按模板外/内规则
```

```text
文档签名包含返回类型 R
特定重载必须写 R + 限定名
函数/方法/调用运算符还要写参数列表
class 转换写 operator()，不写参数列表
裸名（不写 R、不写参数列表）= 整个重载集
只写参数列表不写返回类型不是完整签名
```

```text
文档签名与语言源码签名分离
  文档签名：tag 选择与归属；包含 R，R 必须在限定名前
  语言源码签名：仍由 03/04 定义；普通函数返回类型不参与重载
  转换函数：目标 R 是语言函数身份的例外
  文档 tag 不改变语言语法或重载规则
```

```text
@constructor / @destructor 没有返回类型
  不套用 R 签名规则
  仍写完整名字/签名
```

```text
裸名：
  @operator [namespace::][class/struct::]operator[symbol]
  @operator [namespace::][class/struct::]operator()
  @operator [namespace::][class/struct::]operator
  @operator [namespace::]operator

operator() 无 R = 所有调用运算符重载
operator 无 R  = 所有转换重载
operator() 带 R = 特定转换
operator()(...) 带 R = 特定调用
```

```text
普通运算符：
  @operator Vec& Vec::operator+=(const Vec&)

调用运算符：
  @operator int C::operator()()
  @operator int C::operator()(int)

转换运算符：
  @operator int C::operator()            // class 成员转换到 int
  @operator int operator(Temperature)    // struct 自由转换到 int

裸名：
  @function add
  @method get
  @operator C::operator+                // 所有 operator+ 重载
  @operator C::operator()               // 所有调用运算符重载
  @operator C::operator                 // 所有转换重载
  @operator operator                    // 命名空间内所有自由转换重载
```

```text
裸名 @operator C::operator()：
  选中 C 中所有调用运算符重载
  不包括转换函数

裸名 @operator C::operator：
  选中 C 中所有转换重载
  不包括调用运算符

裸名 @operator operator：
  选中 namespace 内所有自由转换重载

@operator C::operator+
  选中所有 operator+ 重载
```

```text
成员内（省略 C::）：
  @operator operator             // 所有转换重载
  @operator operator()           // 所有调用重载
  @operator int operator()       // int 转换重载
  @operator int operator()()     // 零参调用重载
  @operator int operator()(int)  // 单参 int 调用重载
  @operator operator+            // 所有 + 运算重载
```

```text
成员外：
  @operator C::operator()        // C 下所有调用重载
  @operator C::operator          // C 下所有转换重载
  @operator operator             // namespace 内所有转换重载
  @operator int C::operator()    // C 下 int 转换重载
  @operator int operator(S)      // namespace 内 S 转 int 重载
  @operator int C::operator()()  // C 下零参调用重载
  @operator int C::operator()(int) // C 下单参 int 调用重载
  @operator C::operator+         // C 下所有 + 运算重载
  @operator operator+            // namespace 内所有自由 + 运算重载
```

```text
namespace 内：
  @operator operator             // namespace 内所有自由转换重载
  @operator operator+            // namespace 内所有自由 + 重载
  @operator int operator(S)      // namespace 内 S 转 int 重载
  @operator Vec operator+(Vec, Vec) // namespace 内自由 + 的特定重载

限定到某个 namespace/class：
  @operator math::operator       // math 内所有自由转换重载
  @operator math::operator+      // math 内所有自由 + 重载
  @operator int math::operator(S) // math 内 S 转 int 的重载
  @operator math::C::operator()  // math::C 下所有调用重载
  @operator math::C::operator    // math::C 下所有转换重载
  @operator int math::C::operator() // math::C 下转换到 int 的重载
```

```text
operator[symbol]：
  普通运算符符号，如 operator+ / operator+= / operator[] / operator->

operator()([param])：
  调用运算符；参数列表可为空

operator()：
  class 成员转换，返回类型 R 是转换目标；源是 this

operator：
  裸名转换重载集；不带 R

operator([param])：
  struct 自由转换，返回类型 R 是转换目标；参数是源类型
```

```text
语言源码与文档 tag 的对照：
  语言源码 class 转换：R operator() const
  文档 tag 转换：@operator R C::operator()

  语言源码 struct 转换：R operator(S)
  文档 tag 转换：@operator R operator(S)

  语言源码调用：R operator()() / R operator()(Args...)
  文档 tag 调用：@operator R C::operator()() / @operator R C::operator()(Args...)

  文档 tag 转换重载集：@operator C::operator
  文档 tag 调用重载集：@operator C::operator()
```

```text
@operator 不再使用 operator(R) 表示转换
  转换目标 R 写入文档签名的返回类型
  operator(R) 形式删除
```

```text
[namespace::]：
  可选，可重复；表示命名空间限定
[class/struct::]：
  可选；仅成员运算符/成员构造/成员析构使用
[param]：
  参数类型列表；可以是空
  多个参数用逗号分隔
  operator 的符号写在 operator 后，如 operator+ / operator()
  构造/析构使用类型名；析构使用 ~类型名
```

```text
@function → 自由函数
@method → 普通方法
@constructor → 构造
@destructor → 析构
@operator → 运算符
```

**用法**

```rc
//! @function int add(int, int) > 两数相加
//! @parameter a > 第一个数
//! @parameter b > 第二个数
//! @returns > 两数之和
int add(int a, int b) {
    return a + b;
}
```

```rc
// 父 tag 不带 >：只选中，不覆盖函数说明
//! @function int add(int, int)
//! @parameter a > 左操作数
//! @parameter b > 右操作数
//! @returns > 和
int add(int a, int b);
```

```rc
// 父 tag 与子 tag 都可以不带 >：只选中对应目标
//! @function int add(int, int)
//! @parameter a
//! @parameter b > 右操作数
//! @returns
int add(int a, int b);
```

```rc
// > 后为空：清空函数说明
//! @function int add(int, int) >
int add(int a, int b);
```

```rc
// 错误：裸名选中整个重载集，不能作为子 tag 的父目标
//! @function add
//! @parameter a > 左操作数
int add(int a, int b);
```

```rc
// 错误：子 tag 不能先于主 tag
//! @parameter a > 左操作数
//! @function int add(int, int)
int add(int a, int b);
```

```rc
// 错误：参数名不存在
//! @function int add(int, int)
//! @parameter x > 左操作数
int add(int a, int b);
```

```rc
class C {
    public {
        // 错误：构造函数没有返回值
        //! @constructor C(int)
        //! @returns > 不可写
        C(int);
    }
}
```

```rc
// 裸名：整个重载集
//! @function add > 所有 add 重载
int add(int a, int b);
int add(int a, int b, int c);
```

```rc
// 完整签名：只选这个重载
//! @function int add(int, int, int) > 三数相加
int add(int a, int b, int c);
```

```rc
// 零参重载：R name()，不是整个重载集
//! @function int add() > 零参重载
int add();
```

```rc
class Counter {
    public {
        // 裸名：整个方法重载集
        //! @method get > 所有 get 重载
        int get();
        int get(int delta);
    }
}
```

```rc
class Counter {
    public {
        // 完整签名：只选这个重载
        //! @method int get(int) > 带参 get
        int get(int delta);
    }
}
```

```rc
//! @operator Vec& Vec::operator+=(const Vec&) > 累加
Vec& Vec::operator+=(const Vec& other);

//! @operator Vec math::operator+(Vec, Vec) > 向量加法
Vec math::operator+(Vec a, Vec b);
```

```rc
//! @operator int C::operator() > 转换到 int
//! @operator double C::operator() > 转换到 double
//! @operator int C::operator()() > 零参调用

//! @operator int operator(Temperature) > 从 Temperature 转换到 int
int operator(Temperature t);
```

```rc
class Counter {
    public {
        //! @constructor Counter(int) > 初始化
        Counter(int x);

        //! @destructor ~Counter() > 释放
        ~Counter();

        //! @operator Counter& operator+=(const Counter&) > 累加
        Counter& operator+=(const Counter& other);
    }
}
```

```rc
//! @constructor Counter::Counter(int) > 初始化计数器
//! @destructor Counter::~Counter() > 释放计数器
```

```rc
//! @type UserID > 用户 ID
type UserID int

//! @struct Point > 点
struct Point {
    //! @member x > X 坐标
    int x;
    //! @member y > Y 坐标
    int y;
}

//! @class Counter > 计数器
class Counter {
    //! @member value > 当前值
    int value;
    public {
        //! @method int get() > 取值
        int get();
    }
}

//! @enum Color > 颜色
enum Color {
    //! @member Red > 红
    Red,
    Green
}
```

```rc
// 模板外：写 <T>
//! @function T id<T>(T x) > 恒等
template<T> {
    T id(T x) { return x; }
}

//! @class Box<T> > 盒子
template<T> {
    class Box {
        //! @member value > 值
        T value;
        //! @method T get() > 取值
        T get();
    }
}

class C {
    //! @method T map<T>(T x) > 映射
    template<T> {
        T map(T x);
    }
}
```

```rc
// 模板内：可省略 <T>
template<T> {
    //! @function T id(T x) > 恒等
    T id(T x) { return x; }
}

template<T> {
    //! @class Box > 盒子
    class Box {
        //! @member value > 值
        T value;
        //! @method T get() > 取值
        T get();
    }
}

class C {
    template<T> {
        //! @method T map(T x) > 映射
        T map(T x);
    }
}
```

```rc
// 模板外：类模板 + 方法模板
//! @method U Box<T>::map<U>(U x) > 映射

// 类模板内、方法模板外：省略类模板 T，保留方法模板 U
template<T> {
    class Box {
        //! @method U map<U>(U x) > 映射
        template<U> {
            U map(U x);
        }
    }
}

// 方法模板内：省略 U
template<T> {
    class Box {
        template<U> {
            //! @method U map(U x) > 映射
            U map(U x);
        }
    }
}
```

**反例**

```rc
//! @method Counter > 错误：构造不用 @method
//! @method ~Counter > 错误：析构不用 @method
//! @function operator+ > 错误：运算符不用 @function
//! @method operator+ > 错误：运算符不用 @method
```

```rc
/* block comment is not allowed */
```

**检查**

```text
块注释不得被接受为注释
文档注释不得改变程序语义
语言包只能归一化关键字、tag 名、预处理命令名，不得改写说明正文
@operator 不得用 @function/@method 代替
@constructor/@destructor 不得用 @method 代替
文档签名包含 R 且 R 在限定名之前
裸名选中整个重载集，特定签名只选中匹配重载
@operator C::operator() 选调用重载集，@operator C::operator 选转换重载集
无 > 只选中、不覆盖已有说明
> 后为空清空目标说明
子 tag 必须在主 tag 之后，父必须是单个可调用目标
@parameter 名字必须存在；重复 @returns/@parameter 报错
@constructor/@destructor 不得写 @returns
@object 不是 tag；类型用 @type/@struct/@class/@enum
struct/class/enum 成员用 @member
模板外 tag 必须写 <...>；模板内可省略
模板 <...> 是模板参数列表，不是实例化实参
类模板 + 方法模板必须区分 C<T>:: 与 name<U>
```

## 1.4 标识符

**设计意图**：标识符支持 Unicode 名称，但关键字只使用 ASCII canonical 形式。限定名在词法层合成一个标识符，简化名称解析。

**规则 RC-LEX-04**

```text
标识符：
  起始：_ 或 Unicode XID_Start
  后续：Unicode XID_Continue
  唯一允许的符号是 _
  $ 不是标识符字符
  必须是合法 UTF-8
```

```text
:: 限定名：
  在词法层拼成一个 IDENT
  A::B::C 是一个限定标识符
  :: 不是通用标识符字符
```

**用法**

```rc
int 变量 = 1;
int x = 数学::加(1, 2);
```

**反例**

```rc
int $x;                 // $ 非法
int x-y;                // - 不是标识符字符
```

**检查**

```text
标识符的文本不经过语言包归一化
标识符只按源码文本和 Unicode 规则解析
```

## 1.5 关键字

**设计意图**：关键字使用 ASCII canonical 小写；语言包可以提供本地词别名，但只在词法层把本地词映射成同一个 canonical 关键字，不改变用户标识符、字符串或注释。

**规则 RC-LEX-05**

```text
实际关键字（ASCII canonical 小写，按功能分类）：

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
分类只用于阅读
所有关键字地位相同
分类不改变语法、优先级或语言包归一化
```

```text
上下文说明符（不是关键字）：
  main
  pack(N)
  virtual
  override
  final
```

```text
已移除的词：
  object / function / method

它们现在是普通标识符，不保留兼容语法。
```

```text
语言包：
  对关键字只映射名字
  不改变用户标识符、字符串、注释的文本
  关键字归一化不影响产物字节、指纹或缓存键
```

**用法**

```rc
// 中文语言包可以把“如果”映射为 if
if (x > 0) {
    return 1;
}
```

**反例**

```rc
object A { ... }       // object 不是关键字
function f() { ... }   // function 不是关键字
method m() { ... }     // method 不是关键字
```

**检查**

```text
语言包不得改变用户标识符
语言包不得改变错误分类
关键字必须只匹配 canonical 形式或语言包提供的别名
```

## 1.6 字面量

**设计意图**：字面量必须能直接表达语言值，但避免数字后缀带来的隐式类型和 ABI 歧义。`null` 表示普通零值，`nullptr` 表示空指针，两者不互换。

**规则 RC-LEX-06**

```text
布尔：
  true / false

空值：
  null     普通类型零值
  nullptr  空指针

整数：
  十进制
  0x / 0X 十六进制
  0b / 0B 二进制
  无八进制
  无后缀
  负数由一元负号表达

整数常量：
  按任意精度解析
  有唯一目标整型时：
    按目标类型做范围检查
    值在目标范围内 → 允许该常量转换（不算隐式窄化）
    值越界 → 编译错误
    目标 unsigned 时拒绝负值
    目标 bool 不接受整数常量
    目标 enum / type / 指针不接受整数常量
  无目标时：
    int 能表示 → int
    否则 long 能表示 → long
    否则 → 编译错误
  直接写作 -字面量 且目标是整型时：
    允许目标类型的最小值
    -(字面量) 不享有该特殊规则
  十六进制/二进制无目标时也不自动选 unsigned

浮点：
  十进制浮点
  指数形式
  无后缀
  无固有宽度
  按编译期唯一目标类型确定
    float → f32 检查/舍入
    double → f64 检查/舍入
  无目标 → double
  auto → double
  目标类型不是 float/double → 错误
  溢出或非零下溢到 0 → 编译错误
  目标推断只作用于字面量本身，不穿过算术表达式
  重载候选没有唯一目标类型时按 double 处理

字符：
  单字符字面量
  char 只有 1 字节
  直接字符必须是单字节 UTF-8
  转义见下
  多字节字符不能初始化 char

字符串：
  双引号字符串
  类型为 const char[N]
  N = 解码后字节数 + 1（含结尾 NUL）
  嵌入 NUL 也计入字节数
  静态、只读、NUL 结尾

转义（参考 C++ 字符字面量规则）：
  简单转义：
    \'  \"  \?  \\  \a  \b  \f  \n  \r  \t  \v
  八进制转义：
    \ooo，1-3 位八进制数字，一个字节
    \0 是八进制转义
  十六进制转义：
    \x 后至少 1 位十六进制数字，一个字节
    按 C++ 规则取最长十六进制序列
  通用字符名：
    \uXXXX，4 位十六进制
    \UXXXXXXXX，8 位十六进制
    必须是 Unicode 标量值
    按 UTF-8 编码
  未知转义 → 错误
  数字转义值超过 0xFF → 错误
  代理码点或超出 Unicode 范围 → 错误
  字符字面量解码后必须恰好 1 字节
  数字转义按 1 字节位模式；char 按有符号 1 字节解释
  字符串字面量按字节拼接；通用字符名按 UTF-8 编码
```

```text
数字分隔符：
  只允许 _
  只能夹在数字之间
  不能开头/结尾/连续
  不能紧邻前缀、小数点、指数符号
  逗号不是数字分隔符

数字后缀：
  u/U、l/L、ul/lu、ll/LL、i32/u64、f/F 等全部非法
  需要宽度或无符号类型时写声明类型或显式转换
```

```text
null：
  标量 → 0
  bool → false
  struct / 定长数组 → 全零
  class / 引用 / 指针不允许

nullptr：
  只用于指针
  不能用于标量

null 与 nullptr 不互换：
  int x = null;       // 合法
  int x = nullptr;    // 非法
  T* p = nullptr;     // 合法
  T* p = null;        // 非法
```

**用法**

```rc
int a = 42;
int b = 0b1010;
int dec = 0123;                    // 十进制，不是八进制
int sep = 1_000;                   // 数字分隔符
unsigned long c = 0xFFFF_0000;

short s = 1;                       // 常量在 short 范围内
unsigned int u = 4;                // 常量在 unsigned int 范围内
int minInt = -2147483648;          // 直接负号可取得 int 最小值
auto ai = 1;                       // 无目标 → int
auto al = 0xFFFFFFFF;              // 无目标：int 放不下 → long

float f = 1.5;                     // 目标类型 float
double d = 1.5;                    // 目标类型 double
auto x = 1.5;                      // 无目标类型 → double

char quote = '\'';
char newline = '\n';
char byte = '\xFF';                // 0xFF 字节位模式
const char[] s = "line\n\"quoted\"\\end";
const char[] u = "\u4F60\U0001F600";
```

```rc
int x = null;
Point p = null;
char[4] buf = null;
int* p = nullptr;
```

**反例**

```rc
int a = 1f;          // 非法：数字后缀
int d = 1__000;      // 非法：连续分隔符

int* p = null;       // 非法：null 不是指针
int x = nullptr;     // 非法：nullptr 不是标量

char tooBig = 300;   // 非法：常量超出 char 范围
unsigned int neg = -1; // 非法：unsigned 目标拒绝负值

float over = 1e100;  // 非法：目标 float 溢出
float under = 1e-100; // 非法：非零下溢到 0
int n = 1.5;         // 非法：目标不是 float/double

char bad2 = '\q';    // 非法：未知转义
char bad3 = '\x';    // 非法：hex 转义缺少数字
char bad4 = '\400';  // 非法：八进制值超过 0xFF
char bad5 = '\uD800';// 非法：代理码点
char bad6 = '\u4F60';// 非法：UTF-8 为 3 字节，char 只能 1 字节
const char[] bad7 = "\x41B"; // 非法：hex 取最长序列，值超过 0xFF
```

**检查**

```text
字面量必须先按语法分类，再按目标类型检查
数字字面量不得接受任何后缀
整数常量按目标类型做范围检查；无目标时 int→long
整数常量范围内窄化合法；越界报错
unsigned 目标拒绝负值
直接负号可取得目标最小值
浮点字面量无目标类型时是 double
浮点字面量只在唯一目标类型上下文反向推断
浮点字面量目标溢出/非零下溢报错
null 与 nullptr 的类型规则不得合并
字符串字面量不可写
转义序列必须完整合法
数字转义值不得超过 0xFF
字符字面量必须恰好 1 字节
字符串长度按解码后字节数加 NUL 计算
```

## 1.7 运算符与标点

**设计意图**：运算符优先级与结合性照 C++20，减少学习成本；但不引入 C++ 中与 RC 对象模型无关的运算符。

**规则 RC-LEX-07**

```text
标点：
  ( ) { } [ ]
  . -> :: ; , ? :
  + - * / % ++ --
  == != < > <= >=
  && || !
  & | ^ ~ << >>
  = += -= *= /= %= &= |= ^= <<= >>=
  ...
```

```text
优先级从低到高（照 C++20）：
  1  = += -= *= /= %= &= |= ^= <<= >>=   右
  2  ?:                                  右
  3  ||                                  左
  4  &&                                  左
  5  |                                   左
  6  ^                                   左
  7  &                                   左
  8  == !=                               左
  9  < > <= >=                           左
 10  << >>                               左
 11  + -                                 左
 12  * / %                               左
 13  一元 + - ! ~ & * ++ -- (类型) sizeof typeof typecast new delete  右
 14  后缀 () [] . -> ++ --              左
 15  ::                                  左
```

```text
不允许自定义优先级
RC 删除 .* / ->* / <=> / co_await
:: 最高
```

```text
求值：
  求值顺序左到右
  && / || 只接受 bool
  左侧决定结果时右侧完全不求值
  ?: 只求一个分支
```

**用法**

```rc
int x = a + b * c;          // 先乘后加
bool ok = p != nullptr;     // 指针比较
bool yes = x > 0 && f();    // f() 在 x <= 0 时不求值
```

**反例**

```rc
bool b = 1 && true;         // 编号 1：&& 不接受 int
```

**检查**

```text
优先级/结合性不可由实现改变
&& / || 的操作数必须可转换为 bool
短路求值不得产生副作用
```

## 1.8 语言包

**设计意图**：语言包只负责读入本地关键字、结构化注释 tag 名和预处理命令名，不进入语言语义、类型信息、ABI 或产物字节。

**规则 RC-LEX-08**

```text
语言包是词法层配置
控制：
  关键字
  结构化注释的 tag 名（@ 之后）
  预处理命令名（# 之后）
  可选运算符全角/半角折叠

只把本地名字映射为 canonical 名字
不改变标识符
不改变字符串
不改变注释正文
不改变宏体
不改变命令参数
不改变语义
不改变产物字节
不改变缓存键
```

```text
映射单位：
  关键字：一个完整关键字
  tag：@ 后的完整 tag 名
  预处理命令：# 后的完整命令名
  运算符：固定运算符表 token，只做宽度折叠
  #else if 等多词命令作为一个完整命令名匹配

@/# 符号本身不映射
tag 的说明正文不映射
#define 的宏名、宏体不映射
#cmd 的库名、native 名、参数不映射
```

```text
未定义的关键字别名 → 词法错误
未定义的 tag 别名 → 文档注释错误
未定义的预处理命令别名 → 预处理错误
语言包不能引入新的关键字、tag 或预处理命令
语言包不能改变关键字、tag、预处理命令的大小写/组合规则
```

```text
语言包文件与选择：
  文件扩展名 .lang
  UTF-8 JSON
  id 必须与文件名一致
  语言包由根入口 .rc 第一行选择：
    --lang <id>
  --lang 是固定 ASCII 记号，不受语言包控制
  BOM 先剥离，--lang 仍必须是第一行
  --lang 之前不得有空行或注释
  --lang 只允许出现在根入口 .rc
  导入文件 / .rcl 内出现 --lang → 错误
  无 --lang → 只接受 canonical 名字
  CLI / Context 不覆盖 --lang
  包缺失、JSON 非法、id 与文件名不符 → 编译错误
```

```json
{
  "id": "zh",
  "caseSensitive": true,
  "widthInsensitive": false,
  "words": {
    "if": ["如果"],
    "@method": ["@方法"],
    "#define": ["#定义"]
  }
}
```

```text
words：
  键 = canonical 关键字 / @tag / #命令
  值 = 本地别名列表
  键不能引入新的 canonical
  不接受标识符、字符串、宏体、命令参数
  别名必须非空
  canonical 必须在对应表存在
  同一 alias 不得映射到两个 canonical
  caseSensitive=false 时别名按 ASCII 大小写归一化后判重
  与 canonical 冲突的 alias → 错误
  words 缺省合法

caseSensitive：
  canonical 永远精确 ASCII 小写
  false 只让别名匹配忽略 ASCII 大小写
  不做 Unicode 大小写折叠

widthInsensitive：
  默认 false
  true 只对固定运算符表做全角/半角折叠
  不影响关键字、标识符、字符串、注释、数字
```

**用法**

```text
中文语言包：
  整数 → int
  如果 → if
  否则 → else
  @方法 → @method
  @参数 → @parameter
  @返回值 → @returns
  #定义 → #define
  #如果 → #if
  #否则 → #else
```

```text
不映射：
  变量名
  字符串内容
  //! 的说明正文
  宏名与宏体
  预处理命令的参数
  调用约定预定义宏名
```

## 1.9 预处理

**设计意图**：预处理只做文本宏和条件编译。导入/导出是声明关键字，不是文本替换；因此没有 `#include`、`#elif` 或 `defined`。

**规则 RC-PRE-01**

```text
预处理指令（按功能分类）：

宏定义：
  #define

条件编译：
  #if
  #ifdef
  #ifndef
  #else
  #else if
  #else ifdef
  #else ifndef
  #endif

原生绑定：
  #cmd
```

```text
预处理命令名受语言包控制
# 符号不映射
命令参数不映射
```

```text
import / export 是声明关键字，不是预处理指令
export 不是预处理
```

```text
不支持：
  #include
  #undef
  #elif
  defined
  函数宏
```

```text
预定义宏（编译器必须提供）：
  DEFAULT
  CDECL
  STDCALL
  FASTCALL
  WIN64
  SYSV64

调用约定 token（编译器扩展）：
  RC 核心语言不定义 calling convention / ABI
  编译器必须提供这些 token
  不是关键字
  不受语言包控制
  不得被用户 #define 重定义
  RC 推荐书写位置：
    函数类型前缀
    #cmd 的调用约定位置
  ABI 语义、类型兼容、支持范围由编译器/工具链定义
  #cmd [RC名] <库来源> [调用约定] 返回类型 导出名(参数...);

RC 作者应避免把 DEFAULT / CDECL / STDCALL / FASTCALL / WIN64 / SYSV64
用作标识符；这些名称保留给调用约定 token。
```

```text
#define NAME
#define NAME 值
```

```text
#define 是对象宏/文本替换
无值按 1
重复定义报错
不参与类型检查
符号别名用 alias
类型别名用 using
```

```text
宏作用域：
  在当前源文件/TU 中，定义之后按书写顺序生效
  不进入包含/导入的其他文件
  import / export 不传递宏
  不支持 #undef
  不支持函数宏、字符串化、token 拼接
  宏只在普通源码文本中展开
  不展开到字符串、注释、#cmd 库名/native 名
  展开结果必须能被本规范解析
```

```text
条件：
  #if 只支持编译期常量表达式
  #ifdef / #ifndef 只接一个标识符
  支持 && || ! 比较/算术/括号
  条件表达式按 64 位有符号求值
  未定义标识符按 0
  除零/溢出报错
  不支持 defined
  嵌套条件块允许
  #else if... 必须在最终 #else 之前
```

**用法**

```rc
#define MAX 10

#ifdef MAX
    int n = MAX;
#else ifdef TEST
    int n = 1;
#endif
```

**反例**

```rc
#define MAX 10
#define MAX 10           // 重复定义，即使值相同也报错

#define F(x) (x)         // 函数宏不支持

#if defined(MAX)         // defined 不支持
```

**检查**

```text
预处理不能改变标识符身份
预处理结果必须可由本规范语法解析
条件结果不得进入运行期分派
```

## 1.10 `#cmd`

**设计意图**：让 RC 调用普通平台原生库，同时把 native 符号名、调用约定、库位数与 RC 名字分开。`#cmd` 不是 export；需要导出的 RC 函数应另行声明。

**规则 RC-PRE-02**

```rc
#cmd "lib.dll" CDECL int api(int);
#cmd "lib.dll" STDCALL int win_api(int);
#cmd rc_add "foo.dll" STDCALL int add(int, int);
#cmd "foo.dll" int "add"(int, int);
```

```text
#cmd [RC名] <库来源> [调用约定宏] 返回类型 导出名(参数...);

库来源：
  "path"
  embed("vpath")

调用约定宏：
  编译器预定义：DEFAULT / CDECL / STDCALL / FASTCALL / WIN64 / SYSV64
  不是关键字，不受语言包控制
  只在该位置识别
  C 风格无类型变参使用裸 ...：int api(int, ...);
  x86 Windows 的 native C 变参函数必须使用 cdecl
  C 原型使用 stdint/stdchar/stdfloat 的 C ABI 别名（CInt/CLong/CLongLong/CDouble…）
  RC 的 8 字节 long 不能直接当 C long
  RC 作者应避免把这些名称用作标识符
  见 1.9 预定义宏

RC名省略 = 导出名
RC名不同 = RC 别名
```

```text
#cmd 不是 export
#cmd 不产生普通 RC 导出符号
#cmd 依赖 C ABI
#cmd 目标不可为模板
#cmd 只能出现在顶层/namespace
```

```text
#cmd 函数值：
  #cmd 声明的约定决定函数值/指针类型
  #cmd "lib" STDCALL int f(int);
    f   → 函数值 STDCALL int(int)
    &f  → 函数指针 STDCALL int(int)*
  DEFAULT → 默认约定；CDECL/STDCALL/FASTCALL/WIN64/SYSV64
    各自对应 CONV 前缀
  所有约定都可作为函数值/指针
  函数值/指针的约定必须与声明一致
  不同约定不隐式互转
  #cmd 函数可用 RC 别名/重载名取值
  #cmd 函数不能作为模板
```

```text
#cmd 同 RC 名可重载
  每个重载独立绑定 native 符号
  同一签名重复声明 → 错误
  不同重载不得共享同一 native 符号
  参与普通函数重载决议

#cmd 参数可有默认值
  默认值必须编译期常量
  空位只对应有默认值的参数
  native 调用始终传全参数

调用约定（编译器扩展）
  不是 RC 核心类型
  编译器预定义 token
  可用于函数类型前缀和 #cmd
  不是关键字，不受语言包控制
  目标不支持的约定 → 编译错误
  省略 = DEFAULT
  实现/工具链定义 ABI 语义和类型兼容

不写 arch
  位数由 loader 读 PE/ELF 头推导
  不匹配 → 运行期错误

导出名：
  标识符 + 约定宏 → 生成修饰名
  字符串 → 精确名，不修饰
  修饰名不写回 RC 符号表/调用点/重载决议
```

**用法**

```rc
#cmd "foo.dll" STDCALL int add(int, int);

int main() {
    return add(1, 2);
}
```

```rc
#cmd "mylib" int native_fn(int);
export int api(int x) : native_fn;
```

**反例**

```rc
#cmd int add(int, int);              // 缺库来源
#cmd "foo.dll" int add;              // 缺参数列表/声明格式不完整
```

**检查**

```text
#cmd 的目标按 C ABI 签名检查
#cmd 的 native 名和 RC 名不得混用
#cmd 不进入 export 面
```

## 1.11 `embed`

**设计意图**：编译期资源以类型化方式进入程序；路径必须编译期确定，避免运行期查找和路径穿越。

**规则 RC-PRE-03**

```rc
embed "res/logo.png" "assets/logo.png"       // 注册文件
embed "res/" "assets"                       // 注册目录
const unsigned char[] data = embed("res/logo.png"); // 编译期字节
Image img = embed<Image>("res/logo.png");           // 普通构造
bool ok = embed(vfile, p, n);                       // 运行期字节
bool ok2 = embed<Image>(vfile, img);                // 运行期构造
```

```text
embed 注册语句：
  embed "vpath" "sourcepath"
  两个字符串字面量
  不带括号
  不带逗号
  只能出现在顶层
  不写 ;
  允许跨行
  第二个字符串字面量后结束

embed 使用表达式：
  必须带括号或模板实参
  embed("源") / embed<Image>("源") / embed(vfile, p, n)
  仍作为表达式使用
  语句/声明仍按普通语法写 ;
```

```rc
embed
    "res/logo.png"
    "assets/logo.png"
```

```text
embed 是关键字
embed 路径是字面量
编译期资源注册/读取
运行期读取/构造返回 bool
路径不本地化
```

```text
vfile：
  运行期虚拟资源路径
  类型 const char*

编译期资源：
  embed(vpath)              → const unsigned char[N]
  vpath 必须已注册，否则编译错误

embed<T>：
  embed<T>(vpath) 等价于 T(embed(vpath))
  字节来自资源，长度 N 随字节一起提供
  T 必须是 class
  T 提供普通构造函数 T(const unsigned char*, long)
  构造按正常运行期调用执行
  不是编译期执行 T 的构造
  T 构造可抛异常/有副作用
  embed<T>(vpath) 不是编译期常量 T

运行期：
  embed(vfile, const unsigned char*& p, long& n) → bool
  embed<T>(vfile, T& out)                        → bool
  读字节后按同一构造方式构造 T，并移入 out
  T 必须可移动赋值
  失败：返回 false；p = nullptr、n = 0；out 不变
  构造抛出的异常原样传播

注册：
  embed "vpath" "sourcepath"
  vpath 以 / 结尾 → 目录注册
  vpath 不以 / 结尾 → 文件注册
  sourcepath 相对于声明它的源文件目录
  sourcepath 必须与文件/目录类型一致
  目录注册递归普通文件
  目录注册的 virtual = vpath + 相对文件路径
  只允许顶层
  资源属于当前模块，默认不导出

路径：
  / 分隔，区分大小写
  禁止绝对路径、.、..、反斜杠、通配符
  不允许符号链接
  空目录 → 错误

冲突：
  同一 vpath 只能注册一次
  文件与目录不能重叠
  两个目录不能产生同一 vpath

运行期：
  不提供目录视图/枚举
  未注册 vfile → false
  仅能读取已注册资源
```

**用法**

```rc
Image logo = embed<Image>("assets/logo.png");
```

**反例**

```rc
const char* p = "assets/logo.png";
Image img = embed<Image>(p);   // 路径必须是字面量
```

**检查**

```text
embed 路径必须编译期确定
资源不存在 → 编译错误
embed<T> 按普通构造执行，不在编译期执行 T 构造
embed<T> 不是编译期常量 T
运行期读取失败 → 返回 false
embed 注册语句写 ; → 错误
embed 注册语句不能写括号或逗号
embed 注册语句必须有两个字符串字面量
embed 注册语句允许跨行
embed 使用表达式仍使用普通语句分号
```

---

