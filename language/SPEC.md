# RC Language Specification — Version 1

> 状态：现行语言规范，版本 1。
> 适用：所有 RunCode 实现。规范只定义语言；执行器、加载器、格式、ABI、工具链不在本文。
> 语言规范与产品实现冲突时，以本文为准。

---

## 1. 范围与一致性

```text
本文定义：
  词法
  语法
  类型系统
  声明
  表达式
  语句
  对象模型
  值与生命周期语义
  编译期诊断

本文不定义：
  程序如何执行
  目标平台机器码
  文件格式
  二进制 ABI
  执行器上下文
  线程/进程模型
  工具链命令
```

```text
实现可以：
  使用字节码、原生代码、解释器、混合执行

实现不能：
  改变本规范的语义
  增加本规范之外的强制语法
  让同一程序在不同实现中有不同语言结果
```

```text
实现差异只允许在：
  资源限制
  实现限制
  未定义行为之外的可诊断错误
  性能
  可调用的外部环境
```

---

## 2. 源文件与词法

### 2.1 源文件

```text
UTF-8
按字节读取
源码文件扩展名由实现定义
语言本身不依赖文件路径
```

### 2.2 空白与换行

```text
空格、制表符、换行、回车用于分隔记号
换行不总是语句结束
连续语句允许写在同一行
```

### 2.3 注释

```text
只允许：
  // 行注释
  //! 结构化注释
```

```text
不允许块注释
```

```text
//! @tag [name] > text
```

```text
结构化注释不进入执行语义
结构化注释只供语言/文档工具收集
```

### 2.4 标识符

```text
标识符：
  以 _ 或 Unicode XID_Start 开头
  后续为 Unicode XID_Continue
  唯一允许的符号是 _
  $ 不是标识符字符
  允许 Unicode；必须是合法 UTF-8
```

```text
:: 限定名在词法层拼成一个 IDENT
:: 不是通用标识符字符
```

### 2.5 关键字

```text
关键字一律使用 canonical ASCII 小写
```

```text
实际关键字集：
  alignof alias auto bool break case catch char class const continue
  countof default delete do double else embed enum exit explicit export false finally
  float for if import int long namespace new null nullptr operator private
  protected public return short signed sizeof static struct switch
  template this throw true try typecast type typeid typeof unsigned
  using void while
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
已移除词：
  object
  function
  method
```

```text
object/function/method：
  不再是语言关键字
  源码中作为普通标识符处理
  不提供兼容语法
```

```text
语言包：
  可把本地词映射到 canonical 关键字
  归一化只作用于关键字
  不改变用户标识符/字符串/注释的文本
```

### 2.6 字面量

```text
true / false
null
nullptr

null：
  普通类型的零值字面量
  标量 → 0
  bool → false
  struct / 定长数组 → 全零
  class / 引用 / 指针不允许

nullptr：
  仅用于指针
  空指针
  不能用于标量

null 与 nullptr 不互换：
  int x = null;       ✅
  int x = nullptr;    ❌
  T* p = nullptr;     ✅
  T* p = null;        ❌

整数：
  十进制
  0x / 0X 十六进制
  0b / 0B 二进制
  无八进制
  无后缀（u/U、l/L、ul/lu、ll/LL、i32/u64 等非法）
  负数由一元负号表达

数字分隔符：
  只允许 _
  只能夹在数字之间
  不能开头/结尾/连续/紧邻前缀/小数点/指数符号
  逗号不是数字分隔符

浮点：
  十进制浮点 / 指数
  无后缀
  无目标默认 f64
  有目标按 f32/f64 检查/舍入
  1.0f / 1f / 1.0L 非法

字符：
  单字符字面量
  char 只有 1B，只能容纳单字节 UTF-8 字符
  多字节字符不能初始化 char

字符串：
  双引号字符串
  类型是 const char[N]
  N = UTF-8 字节数 + 1（含 NUL）
  静态、只读、NUL 结尾
  不支持 \u、宽/UTF 前缀、raw string、相邻字面量拼接
```

```text
字面量必须可在声明类型中表示
常量越界在编译期诊断
```

### 2.7 运算符与分隔符

```text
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
 14  后缀 () [] . -> ++ --             左
 15  ::                                  左
```

