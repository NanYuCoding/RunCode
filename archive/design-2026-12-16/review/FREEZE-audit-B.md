# 设计冻结审计 B（D04–D08 跨文档）

> 只读审计；未改文件、未构建。范围：FREEZE / D04 / D05 / D06 / D07 / D08 / D09 的接口点。
> 结论：**阻塞 5 条**；修完可冻结。仅列会令实现分叉或无法落地的矛盾。

| # | 证据（文档+规则） | 冲突点 | 唯一改法 |
|---|---|---|---|
| B1 | D08 A36「`Run` 执行 Program 的顶层/入口」；D08 A30 `LoadModule` 返回 Program；D06 M2「`.rcm` 不含顶层可执行语句」 | `.rcm` 模块 Program 既没有顶层语句，也没有定义 entry；`LoadModule` 后调 `Run` 时“入口”不存在，实现只能各自发明“跑 init”或报错 | 在 D08 明确：`Run` 只接受 **script** Program（`Compile kind=script` / `LoadScript`）；模块 Program 只允许 `Call` 导出符号；对模块调用 `Run` 返回 `RC_E_NO_ENTRY`（新增/复用的稳定码） |
| B2 | D06 M46「NATIVE 执行需 `allow_native=true` 且宿主显式信任该 `source_fp`」；D08 A15 只有 `flags.ALLOW_NATIVE`；D08 A85「签名/信任策略见 D06」 | D08 没有任何 API/选项表达“信任某个指纹”；`allow_native` 是布尔开关，无法满足 D06 的双条件，NATIVE 永远不可能执行（或实现私自把 allow 当 trust） | 在 D08 `RCCtxOptions` 增加 `trusted_native_fps[] / trusted_native_count`（或 `RCContextTrustNativeFp()`）；D06 M46 明确“allow_native 只是总开关，指纹必须在信任表内”；两处同步 |
| B3 | D09 D19「`.rcd` 可签名（D06 域签名覆盖正文）」；D08 A63 `sign/verify` 接受 `.rcd`；D06 M17/M18 只定义 `.rcm` 尾签名块 | `.rcd` 的签名块位置、长度、magic、覆盖范围（正文/含 Format/Meta）、是否与 `.rcm` 同一 alg 都未定义；`sign/verify .rcd` 无格式可依 | 在 D09 定义 `.rcd` 签名尾：固定 `RCDS` + `u32 size` + `u8 alg` + `mac[32]`，覆盖签名块以外的全部 UTF-8 正文；与 D06 HMAC 参数一致；D08 按 magic 分派 |
| B4 | D05 F58「全局初值编译进模块 `init` 函数」；D06 M39 `init_entry` / M77「执行模块 `init` 函数」 | D05 的 §9 发码只定义普通函数/入口，没有定义“模块 init 函数”的生成、函数表条目、入口索引与 `init_entry` 的对应；D06 无法从产物找到它 | 在 D05 §9 增加：每个模块生成一个隐藏 `__module_init`（无参/void），函数表记录 `is_init` 与 code entry；GLOBALS 复杂初值的 `init_entry` 指向该函数内的片段/子入口；D06 M39 直接使用该索引 |
| B5 | D06 M17 签名块 `{u32 sig_size; ...}` 在文件尾；D06 M22 用 `file_size - 签名块` 定位段表末尾 | 段表范围需要“签名块大小”，而大小字段在签名块自身开头；读取者不知道块起点，无法无歧义地切分（可变长时循环依赖） | 固定签名块 40B（`sig_size` 必须=40），签名块位于 `file_size-40`；或 header 增加 `sig_offset/sig_size` 绝对值；推荐前者并写进 M17/M22 |

**非阻塞但建议同批修（不单列）**：D08 A37 `Call` 对 `.rcs`（无导出）应明确返回 `RC_E_NO_EXPORT`；D06 M17/M18 的 `alg` 只认 1，未知 alg 拒绝；D08 A62 `docs .dll` 需要 D07 声明文本的 `META` 才能填 `Meta.Module`，D07 已具备。

**判定**：B1–B5 修完，D04–D08 的产物/入口/签名/初始化四条链才闭合；其余接口（opcode/SIZE_OF/Y8/11 段/RCValue/六导出）未发现阻塞矛盾。
