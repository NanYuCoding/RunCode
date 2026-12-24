# 附录 A. 关键字与结构化注释 tag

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

关键字外的上下文说明符：
  main pack(N) virtual override final
```

## A.1 结构化注释 tag

```text
调用目标：
  @function @method @operator @constructor @destructor

类型：
  @type @struct @class @enum

成员与数据：
  @member @constant @variable

命名空间：
  @namespace

子 tag：
  @parameter @returns
```

```text
tag 名受语言包控制
@ 符号不映射
说明正文不映射
```

# 附录 B. 预处理与 `#cmd`

```text
指令（按功能分类）：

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
命令名受语言包控制
# 符号不映射
命令参数不映射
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
预定义宏（编译器必须提供）：
  DEFAULT
  CDECL
  STDCALL
  FASTCALL
  WIN64
  SYSV64

调用约定（编译器扩展）
RC 核心不定义 calling convention
不是关键字
不受语言包控制
推荐用于函数类型前缀
也用于 #cmd 调用约定位置
ABI 语义由实现/工具链定义
```

```text
#cmd [RC名] <库来源> [调用约定宏] 返回类型 导出名(参数...);

库来源：
  "path"
  embed("vpath")

调用约定宏（编译器预定义，非关键字，不受语言包控制）：
  DEFAULT / CDECL / STDCALL / FASTCALL / WIN64 / SYSV64

C ABI 变参示例：
  #cmd "libc" CInt printf(const CChar*, ...);
  #cmd "libc" CInt vprintf(const CChar*, VaList);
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

// 调用约定函数类型
STDCALL int(int) sf;
STDCALL int(int)* sfp;
STDCALL (STDCALL int(int)*)(int) sfp2;

// 回调声明（编译器扩展）
STDCALL int callback(int a) { return a; }
STDCALL []int(int a) { return a; }
export STDCALL int callback2(int a);

// C 风格无类型变参 + stdarg
import stdarg;
int sum(int n, ...) {
    VaList ap;
    va_start(ap, n);
    int s = 0;
    for (int i = 0; i < n; ++i) {
        s += va_arg<int>(ap);
    }
    va_end(ap);
    return s;
}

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

// 模板特化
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

// 类外定义
Counter::Counter(int initial) : value(initial) { }
void Counter::increment() { value = value + 1; }

// const 方法值
(const Counter)::int() get_const = Counter::get;
(const Counter)::int()* get_const_ptr = &Counter::get;

// 别名
alias show print;
alias show_int print(int);

// lambda：无捕获转函数值；&lambda 转函数指针
auto plain = []int(int x) { return x; };
int(int) lambda_value = plain;
int(int)* lambda_pointer = &plain;

// new
Counter* heapCounter = new Counter(1);
int* heapArray = new int[3];

// 程序入口
int main((const char*) args...) {
    return countof(args);
}

// enum
enum Color {
    Red,
    Green
}

// type
type UserID int

// 前向声明：不完整类型
class C;
struct S;
type T;
enum E;

// import / export import：单行，不带 ;
import <typeinfo>
import "x.rcl"
export import "x.rcl"

// embed 注册：不带 ;，允许跨行，第二个字符串后结束
embed "res/logo.png" "assets/logo.png"

// embed 使用表达式仍按普通语法带 ;
const unsigned char[] logo = embed("res/logo.png");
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
