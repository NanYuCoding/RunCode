# 设计冻结候选（Freeze Candidate）

> **状态**：待用户确认　| **日期**：2026-11-12
> **用途**：把 D00–D12 + N01/N02 的最终决策压成一页，供你一次性确认或按编号修改。确认后这些文档从“草案”升为“已确认/冻结”，才允许创建工程骨架。

---

## 1. 文档清单与复核

| 文档 | 版本 | 复核报告 | 状态 |
|---|---|---|---|
| D00 总纲 | v1.3 | — | 待确认 |
| D01 架构与技术基线 | v0.4 | `review/D01-review.md` | 待确认 |
| D02 类型系统 | v0.2 | `review/D02-D03-review.md` | 待确认 |
| D03 值与内存模型 | v0.4 | `review/D02-D03-review.md` + Freeze A | 待确认 |
| D04 执行模型 | v0.4 | `review/D04-review.md` + Freeze A/B | 待确认 |
| D05 编译器管线 | v0.3 | `review/D05-D06-review.md` + Freeze B | 待确认 |
| D06 模块与装载 | v0.4 | `review/D05-D06-review.md` + Freeze A/B | 待确认 |
| D07 库 ABI 与宿主面 | v0.4 | `review/D07-D08-review.md` + Freeze A/C | 待确认 |
| D08 前端 API 与 CLI | v0.4 | `review/D07-D08-review.md` + Freeze B/C | 待确认 |
| D09 文档产物与语言包 | v0.3 | `review/D09-D10-review.md` + Freeze C | 待确认 |
| D10 测试与验收 | v0.3 | `review/D09-D10-review.md` + Freeze C | 待确认 |
| D12 库线程与共享内存 | v0.1 | 新增（待复核） | 待确认 |
| N01 执行引擎与并发模型 | v4 | Freeze C | 待确认 |
| N02 x86 native 后端 | v0.1 | 新增（待复核） | 待确认 |

D00–D10 的复核/冻结审计「必须修改」已修复；D12/N02 为新增设计，复核进行中（报告回来后补结论）；设计层无「首版不做/待定」空洞。

---

## 2. 决策摘要（一页）

### D00 总纲
- 设计先行：D01–D12 + N01/N02 全部确认前零实现。
- 设计完整性：不允许「首版不做 / 以后再说 / 待定」作为设计空洞；实现可分期。

### D01 架构
- C++20；MinGW-w64 g++ 16.2 主、MSVC 冒烟；CMake + Ninja。
- **16 模块**：base/types/front/sema/codegen/bytecode/rcm/rcd/runtime/vm/native/loader/abi/platform/api/cli。
- 公共边界只 C ABI；内部 STL；异常仅库异常、RTTI 关。
- **Windows x86/x64 双构建**；类型宽度冻结；Core 不实现线程，库线程可进入同一 Context（D12）；真并行；native 与 VM 同语义。

### D02 类型
- 11 个标量类型；long=8B、float=4B、bool/char=1B。
- nominal 类型 + FNV-1a-128 语义指纹；布局指纹仅自证。
- `type` 记录/别名、`object` 单继承静态绑定、`enum` int32、数组六形态。
- `T*`/`T&` 16B 位置；`无*` 8B 裸指针；引用不可空；函数值 16B `{code_id,sig_id}`。
- 文本 = 库 `object`（核心零特判）。

### D03 值/内存
- 独立实例仅帧/数组/堆；记录/对象是内联段。
- 位置 16B `{id,gen,offset,region,flags}`；墓碑 + 代际；数组扩容不换代。
- 数组：定长即分配、动态首次写分配、同层等长、行主序、读越界报错/写动态维扩展。
- 帧实例 + 编译期偏移；FFI 调用期借出裸地址；无 GC/refcount；元数据线程安全，脚本数据竞争归库（D12）。

### D04 执行
- 12B 定长指令 `[op32|a32|b32]`；字节求值栈；标量 8B 槽、聚合内联。
- 逐 opcode 操作数/栈效果表；`COPY`/`MOVE`/`DESTROY`；`TEMP_ADDR` 物化临时聚合；`SIZE_OF`；`E31a` 聚合 ret 位置。
- `ExecutionEngine` 内部接口（VM/native x64/x86）；`Program.native_image` 可空只读；每次 Invoke 独立 VM 状态。
- 校验器强制：类型栈 + 局部/全局绑定 + 生命周期（未构造/已构造/已 MOVE/已 DESTROY）。
- 无 `LINE` 指令，行表 `pc→span`；错误终止不展开；多线程中断为 Context 级标志。

### D05 编译器
- 两遍：PASS A 声明/类型/布局，PASS B 体/检查/IR/发码。
- AST arena；预处理/词法/语法/类型检查/常量求值/IR/12B 发码/诊断。
- 默认参数 Y8：任意位置、空位调用、编译期补齐、零参优先、全默认歧义。
- 全局初值 = 常量表达式，编译进隐藏 `__module_init`；缓存键不含语言包。

### D06 模块/装载
- `.rcm`/`.rcs`；64B 头 + **11 段**（CODE/CONST/TYPES/EXPORTS/IMPORTS/DEPENDS/GLOBALS/META/NATIVE/EMBED/DEBUG，DEBUG 最后）。
- 段表 11×28B；段哈希 FNV-1a-64；身份指纹 FNV-1a-128 规范化流；签名块固定 40B、HMAC-SHA256（alg=1）。
- 搜索：入口目录→modules→lib→stl→embed；装载 9 阶段：阶段 5 Head+Bind、阶段 8 模块 init+Init；失败逆序回滚。
- 每 Context 拷贝 code + 装载期重定位；Program 冻结、不跨 Context；NATIVE 需 allow+信任，解析成 `native_image`；NATIVE 段带 arch（x64/x86），不匹配回退 VM。