```text
不允许自定义优先级
RC 删除 .* / ->* / <=> / co_await
:: 最高
&& / || 只接受 bool；左侧决定结果时右侧完全不求值
?: 只求一个分支
求值顺序左到右
```

```text
不引入新的运算符优先级
```

### 2.8 预处理

```text
预处理指令：
  #cmd
  #define
  #ifdef
  #ifndef
  #if
  #else
  #else if
  #else ifdef
  #else ifndef
  #endif
```

```text
import / export 是声明关键字
不是预处理指令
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
#cmd [RC名] <库来源> [调用约定] 返回类型 导出名(参数...);
```

```text
库来源：
  "path"
  embed("vpath")

调用约定：
  DEFAULT / CDECL / STDCALL / FASTCALL / WIN64 / SYSV64

RC名省略 = 导出名
RC名不同 = RC 别名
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
条件：
  #if 只支持编译期常量表达式
  #ifdef/#ifndef 只接一个标识符
  支持 && || ! 比较/算术/括号
  条件表达式按 64 位有符号求值
  未定义标识符按 0
  除零/溢出报错
  不支持 defined
  嵌套条件块允许
  #else if... 必须在最终 #else 之前
```

```text
条件编译条件必须是编译期可判定条件
条件结果不得进入运行期分派
预处理不能改变标识符身份
预处理结果必须可由本规范语法解析
```

### 2.9 `#cmd`

```rc
#cmd "lib.dll" CDECL int api(int);
#cmd "lib.dll" STDCALL int win_api(int);
#cmd "foo.dll" STDCALL int add(int, int);

#cmd "foo.dll" int "add"(int, int);
#cmd "foo.dll" STDCALL int "add"(int, int);
```

```text
#cmd [RC名] <库来源> [调用约定] 返回类型 导出名(参数...);
```

```text
库来源：
  "path"
  embed("vpath")

调用约定：
  DEFAULT / CDECL / STDCALL / FASTCALL / WIN64 / SYSV64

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
#cmd 同 RC 名可重载
  每个重载独立绑定 native 符号
  同一签名重复声明 → 错误
  不同重载不得共享同一 native 符号
  参与普通函数重载决议

#cmd 参数可有默认值
  默认值必须编译期常量
  空位只对应有默认值的参数
  native 调用始终传全参数

调用约定只用于 #cmd
  是 Builder 预定义宏，不是用户关键字
  目标不支持的约定 → 编译错误
  省略 = DEFAULT

不写 arch
  位数由 loader 读 PE/ELF 头推导
  不匹配 → 运行期错误
```

```text
导出名：
  标识符 + 约定 → 生成修饰名
  字符串       → 精确名，不修饰
  修饰名不写回 RC 符号表/调用点/重载决议
  省略约定 = DEFAULT ABI
```

### 2.10 `embed`

```rc
embed("res/logo.png", "assets/logo.png");   // 注册文件
embed("res/", "assets");                    // 注册目录
const unsigned char[] data = embed("res/logo.png"); // 编译期字节
Image img = embed<Image>("res/logo.png");          // 编译期构造
bool ok = embed(vfile, p, n);                       // 运行期字节
bool ok2 = embed<Image>(vfile, img);                // 运行期构造
```

```text
embed 是关键字
embed 路径是字面量
编译期资源注册/读取/构造
运行期读取/构造返回 bool
路径不本地化
```

---

## 3. 语法

### 3.1 类型

```ebnf
type        ::= base-type type-suffix*
base-type   ::= scalar | named-type | enum-type | class-type
              | function-type | group-type
type-suffix ::= '*' | '&' | '&&' | '[' const-expr? ']'
function-type ::= type '(' type-list? ')'
group-type  ::= '(' type ( ',' type )+ ')'
```

```text
数组后缀写在类型名之后、变量名之前
```

```text
正确的 C 风格数组声明非法
```

### 3.2 声明

```ebnf
declaration ::= var-decl | func-decl | type-decl | struct-decl
              | class-decl | enum-decl | namespace-decl | using-decl
              | alias-decl | template-decl | import-decl | export-decl

var-decl     ::= modifiers? type declarator ( '=' expr )? ';'
type-decl    ::= 'type' name type ';'
func-decl    ::= modifiers? type name '(' params? ')' ( block | ';' | ':' forward-target ';' )
struct-decl  ::= 'struct' name ( ':' base-list )? 'pack' '(' n ')'? '{' field* '}'
               | 'struct' name ':' base-list ';'
class-decl   ::= 'class' name final? ( ':' base-list )? 'pack' '(' n ')'? ( '{' class-member* '}' | ';' )
enum-decl    ::= 'enum' name ( '(' type ')' )? ( ':' enum-base )? ( '{' enum-item* '}' | ';' )
```

