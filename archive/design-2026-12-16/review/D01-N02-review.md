# D01 / N02 独立复核：x86/x64 与冻结宽度

> 只读复核；范围 D01、N02、N01 x64、D07、D03、D06、D10、D12。
> 结论：**需先改 9 条阻塞；宽度冻结本身一致，断点集中在“owner/attach 旧措辞”“frame 能否跨线程”“NATIVE x86 校验”“D07 x86 ABI 未收口”。**

## 必须修改（9）

| # | 规则 | 问题 | 证据 | 唯一改法 |
|---|---|---|---|---|
| 1 | D03 M95 vs D12 T22 | M95 说“脚本位置指向另一调用的帧是数据竞争/未定义”，但 T22 要求库线程使用主线程的局部变量，主线程 `等待所有` 保活。worker 的 Invoke 与主 Invoke 是两次调用，按 M95 主线程局部位置不可用，T22 的保活承诺落空 | D03 M95；D12 T22；D12 T3/T7 | 明确：帧实例归创建它的 Invoke，但该 Invoke **活动期间**位置可跨线程传递/访问（受 T16/T17 数据竞争约束）；Invoke 返回后位置失效。不同 Invoke 不共享私有栈，但可通过位置访问活动帧内存 |
| 2 | D12 Q16 vs T11/T35/T45 | Q16 要求“无线程才可 Destroy”并报 `RC_E_THREADS_ALIVE`；但 T11/T35/T45 与 D08 A19 都是“无活动 Invoke → 允许，否则 `RC_E_BUSY`”。Core 按 T12 不保存线程句柄，无法判断“无线程” | D12 Q16、T11/T35/T45、T12；D08 A19 | Q16 改为“无活动 Invoke → 允许 Destroy；否则 `RC_E_BUSY`”；删除 `RC_E_THREADS_ALIVE`（未定义且不可实现） |
| 3 | N02 X31/X43 | N02 使用“attached 线程”，但 D12 T1/T3 明确 **不提供 attach/detach**；D01 A39、D08 A17、D10 T122 同口径 | N02 X31/X43；D12 T1/T3；D01 A39；D08 A17；D10 T122 | X31/X43 改为“多个并行 `RCContextInvoke` 线程（无 attach/detach）”；全文去掉 attached 术语 |
| 4 | D07 Q14 | Q14 仍写“线程：A Context owner 线程”，与 A80/A81/D12 T3“同一 Context 任意线程 Invoke、库可重入”冲突 | D07 Q14、A80/A81；D12 T3 | Q14 改为“任意线程 Invoke；库可重入；Core 不加 owner/执行锁” |
| 5 | D07 A28 | A28 说 `invoke_value`“库不得跨线程调用”，但 A29a 说 `RCHost` 函数可被多个库线程并发调用；D12 T3/T7 也允许任意 OS 线程 Invoke | D07 A28、A29a；D12 T3/T7 | A28 改为“`invoke_value` 可从任意 OS 线程调用；每次调用独立 VM 状态；库不得把本次 `self/argv/ret/host` 指针保存到另一线程或调用返回后” |
| 6 | N01 N1/N5 | N1 的 `ExecutionEngine` 只有 `call(symbol,args)`，没有 D04 E65a 的 `invoke(fn, argv, argc, ret)`；N5 生命周期从 `load` 开始，D04 E65a 是 `create(Program, options)` | N01 N1/N5；D04 E65a；D12 T7/T32 | N1 增加 `invoke(fn, argv, argc, ret)`；N5 改为 `create(Program, options) → run/invoke → destroy`，与 D04 E65a 逐字对齐 |
| 7 | D06 NATIVE 表 / M64a | 段表描述仍写“可选 **x64** 机器码”，但 M43 的 `arch` 是 `0=x64,1=x86`；M64a 的填充校验只列 `source_fp/compiler_id/cpu_features`，漏 `arch`，而 M44 要求校验 arch | D06 §4 表 NATIVE 行；M43/M44/M64a | 表行改“x86/x64 机器码”；M64a 的校验条件补 `arch`（并引 M44/M46 的 allow+trust），否则 x86/x64 image 可能被错填 |
| 8 | D10 T41 | T41 仍写“owner 违约：debug 下跨线程调用触发断言/诊断”，与 D12 T3“任意线程 Invoke 正常”、D08 A17/A38a 冲突；会把正常库线程调用误判为违约 | D10 T41；D12 T3/T7；D08 A17/A38a | T41 改为“任意线程 Invoke 正常；活动 Invoke 时 Destroy → `RC_E_BUSY`；跨线程位置失效 → `RC_E_STALE_POSITION`；数据竞争不产生 Core 错误码”；删除 owner 违约用例 |
| 9 | D07 A3a vs N02 §2 | D07 只写 `RC_CALL=__cdecl`、调用者清栈；N02 X7–X12 另定 sret、int64 8B 对齐、16B 栈、SSE2、edx:eax/helper。D07 是库 ABI 权威，却未引用 N02，C 库作者/#DLL 在 x86 上看不到 sret/int64/栈规则 | D07 A3a；N02 X7–X12；D07 §10 #DLL | D07 增 A3b：“x86 参数/返回细节（sret、int64 对齐、16B 栈、SSE2）与 N02 §2 同权威；#DLL marshal 按此”；或把这些规则搬进 D07 §3 |

## 已核对、非阻塞

- **宽度冻结一致**：D03 M22/M98/M99、D07 A4/A9、N02 X17 都是 `无*` 8B、位置 16B、`RCValue` 24B、offset/id 32 位；x86 零扩展/FFI 截断在 N02 X18–X20。
- **NATIVE 架构**：D06 M43 `arch`、M44 匹配/回退、M81 缓存键含 arch；D10 G6 明确 x64/x86 各自差分；N02 X22/X39 同口径。
- **x86 调用约定主体**：N02 X6–X12（cdecl、sret、SSE2、16B、int64 寄存器对/helper）与 D07 `RC_CALL` 无矛盾；断点只是 D07 未收口（#9）。
- **4GB 边界**：D03 M50 `≤4GB−1` 与 N02 X21 `SIZE_MAX`（x86 上即 4GB−1）数值一致；N02 的“4GB”括注建议改为“4GB−1”，非阻塞。
- **线程库 x86/x64**：D12 T41/T44、N02 X31/X33 一致；`RCValue` 24B/8B 对齐有声明，但建议实现期加 `static_assert`（非阻塞）。
- **D01 A4“LP64/LLP64”**：Windows x86 是 ILP32、x64 是 LLP64；建议改“ILP32/LLP64”，不阻塞。

## 判定

修 1–9 后可继续冻结；其中 1/2/3 会直接让“库线程共享主线程内存”和“Destroy/attach”实现分叉，优先修。
