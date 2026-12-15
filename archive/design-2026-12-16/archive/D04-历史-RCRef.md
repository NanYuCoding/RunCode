# D04 历史归档：16B RCRef 执行模型

> **状态**：历史归档，**不具规范效力**
> **来源**：`D04-执行模型.md` v0.10
> **现行口径**：D02 v1.1、D03 v1.0、D04 v0.17、D13 v1.25
> **归档日期**：2026-11-18

## 旧模型

- 12B 定长指令 `[op32|a32|b32]`；
- 字节求值栈；标量 8B 槽；
- `CALL_METHOD` 的 `self` 为 16B `RCRef`；
- `NEW_OBJECT`/`NEW_ARRAY` 压 16B `RCRef`；
- `LOCAL_ADDR`/`GLOBAL_ADDR`/`TEMP_ADDR`/`FIELD_ADDR`/`ELEM_ADDR` 产生 16B `RCRef`；
- `LOAD_FIELD`/`STORE_FIELD` 基对象 16B `RCRef`；
- `CHECK_NULL` 检查 16B `RCRef`；
- `LOAD_IND`/`STORE_IND` 解引用 16B `RCRef`；
- 数组/指针/引用/函数值栈槽 16B；
- 方法 `self` 第 0 个参数 16B；
- `LOAD_FUNC` 压 16B `{code_id, sig_id}`。

## 归档说明

- 仅用于追溯；
- 新执行模型使用裸指针；
- 函数/方法指针使用 8B `RCCodePtr`；
- 16B `RCRef` 已删除。
