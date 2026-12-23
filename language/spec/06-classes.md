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
  非 const 方法：this 是 C*
  const 方法：this 是 const C*
  自由函数没有 this
  类内裸成员等价 this->成员
  this 不写进参数表
  this 不可赋值、不可取址
  const 方法的 this 不可写非 const 字段
  没有 mutable
```

```text
const 方法：
  方法签名的一部分
  const 方法可以被 const C* / C* 调用
  const 对象只能调用 const 方法
  非 const 方法不能通过 const 对象调用
  可与非 const 方法构成重载
  方法声明 const 写在参数表后
  方法值/方法指针类型写 (const C)::R(S)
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
  = 0 是纯虚声明，不是定义
  以 ; 结束

override final 顺序：override 在前，final 在后
```

```text
变参虚方法：
  virtual R f(T...);
  virtual R g((T1,T2)...);
  直接调用按普通方法解析，再做虚分派
  obj.f(args...) / p->f(args...) / r.f(args...)
  override 必须签名相同：
    返回类型/方法 const/参数类型/包形状相同
    T... 与 (T1,T2)... 不互相覆盖
    包仍必须最后、最多一个
  pure virtual 变参方法允许
  默认参数不进签名：
    直接调用按静态类型找到的默认值
    派生类默认值不通过虚分派改写
  方法值/方法指针的变参形式见 03/04
  vtable 槽存同签名函数指针；调用点传 this、实参和运行期数量
```

```text
C 风格无类型变参：
  只用于自由函数
  方法/构造函数/析构函数不使用裸 ...
  这些成员继续使用 T... / (T1,T2)... 类型化包
  因此也不存在 C 风格变参虚方法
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
  virtual ~C() = 0;          // 纯虚声明，以 ; 结束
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

vtable[-1] 存 const (void*) 类型描述符指针
  只读 void 指针（const 指针）
  指针宽度随目标平台
  跨模块装载时描述符必须归一化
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
    struct Inner { }       // 不支持嵌套类型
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