```text
声明顺序：
  先声明后使用
  模板/命名空间可前向声明
  函数/方法可声明；实现体可在实现文件
```

```text
定义与声明：
  type T underlying;        → 定义
  struct S { ... };         → 定义
  class C { ... };          → 定义
  enum E { ... };           → 定义
  R f(Args...) { ... }      → 定义
  R f(Args...);             → 声明

  class 数据成员             → 定义（布局）
  class 方法/构造/析构/运算符：
    有实现体                → 定义
    无实现体                → 声明
```

```text
不透明/前向类型：
  class C;                   → 合法（无基类前向声明，不完整类型）
  type T;                    → 非法
  struct S;                  → 不能声明不透明/不完整类型
  class C : Base;            → 空定义，不是前向声明
  struct S : Base;           → 空定义，不是前向声明

  class C; 只有后续定义后才可用于值布局
```

```text
透明别名：
  using 别名 目标;           → 同一类型，透明
  type T underlying;         → 新 nominal 类型，不是透明别名
```

### 3.3 变量与常量

```text
const 只读
static 仅用于局部变量
```

```text
const 修饰其后的完整类型表达式
```

```rc
const char* p;
const (char*) q;
const (const char*) r;
```

```text
const 重复 → 错误
const 不自动等于编译期常量
只有初始化器是编译期常量表达式时，const 才可用于长度/索引
```

```text
非法：
  char* const p;          // 末尾 const
  char const* p;          // const 夹在中间
  const const char* p;    // 同层重复 const
  const (const char)* p;  // 同层重复 const

方法 const 写在参数表后
不属于类型后缀
```

### 3.3.1 `auto`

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

### 3.4 函数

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
```

```text
返回类型括号消歧：
  (R)(Args...)

int(int) f;                 // 函数(int) -> int
int(int)* fp;               // 函数指针
(int(int)*)(int) g;         // 函数(int) -> int(int)*
(int(int)*)(int)* gp;       // 指向 g 的指针
(int[3]*)(int) h;           // 函数(int) -> int[3]*
```

```text
函数名在值语境可退化为函数指针
& 可省略
方法指针必须写 &C::m
```

```text
省略返回类型不允许
函数重载按签名区分
```

```text
函数声明：
  R f(Args...);

函数定义：
  R f(Args...) { ... }

声明可有多个，定义只能一个
实现必须匹配声明签名
```

### 3.4.1 `explicit`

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
```

```text
拷贝初始化/隐式实参排除 explicit
不引入 implicit 关键字
```

### 3.4.2 函数转发

```rc
int g(int x);
int f(int x) : g;              // 新符号，转发 g

#cmd "mylib" int native_fn(int);
export int api(int x) : native_fn;   // 转发 #cmd 导入
```

```text
f 是新符号、新 ABI
alias 仍是同一符号
只在顶层/namespace
f 与目标都是自由函数或 #cmd
```

```text
签名必须精确匹配
默认参数不继承
this 不参与
#cmd 目标只允许 C ABI 兼容类型
#cmd 本身仍不可 export
f 可以 export
```

```text
模板目标必须显式写 g<T>
不从 f 的签名反推模板参数
g<T> 是实例，不是模板模式
签名 = 模板实参替换后的签名
```

```text
不能写成 int g<T>(int)
<T> 只出现在转发目标
转发目标不是表达式
g<T> 固定为模板实例
不允许 g < T 比较/移位
禁止循环
```

### 3.5 命名空间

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

### 3.5.1 别名、static 与 export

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
  alias 不新增符号/id/ABI 导出
  不用于构造/析构/运算符
```

```text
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

```rc
static int x;
static const int k = 1;
static int[4] a;
```

```text
static 只允许修饰变量
只用于局部变量
顶层 static 已移除
每个 Context 一份
零初始化；带初始化器时首次执行到声明时初始化一次
生命周期到 Context/进程退出
不能修饰函数/成员/参数/类型
不能是引用/void
数组必须定长
书写顺序：static [const]* <类型表达式> name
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
  必须位于 const/static/类型/template 之前
```

