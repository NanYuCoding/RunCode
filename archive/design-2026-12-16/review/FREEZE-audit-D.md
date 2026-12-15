# 冻结修复复验 D

> 只读复验；范围：FREEZE-audit A/B/C 的 15 条阻塞 + 当前 D03–D09/N01。
> 结论：**12 条闭合，3 条未闭合（B3 与 C1 同源，B4 独立）；修完可冻结。**

## 逐条结果

| # | 检查 | 状态 | 证据 / 缺什么 |
|---|---|---|---|
| A1 | 函数值 16B 布局 | **已闭合** | D03 §3.1 = `{code_id u64, sig_id u64}`、无 flags；D07 A7 `lo/hi`；D02 T8/T73 一致 |
| A2 | enum 作 `RCValue` SCALAR | **已闭合** | D07 A13a 明确 SCALAR 含枚举；D03 §3.1 枚举行同 int SCALAR |
| A3 | Position.flags 权威 | **已闭合** | D03 §2.1 注释“必须为 0”；D07 A9 唯一视图 flags；M20 只讲 region |
| A4 | 聚合外部返回 retpos | **已闭合** | D04 E31a + `CALL_EXT` 表行；D07 A12/A21 对应 |
| A5 | 装载阶段 RCLibInit | **已闭合** | D06 §6.3 阶段 5 = LoadLibrary+Head+Bind；阶段 8 = 模块 init + RCLibInit |
| B1 | Run 仅 script | **已闭合** | D08 A36/A36a/A37：模块 Run → `RC_E_NO_ENTRY`；`.rcs` Call 无导出 → `RC_E_NO_EXPORT` |
| B2 | TrustNative 入口 | **已闭合** | D08 `RCContextTrustNative` + `--trust-native` + A44a/A85；D06 M46 引用 |
| B3 | `.rcd` 签名 | **未闭合** | D09 D19/D1 定义了 `RCD1`+正文+可选 40B；D06 M18a 定义域；但 `.rcd` 没有 flags/sig offset，读侧无法确定“可选 40B 是否存在”，只能猜尾部；D09 D1 未给检测规则 |
| B4 | `__module_init` | **未闭合** | D05 F75a/F75b：`init_entry` 指向 `__module_init` 函数入口；D06 M39 写“指向模块 init 函数中的**初始化片段**”（片段≠函数入口），实现会分叉 |
| B5 | 签名块固定 40B | **已闭合** | D06 M17 `sig_size=40`、块在 `file_size-40`；M22 用 `flags.bit0 ? 40 : 0` |
| C1 | `.rcd` 签名格式 | **未闭合（同 B3）** | D09 D19 的 40B 块格式/域已定义；缺“可选块存在性”的显式标志或读侧唯一判定 |
| C2 | `--lang` 覆盖 | **已闭合** | D09 L12 覆盖 `#lang`、不报冲突；D08 A13 同步 |
| C3 | ExecutionEngine | **已闭合** | D04 E65a 内部接口；N01 N1/N3 对齐；D08 前端仍只依赖 RCApi |
| C4 | trust 入口 | **已闭合** | 同 B2；D08 API/CLI/选项三处齐全 |
| C5 | native_image | **已闭合** | D04 E65/E65b `Program.native_image`；D06 M64a 装载期填入/回退 |

## 新引入/残留矛盾（≤3）

1. **`.rcd` 可选签名块的存在性判定未定义**（B3/C1 同源）：`RCD1` 头没有 `flags`，`sig_size` 又在块内；读者无法区分“正文结束”与“正文+40B 签名”，尤其 JSON 尾部空白/垃圾时。建议二选一：①`RCD1` 头加 `u8 flags`（bit0=有签名）；②D09 D19 写死读侧规则“解析 JSON 得到正文结束偏移，剩余 0 或 40；40 时 sig_size 必须=40”，并禁止其他尾随字节。
2. **`init_entry` 语义不一致**（B4）：D05 指向函数入口，D06 指向“初始化片段”。统一为“`init_entry` = `__module_init` 的函数表索引/code entry”，或明确“片段 = 函数入口”。
3. 未发现第三项独立的新矛盾；A1–A5、B1/B2/B5、C2–C5 的修复未引入宽度/所有权/阶段接口冲突。

## 判定

修掉 B3/C1 的“可选签名判定”和 B4 的 `init_entry` 语义后，15 条全部闭合；当前**不建议冻结**。
