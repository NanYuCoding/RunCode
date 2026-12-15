# D03 历史归档：16B RCRef 模型

> **状态**：历史归档，**不具规范效力**
> **来源**：`D03-值与内存模型.md` v0.10
> **现行口径**：D02 v1.1、D03 v1.0、D13 v1.25
> **归档日期**：2026-11-18

## 旧模型

```text
RCRef {
    uint64_t instance;  // 8B 逻辑指针
    uint32_t offset;    // 4B
    // padding 4B
}                       // 16B
```

- 语言 `T*`/`T&` 16B `RCRef`；
- `void*` 8B 裸地址；
- 指针/引用类型 `m_Size = 16`；
- `&局部` = `RCRef{frame_ptr, offset}`；
- `operator[]` 返回 `RCElemRef` 代理（`RCRef` + 类型）；
- FFI 调用瞬间把 `RCRef` 展开成真实地址；
- 空引用 `instance == 0`；
- 无 gen/flags；
- 旧 ref 悬垂/UB。

## 旧规则摘要

- 类型节点 24B：name/elems/count/size；
- 实例 24B：type/data/gen；
- 数组 count/size 递归；
- 动态数组 COW；
- 实例表 id→RCInstance；
- 帧是 RCInstance；
- 无 GC/refcount；
- `RCRef` 可跨线程传递，但实例销毁/访问并发是数据竞争。

## 归档说明

- 仅用于追溯；
- 新代码/新文档不得使用 16B 语言指针；
- 现行语言数据指针是裸地址；数组只保留定长；动态数组是库 `Vector<T>`；
- 16B `RCRef` 已删除；