```text
export import：
  只用于路径/源码包重导出
  不能 export import <name>
```

### 3.6 结构体与类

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
  取代旧 object
```

```text
访问控制：
  顶层无 public/private
  class 内 public/private/protected
  struct 无访问控制节
```

```text
struct 布局/初始化：
  基类字段在前
  派生字段在后
  空基类 EBO
  无初始化项
  基类/派生字段名全链唯一
  指定初始化器扁平书写
  不支持 .base = {}
  顺序初始化可尾部省略
  不可中间空位
```

```text
class 构造：
  只支持构造初始化
  不支持 Foo f = { ... }
  不支持 .field = 聚合初始化
  const 字段必须初始化
  含 const 字段的对象不能整体赋值
  拷贝构造仍可
```

```text
class 用访问块：
  public { ... }
  private { ... }
  protected { ... }
```

```text
class 无基类时：
  class C { ... }
```

```text
省略访问控制 = public
```

### 3.6.1 类成员声明与类外定义

```text
class 定义本身是完整类型：
  字段决定布局
  方法声明不改变布局
  方法无实现体仍是声明
```

```rc
class C {
    int x;
    void f();
    void g() { }
    C();
    ~C();
    C operator+(C& rhs);
};
```

```text
数据成员：
  声明即定义（属于对象布局）

方法/构造/析构/运算符：
  有实现体 → 定义
  无实现体 → 声明
```

```text
类外定义：
  void C::f() { ... }
  C::C() { ... }
  C::~C() { ... }
  C C::operator+(C& rhs) { ... }
```

```text
类外定义必须：
  匹配类内声明
  只能定义一个实现
  不能改变参数/返回/签名
  属于实现文件，可放在 src
```

```text
class 成员声明即定义：
  仅适用于数据成员/布局

方法无实现体：
  是声明，不是定义
```

### 3.6.2 继承、虚函数、enum 与 pack

```rc
class C;                       // 前向声明
class C : Base;                // 完整空派生定义
struct S : Base;               // 完整空派生定义
class D final : public Base {  // 类定义
};
```

```text
class C; 合法：无基类前向声明
class C : Base; 是完整空派生定义
struct S : Base; 是完整空派生定义
struct S; 不能作前向声明
type T; 不能作前向声明
```

```text
class 继承：
  基类子句用 :
  省略访问控制 = public
  显式：public / private / protected
  单继承
  final 写在类名后、: 前
```

```text
struct 继承：
  基类只能是 struct
  隐式 public
  不写访问控制
  无多态
```

```text
virtual：
  只用于 class 方法/析构
  写在返回类型前

override：
  写在参数表后
  必须匹配基类 virtual

final：
  写在类名后（类）
  写在参数表后（方法）

纯虚：
  virtual R f(...) = 0;
```

```text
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
enum 无 {}（带 : BaseEnum）：
  复制基枚举成员，无新增
```

```text
enum：
  继承整型底层
  默认 int
  (整型) 只能是整型标量
  : BaseEnum 继承成员与底层
  无 enum class / enum struct
  无匿名 enum
  成员只能 Name::A 访问
  不能 using Name::A
  派生与基枚举互转必须显式
  枚举可隐式退化为底层整型
```

```text
pack(N)：
  允许 struct / class
  N=0 自然布局
  N=1/2/4/8/16 为对齐上限
  多态 class 的 vptr 参与 pack
  所有声明一致
  定义重复 N
  嵌套只 cap 成员
  数组 stride 不变
  基类不重排
  最终布局由 Builder/target 决定
```

```text
不支持：
  嵌套 struct/class/enum/type/namespace
  class/struct 体内声明嵌套类型
  多重继承
  虚继承
```

```text
this：
  方法/构造/析构的隐式接收者
  类型是当前 class 的指针
  自由函数没有 this
  类内裸成员等价 this->成员
  this 不写进参数表
```

### 3.6.3 运算符重载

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
```

```text
可成员或非成员：
  + - * / %
  == != < <= > >=
  & | ^ ~ !
  << >>
  ++ --
  += -= *= /= %= ...
```

```text
转换：
  class 源用成员 R operator() const
  struct 源用自由函数 R operator(S)
  explicit 关闭隐式转换
```

