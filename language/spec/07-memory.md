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

= delete 是删除定义（deleted definition），不是普通声明
以 ; 结束
被选中 → 编译错误
不生成符号
= default 在 RC 不支持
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
Counter* c = new Counter(1);
int* a = new int[3];
delete p;
delete c;
delete a;
```

```text
new T            → 默认构造一个 T，返回 T*
new T(args...)   → 按实参构造一个 T，返回 T*
new T[n]         → 分配并默认构造 n 个，返回首元素 T*
new T[n](...)    → 不支持数组构造实参
delete p         → 释放一个对象/数组
delete nullptr   → no-op
没有 delete[]
没有 placement new
没有 new T{}
void 不能 new
分配失败 → 运行期错误，不返回 nullptr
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

