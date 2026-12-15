# D03 历史：运行时类型树与 RCArray

> **归档日期**：2026-12-09
> **原因**：AOT + JIT 下类型身份/布局在编译期确定；运行期不再维护 `name -> RCDataType*` 类型树，也不再用名字后缀解析 kind；`RCArray<T>` 视图由库 `Span<T>` 取代。
> **状态**：历史，不再生效。

## 1. `RCArray<T>`

```cpp
template <class T>
class RCArray {
public:
    T*       ptr()       { return m_Ptr; }
    const T* ptr() const { return m_Ptr; }
    uint32_t count() const { return m_Count; }

private:
    T*       m_Ptr   = nullptr;
    uint32_t m_Count = 0;
};
```

| # | 规则 |
|---|---|
| M1 | 非拥有视图：`ptr + count`，不拥有、不扩容、不延长生命周期。 |
| M2 | 只用于调用瞬间；底层存储不得在使用期间移动/销毁。 |
| M3 | 可平凡拷贝；无虚表。 |

## 2. `RCDataType`（24B）

```cpp
class RCDataType {
private:
    const char*          m_Name;   // 8
    RCArray<RCDataType>* m_Elems;  // 8
    uint32_t             m_Count;  // 4
    uint32_t             m_Size;   // 4
};
static_assert(sizeof(RCDataType) == 24);
```

| # | 规则 |
|---|---|
| M7 | `m_Name` 指向名字池；只做诊断/类型表达式，不是类型身份。 |
| M8 | `m_Elems`：数组=元素；记录/class=字段；指针/引用=目标；函数=参数。 |
| M9 | `m_Count`：标量=1；数组=元素个数；记录/class=1；指针/引用=1。 |
| M10 | `m_Size`：标量=宽度；记录/class=总字节；数组=元素大小；指针/引用按模式；函数=0。 |

## 3. kind 派生

```cpp
bool is_array(t)     { return name_has_bracket(t->name()); }
bool is_pointer(t)   { return name_ends_with(t->name(), '*'); }
bool is_reference(t) { return name_ends_with(t->name(), '&'); }
bool is_function(t)  { return name_has_paren(t->name()); }
bool is_record(t)    { return !is_array(t) && t->elems() != nullptr; }
bool is_scalar(t)    { return !is_array(t) && t->elems() == nullptr; }
```

| # | 规则 |
|---|---|
| M11 | 类型名规范后缀：`int[4]`、`int[4][3]`、`int*`、`int&`、`int(int)`。 |
| M12 | `struct`/`class` 布局同规则；class 行为不塞进类型节点。 |
| M13 | 数组维度顺序=后缀顺序；`int[4][3]` 外层 4、内层 3。 |

## 4. 淘汰理由

```text
AOT：布局由编译器静态决定
JIT：布局从 .rci/.rcs TYPES 表读取
```

```text
运行期不需要：
  name -> RCDataType*
  name_has_bracket / ends_with
  可变类型树
  每 Context 类型注册
```

```text
运行期类型描述符只允许用于：
  host RCValue 的 type_id
  debug / typecast
  诊断
```

```text
字段偏移/大小/对齐不得再查运行期类型树
```
