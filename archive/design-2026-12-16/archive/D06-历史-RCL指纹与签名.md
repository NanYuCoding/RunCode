# D06 历史：`.rcl` RCIF 指纹与签名

> **状态**：历史归档，不具规范效力
> **来源**：原 `D06-模块与装载.md` §3
> **现行口径**：`.rcl` 是 tar 源码包（D21），不再有 RCIF 头/段/指纹/签名；`.rci` 的 RCIF 规则见 D17；`.rcs` 的签名边界见 D31（当前未定义签名块）。
> **归档日期**：2026-12-10

## 3.1 身份指纹（FNV-1a-128）

| # | 规则 |
|---|---|
| M13 | 指纹输入 = `format_version, kind, abi_major, abi_minor, library_name, library_version, author, code_seg_hash, const_seg_hash, types_seg_hash, exports_seg_hash, imports_seg_hash, depends_seg_hash, globals_seg_hash, max_call_depth, max_stack_bytes, max_frame_bytes`；**不含** license/description/renamedFrom/meta 内部行/native/debug/路径/语言包。 |
| M13a | **规范化字节流（唯一）**：所有整数小端定宽（u16/u32/u64）；字符串 = `u32 len + UTF-8 bytes`（不含 NUL）；字段顺序固定为 M13 列出的顺序；段哈希为 `u64`；流开头 = `u16 domain_len + "RC-RCM" + u8 stream_version(1)`。`fingerprint_of` 只吃这段流，不再接受任意字节。 |
| M13b | 身份指纹 = 上述流的 FNV-1a-128（16B）；段哈希 = 段字节的 FNV-1a-64（8B，仅快速校验，不参与身份）。 |
| M14 | 段哈希 = 该段**规范化字节**的 FNV-1a-64；段内顺序必须确定（D05 发码顺序）。 |
| M15 | 身份指纹由唯一实现 `fingerprint_of(domain, stream)` 计算；域标签固定 `"RC-RCM"`、流版本 1；禁止 `std::hash`。 |
| M16 | 指纹是**身份**：符号 id、依赖锁、缓存键都用它；名字只用于查找（D02 T77–T79）。 |

## 3.2 签名（可选）

| # | 规则 |
|---|---|
| M17 | 尾部可选签名块**固定 40B**：`{uint32_t sig_size=40; uint8_t alg; uint8_t reserved[3]; uint8_t mac[32];}`；`flags.bit0` 指示存在；存在时块位于 `file_size-40`。 |
| M18 | `alg=1` HMAC-SHA256（只认 1）；密钥由宿主配置（D08）；覆盖**除签名块以外的全部字节**（签名块自身置 40B 零占位）。 |
| M18a | DOCS 只来自 `.rcl` 包内 `.rc` 源码注释；`.rci`/`.rcs` 不保留 DOCS 段；无独立 DOCS 签名。 |
| M19 | 签名失败 → `RC_E_RCL_SIGNATURE`；未配置密钥时，若产物带签名则拒绝（不静默跳过）。 |
| M20 | 指纹与签名职责不同：指纹用于身份/缓存；签名用于完整性/来源。两者都校验，缺一不可（有签名时）。 |
