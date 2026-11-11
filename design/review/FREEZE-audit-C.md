# 设计冻结审计 C（D09/D10/N01 与 D02/D08 交叉）

> 只读审计；结论：**存在 5 条会阻塞冻结的跨文档矛盾**，修完才能冻结。

## 阻塞项

### B1 `.rcd` 签名没有字节格式，D08 却已承诺 sign/verify `.rcd`

- 证据：`D09 D19` 说 `.rcd` 可签名、`D06 域签名覆盖正文`；`D08 A63` 的 `sign/verify` 接受 `.rcd`；但 `D06 M17/M18` 只定义了 `.rcm` 尾部签名块 `{sig_size,alg,mac[32]}` 与“覆盖除签名块外全部字节”，没有 `.rcd` 的 magic/域/签名块位置。
- 冲突：D08 无法实现 `.rcd` 签名；D06 也没有 `RC-RCD` 域签名定义。`D09 D19` 的引用悬空。
- 唯一改法：在 D09 增加 `D19a`：`.rcd` 签名 = `RCD1` magic + 正文 + 尾部 `{sig_size,alg,mac[32]}`，域固定 `"RC-RCD"`、签名块置零参与覆盖；同时 D06 §3.2 补“`.rcd` 用同一 HMAC 算法、不同域”。若不做，则删 D09 D19 与 D08 A63 的 `.rcd` 签名，二者只能选一。

### B2 `--lang` 与 `#lang` 是“覆盖”还是“冲突”未定

- 证据：`D09 L12` 同一句里写“CLI `--lang id` 覆盖/选择包；与 `#lang` 冲突 → 编译错误”；`D08 A13` 只说 `--lang` 选择包，未给优先级。
- 冲突：“覆盖”与“冲突报错”互斥；编译器无法同时实现。
- 唯一改法：定 **CLI `--lang` 覆盖 `#lang`（宿主显式选择优先，不报错）**，删掉 D09 L12 的“冲突 → 编译错误”；D08 A13 补“覆盖 source `#lang`”。若反过来选 `#lang` 优先，则 D08 的 `--lang` 必须降级为默认值并写清“被 `#lang` 覆盖”。

### B3 `ExecutionEngine` 在 N01 是“前端依赖的接口”，D04/D08 里不存在

- 证据：`N01 N1` 定义 `ExecutionEngine` 为 D04 之上的抽象；`N01 N3` 说“前端只依赖 ExecutionEngine”；但 `D04 E66` 只有 `VMNew/VMLoad/VMRun`，没有 `ExecutionEngine`；`D08 A1` 说前端依赖 `RCApi`，也没有 engine 句柄/接口。
- 冲突：三处对“前端依赖什么”给出三种答案；native 引擎没有可实现的挂载点。
- 唯一改法：在 D04 §9 增加**内部** `ExecutionEngine`（`create/load/run/call/interrupt/destroy`），VM 与 native 各一实现；D08 的 `api` 层按 `RCCtxOptions.engine` 选择，前端仍只依赖 `RCApi`；把 `N01 N3` 改成“api 层依赖 ExecutionEngine，前端只依赖 RCApi”。

### B4 D06 要求“宿主显式信任 NATIVE 指纹”，D08 只有 `ALLOW_NATIVE`，没有信任入口

- 证据：`D06 M46`：NATIVE 执行需 `allow_native=true` **且**宿主显式信任该 `source_fp`；`D08 A15` 只有 `flags.ALLOW_NATIVE`，`RCCtxOptions`/CLI 没有 trusted fingerprint 字段或 API。
- 冲突：D06 的第二条件在 D08 无实现入口；要么永远不能执行 NATIVE，要么实现被迫放宽 D06。
- 唯一改法：在 D08 增加 `RCContextTrustNative(RCCtx*, const uint8_t fp[16])`（或 `trusted_native[]` 选项），并写进 `RCApi` 与 CLI `--trust-native <fp>`；D06 M46 引用该入口。若不做，则把 D06 M46 改为“只认 allow_native”，二者只能选一。

### B5 NATIVE 代码在 D06 段里，但 D04 `Program` 没有承载它的字段

- 证据：`D06 M43` 定义可选 NATIVE 段（代码+重定位+CPU 特性）；`N01 N41/N1` native 引擎从 IR/Program 执行；`D04 E65` 的 `Program` 只列 code/常量/类型/函数/方法/全局/外部/重定位/调试，没有 native image；`D08 A14` 却允许选择 native 引擎。
- 冲突：native 引擎无输入；D06 段与 D04 Program 之间缺“NATIVE 如何进入 Program”的接口。
- 唯一改法：在 D04 E65 的 `Program` 增加 `native_image`（不透明、只读，可空）；D06 M64 明确装载时把 NATIVE 段解析成该 image（校验/回退后）；N01 N1/N2 引用该字段。或者定义 `ExecutionEngine::load_native(Program, container)`，但必须写进 D04 API 并让 D08 调用。

## 已核对、非阻塞

- `D09 L21/L26` UTF-8 tag 扫描已闭合；`D09 D7` 已引 `D05 F54a–F54e`；`D09 D15` 三层排序已闭合；`D09 D5/D19` 的 `.dll` 入口已由 `D08 A62/A63` 提供（除 B1 的签名格式）。
- `D10 G2` 已拆“可观察/内部”；`G6` 1.5× 阈值与 `D08 A14` 的 auto 默认一致（未达标 auto=VM）；`R8` 已改为 root 布局自检。
- `D02` canonical 关键字/类型词与 `D09 L3/L7` 的 `words`/`docTags` 分工一致；`D05 F14` 已含 docTags。

## 结论

B1–B5 修完前**不能冻结**；其中 B1/B2/B4 是“实现会立刻分叉”，B3/B5 是“native 引擎缺接口”。
