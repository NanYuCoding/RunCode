# FREEZE 最终修复复验

> 只读复验；范围：D12-review 5 条、D12-consistency 5 条、D01-N02-review 9 条，共 19 条。
> 结论：**19/19 已闭合；新增 1 条会导致实现分叉的矛盾（D01 A42c），修掉即可冻结。**

## 1. 19 条逐条结果

### D12-review（5）
| # | 结果 | 证据 |
|---|---|---|
| M1 attach 残留 | 闭合 | D12 T36/§7 表只写 `RCContextInvoke`；T1/T3/T7/T31 无 attach；全文 attach 仅用于否定句 |
| M2 Q16 错误码 | 闭合 | D12 Q16 = 无活动 Invoke 才可 Destroy，否则 `RC_E_BUSY`；全文无 `RC_E_THREADS_ALIVE` |
| M3 exit 进程语义 | 闭合 | D12 T6/T29 设 Context 终止标志；D04 E49/E49a 所有活动 Invoke 返回、不 `ExitProcess`；D08 A40 宿主/CLI 退出 |
| M4 D07 owner 线程 | 闭合 | D07 Q14 = 任意线程 Invoke/每调用状态/库可重入；A18 允许位置按值跨线程、禁缓存指针 |
| M5 线程错误交付 | 闭合 | D12 T30a：线程句柄保存 `RCError` 副本；`等待` 返码、`线程.错误` 取详情；无 Core 内部指针 |

### D12-consistency（5）
| # | 结果 | 证据 |
|---|---|---|
| E1 D01 Q9 Attach/Invoke | 闭合 | D01 Q9 = OS 线程 + `RCContextInvoke`，无 attach |
| E2 N02 attached 线程 | 闭合 | N02 X31/X43 = 多个 OS 线程直接 Invoke；无 attached |
| E3 N01 x64 标注 | 闭合 | N01 表/§2/N10 均标 x64 段，x86 见 N02 |
| E4 文档树 D00–D11 | 闭合 | README L23、D01 §5 树均写 D00–D12 + notes/N01、N02 |
| E5 FREEZE 措辞 | 闭合 | FREEZE 表 D12/N02 已列复核报告；说明改“复核已回、5+9 已修、待最后复验” |

### D01-N02-review（9）
| # | 结果 | 证据 |
|---|---|---|
| 1 M95 帧位置跨线程 | 闭合 | D03 M95：创建它的 Invoke 活动期间位置可跨线程访问；返回后失效；T22 保活成立 |
| 2 Q16 统一 busy | 闭合 | D12 Q16/T11/T35/T45/D08 A19 全为无活动 Invoke + `RC_E_BUSY` |
| 3 N02 attached | 闭合 | 同 E2；X31/X43 已改 |
| 4 D07 Q14 | 闭合 | A 任意线程 Invoke / 每调用 VM 状态 / 库可重入 |
| 5 D07 A28 | 闭合 | invoke_value 任意 OS 线程；每次独立 VM 状态；禁保存调用期指针 |
| 6 N01 N1/N5 | 闭合 | N1 含 `invoke(fn,...)`；N5 = `create(Program, options)` → run/invoke → destroy |
| 7 D06 NATIVE/M64a | 闭合 | 段表 = x86/x64；M43 `arch`；M64a 校验 `source_fp/arch/compiler_id/cpu_features` + allow/trust |
| 8 D10 T41 | 闭合 | T41 = 任意线程 Invoke 正常；Destroy busy；跨线程位置 stale；数据竞争无 Core 错误码 |
| 9 D07 A3b | 闭合 | A3b 收口 x86 sret/int64 8B/16B 栈/SSE2/edx:eax，与 N02 §2 同权威 |

## 2. 新矛盾（1，阻塞）

| # | 位置 | 现状 | 冲突 | 建议 |
|---|---|---|---|---|
| N1 | D01 A42c（L173） | “`exit(n)` 从任意线程**立即终止进程**（D12）” | D12 T29/D04 E49a/D08 A40 已改为“Context 终止标志 + 宿主/CLI 读码后退出；Core 不调 `ExitProcess`”；D01 仍写成 Core 立即杀进程，实现会二选一 | 改为“`exit(n)` 设 Context 终止标志，所有活动 Invoke 返回；宿主/CLI 读码后退出进程；Core 不调 `ExitProcess`” |

其余未发现新矛盾；D03/D04/D07/D08/D12/N01/N02 的线程/退出/错误/宽度口径互相一致。

## 3. 判定

- 19/19 原阻塞闭合。
- 只需修 D01 A42c 一处措辞（不改语义架构），即可把 FREEZE 判为可冻结。
