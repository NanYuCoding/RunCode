# D07 / D08 独立复核

> 复核范围：D07、D08、D02/D03/D04/D06、N01 §3。只读，未改文件、未构建。
> 时间：2026-11-12。

## 结论

**需先改（6 条必须修改）；修完可继续 D09。** 方向对（C ABI + RCValue + 声明文本 + 六导出；CLI 单表 + JSON + 退出码），但 `RCValue` 与 D03 位置的映射、宿主表可达性、声明文本的布局自证、`.rcs` 的运行语义、`--json` 的 stdout 冲突这五处还没闭合。

## 必须修改（6）

| # | 规则 | 问题 | 证据 | 建议改法 |
|---|---|---|---|---|
| M1 | D07 A4 / A9 / A13 | ①A4 说 `RCValue`/`RCHost` 首字段都是 `uint32_t size`，但 `RCValue` 首字段是 `type_id`，没有 `size`；②`RCValue.flags` 与 A9 塞进 `hi` 高 16 位的 `flags` 是两份，谁权威未定；③`kind` 与 `type_id` 可互相矛盾（kind=SCALAR 但 type_id 指记录），`NULL` 时 type_id 是否保留也未定。 | D07 A4/A8/A9/A13；D03 §2.1 位置布局 | 二选一：①A4 明确“`RCHost`/选项结构首字段 size，`RCValue` 例外”；②给 `RCValue` 加 size 变 28/32B（不推荐）。`RCValue.flags` 定为唯一值视图标志，位置内 flags 恒 0；补不变式“kind 必须与 type 的 kind 一致，NULL 时 type_id 保留原类型”。 |
| M2 | D07 A29 / A37 | A29 说“Init 时由核心注入的长期表除外”，但 `RCLibInit(RCLibrary*)` 只拿到 `RCLibrary*`；A37 又说 `RCLibrary` 只暴露 `decl` + 私有 `self`。库在运行期拿不到 `RCHost*`，`set_i64/field_set/invoke_value` 全用不了。 | D07 A29/A37、§5.2；D07 A53/A65 | `RCLibrary` 必须暴露 `RCHost* host`（Init 前由核心填好），或 `RCLibInit(RCLibrary*, RCHost*)`。同时明确 host 表生命周期 = 该 Context 的库实例生命周期，库只能存 `RCLibrary*` 不能存 host 指针。 |
| M3 | D07 A48 / A52 / A56 + §6.2 | ①A48 禁止写 `SIZE/ALIGN`，A56 又要求库结构体必须给 size/align，A53 说“别处提供”——但树协议没有“别处”；②A52 说私有成员不进文本，但 D02 对象的私有字段参与布局/拷贝/析构，核心必须知道；③节点表没有 `MEMBER/FIELD` 节点，`TYPE/OBJECT` 的 `MEMBERS` 没有字段子节点；`OPERATOR` 没有“成员/自由函数”判别字段。 | D07 A48/A52/A53/A56、§6.2；D02 §3.2/§4.2 | ①加 `LAYOUT { SIZE n ALIGN n }`（或 `SIZE`/`ALIGN` 叶子）只用于**库定义类型**，核心与推算比对，不一致报 `RC_LAYOUT_DRIFT`；②声明文本必须含**全部数据字段**（含私有，标 `ACCESS`），只隐藏方法体/实现细节；③补 `MEMBER { NAME TYPE ACCESS DOC }`；`OPERATOR` 加 `FORM member|free`。 |
| M4 | D07 A2 / A86 | `RCLibAbi()` 只返回 `RC_ABI_MAJOR`；D06 M10 需要 ABI minor 做“核心 minor ≥ 库 minor”的兼容判断。装载器无法知道库 minor。 | D07 A2/A86；D06 M10 | `RCLibAbi()` 返回 `(major<<16)|minor`（或新增 `RCLibAbiMinor`）。装载器按 major 严格、minor 上限校验；文档写清打包格式。 |
| M5 | D08 A31 / A58 | `run` 接受 `.rcs`，但 A31 说 `.rcs` 不通过 `LoadModule` 装载、脚本用 `run` 直接编译执行。`.rcs` 是 D06 定义的**已构建容器**（RCS1），不是源码；到底“run 直接编译 .rcs”还是“run 装载 .rcs 容器”没定。 | D08 A31/A58；D06 M1/M3 | 明确：`run x.rc` = 编译并执行；`run x.rcs` = 按 D06 读容器并执行（不是再编译）；`.rcs` 的 `LoadModule` 仍禁止，但 `run` 走容器读取。两条路径分开写。 |
| M6 | D08 A49 / A68 / A78–A80 | ①A49 脚本 stdout 走 `stdout_fn`（默认进程 stdout），A68 又说 `--json` 时 stdout 只输出 JSON；脚本 `print` 会直接污染 JSON。②`-execute` 允许载荷 `.rcm`，但 D06 模块禁止顶层语句、也没有“入口”定义；`.rcm` 载荷无法直接 run。 | D08 A49/A68/A78/A80；D06 M2 | ①`--json` 时脚本 stdout 改走 stderr，或收进 JSON 的 `stdout` 字段；必须二选一并写死。②`-execute` 载荷只允许 `.rcs`（或给 `.rcm` 定义 `entry` 导出）；否则 `-execute <.rcm>` 编译期拒绝。 |

## 建议修改（4）

| # | 规则 | 问题 | 建议 |
|---|---|---|---|
| S1 | D07 A16 | “非 0 是 RCErrorCode（负值）或库自定义正码（由 host 转错误）”含混：错误码到底是 int32 负值、uint32、还是正/负分段？ | 定死：返回 0 成功；负值 = 核心错误码；正值 = 库自定义错误，必须 `set_error` 填详情；核心原样上抛/转 `RC_E_LIB_FAILED`。 |
| S2 | D07 A17 | 变参 `argv/argc` 的跨边界打包规则没有写；“varargs 另给打包规则”是空引用。 | 补：变参打包为 `RCValue` 连续数组，`argc` 是元素数；`(T…)argv` 每个元素按 T 的 RCValue 形式；库侧按 D02 T17–T19 解包。 |
| S3 | D08 A19 | “Destroy 只在 idle；运行中先 Interrupt 并等执行线程到安全点”自相矛盾：运行中不是 idle，谁等、哪个线程等没写。 | 改成：Destroy 只能由 owner 线程在 idle 调用；要停运行中的 Context，先由任意线程 `Interrupt`，owner 线程等 `Run` 返回后再 Destroy；跨线程 Destroy 返回 `RC_E_BUSY`。 |
| S4 | D08 A33/A78 | `RCProgramWrite(kind)` 与 `-execute` 的 kind 校验未闭合：能否把 script Program 写成 module，或把 module 写成 `-execute`。 | 写盘/打包前校验 Program 的原始 kind；module→`.rcm`、script→`.rcs`；`-execute` 只接受 script（或显式 entry 的 module）。 |

## 与 D06/N01 的对齐

- 六导出/Head/Bind/Init/Fini 与 D06 §6.3 阶段 3–5 基本对齐；但 M2 的 host 可达性必须在 Init 前解决，否则 Init 里无法用 host。
- Context 线程封闭/Interrupt/MoveToThread 与 N01 §3.2 一致（除 S3 的 Destroy 措辞）。
- `RCHost` 版本协商 `size` + 尾部追加与 D01 A26 一致；但 `RCValue` 的 size 例外要写清（M1）。

## 可继续的前提

修完 M1–M6 后，D07/D08 可作为 D09 的稳定基础；否则 `RCValue` 与位置的映射、声明文本布局、`.rcs` 运行语义会在实现期直接分叉。
