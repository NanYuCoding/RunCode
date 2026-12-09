# D26 RC 示例：入门 / 进阶 / 互操作

> **状态**：设计示例 v1.8（2026-12-09）——数组声明类型名后置；**未实现**
> **性质**：语法示例集，不替代规范；冲突以 D02/D05/D13/D22–D25 为准。

---

## 1. 入门

### 1.1 变量与函数

```rc
int add(int a, int b) {
    return a + b;
}

int main() {
    int x = add(1, 2);
    return x;
}
```

### 1.2 条件与循环

```rc
int sum_to(int n) {
    int sum = 0;
    for (int i = 1; i <= n; i++) {
        sum += i;
    }
    return sum;
}
```

### 1.3 结构体

```rc
struct Point {
    int x;
    int y;
}

int main() {
    Point p = Point(1, 2);
    return p.x + p.y;
}
```

### 1.4 枚举

```rc
enum Color {
    Red,
    Green,
    Blue
}

int main() {
    Color c = Color::Green;
    return c;
}
```

### 1.6 继承初始化

```rc
struct Base {
    int x;
}

struct Derived : Base {
    int y;
}

int main() {
    Derived a = { 1, 2 };       // x=1, y=2
    Derived b = { .y = 2 };     // x=0, y=2
    return a.x + b.y;
}
```

```text
基类字段在前
指定初始化扁平
不支持 .base = {}
```

### 1.5 指定初始化

```rc
struct Point {
    int x;
    int y;
}

int main() {
    Point a = { .x = 0, .y = 0 };
    Point b = { .y = 2 };
    return a.x + b.y;
}
```

```text
指定初始化：
  .字段 = 值
  任意顺序
  缺省补零
  class 成员用 .foo = Foo(...)
```

顺序初始化：

```text
可尾部省略
可空 {}
不可中间空位
```

```rc
Point bad = { 1, , 3 }; // ❌
```

数组指定初始化：

```rc
int main() {
    int[3] arr = {
        [0] = 1,
        [1] = 2,
        [2] = 3
    };
    return arr[1];
}
```

```text
出现指定项后不可与顺序初始化混写
省略元素补零/默认构造
```

部分指定：

```rc
int main() {
    int[3] arr = {
        [1] = 2
    };
    return arr[1] + arr[0];
}
```

const 与推断：

```rc
int main() {
    const int n = 3;
    int[] a = { [n - 1] = 7 };
    return a[2];
}
```

多维：

```rc
int main() {
    int[][2] m = {
        { 1, 2 },
        { 3, 4 }
    };
    return m[1][0];
}
```

递归指定初始化：

```rc
struct Inner {
    int x;
    int y;
}

struct Mid {
    Inner in;
    int z;
}

int main() {
    Mid m = {
        .in = {
            .y = 2
        },
        .z = 3
    };
    return m.in.y + m.z;
}
```

---

## 2. 进阶

### 2.1 命名空间

```rc
namespace App::Math {
    int add(int a, int b) {
        return a + b;
    }
}

int main() {
    return App::Math::add(1, 2);
}
```

### 2.2 类

```rc
class Counter {
    int value;

public {
    Counter() {
        value = 0;
    }

    void inc() {
        value += 1;
    }

    int get() const {
        return value;
    }
}
}

int main() {
    Counter c;
    c.inc();
    return c.get();
}
```

### 2.3 模板

```rc
template<T> {
    class Box {
        T value;

    public {
        Box(T v) {
            value = v;
        }

        T get() const {
            return value;
        }
    }
    }
}

int main() {
    Box<int> b = Box<int>(1);
    return b.get();
}
```

### 2.4 Lambda

```rc
int main() {
    int base = 10;

    auto f = [base]int(int x) {
        return base + x;
    };

    return f(1);
}
```

### 2.5 非成员运算符

```rc
struct Vec {
    int x;
    int y;
}

Vec operator+(Vec a, Vec b) {
    return Vec(a.x + b.x, a.y + b.y);
}

int main() {
    Vec a = Vec(1, 2);
    Vec b = Vec(3, 4);
    Vec c = a + b;
    return c.x + c.y;
}
```

---

## 3. 互操作

### 3.1 原生导入

```rc
#cmd "lib.dll" CDECL int native_add(int a, int b);

int main() {
    return native_add(1, 2);
}
```

### 3.2 导出函数

```rc
export int add(int a, int b) {
    return a + b;
}
```

```text
DLL/SO 只导出自由函数
```

### 3.3 不透明句柄

```rc
export P64 counter_create();
export void counter_destroy(P64 c);
export int counter_get(P64 c);
```

C 头：

```c
typedef struct Counter Counter;

Counter* counter_create(void);
void counter_destroy(Counter*);
int counter_get(Counter*);
```

### 3.4 pack 结构体

```rc
struct Header pack(4) {
    P64 next;
    int value;
}
```

C 头：

```c
#pragma pack(push, 4)
typedef struct Header {
    uint64_t next;
    int32_t value;
} Header;
#pragma pack(pop)
```

### 3.5 显式布局

```text
sizeof(Header) = 12
offsetof(Header, next) = 0
offsetof(Header, value) = 8
```

```text
作者负责 C 头与断言
```

### 3.6 P32/P64

```rc
P64 addr = (P64)(unsigned long)ptr;
void* p = (void*)(unsigned long)addr;
```

```text
x86：P64 高 32 位必须 0
x64：P32 只能低 4GB
```

---

## 4. 边界

```text
示例不是实现
模板/类/捕获/FFI 细节以规范为准
C 头由作者维护
```

---

## 5. 结论

```text
入门：函数/结构体/枚举
进阶：命名空间/类/模板/lambda/运算符
互操作：#cmd/export/句柄/pack/P32/P64
```