### D07 库 ABI
- `rcbase.h`/`rccore.h`/`rclib.h`；`RCValue` 24B；`RCInvoke(self,argv,argc,ret,host)`。
- `RCHost` 版本化 POD 表；六导出 `RCLibAbi/Head/Bind/Init/Fini/LastError`；ABI packed major/minor。
- 声明树协议 v1：HEAD+BODY；`LAYOUT`/`MEMBER`/`OPERATOR FORM`；全部数据字段（含私有）进文本。
- `RCValue` SCALAR 明确包含 enum；`#DLL` 独立原生通道；跨 DLL 只走 host alloc/dealloc；DllMain 禁调 ABI。
- x86 `RC_CALL=__cdecl`；`RCInvoke` 多线程可重入；库必须可重入/自持锁。

### D08 API/CLI
- `RCRuntimeGetApi` 函数表 + 扁平导出；Context 任意线程 `Invoke`（每调用 VM 状态），无 attach/detach。
- 编译/装载/写盘/运行/调用；`LoadScript` 读 `.rcs`；`ProgramWrite` kind 必须匹配。
- `Run` 只执行 script；模块只 `Call`（`RC_E_NO_ENTRY`）；`RCContextTrustNative` + `--trust-native` 控制 NATIVE。
- CLI：`run/build/check/docs/sign/verify/version/help`；`build -module|-script|-execute <output>`；`-execute` 仅 script。
- 退出码 0/1/2/3/130 + 脚本 `exit(n)` 透出；`--json` 捕获脚本 stdout/stderr；`--lang` 覆盖 `#lang`。

### D09 文档/语言包
- 语言包 JSON：`{id,version,caseSensitive,widthInsensitive,words,docTags}`；只归一化关键字 + doc tag。
- `//! @tag [名字] > 说明`；tag 全集；UTF-8 扫描；相对注释；挂下一声明。
- `.rcd` v3：`RCD1` magic + `Format/Meta/Members`，PascalCase，`Doc/Parameters/Returns/Required`；只从 `.rcm`/库生成；固定键序/LF/双跑逐字节；可选 40B `RC-RCD` 签名。

### D10 测试
- G0 构建/G1 单元/G2 一致性/G3 黄金确定/G4 ABI/G5 装载安全/G6 VM-native 差分/G7 并发/G8 CLI-API/G9 性能。
- 错误码 100% 覆盖；规则→测试追溯；旧 verify 按 A–F 迁移（行为保留、实现快照重写）。
- native 阈值：四组基准几何平均 ≥1.5× VM（x64/x86 各自独立），未达标该架构 auto 默认 VM。
- G7：同一 Context 多线程 Invoke 真并行、保活、中断、数据竞争契约。

### D12 库线程/共享内存
- 线程由库实现；Core 只提供跨线程可访问内存 + `RCContextInvoke`，无 attach/detach/线程句柄。
- 同一 Context 多线程真并行；每 Invoke 独立 VM 状态；元数据线程安全；脚本数据竞争归库/脚本。
- 主线程 `线程.等待所有()` 保活；`exit` 立即终止；无自动 join；无 detach/强制 kill。

### N01 引擎/并发
- VM + native **x64 + x86** 同语义；native 管线/ABI/寄存器分配/栈图/helper/AOT-JIT/调试/安全/差分。
- 线程由库实现；Core 只提供跨线程内存 + `RCContextInvoke`；主线程 `等待所有` 保活；真并行；数据竞争归库/脚本。
- 实现阶段 N0–N4、C0–C3；设计已闭合。

### N02 x86 后端
- 32 位 x86 native：cdecl/sret/SSE2/16B 栈对齐；64 位整数用寄存器对+helper。
- 逻辑 `无*` 8B、位置 16B、RCValue 24B 冻结；内部 32 位地址；FFI 边界截断/零扩展。
- `.rcm` NATIVE 段 arch=x86；x64/x86 各自差分；32 位 OS/WOW64 冒烟。

---

## 3. 确认方式

| 方式 | 你回复 | 我做什么 |
|---|---|---|
| **全部按决定** | 「全部按决定」 | 把 D00–D12 + N01/N02 状态改为已确认/冻结，写入 D11，打 `design-freeze-v1`，进入 IP-00 工程骨架 |
| **逐份确认** | 「D01 确认，D02 确认…」 | 按份冻结；未确认的保持草案，不进入实现 |
| **按编号改** | 「D03 Q5 改成…，D07 A16 改成…」 | 先改对应文档、版本 +1、重跑受影响的复核，再请确认 |

---

## 4. 冻结后动作

1. D11 记录每份文档的确认日期/版本/结论；状态从“草案”变“已确认”。
2. 打 git tag `design-freeze-v1`。
3. 创建 **IP-00 工程骨架**：CMake/Ninja、16 模块目录、公共头、测试 harness、CI 脚本；严格按 D01/D10。
4. 之后每个实现包 `IP-xx`：先写实现简报、重读对应设计全文、实现、独立子代理复核、过 D10 闸门。

---

## 5. 设计层验收

- D00–D12 + N01/N02 无「待定/首版不做」空洞；每份决策表有结论。
- 三路复核的 18 条必须修改全部修复；建议项已吸收或明确不做。
- 每个核心能力有规则、边界、失败面、测试映射。
- 当前**没有**任何 `src/`、构建脚本或工程骨架。
