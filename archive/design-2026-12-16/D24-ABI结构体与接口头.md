# D24 DLL/SO 导出面与结构体布局

> **状态**：设计基线 v2.1（2026-12-08）——class pack/工具链输出同步；**未实现**
> **范围**：RC 生成的 DLL/SO 导出面、跨产物结构体、pack、Builder 接口头。
> **上游**：D02 类型系统、D03 值布局、D07 库 ABI、D22 Builder、D23 导出名。
> **性质**：Builder/目标策略规范，不是语言关键字。

---

## 1. 导出面

DLL/SO 只导出：

```text
顶层自由函数
```

不导出：

```text
struct
class
type
enum
常量
全局变量
模板
```

```text
export 只作用于函数
```

---

## 2. 跨产物结构体

作者如需在多个产物之间使用结构体：

```text
作者自己明确知道布局
作者自己维护 C 头/RC 接口
作者自己保证两边一致
```

```text
编译器不跨产物校验布局
Builder 不推断结构体 ABI
```

---

## 3. 编译器保证

编译器只保证：

```text
同一编译器
同一版本
同一 target
同一布局选项
```

下布局一致。

```text
不同编译器
不同 target
不同版本
不同 packing
```

不保证布局一致。

---

## 4. pack

RC 提供 `pack(N)` 限定布局：

```rc
struct AbiNode pack(4) {
    P64 next;
    int value;
}
```

```text
N=0       自然布局
N=1/2/4/8/16  成员对齐上限
N=12      非法
```

规则：

```text
成员偏移按 min(natural, N) 对齐
N=0 不设上限
类型对齐 = 成员有效对齐最大值
大小按类型对齐取整
```

```text
pack 适用于 struct/class
跨 ABI 只用作者定义的布局
```

---

## 5. 工具链输出

工具链最多生成：

```text
不透明类型
函数原型
```

例如：

```c
typedef struct Foo Foo;

Foo* foo_create(void);
void foo_destroy(Foo*);
int foo_call(Foo*, int);
```

```text
不生成 Foo 的字段布局
不生成完整结构体定义
```

RC 接口用句柄：

```rc
export P64 foo_create();
export void foo_destroy(P64 foo);
export int foo_call(P64 foo, int x);
```

```text
只暴露不透明句柄
不生成 Foo 字段布局
```

C 头作者可写：

```c
typedef struct Foo Foo;

Foo* foo_create(void);
void foo_destroy(Foo*);
int foo_call(Foo*, int);
```

---

## 6. 完整结构体头

如果作者需要按值传结构体或访问字段：

```text
作者自己写完整 C 头
```

```c
#pragma pack(push, 4)
typedef struct AbiNode {
    uint64_t next;
    int32_t value;
} AbiNode;
#pragma pack(pop)
```

```text
作者自己写 sizeof/offsetof 静态断言
```

---

## 7. class 字段

```rc
struct Node {
    Foo foo;
    int value;
}
```

```text
允许嵌入
按对象表示复制
```

```text
Foo 的构造/析构/vptr/内部指针
跨语言语义
全部由作者负责
```

---

## 8. 失败面

```text
导出非函数
pack 值非法
pack 用于 class
```

---

## 9. 不变式

```text
DLL/SO 只导出函数
结构体布局作者负责
编译器只保证同编译器/同 target
pack 可选
Builder 只生成不透明类型 + 函数原型
```

---

## 10. 结论

```text
导出面只有函数
结构体跨产物由作者保证
编译器保证范围有限
pack 提供布局约束
Builder 不生成完整结构体 ABI 头
```
