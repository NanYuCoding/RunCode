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
  以字母或 _ 开头
  后续可为字母、数字、_
  支持 Unicode XID 时按 Unicode XID 规则
```

```text
_ 单独出现不是普通标识符的有效名字
```

### 2.5 关键字

```text
关键字一律使用 canonical ASCII 小写
```

```text
实际关键字集：
  alignof alias auto bool break case catch char class const continue
  default delete do double else embed enum explicit export false finally
  float for if import int long namespace new nullptr operator private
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
nullptr

整数：
  十进制
  后缀按实现支持范围
  负数由一元负号表达

浮点：
  十进制浮点
  f 后缀用于单精度字面量

字符：
  单字符字面量

字符串：
  双引号字符串
```

```text
字面量必须可在声明类型中表示
常量越界在编译期诊断
```

### 2.7 运算符与分隔符

```text
( ) { } [ ]
. :: ; , ? :
+ - * / % ++ --
== != < > <= >=
&& || !
& | ^ ~ << >>
= += -= *= /= %= &= |= ^= <<= >>=
...
```

```text
具体优先级与结合性由实现按语言规则固定
不引入新的运算符优先级
```

### 2.8 预处理

```text
预处理阶段可处理：
  import
  export
  if
  elif
  else
  endif
  define
  embed

预处理不能改变标识符身份
预处理结果必须可由本规范语法解析
```

```text
条件编译条件必须是编译期可判定条件
条件结果不得进入运行期分派
```

---

## 3. 语法

### 3.1 类型

```ebnf
type        ::= base-type type-suffix*
base-type   ::= scalar | named-type | enum-type | class-type
              | function-type | group-type
type-suffix ::= '*' | '&' | '[' const-expr? ']'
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
func-decl    ::= modifiers? type name '(' params? ')' ( block | ';' )
struct-decl  ::= 'struct' name ( ':' base-list )? 'pack' '(' n ')'? '{' field* '}'
class-decl   ::= 'class' name final? ( ':' base-list )? '{' class-member* '}'
enum-decl    ::= 'enum' name ( ':' enum-base )? '{' enum-item* '}'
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
  type T;                   → 非法
  struct S; / class C;      → 不能声明不透明/不完整类型
  class C : Base;           → 空定义，不是前向声明
  struct S : Base;          → 空定义，不是前向声明

  RC v1 不提供 opaque/incomplete type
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

### 3.6 结构体与类

```text
struct：
  纯数据
  仅字段
  无方法/构造/析构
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
throw
try / catch / finally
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

export import：
  只用于路径/源码包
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
bool 不可作为数组长度/索引
数组长度必须是编译期正整型常量
sizeof/alignof 结果为 unsigned long 编译期常量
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

### 4.2 类型身份

```text
struct/class/type 为 nominal 类型
类型身份由声明标识，不由底层布局相同决定
```

```text
type 定义新 nominal 类型
alias 只建立别名，不产生新类型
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
