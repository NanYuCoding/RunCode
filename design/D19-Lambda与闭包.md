# D19 Lambda 与闭包（设计基线）

> **状态**：设计基线 v1.4（2026-12-07）——捕获边界/Function 语义；未实现
> **性质**：显式捕获 lambda 语法/类型/生命周期规则。
> **前置**：
> - 函数类型 `R(Args...)`
> - 引用/指针/class/`Function`
> - 无 GC、无借用检查

---

## 1. 语法

```text
[调用约定] [CaptureList]ReturnType(ParamList) { Body }
```

```text
[调用约定] 可省略
[调用约定] 是 Builder 扩展，不是语言原生
```

示例：

```rc
[]int(int x) {
    return x + 1;
}
```

```rc
CDECL []int(int x) {
    return x + 1;
}
```

## 2. 必写

```text
ReturnType
()
[]
Body
```

不支持返回类型推导。

## 3. 捕获列表

```text
[]          无捕获
[x]         按值
[&x]        按引用
[this]      当前对象指针
[x, &y]     混合
```

不支持：

```text
[=]
[&]
[x = expr]
...
mutable
```

## 3.1 调用约定 lambda

```rc
CDECL []int(int x) {
    return x + 1;
}
```

规则：

```text
调用约定只允许非捕获 lambda
[] 必须为空
CDECL []... 类型 = CDECL int(int)*
可直接作为 native 回调
```

禁止：

```rc
CDECL [x]int(int y) { ... }   // ❌
```

```text
捕获 lambda 不能带调用约定
捕获 lambda 不能直接作为 C 回调
```

无调用约定的非捕获 lambda：

```rc
[]int(int x) { ... }
```

```text
仍是 RC lambda
传 #cmd native 回调参数时由编译器生成 thunk
```

## 4. 捕获语义

### 按值

```rc
int base = 10;

auto f = [base]int(int x) {
    return base + x;
};
```

```text
创建时复制
闭包拥有副本
body 内只读
```

### 按引用

```rc
int total = 0;

auto f = [&total]int(int x) {
    total += x;
    return total;
};
```

```text
保存引用
不延长生命周期
不得逃逸
```

### this

```rc
class C {
    int field;
    public {
        Function<int(int)> f() {
            return [this]int(int x) {
                return field + x;
            };
        }
    }
};
```

```text
保存 this 指针
不复制对象
对象必须先于闭包销毁
```

## 4.1 捕获边界

按值捕获 class：

```text
捕获时调用拷贝构造
闭包拥有副本
闭包析构时调用析构
不可拷贝类型 → 编译错误
```

引用/this：

```text
不延长生命周期
不检查逃逸
悬空由作者负责
```

重复捕获：

```rc
[x, x]        // ❌
[&x, x]       // ❌
[this, this]  // ❌
```

```text
同一变量/this 只能捕获一次
```

递归：

```rc
Function<int(int)> f;
f = [&f]int(int x) {
    if (x <= 1) return 1;
    return x * f(x - 1);
};
```

```text
先声明 Function
再引用捕获
auto f = [&f]... 非法
```

Function：

```text
空调用 → RC_E_FUNCTION_EMPTY
复制 → 闭包深拷贝
引用/this 捕获复制后仍指向原对象
SBO 后置
```

## 5. 闭包类型

```text
lambda 产生唯一闭包类型
类型不可命名
可用 auto / Function 保存
operator() 为 const
```

## 6. 拷贝/移动

```text
按值捕获：随闭包复制/移动
按引用捕获：仍引用同一对象
this：仍指向同一对象
```

## 7. 生命周期

```text
闭包对象生命周期 = lambda 对象生命周期
按值捕获：闭包拥有副本，可逃逸
按引用捕获：借用，不得逃逸
this：借用对象，不得逃逸
```

## 8. 函数指针

```rc
[]int(int) { return 1; }   // 可转 int(int)*
[x]int(int) { return x; }  // 不可转
```

## 9. Function

```rc
Function<int(int)> f =
    [base]int(int x) {
        return base + x;
    };
```

`Function` 复制/移动闭包。

### 9.1 Function 实现

```rc
template<F>
Function(F f);
```

```text
构造模板从实参推断闭包类型 F
标准库内部用 invoke/destroy/copy thunk
不要求编译器特判 Function
```

```text
F = 闭包类型
闭包类型不可命名不影响推断
```

## 10. 禁止

```rc
int(int) { ... }              // 缺 []
[=]int(int) { ... }
[&]int(int) { ... }
[x = 1]int(int) { ... }
[x]int(int) mutable { ... }
[this]int(int) { ... }        // 非成员
```

## 11. 与 #cmd

捕获 lambda 不能作为 C 回调。

无捕获 lambda 可转函数指针后传给 `#cmd`。

## 12. L0

```text
L0-EXPR-16 lambda
L0 v4.45 重开
待案例
```

## 13. 结论

```text
显式捕获
[] 必写
返回类型必写
无默认捕获/mutable/初始化捕获/泛型
无捕获可转函数指针
```

未开始实现。