```text
禁止：
  && || , & 的重载
  operator new / operator delete
  同一签名同时成员和非成员
  成员与非成员重复转换
```

```text
重载候选统一使用同一转换等级
并列最优 → 歧义
成员不优先
operator== 可生成 != 取反
< 等不自动生成
```

### 3.6.4 方法转发

```rc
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
裸名分层：
  当前类方法
  → 基类方法
  → 自由函数
某层有可行候选即停，不再向下回退
层内歧义 → 编译错误
```

```text
C::g      只查当前类
Base::g   只查基类
ns::g     只查命名空间自由函数
::g       只查顶层自由函数
: native_fn 转发到 #cmd；不转发 this
: g<int>  转发到模板实例；必须显式写模板实参
```

```text
不支持 this.g / this.Base::g 作为转发目标
同类/基类目标隐式转发 this
自由函数/#cmd 目标不转发 this
签名精确匹配
默认参数不继承
访问控制先过滤
转发调用为直接调用，不做虚分派
禁止构造/析构/运算符转发
禁止循环
```

### 3.7 构造初始化

```text
class 只支持构造初始化
struct 支持聚合初始化
```

```rc
Foo f(1);
Foo g = Foo(1);

Foo h(1) : Base(2), x(3) {
}
```

```text
不支持：
  Foo f = { ... }
  .field = 聚合初始化 class
```

```text
构造初始化列表：
  基类在前
  字段按声明顺序
  const 字段必须在这里初始化
```

### 3.8 聚合初始化

```rc
Point p = { 1, 2 };
Point q = { .x = 0, .y = 1 };
```

```text
顺序初始化：
  从第一个字段开始
  可省略尾部
  不可中间空位

指定初始化：
  .字段 = 表达式
  任意顺序
  可省略
  不可重复/未知字段
  可与嵌套 {} 组合
```

```text
数组：
  [index] = value
  指定与顺序不可混用
  不可重复/越界
```

### 3.9 模板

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
模板参数：
  裸标识符 = 类型参数
  不写 class / typename
  类型 名字 = 值参数
  值参数必须编译期常量
  参数包：T... / long... N
  参数不泄漏到组外
  不允许空位/尾逗号/重复参数名
```

```text
模板组：
  只在顶层/namespace
  类内只允许方法模板组
  组内只允许声明
  组内可 export/using/alias
  组内禁止 import/全局变量
```

```text
模板特化：
  类模板支持主模板/偏特化/显式全特化
  函数模板不支持偏特化，改用重载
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
```

```text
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

```text
不支持：
  CTAD
  模板别名
  默认模板参数
  模板模板参数（非包）
  类内类型模板/namespace/全局变量
  虚方法模板/构造模板/析构模板/运算符模板
```

### 3.10 函数值、方法值与 lambda

```rc
int(int) f;
int(int)* fp;

auto fn = [base]int(int x) {
    return base + x;
};
```

```text
函数类型：
  R(Args...)

方法值：
  C::R(Args...)

方法指针：
  C::R(Args...)*
```

```text
lambda 必写：
  []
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
无捕获 lambda 可带调用约定
捕获 lambda 不能带调用约定
```

### 3.11 语句

```text
if / else
while
do / while
for
switch / case / default
break / continue
return
exit
throw
try / catch / finally
```

```text
exit(expr);

expr 必须是整数表达式
退出码按 0–255；超出取模
终止当前执行
不跑析构
不能被 catch
```

```text
if/else/for/while 分支必须使用 {}
不接受单语句分支
```

### 3.12 导入

```rc
import <stdint>;
import <stdfloat>;
import <stdchar>;
import <stdptr>;
import <network>;
import <typeinfo>;
```

```text
标准库/系统模块：
  必须使用 <name>
  name 不带扩展名
  name 不是文件路径
```

```text
标准库模块由实现提供
公共 API：stdlib/<name>.rc
实现：stdlib/src/<name>.rc
import <name> 导入公共 API
实现由工具链选择
```

```text
公共 API 不 import 普通实现
实现单向 import 公共 API
模板/inline 定义在公共 API 中可见
```

```rc
import "x.rcl";
export import "x.rcl";
```

```text
路径/源码包：
  使用 "path"
  必须带文件或包路径
```

