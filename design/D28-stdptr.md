# D28 stdptr 类型与运算符

> **状态**：设计基线 v1.3（2026-12-07）——TP 解引用/前后缀/nullptr；**未实现**
> **范围**：标准库地址类型与指针算术；不改变语言关键字。
> **上游**：D02 类型系统、D03 值布局、D13 运算符。
> **性质**：标准库设计，不是语言内建类型。

---

## 1. 四个类型

```rc
type P32 unsigned int;
type P64 unsigned long;

template<T> class TP32 { ... }
template<T> class TP64 { ... }
```

| 类型 | 布局 | 语义 |
|---|---|---|
| P32 | 4B align 4 | 无类型 32 位地址 |
| P64 | 8B align 8 | 无类型 64 位地址 |
| TP32<T> | 4B align 4 | 有类型 32 位地址 |
| TP64<T> | 8B align 8 | 有类型 64 位地址 |

```text
P32/P64 是真实地址值
TP32/TP64 是带 pointee 的地址包装
```

---

## 2. P32/P64

```text
无 pointee
不可解引用
不可 -> / []
单位：字节
```

允许：

```text
+
-
+=
-=
++
--
==
!=
<
<=
>
>=
```

```rc
P64 p;
p + 8;
p - 8;
p += 8;
p -= 8;
p++;
p--;
```

```text
P - P → long（字节差）
P + P → 禁止
```

---

## 3. TP32<T> / TP64<T>

```text
有 pointee<T>
单位：元素
步长 = sizeof(T)
```

允许：

```text
+
-
+=
-=
++
--
*
->
[]
==
!=
<
<=
>
>=
```

```rc
TP64<int> p;
p + 1;   // +sizeof(int) 字节
```

```text
TP - TP → long（元素差）
```

---

## 3a. TP 解引用

```text
*   → T&
[]  → T&
->  → T*
```

```rc
TP64<int> p = raw;

*p = 1;
p[2] = 3;
p->field = 4;
```

```text
空指针解引用 → RC_E_STDPTR_NULL_DEREF
不做越界检查
```

```text
operator* / operator[] / operator-> 必须是成员
```

---

## 3b. TP 前后缀

```text
++p  → TP&
p++  → TP（旧值）
--p  → TP&
p--  → TP（旧值）
```

```rc
TP64<int> p;

++p;
p++;
--p;
p--;
```

---

## 3c. nullptr

```rc
TP64<int> p = nullptr;

if (p == nullptr) { }
if (p != nullptr) { }
```

```text
不提供 operator bool
避免隐式转整数/参与算术
```

---

## 4. 转换

```text
T* ↔ TP
T* ↔ P32/P64（显式）
P32 ↔ TP32<T>
P64 ↔ TP64<T>
TP32<T> ↔ TP64<T>
```

| 从 | 到 | 检查 |
|---|---|---|
| `T*` / `void*` | `P32` | x64 地址 ≤ 0xFFFFFFFF |
| `T*` / `void*` | `P64` | x86 零扩展 |
| `P32` | `T*` | 无 |
| `P64` | `T*` | x86 高 32 位必须 0 |
| `T*` | `TP32<T>` | x64 地址 ≤ 0xFFFFFFFF |
| `T*` | `TP64<T>` | 无 |
| `TP32<T>` | `T*` | 零扩展 |
| `TP64<T>` | `T*` | x86 高 32 位必须 0 |
| `P32` | `TP32<T>` | 无 |
| `TP32<T>` | `P32` | 无 |
| `P64` | `TP64<T>` | 无 |
| `TP64<T>` | `P64` | 无 |
| `TP32<T>` | `TP64<T>` | 扩宽 |
| `TP64<T>` | `TP32<T>` | 收窄检查 |

```text
(P64)raw 合法
不需要 (P64)(unsigned long)raw
```

```text
T* → P32/P64 必须显式
P32/P64 → T* 必须显式
不同 T 不隐式互转
```

---

## 5. 转换运算符必须成员

```rc
template<T> class TP64 {
    P64 value;

public {
    operator T*();   // 必须成员
}
}
```

```text
operator T* 不能是成员外模板
operator= 也不能成员外
```

```text
其余算术/比较运算符可成员外模板
```

---

## 6. 赋值

```text
= 内建复制赋值
不重载
```

```rc
TP64<int> a = b;
P64 p = q;
```

---

## 7. 比较

P32/P64：

```text
==
!=
<
<=
>
>=
<
<=
>
>=
```

```text
按无符号地址数值比较
跨对象也确定
```

TP32<T>/TP64<T>：

```text
==
!=
<
<=
>
>=
<
<=
>
>=
```

```text
仅同一 T
比较底层地址
```

```text
不同 T 的 TP 不比较
P 与 TP 混合不比较
```

---

## 8. 范围

```text
P32 在 x64：结果 ≤ 0xFFFFFFFF
P64 在 x86：高 32 位必须 0
TP64 → TP32：收窄检查
```

错误：

```text
RC_E_PTR_RANGE
```

```text
不静默截断
不回绕
```

---

## 9. 无自由函数

```text
stdptr 不导出命名自由函数
```

```text
无 p64_add
无 p64_sub
无 p64_diff
```

```text
全部通过运算符
```

---

## 10. ABI

```text
P32/P64 可用于 ABI 结构体
TP32/TP64 是 class，不用于 ABI 结构体
```

```text
跨边界用 P32/P64
```

---

## 11. 错误

```text
E_STDPTR_RANGE
E_STDPTR_TYPE_MISMATCH
E_STDPTR_NULL_DEREF
```

---

## 12. 结论

```text
P32/P64：字节算术 + 完整数值比较
TP32/TP64：元素算术 + 完整同 T 比较
TP：* / -> / [] / 前后缀 ++--
TP：nullptr 比较
不提供 operator bool
转换运算符必须成员
其余运算符成员外
无自由函数
```
