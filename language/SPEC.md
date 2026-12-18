# RC Language Specification

> 版本：1
> 状态：规范性设计文档；尚未实现。
> 本文件是 `language/` 的唯一语言规范源。

## 如何阅读本规范

本规范参考 [C++ Core Guidelines](https://github.com/isocpp/CppCoreGuidelines) 的表达方式：每个主题先说明**为什么这样设计**，再给出**语法、语义、用法、反例和检查方式**。C++ Core Guidelines 只是表达方式的参考；RC 的合法性始终以本规范为准，不把 C++ 标准当作 RC 的语义来源。

每个主题使用以下结构：

```text
设计意图  Why：这个语法解决什么问题，为什么不是另一种形式
规则      What：必须/不得/应当/可以；具体语义
用法      How：可运行或可类型检查的示例
反例      Don't：常见错误或禁止的写法
检查      Check：编译器必须拒绝什么，或一致性测试应覆盖什么
```

规则编号形如 `RC-LEX-01`。规则编号用于引用和测试定位，不是错误码；错误分类见第 8 章。

### 规范用词

```text
必须 / 必须不：违反即不是合法 RC 程序或不是合法实现
应当：规范期望；实现若偏离必须在实现文档中说明
可以：实现可选择
未指定：规范不规定；实现可以自选，但不得改变语言可观察结果
```

### 本规范不定义

```text
执行方式（字节码、JIT、AOT、解释器）
文件格式与魔数
二进制 ABI
工具链命令与构建配置
上下文、线程、进程模型
标准库 API 与实现
```

这些内容由 `toolchain/` 和 `stdlib/` 分别定义。标准库不是语言原生规范的一部分。

## 目录

- [0. 总则](#0-总则)
- [1. 源码与词法](#1-源码与词法)
- [2. 类型系统](#2-类型系统)
- [3. 声明、函数与模板](#3-声明函数与模板)
- [4. 表达式](#4-表达式)
- [5. 语句](#5-语句)
- [6. 类与对象模型](#6-类与对象模型)
- [7. 值、内存与生命周期](#7-值内存与生命周期)
- [8. 程序、诊断与版本](#8-程序诊断与版本)
- [9. 与 C++ 的关系](#9-与-c-的关系)
- [附录 A. 关键字](#附录-a-关键字)
- [附录 B. 预处理与 #cmd](#附录-b-预处理与-cmd)
- [附录 C. 优先级速查](#附录-c-优先级速查)
- [附录 D. 语法速查](#附录-d-语法速查)

---

# 0. 总则

## 0.1 设计目标

```text
1. 语义显式：声明、定义、转换、生命周期都要求在源码中表达
2. 值语义优先：对象默认是值，复制即复制字段
3. 编译期决策：类型检查、重载、模板、常量求值尽量在编译期完成
4. 行为与数据分离：struct 是纯数据；class 是带行为的对象
5. 受限的多态：单继承；virtual 可选；不承担多继承/虚继承复杂度
6. 明确的边界：语言不定义执行器、ABI、文件格式、标准库
7. 可替换实现：API 文件与实现文件分离，实现源可在构建期替换
8. 错误不静默：非法程序必须被诊断；不能靠运行期猜测补救
```

## 0.2 语言取舍

```text
采用：
  值语义
  单继承
  模板组
  构造/析构
  显式转换
  可显式 export
  可替换实现源

不采用：
  多继承、虚继承
  GC
  动态数组
  模板概念/SFINAE
  可变参数宏、函数宏
  块注释
  返回值类型推断
  自定义运算符优先级
  运行期 target 分派
  #include
  #elif
  数字字面量后缀
```

这些取舍是 v1 的规范决定，不是实现限制。

## 0.3 与 C++ 的关系

RC 借用 C++ 的**声明/定义分离、重载、模板、构造/析构、虚函数和单继承**的表达方式，但不是 C++ 的方言：

```text
RC 的 struct 是纯数据，不是“默认 public 的 class”
RC 的 class 才是行为对象
RC 没有枚举类 enum class
RC 没有多继承和虚继承
RC 没有模板概念、CTAD、模板别名
RC 没有数字字面量后缀
RC 没有 #include
RC 没有 #elif
RC 的预处理条件写 #else if
RC 的 inline 不是关键字；需要可见实现放在 API 文件
```

---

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
```

**用法**

```rc
int x = 1; int y = 2;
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
//! @tag [名字] > 说明
```

```text
tag 必须是 ASCII canonical 小写
名字可以省略；省略时回落到所挂声明的名字
> 之后是说明文本
一组连续 //! 组成一个文档块
文档块挂到下一行最近的声明
```

```text
支持的 tag：
  @function  自由函数
  @method    方法；构造写 @method 类型名，析构写 @method ~类型名
  @operator  运算符；名字只写运算符符号
  @parameter 参数
  @returns   返回值
  @member    成员
  @type      类型
  @object    对象
  @constant  常量
  @variable  变量
  @namespace 命名空间
```

**用法**

```rc
//! @function add > 两数相加
//! @parameter a > 第一个数
//! @parameter b > 第二个数
//! @returns > 两数之和
int add(int a, int b) {
    return a + b;
}
```

```rc
//! @operator + > 向量加法
Vec operator+(Vec a, Vec b);
```

**反例**

```rc
/* block comment is not allowed */
```

**检查**

```text
块注释不得被接受为注释
文档注释不得改变程序语义
语言包只能归一化 tag 的关键字/别名，不得改写说明正文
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
实际关键字（ASCII canonical 小写）：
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
已移除的词：
  object / function / method

它们现在是普通标识符，不保留兼容语法。
```

```text
语言包：
  只映射关键字别名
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

浮点：
  十进制浮点
  指数形式
  无后缀
  无目标默认 f64

字符：
  单字符字面量
  char 只有 1 字节，只能容纳单字节 UTF-8 字符
  多字节字符不能初始化 char

字符串：
  双引号字符串
  类型为 const char[N]
  N = UTF-8 字节数 + 1（含 NUL）
  静态、只读、NUL 结尾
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
unsigned long c = 0xFFFF_0000;
float f = 1.5;                     // 字面量无后缀；需要按目标类型检查
```

```rc
int x = null;
Point p = null;
char[4] buf = null;
int* p = nullptr;
```

**反例**

```rc
int a = 1f;          // f 后缀非法
int b = 0123;        // 十进制 123，不是八进制
int c = 1_000;       // 合法：_ 在数字之间
int d = 1__000;      // 非法：连续分隔符
int* p = null;       // 非法：null 不是指针
int x = nullptr;     // 非法：nullptr 不是标量
```

**检查**

```text
字面量必须先按语法分类，再按目标类型检查
数字字面量不得接受任何后缀
null 与 nullptr 的类型规则不得合并
字符串字面量不可写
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

**设计意图**：语言包只负责读入本地关键字，不进入语言语义、类型信息、ABI 或产物字节。

**规则 RC-LEX-08**

```text
语言包是词法层配置
只把本地词映射为 canonical 关键字
不改变标识符
不改变字符串
不改变注释
不改变语义
不改变产物字节
不改变缓存键
```

```text
未定义的关键字别名 → 词法错误
语言包不能引入新的关键字
语言包不能改变关键字的大小写/组合规则
```

**用法**

```text
中文语言包：
  整数 → int
  如果 → if
  否则 → else
```

```text
不映射：
  变量名
  字符串内容
  //! 的说明正文
```

## 1.9 预处理

**设计意图**：预处理只做文本宏和条件编译。导入/导出是声明关键字，不是文本替换；因此没有 `#include`、`#elif` 或 `defined`。

**规则 RC-PRE-01**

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
#cmd [RC名] <库来源> [调用约定] 返回类型 导出名(参数...);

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
  是实现/工具链预定义宏，不是用户关键字
  目标不支持的约定 → 编译错误
  省略 = DEFAULT

不写 arch
  位数由 loader 读 PE/ELF 头推导
  不匹配 → 运行期错误

导出名：
  标识符 + 约定 → 生成修饰名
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
embed("res/logo.png", "assets/logo.png");      // 注册文件
embed("res/", "assets");                      // 注册目录
const unsigned char[] data = embed("res/logo.png"); // 编译期字节
Image img = embed<Image>("res/logo.png");           // 编译期构造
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
运行期读取失败 → 返回 false
```

---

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
函数类型：
  R(Args...)
函数指针：
  R(Args...)*

方法值：
  C::R(Args...)
方法指针：
  C::R(Args...)*
```

```text
(R)(Args...) 括号用于返回类型消歧
(T) 单类型不是组
(T1, T2) 2 个以上才是组类型
```

```rc
int(int) f;                 // 函数(int) -> int
int(int)* fp;               // 函数指针
(int(int)*)(int) g;         // 函数(int) -> int(int)*
(int(int)*)(int)* gp;       // 指向 g 的指针
(int[3]*)(int) h;           // 函数(int) -> int[3]*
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
变参：
  ... 是唯一变参标记
  T... args 是函数参数包
  T... 是类型参数包
  args... 是包展开
  countof(args) 取数量
  变参必须是最后一个参数
  一个函数最多一组变参
```

**用法**

```rc
int add(int a, int b) { return a + b; }

int(int) f = add;
int(int)* fp = add;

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
  enum Name : BaseEnum;

无 {}（带 : BaseEnum）= 复制基枚举成员，无新增
没有 enum class / enum struct
没有匿名 enum
(整型) 可省略，默认 int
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
派生枚举与基枚举 typeid 不同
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
enum class E { A };        // 不支持
enum E : int*;             // 基不是 enum
enum E(float) { A };       // 非整型底层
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
type UserID int;

UserID id = (UserID)42;
int n = (int)id;
```

**反例**

```rc
type BadStruct Point;       // struct 不能作 Base
type BadEnum E;             // enum 不能作 Base
type BadClass C;            // class 不能作 Base
type BadRef int&;           // 引用不能作 Base
type BadVoid void;          // void 不能作 Base
```

**检查**

```text
type 只能出现在类型/声明位置
Base 规则递归检查
type 不产生成员/方法
```

## 2.8 `struct` 与 `class` 的类型身份

**设计意图**：struct 是纯数据，class 是带行为对象；两者都是 nominal 类型。class 可以前向声明；struct 和 type 不能。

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
class C;                 // 合法：无基类前向声明，不完整类型
type T;                  // 非法
struct S;                // 不能作前向声明
class C : Base;          // 完整空派生定义
struct S : Base;         // 完整空派生定义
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
class C; 只能作为不完整类型使用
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

方法 const 写在参数表后
不属于类型后缀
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
组类型转换：
  目标组类型显式转换：(T1,T2)src
  也可逐成员显式转换构造
  必须保持组数/组宽/顺序
  逐成员递归转换
  对应成员位宽不一致合法但不建议
  不支持 (bool)[0] 简写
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

**用法**

```rc
unsigned long x = sizeof(int);       // 4
int[3] arr = { 1, 2, 3 };
int n = countof(arr);                // 3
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
```

## 2.12 `typeof`、`typeid`、`typecast`

**设计意图**：`typeid` 是类型标识值，`typeof` 取静态类型，`typecast` 做运行期安全转型；不使用 `dynamic_cast` 关键字。

**规则 RC-TYP-11**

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

**用法**

```rc
typeid id = typeof(Point);
const TypeInfo& ti = typeof<TypeInfo>(Point);

Derived* d = typecast<Derived>(base);
void* most = typecast<void>(base);
```

**反例**

```rc
typeid id = 0;              // 需要转换
Derived* d = typecast<Derived>(value);  // 源必须是指针
```

**检查**

```text
typeid 不可与 unsigned long 隐式互换
typecast 源必须指向多态 class
typecast 失败返回 nullptr
```

# 3. 声明、函数与模板

## 3.1 声明与定义

**设计意图**：声明只暴露名字和签名；定义提供布局或实现。API 文件只放声明和可见定义，实现文件提供定义。C++ 风格分离使实现源可替换。

**规则 RC-DEC-01**

```text
type/struct/enum 声明即定义
class 定义即定义
class C; 是前向声明（不完整类型）
函数/方法/构造/析构/运算符可以不写实现体 → 声明
有实现体 → 定义
```

```text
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
```

**用法**

```text
api.rc:
  class Counter {
      int value;
      Counter();
      void increment();
      int get();
  };

src.rc:
  import "api.rc";
  Counter::Counter() { value = 0; }
  void Counter::increment() { value = value + 1; }
  int Counter::get() { return value; }
```

**反例**

```rc
type T;              // 非法：type 必须有底层
struct S;            // 非法：struct 不能作不透明前向声明
class C;             // 合法：前向声明
class C : Base;      // 空定义，不是前向声明
```

**检查**

```text
声明和定义的签名必须匹配
同一实体不得有多个定义
无定义的声明只有在链接时使用才报未定义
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

**设计意图**：函数签名显式；函数名在值语境退化为函数指针；声明可以有多个，定义只能一个。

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
```

```text
函数名在值语境可退化为函数指针
& 可省略
方法指针必须写 &C::m
```

```text
函数声明：
  R f(Args...);

函数定义：
  R f(Args...) { ... }

声明可有多个，定义只能一个
实现必须匹配声明签名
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
  必须位于 const/static/类型/template 之前

无 export：
  对外不可见
  不进入导入方的名字空间
  实现源中的辅助符号可以由工具链保持私有
```

```text
export import：
  只用于路径/源码包
  只用于顶层
  不允许 export import <name>
```

**用法**

```rc
using MyInt int;
alias show print;
export int api(int x);
```

**反例**

```rc
alias 整数 int;          // 类型表达式不能作 alias 目标
using A = T;              // using 不写 =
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
  参数包：T... / long... N
  参数不泄漏到组外
  不允许空位/尾逗号/重复参数名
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
    int count() { return countof(T); }
}
```

**反例**

```rc
template<T = int> { ... }                  // 默认模板参数不支持
template<template<T> class C> { ... }      // 模板模板参数不支持
Box b(1);                                  // CTAD 不支持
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

**设计意图**：标准库/系统模块用 `<name>`，路径/源码包用 `"path"`。导入只导入 API，不导入实现源。

**规则 RC-DEC-11**

```rc
import <stdint>;
import <vector>;
import <network>;
import <typeinfo>;

import "x.rcl";
export import "x.rcl";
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
import <name>：
  只导入，不重导出
  不允许 export import <name>
  只用于顶层
  不进入函数体/类型体

export import：
  只用于路径/源码包
  只用于顶层
  不允许 export import <name>
```

**用法**

```rc
import <vector>;
import "my_module.rcl";
```

**反例**

```rc
import "vector";          // 标准库不能用路径
export import <vector>;   // 不允许
```

**检查**

```text
模块名是 canonical 小写
name 不带扩展名
不存在 import <type>
类型信息模块使用 typeinfo
```

---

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
typeof / typeid / typecast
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

**用法**

```rc
int x = add(1, 2);
Counter c(1);
c.increment();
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
无捕获 lambda 可带调用约定
捕获 lambda 不能带调用约定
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
    int count() {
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

# 5. 语句

## 5.1 语句模型

**设计意图**：控制流必须使用块；声明和语句有明确作用域；错误路径不自动销毁对象（`exit`/错误），正常作用域退出按规则析构。

**规则 RC-STM-01**

```text
语句：
  块
  声明语句
  表达式语句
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
if / else / for / while 分支必须使用 {}
不接受单语句分支
```

**用法**

```rc
if (x > 0) {
    x--;
} else {
    x++;
}
```

**反例**

```rc
if (x > 0) x--;       // 不允许
```

## 5.2 条件

**设计意图**：条件使用语境 bool；`explicit operator bool` 可在语境转换中生效，但不能把任意类型隐式复制成 bool。

**规则 RC-STM-02**

```text
if / while / for 条件使用语境 bool
! / && / || / ?: 条件使用语境 bool
bool b = x; 不允许隐式转换
```

**用法**

```rc
if (p != nullptr) {
    use(p);
}
```

## 5.3 循环

**规则 RC-STM-03**

```text
while (cond) { }
do { } while (cond);
for (init; cond; step) { }

for 的三段均可省略
for (;;) 等价于条件恒真
init 的作用域限制在 for 内
break/continue 只能在循环/switch 内
```

**用法**

```rc
for (int i = 0; i < n; i++) {
    if (a[i] == target) {
        break;
    }
}
```

## 5.4 switch

**规则 RC-STM-04**

```text
switch 条件必须是整型或枚举
case 标签必须是编译期常量
同一 switch 内 case 值不可重复
default 最多一个
case 分支按顺序执行，不自动 break
需要离开时写 break
不引入新的 fallthrough 关键字
```

**用法**

```rc
switch (mode) {
case 1:
    step();
    break;
default:
    break;
}
```

## 5.5 break / continue / return

**规则 RC-STM-05**

```text
break：离开最近循环或 switch
continue：进入最近循环下一轮
return：返回表达式；返回类型必须匹配
```

```text
void 函数：
  return; 合法
  return 表达式; 非法

非 void 函数：
  return 表达式; 必须
  return; 非法

构造/析构：
  无返回类型、无返回值
  体内 return 表达式 → 错误
  裸 return; 允许
```

**用法**

```rc
int choose(int x) {
    if (x > 0) {
        return 1;
    }
    return 0;
}
```

**反例**

```rc
int x = 1;
return;          // 非 void 函数不合法
```

## 5.6 exit

**设计意图**：`exit` 是语言级终止；它不展开析构，不进入 catch，不依赖宿主结束进程。

**规则 RC-STM-06**

```rc
exit(3);
```

```text
exit(expr);
  expr 必须是整数
  退出码 0–255，超出取模
  终止当前执行
  不跑析构
  不能被 catch
```

**用法**

```rc
if (fatal) {
    exit(2);
}
```

**检查**

```text
exit 不是普通函数调用
exit 之后的代码不执行
exit 不进入 catch
```

## 5.7 异常

**规则 RC-STM-07**

```text
throw 表达式;
try { } catch (类型 名字) { } finally { }

catch 按书写顺序匹配
多个可匹配 → 第一个匹配
finally 总是执行
exit / 运行期错误不进入 catch
异常不跨线程、不跨 C ABI
在析构函数中 throw → RC_E_EXCEPTION_IN_DTOR
```

**用法**

```rc
try {
    risky();
} catch (Error e) {
    handle(e);
} finally {
    cleanup();
}
```

**反例**

```rc
try {
    exit(1);
} catch (Error e) {
    // exit 不进入 catch
}
```

---

# 6. 类与对象模型

## 6.1 `struct`：纯数据

**设计意图**：struct 是纯数据记录，不带行为；这使布局、聚合初始化、值切片和 ABI 都保持简单。需要构造/析构/方法/成员运算符时使用 class。

**规则 RC-CLS-01**

```text
struct：
  纯数据
  仅字段
  无方法/构造/析构
  无成员运算符
  单继承，基类必须是 struct
  隐式 public 继承
  值语义
```

```text
struct 布局/初始化：
  基类字段在前
  派生字段在后
  空基类 EBO
  空基类无初始化项
  基类/派生字段名全链唯一
  指定初始化器扁平书写
  不支持 .base = {}
  顺序初始化可尾部省略
  不可中间空位
```

**聚合初始化（RC-CLS-01）**

```rc
Point p = { 1, 2 };
Point q = { .x = 0, .y = 1 };
Point r = {};
```

```text
顺序初始化：
  从第一个字段开始
  按字段声明顺序
  可省略尾部
  不可中间空位
  省略字段补零/默认构造
  空 {} 合法

指定初始化：
  .字段 = 表达式
  任意顺序
  可省略
  缺省字段补零/默认构造
  重复字段 → 错误
  未知字段 → 错误
  可与嵌套 {} 组合
  不支持 .base = {}
  不支持 名: 值
```

```text
数组指定初始化：
  [索引] = 值
  出现指定项后不可与顺序初始化混写
  不可重复
  不可越界
  省略元素补零/默认构造
```

**用法**

```rc
struct Point {
    int x;
    int y;
}

Point p = { 1, 2 };
Point q = { .x = 0, .y = 1 };
Point r = {};

int[3] arr = { [0] = 1, [2] = 3 };
```

**反例**

```rc
Point a = { 1, , 3 };       // 中间空位
Point b = { .x = 0, .x = 1 }; // 重复字段
Point c = { .z = 0 };       // 未知字段
```

**检查**

```text
struct 只能有字段
struct 基类只能是 struct
字段名全链唯一
聚合初始化与 class 构造初始化不得混用
```

**反例**

```rc
struct S {
    S();                // 非法
    void f();           // 非法
    S operator+(S a);   // 非法
}
```

**检查**

```text
struct 只能有字段
struct 基类只能是 struct
字段名全链唯一
```

## 6.2 `class`：带行为的对象

**设计意图**：class 承载构造、析构、方法、访问控制、成员运算符和虚函数。它默认仍是值类型；只有 virtual 才引入 vptr/vtable。

**规则 RC-CLS-02**

```text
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

省略访问控制 = public
```

```text
class 继承：
  基类子句用 :
  省略访问控制 = public
  显式：public / private / protected
  单继承
  final 写在类名后、: 前
```

**用法**

```rc
class Counter {
    private {
        int value;
    }
    public {
        Counter(int initial);
        void increment();
        int get() const;
    }
}
```

**反例**

```rc
class A : Base
{
}                       // 合法：基类子句用 :
class B public Base { } // 非法：缺 :
```

**检查**

```text
访问控制先过滤候选
class 单继承
struct 基类只能是 struct
```

## 6.3 构造与析构

**设计意图**：构造负责建立不变量；析构负责释放资源。class 只支持构造初始化；struct 保持聚合初始化。

**规则 RC-CLS-03**

```rc
Claim::Claim(int x) : Base(x), value(x) {
}
```

```text
构造初始化列表：
  基类在前
  字段按声明顺序
  const 字段必须在这里初始化
```

```text
class 只支持构造初始化：
  Foo f(1);
  Foo g = Foo(1);

不支持：
  Foo f = { ... }
  .field = 聚合初始化 class
```

```text
构造/析构没有返回类型、没有返回值
体内裸 return; 允许
体内 return 表达式; 错误
```

```text
const 字段：
  构造后不可写
  含 const 字段的对象不能整体赋值
  拷贝构造仍可
```

**用法**

```rc
class Claim {
    public {
        Claim(int x);
    }
    private {
        int value;
    }
}

Claim::Claim(int x) : value(x) {
}
```

**反例**

```rc
class C {
    C() { return; }       // 合法
    C() { return 1; }     // 非法
}
```

## 6.4 `this`、方法与接收者

**设计意图**：方法有隐式 `this`；自由函数没有。方法接收者按引用传递，值拷贝保留字段值语义。

**规则 RC-CLS-04**

```text
this：
  方法/构造/析构的隐式接收者
  类型是当前 class 的指针
  自由函数没有 this
  类内裸成员等价 this->成员
  this 不写进参数表
```

```text
方法接收者按引用传递
类字段按值复制
```

```text
方法声明：
  R f(Args...);
方法定义：
  R C::f(Args...) { ... }
```

```text
类外定义必须：
  匹配类内声明
  只能定义一个实现
  不能改变参数/返回/签名
  属于实现文件，可放在 src
```

**用法**

```rc
class Counter {
    int value;
    public {
        void set(int x);
        int get() const;
    }
}

void Counter::set(int x) {
    this->value = x;
}
```

**反例**

```rc
void free_function() {
    this->value = 1;      // 自由函数没有 this
}
```

## 6.5 继承与值切片

**设计意图**：单继承覆盖主要值类型场景；切片只复制基类子对象；指针/引用转换必须显式，禁止隐式 class→struct 切片。

**规则 RC-CLS-05**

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

```text
struct 继承：
  基类只能是 struct
  隐式 public
  不写访问控制
  无多态
```

```text
不支持：
  多重继承
  虚继承
```

**用法**

```rc
Base b = derived;          // 值切片
```

**反例**

```rc
struct S { int x; };
class C { public { int x; } };
C c;
S s = c;                   // class → struct 禁止
```

## 6.6 virtual / override / final / 纯虚

**设计意图**：多态是 class 的可选能力；virtual 引入 vptr/vtable；单继承槽位固定；纯虚使抽象类明确。

**规则 RC-CLS-06**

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

override final 顺序：override 在前，final 在后
```

```text
只有 virtual/纯虚方法可覆盖
非虚方法同签名 = 隐藏，不是覆盖
派生类对非虚同签名写 virtual = 错误
派生覆盖自动 virtual；可不重复写 virtual
final 类不可继承
final 方法不可覆盖
```

```text
抽象类：
  含纯虚的 class
  不能值声明/new/数组实例化
  可有指针/引用/typecast
  派生必须覆盖全部纯虚

纯虚析构：
  virtual ~C() = 0;
  编译器生成空定义
  派生析构正常链式调用

构造/析构期间纯虚调用 → 运行期错误
```

**用法**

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

**反例**

```rc
class Base {
    public { void run(int x); }
}

class Derived : public Base {
    public { void run(int x) override; }  // 基类非虚，非法
}
```

## 6.7 对象布局

**规则 RC-CLS-07**

```text
class 虚函数：
  vptr 固定 offset 0
  vtable 槽按基类顺序
  override 同槽
  virtual 引入多态

vtable[-1] 存 typeid（8B 原生值）
vtable[0..] 存 virtual 函数指针
基类槽在前，override 同槽，新增 virtual 追加
```

```text
无 vptr 要求的 class 仍是值类型
vptr 宽度按模式决定
pack(N) 时 vptr 统一参与 pack
```

```text
支持：
  pack(N) 于 struct/class
  N=0 自然布局
  N=1/2/4/8/16 对齐上限
  所有声明一致
  定义重复 N
  嵌套只 cap 成员
  数组 stride 不变
  基类不重排
  最终布局由实现/目标决定
```

**反例**

```rc
struct S {
    virtual void f();     // 非法：struct 无多态
}
```

## 6.8 嵌套类型与作用域

**规则 RC-CLS-08**

```text
所有 struct/class/enum/type/自由函数/全局变量声明
  必须在顶层或 namespace 下

class/struct 体内不支持：
  嵌套 struct/class/enum/type/namespace

struct 体内只能有字段
class 体内只能有字段/方法/构造/析构/成员运算符
type 体内无成员
```

**用法**

```rc
class Outer {
    public {
        int f();
    }
}
```

**反例**

```rc
class Outer {
    struct Inner { };       // 不支持嵌套类型
}
```

## 6.9 类字段包

**设计意图**：字段包允许一个 class 用类型包声明一组同构或成组字段；它是布局和构造/析构规则的一部分，不是普通数组。

**规则 RC-CLS-09**

```rc
template<T...> {
    class C {
        T... fields;
    }
}
```

```text
字段包：
  必须是最后一个字段
  按声明顺序排列
  每个成员自然对齐
  总 size 按最大 align 取整
  空包 size=1
  不与普通字段混排
  按字段包规则初始化/析构
  构造失败清理已构造字段
  字段析构逆序
```

**用法**

```rc
template<T...> {
    class Tuple {
        T... values;
    }
}
```

**检查**

```text
字段包只能位于最后
字段包不能与普通字段混排
空包/大小/对齐按规则计算
```

# 7. 值、内存与生命周期

## 7.1 值语义

**设计意图**：RC 的对象默认按值传递和复制；复制的是对象状态，不是隐式共享引用。指针/引用明确表示地址语义。

**规则 RC-MEM-01**

```text
对象：
  struct/class 的值是对象
  值拷贝按字段复制
  指针/引用是地址语义
```

```text
所有类型默认可拷贝
拷贝语义 = 按成员各自语义：
  标量按值
  对象/数组按成员递归
  指针/引用浅拷贝
```

```text
class 可用拷贝构造/赋值覆盖默认复制
struct 无用户定义拷贝构造/析构
type 不新增特殊成员
```

**用法**

```rc
Point a = { 1, 2 };
Point b = a;       // b 是 a 的副本
b.x = 9;           // a.x 仍为 1
```

**反例**

```rc
int[3] a = { 1, 2, 3 };
int[3] b = a;      // 数组不能整体按值复制
```

## 7.2 拷贝、移动与删除

**设计意图**：移动语义只用于参数/返回和特殊成员；不引入 `std::forward`、右值引用变量或临时对象的隐式延长。`= delete` 让“不可拷贝/不可移动”成为编译期错误。

**规则 RC-MEM-02**

```rc
class C {
    public {
        C(const C&);
        C& operator=(const C&);
        C(C&&);
        C& operator=(C&&);
    }
}

class NoCopy {
    public {
        NoCopy(const NoCopy&) = delete;
        NoCopy& operator=(const NoCopy&) = delete;
    }
}
```

```text
T&& 只用于参数/返回类型
不引入 T&& 变量
不引入 std::forward
move(x) 是标准库函数，不是关键字
```

```text
= delete 只允许用于：
  拷贝构造
  拷贝赋值
  移动构造
  移动赋值

被选中 → 编译错误
不生成符号
```

```text
默认拷贝：按成员复制
默认移动：按成员移动
class 可以覆盖
struct 不提供用户特殊成员
```

**用法**

```rc
class NoCopy {
    public {
        NoCopy(const NoCopy&) = delete;
        NoCopy& operator=(const NoCopy&) = delete;
    }
}
```

**反例**

```rc
int&& r = 1;             // T&& 变量禁止
```

**检查**

```text
= delete 只能用于四个特殊成员
被删除的候选不得被选中
默认复制/移动按成员语义
```

## 7.3 `new` 与 `delete`

**设计意图**：显式堆分配；`delete` 统一处理对象/数组；不引入 `delete[]`；未登记/无效指针删除是运行期错误。

**规则 RC-MEM-03**

```rc
int* p = new int;
int* a = new int[3];
delete p;
delete a;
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

**用法**

```rc
Node* p = new Node;
p->value = 1;
delete p;
```

**反例**

```rc
delete[] p;             // 不存在 delete[]
int* p = new void;      // void 不能 new
```

## 7.4 析构与生命周期

**规则 RC-MEM-04**

```text
析构：
  delete 触发生命周期结束
  作用域结束按语言规则析构
  逆初始化/构造顺序析构
  构造失败清理已构造字段
  异常展开按规则清理

exit / 运行期错误：
  不展开用户析构
  不进入 catch

引用：
  不提供块作用域外的对象引用延长规则
  不保证逃逸引用的生命周期
```

```text
不存在 GC 作为语言要求
实现不得以 GC 改变可观察的析构时序
```

**用法**

```rc
{
    File f("x");
}                         // 作用域退出时析构
```

## 7.5 未定义行为

**规则 RC-MEM-05**

```text
解引用无效指针
越过数组边界
释放已释放对象
使用已析构对象
数据竞争（语言不定义其同步）
未定义行为列表由语言保留，实现不得将其伪装为合法程序
```

```text
实现可以诊断其中一部分
诊断不是语言要求
```

# 8. 程序、诊断与版本

## 8.1 程序入口

**设计意图**：脚本程序由 `main` 进入；模块不执行顶层语句。`main` 的签名和宿主集成由实现约定，但语言规则固定：允许执行到末尾、等价返回 0，`exit(n)` 可以终止。

**规则 RC-PRG-01**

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

**用法**

```rc
int main() {
    // 执行到末尾等价 return 0
}
```

**反例**

```rc
int main() {
    return;              // main 需要 int 返回
}
```

## 8.2 诊断

**设计意图**：错误由稳定信息组成，不依赖界面语言；语言包只负责关键字别名，不负责错误翻译。

**规则 RC-DIAG-01**

```text
错误 = err_id + 参数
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

```text
不允许：
  把编译错误静默成运行期结果
  让语言包改变错误类别
```

**用法**

```text
诊断示例：
  type mismatch: expected int, got long
  use of undeclared name
  ambiguous overload
```

## 8.3 实现定义

```text
实现可以定义：
  源文件扩展名
  资源/极限制（深度、数量、诊断上限）
  目标平台对应的 ABI 细节
  标准库实现
  外部环境提供的能力

实现不能定义：
  关键字/语法/类型规则/重载规则/对象语义
  同一合法程序的语言级结果
```

```text
未定义行为不属于实现自由定义的合法行为
```

## 8.4 版本与扩展

```text
语言规范版本 = 1
实现必须声明支持的语言版本
```

```text
v1 冻结：
  不新增关键字
  不新增语法形式
  不新增声明形式
  不新增运算符
  不新增类型构造语法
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

**检查**

```text
同一实现不得把 v1 源码按 v2 规则解析
扩展不得成为语言关键字的隐式别名
```

---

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

## 9.3 兼容性声明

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

# 附录 A. 关键字

```text
控制：
  if else while do for switch case default break continue return exit

异常：
  try catch finally throw

类型：
  void bool char short int long signed unsigned float double
  struct class enum type typeid

声明/可见性：
  const static auto template explicit
  namespace using alias export import operator
  public protected private

内存：
  new delete

字面量：
  true false null nullptr

查询与资源：
  sizeof countof typeof typecast alignof embed this

关键字外的上下文说明符：
  main pack(N) virtual override final
```

# 附录 B. 预处理与 `#cmd`

```text
指令：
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
不支持：
  #include
  #undef
  #elif
  defined
  函数宏

import / export 是声明关键字，不是预处理指令
```

```text
#cmd [RC名] <库来源> [调用约定] 返回类型 导出名(参数...);

库来源：
  "path"
  embed("vpath")

调用约定：
  DEFAULT / CDECL / STDCALL / FASTCALL / WIN64 / SYSV64
```

# 附录 C. 优先级速查

```text
1  = += -= *= /= %= &= |= ^= <<= >>=       右
2  ?:                                      右
3  ||                                      左
4  &&                                      左
5  |                                       左
6  ^                                       左
7  &                                       左
8  == !=                                   左
9  < > <= >=                               左
10 << >>                                   左
11 + -                                     左
12 * / %                                   左
13 一元 + - ! ~ & * ++ -- (类型) sizeof typeof typecast new delete  右
14 后缀 () [] . -> ++ --                  左
15 ::                                      左
```

```text
&& / || 只接受 bool
?: 只求一个分支
求值顺序左到右
```

# 附录 D. 语法速查

```rc
// 类型
int[3] a;
int[] b = { 1, 2, 3 };
int* p = nullptr;
int& r = a[0];

// 函数
int add(int a, int b);
int add(int a, int b) { return a + b; }

// 默认参数
int f(int a = 0, int b = 1);
f(, 5);

// 转发
int plus(int a, int b) : add;

// struct
struct Point {
    int x;
    int y;
}

// class
class Counter {
    private {
        int value;
    }
    public {
        Counter(int initial);
        void increment();
        int get() const;
    }
}

// 类外定义
Counter::Counter(int initial) : value(initial) { }
void Counter::increment() { value = value + 1; }

// enum
enum Color {
    Red,
    Green
}

// type
type UserID int;
```

```text
本附录是速查，不替代正文规则；冲突时以正文为准
```

---

# 参考

- [C++ Core Guidelines](https://github.com/isocpp/CppCoreGuidelines)
- [C++ Core Guidelines — rendered](https://isocpp.github.io/CppCoreGuidelines/)
- [isocpp.org](https://isocpp.org/)

> RC 语言规范版本 1。未实现。语言规范不定义执行器、文件格式、ABI、标准库 API 或工具链命令。