```text
import <name>：
  只导入，不重导出
  不允许 export import <name>
  只用于顶层
  不进入函数体/类型体
```

```text
export import：
  只用于路径/源码包
  只用于顶层
  不允许 export import <name>
```

```text
导入后使用：
  I32
  Vector
  TypeInfo
  TCP
```

```text
模块名是 canonical 小写
type 是语言关键字
不存在 import <type>
类型信息模块使用 typeinfo
```

---

## 4. 类型系统

### 4.1 类型分类

```text
标量
枚举
数组
指针/引用
函数
组
struct
class
type
typeid
```

```text
标量：
  bool
  char
  short
  int
  long
  float
  double
  signed/unsigned 变体
```

```text
宽度/对齐：
  bool 1/1
  char 1/1（有符号）
  short 2/2
  int 4/4
  long 8/8
  float 4/4
  double 8/8

short/long 是一等类型
signed 是默认
unsigned 只能用于整型
short int / long int / int short / int long 非法
long long / unsigned long long 非法
long double 非法
```

```text
bool 不可作为数组长度/索引
数组长度必须是编译期正整型常量
sizeof/alignof 结果为 unsigned long 编译期常量
```

### 4.1.1 数组、组、包、变参

```rc
int[3] a;
int[] b = { 1, 2, 3 };
int[][2] m = { {1, 2}, {3, 4} };
```

```text
数组符必须写在类型名之后、变量名之前
int a[3] / int b[] 非法
数组是定长对象
只有第一维可用 [] 推断
内层维度必须固定
不存在动态数组
```

```text
组类型：
  (T1, T2)
  2 个以上才是组类型
  (T) 只是单类型消歧
  组是 structural 值类型
  有固定顺序/宽度
  不支持方法/继承/虚函数
  不进 C ABI
  可嵌套
```

```text
组字面量：
  (e1, e2)
  只在组类型上下文成立
  (x) 不是组
  () 不是组
```

```text
变参：
  ... 是唯一变参标记
  T... args 是函数参数包
  T... 是类型参数包
  args... 是包展开
  countof(args) 取数量
  变参必须是最后一个参数
  一个函数最多一组变参
```

```text
不支持：
  动态数组
  T[] 作为无限数组类型
  中间/尾部静态数组空位
  组方法/继承/虚函数
```

```text
语言原生只提供上述标量与裸指针/引用。

标准库层另行提供：
  定宽整型
  标准字符 C8/C16/C32/C64
  P32/P64 地址类型
  TP32/TP64
  typeinfo 类型信息

这些不属于语言原生类型
```

### 4.1.2 指针与成员访问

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
引用折叠：
  T& &    → T&
  T& &&   → T&
  T&& &   → T&
  T&& &&  → T&&

有任一 & → &
全部 && → &&

T&& 只用于参数/返回类型
T&& 变量仍禁止
折叠后仍是单层引用
不存在“引用的引用”对象
T& const 非法
```

### 4.2 类型身份

```text
struct/class/type 为 nominal 类型
类型身份由声明标识，不由底层布局相同决定
```

```text
type 定义新 nominal 类型
alias 只建立别名，不产生新类型
```

### 4.2.1 `type` 的底层类型

```rc
type UserID int;
type UserID2 UserID;
type Handle void*;
type Callback int(int)*;
type Buffer char[16];
type Matrix int[4][4];
```

```text
type Name Base;
```

```text
Base 允许：
  标量
  指针
  函数指针
  方法指针
  定长数组（元素递归满足）
  已有 type
```

```text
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

### 4.3 转换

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
```

```text
组类型转换：
  不做隐式组转换
  目标组类型显式转换：(T1,T2)src
  也可逐成员显式转换构造
  必须保持组数/组宽/顺序
  逐成员递归转换
  对应成员位宽不一致合法但不建议
  不支持 (bool)[0] 简写
```

### 4.4 值切片

```text
struct 派生 → 基：允许
class 派生 → 基：允许
struct → struct：允许
class → class：允许
class → struct：禁止
```

```text
切片只复制基类子对象
不隐式产生 B& / B*
```

### 4.5 重载

```text
同一候选集：
  精确匹配
  宽化
  值切片
  用户定义转换

选择：
  最优候选唯一才可调用
  并列最优 → 歧义
  无可行候选 → 未解析
