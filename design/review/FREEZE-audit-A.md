# FREEZE 审计 A（跨文档阻塞项）

> 只读审计；范围 FREEZE/D01/D02/D03/D04/D07 + 四份复核报告结论。结论：**不能冻结**，有 5 条会直接导致实现分叉的阻塞项。

## B1 函数值 16B 有三套布局

- 证据：D02 T8（16B `{code_id, signature_id}`）；D03 §3.1 宽度表（`{code_id u64, signature_id u32, flags u32}`）；D07 A7/A9（`lo=code_id, hi=sig_id`，flags 在 `RCValue.flags`）。
- 冲突：payload 里到底有没有 `flags` 一列；D03 的 8+4+4 与 D07 的 8+8 不是同一布局。库收到的函数值按 D07 解析、VM 按 D03 构造 → 调用即错位。
- 唯一改法：D03 §3.1 函数值改为 `{code_id u64, sig_id u64}`（16B，无内嵌 flags）；所有视图 flags 只走 `RCValue.flags`；D02 T8/D07 A7/A9 保持。

## B2 枚举在 `RCValue` 里没有合法 kind

- 证据：D02 T1 标量 11 类不含 enum、T4 enum 独立；D03 §3.1 枚举 4B“按标量路径读写”；D07 A13a 规定 `kind=SCALAR` 时 `type_id` 必须是**标量类型**。
- 冲突：库函数形参/返回值是枚举时，`RCValue` 只能填 `SCALAR`，但 `type_id` 是 enum → 违反 A13a；填其他 kind 也没有定义。
- 唯一改法：D07 A13a 把 `SCALAR` 定义为“标量 **或枚举**（enum 走 4B 整数路径）”；D03 §3.1 枚举行明确“同 int 的 SCALAR”。

## B3 位置 `flags` 有两套权威

- 证据：D03 §2.1 `Position.flags` 注释“保留（只读/借用/临时）”、M20；D07 A9 规定位置内 flags **必须为 0**，`RCValue.flags` 是唯一视图标志。
- 冲突：同一 16B 位置的 flags 到底由谁写、谁读；D03 的“只读/借用/临时”与 D07 的“恒 0”互斥。
- 唯一改法：D03 §2.1 把 `Position.flags` 改为“保留，必须为 0”；`M20` 删掉“只读/借用/临时”，统一由 `RCValue.flags` 承载。

## B4 库返回聚合时没有“造 ret 临时记录”的执行规则

- 证据：D04 E31 + `CALL_EXT` 操作数表（`[arg0…argN-1] → [ret]`，ret 由外部签名给）；D07 A12/A21（记录返回值是核心造好的临时记录位置，库写字段）。
- 冲突：D04 只写“按 D07 转换”，没有指令/步骤在调用前分配并压入该临时记录位置；`CALL_EXT` 的栈效果也没有“ret 位置先于实参”。VM 无法按 D07 交付 ret。
- 唯一改法：D04 新增 E31a：聚合返回值时，核心在调用前用帧临时区物化零值记录，先把 `TEMP` 位置压栈作为 ret，再压实参；`CALL_EXT` 栈效果明确为 `[retpos, args] → [retval]`（标量 ret 可省略 retpos）。D07 A12/A21 不改。

## B5 D06 装载阶段没有把 `RCLibInit` 放到唯一阶段

- 证据：D06 §6.3 阶段 5“装载库（D07）”、阶段 8“分配全局区 + 执行初始化”；D07 A33（Head/Bind 在 Init 前）、A34（Init 每 Context 一次）。
- 冲突：阶段 5 是否已调 Init、阶段 8 是否只跑模块 init 未定；实现会出现“阶段 5 Init 一次 + 阶段 8 再 Init”或“永远不 Init”。
- 唯一改法：D06 阶段 5 明确为 `LoadLibrary + RCLibHead + RCLibBind`（不 Init）；阶段 8 明确为“模块 init + 按拓扑序 RCLibInit”；阶段 9 才 ready。D07 A33/A34 不改。

---

**结论**：以上 5 条修完前不应冻结。其余核对项（RCValue 24B/16B 位置字段映射、D02 记录/对象布局、D04 COPY/MOVE/TEMP_ADDR/SIZE_OF 的栈效果、D03 代际/墓碑/扩容不换代）未发现第二套定义。