```

```text
模板与非模板：
  非模板优先
  模板按普通候选排序
```

### 4.6 `sizeof` / `countof` / `alignof`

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

sizeof/alignof：
  标量按自然对齐
  指针/引用按目标指针
  数组按元素
  struct/class 取最大成员
  空 struct = 1
  enum/type 按底层
  void/函数/不完整类型非法

sizeof(T...) → unsigned long[N]   // 仅类型参数包
countof(pack...) → int[N]          // 逐成员数量
```

```text
sizeof/alignof 结果是 unsigned long 编译期常量
countof 结果是 int
sizeof/countof 可作为数组长度
```

### 4.7 `typeof` / `typeid` / `typecast`

```text
typeof(类型)        → typeid
typeof<T>(类型)     → T(typeid)
typeof<TypeInfo>(T) → const TypeInfo&
```

```text
typeid 是内建 nominal 类型
布局/大小/对齐 = unsigned long（8B/8）
0 为无效
与 unsigned long 必须显式转换
只支持 == / !=
```

```text
typecast<T>(p)：
  p 必须是多态 class 指针
  T 是 class 或 void
  返回 T*，失败返回 nullptr
  只做指针，不做值/引用
  运行期检查 vtable/TypeInfo
  不做 dynamic_cast 关键字
  空源返回 nullptr
```

```text
typeof 只取静态类型
不自动改变多态分派
TypeInfo 的公开接口在标准库 typeinfo 中定义
```

---

## 5. 对象模型

```text
struct/class 的值是对象
方法接收者按引用传递
值拷贝按字段复制
```

```text
class 的虚函数：
  vptr 固定 offset 0
  vtable 槽按基类顺序
  override 同槽
  virtual 引入多态
```

```text
final：
  类不可继承
  方法不可覆盖

override：
  必须匹配基类 virtual
```

```text
纯虚方法：
  抽象类
  抽象类不能值实例化
  派生必须实现全部纯虚
```

---

## 6. 值与生命周期

```text
对象有明确生命周期
数组、对象、字段均为连续对象
指针/引用为地址语义
不提供块作用域外的对象引用延长规则
```

```text
new：
  创建对象/数组
delete：
  释放但只释放明确拥有的对象
```

```text
new T          → 分配并构造 T，返回 T*
new T[n]       → 分配并构造 n 个，返回首元素 T*
delete p       → 释放一个对象/数组
delete nullptr → no-op
没有 delete[]
void 不能 new
未登记/无效指针 delete → 运行期错误
```

```text
析构：
  delete 触发生命周期结束
  作用域结束按语言规则析构
  多重继承/多个析构顺序按声明
```

```text
不存在 GC 作为语言要求
实现不得以 GC 改变可观察的析构时序
```

```text
未定义的指针使用：
  解引用无效指针
  越过数组边界
  释放已释放对象
  使用已析构对象
```

---

## 7. 编译期诊断

```text
错误由 err_id + 参数组成
错误模板不翻译
语言包只归一化关键字
```

```text
至少区分：
  词法错误
  语法错误
  类型错误
  名称错误
  重载错误
  常量错误
  语义错误
```

```text
编译期可判定的错误不得推迟到运行期
运行期错误必须有明确错误类别
```

---

## 8. 入口与程序

```text
脚本入口是顶层 main
main 的签名由实现约定
main 允许执行到末尾，等价 return 0
return 表达式; 可选
return; 非法
exit(n) 仍可终止
库/模块不执行顶层语句
```

```text
没有内建处理：
  print
  文件 I/O
  网络
  线程
```

```text
这些能力由标准库/外部库提供
标准库不属于语言原生规范
语言规范不定义标准库的 API/实现
```

---

## 9. 版本与扩展

```text
语言规范版本 = 1
实现必须声明支持的语言版本
```

```text
扩展只允许在：
  标准库
  实现提供的外部接口
  工具链配置
```

```text
扩展不得改变第 2–7 节的语义
```

---

## 10. 待定

```text
语言层当前没有未定语义
标准库不属于语言规范；其待定项见 stdlib/PENDING.md
实现限制（深度/数量/诊断上限）不属于语言语义；见 toolchain/PENDING.md
```

---

## 11. 结论

```text
本文件是语言规范
不定义执行器/格式/ABI
产品必须按本规范衍生
```
