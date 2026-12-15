# E · 前端 / 产品 / 集成规范审计（phase0）

> **范围**：`40-前端与集成.md`（下称 40）、`50-产品族与分发.md`（50）、`README.md` 目录与关键节、`src/cli_main.c` 命令分派。
> **方法**：只读比对，不 build、不 verify、不改源码。`§x.y` = 设计文档节号；引文后的 `:nnn` = `40-/50-` 文档行号；`cli_main.c` / `rccore.h` 一侧的行号直接写在证据里。
> **判定词**：`保留` = 语义必须活到新 Core；`重定` = 语义留、载体或数值要重写；`冲突` = 两处真相互斥，必须裁决。
> **总判定**：CLI 与产品族眼下有**三套互不同步的真相**（40 §6.1 / 50 §13 / cli_main.c）；新值模型会把 40 §1.2 的整张值交换面判为不可用（C10–C16），所以 phase0 必须先裁 CLI 契约，再谈 API 落地。

---

## 1. CLI 命令 / 选项 / 退出码口径（用户可见契约）

### 1.1 设计口径（逐条带节号）

| # | 契约 | 出处 | 原文要点 |
|---|---|---|---|
| D-01 | 命令词 `run` / `build`（无前导横线） | 40 §6.1.2（:427-428） | `run main.rc` 编译并运行；`build main.rc -o main.rcm` 产出 `.rcm` |
| D-02 | Core 六个子命令 | 40 §6.1.2；50 P2（:87） | run / build / check / repl / selftest / version |
| D-03 | Core 不做的五件事 | 40 §6.1.5（:454-463） | 不解析调度、不做 GUI、不打包、不渲染文档、不实现标准库命令 |
| D-04 | 全局选项 | 40 §6.1.3（:434-441） | `--include`（可多次）/`--verbose`/`--quiet`/`--color=auto\|always\|never`/`--arg` |
| D-05 | 退出码六档 | 40 §6.1.4（:443-452） | 0 正常 / 1 运行期 / 2 编译 / 3 装载或 ABI / 4 用法 / 130 中断 |
| D-06 | 构建种类必须显式、互斥 | 50 §13.2（:658）、§13.3 | 单横线 `-module`/`-script`/`-execute`，不自动推断 |
| D-07 | `run` 只吃 `.rc` / `.rcs` | 50 §13.1（:644-645） | `.rcm` 不可 run，只能被装载为依赖 |
| D-08 | `-execute` 预留未实现 | 50 §13.2（:652）、§13.3 S4 | 显式报错，不静默产出 |
| D-09 | 核心根无 CLI 开关 | 40 文末（:662） | 固定 exe 目录；自定义走 `RCContextSetRoot` |
| D-10 | CLI 是唯一调度入口 | 40 §6 F4（:404）、50 P2 | 其它前端不得反向依赖 CLI |
| D-11 | 只有 Core 能产 `.rcm` | 40 §6.1.1（:419）、50 §8.3 C1 | C1 点名 `RCContextBuild` —— 该函数在 40 §1.2 不存在（C8） |
| D-12 | 模块产物落地 | 50 §13.2（:660） | 模块落核心根 `modules/`；脚本产物由调用方指定 |

### 1.2 实现口径（cli_main.c）

| 命令 | 位置 | 行为 | 与设计比 |
|---|---|---|---|
| 自解压前置 | :284-337、:390-394 | exe 尾标 `RCEXE` → payload 解到 temp → `RunModuleFrom`；无尾标才进分派 | 40 无对应；与 50 §6 S1 同构 |
| `build` | :397-590 | 解析 `-module/-script/-execute`、`--key`、`--root`、位置参数=输出；kind 缺失→2（:416） | 合 D-06；违 D-01（`-o` 命中 :413 unknown option→2） |
| `run` | :592-637 | `.rcm`→2（:601-604）；`.rcs`→RunModule；`.rc`→编译临时 `.rcs` 再跑；其它→2 | 合 D-07；违 40 §6.1.2（该处仍写 run 收 `.rcm`） |
| `docs` | :639-656 | `.dll` 从 v3 声明文本生 `.rcd`；`.rcm` 走 `RcdGenerate` | 无任何设计节授权 |
| `sign` | :658-670 | `.rcd --key` 写 HMAC seal | 无设计节 |
| `verify` | :672-685 | `.rcm/.rcd --key` 校验，打 `seal OK/FAILED` | 无设计节；与 verify.sh 同名不同物 |
| 缺失 | — | 无 `check`/`repl`/`selftest`/`version`；无 `--include/--verbose/--quiet/--color/--arg`；无 Ctrl+C 处理（grep 0） | 违 D-02、D-04、D-05 |
| 宿主符号面 | :92、:594 | 只有 `print`（`CLI_HOST_SYMS[]`），按名字绑定进 ext 表 | 合 40 §1.5.2 #3（核心不含打印） |

### 1.3 退出码实测口径

| 码 | 40 §6.1.4 | cli_main.c 实际返回点 | 判定 |
|---|---|---|---|
| 0 | 正常 | build/run/docs/sign/verify 成功；`exit(0)` | 一致 |
| 1 | 运行期错误 | 编译失败 :571/:622、写盘 :588/:625、签名 :585、docs :649、verify :684、run 失败 :607/:631、自解压失败 :321 | **混装**：编译错、装载错全落 1 |
| 2 | 编译错误 | 用法错：`argc<3` :395、kind 缺失 :416、输出缺失 :417、unknown option :413、run `.rcm` :603、未知扩展名 :636 | **语义反了**（2 实际=用法） |
| 3 | 装载或 ABI 失败 | 无返回点 | 缺失 |
| 4 | 用法错误 | 无（全用 2） | 缺失 |
| 130 | 中断 | 无 `SetConsoleCtrlHandler`/signal | 缺失 |
| N | 未规定 | `exit(n)` 原样透出 :608、:632 | 与 1/2/3/130 **同域**（脚本 `exit(2)` 无法与用法错区分） |

### 1.4 §1 判定

- 真正在跑的用户契约只有 **6 条**：命令词、kind 必填、`run` 只吃 `.rc/.rcs`、`.rc` 先编译成临时 `.rcs` 再跑、`exit(n)` 透出、`print` 由宿主给。
- **D-02/D-03/D-04/D-11/D-12 目前是纸面契约**（无实现或实现相反）；`docs/sign/verify` 反过来是"无文档的实现"。
- 退出码是**当前最严重的用户可见漂移**：文档六档、实现三档且含义错位；任何"以文档为唯一真相"的验收都会同时判文档与实现不通过。

---

## 2. 编译与运行分离的 API 形状

### 2.1 设计形状（40 §1.2 六组 + 规则）

| 组 | 函数 | 关键规则 |
|---|---|---|
| ① 版本/初始化 | `RCRuntimeAbi` / `RCRuntimeInit` / `RCRuntimeShutdown` | init 幂等（§1.2①） |
| ② 上下文 | `RCContextCreate/Destroy/LoadLibrary/SetStdout/SetStderr/SetProgress/SetDebugHook/SetRoot` | 独立符号表与堆；单上下文单线程（§2.1 C1–C4）；S1–S3 |
| ③ 编译 | `RCContextCompile/Load`、`RCProgramFree` | 程序只读、可重跑、绑定上下文、失败返回 NULL（§3.1 P1–P4） |
| ④ 运行 | `RCContextRun`、`RCContextCall(symbol, argv, argc, ret)`、`RCContextInterrupt` | Run 跑顶层；Call 按导出名调；槽仅调用期有效（§3.3 R1–R4） |
| ⑤ 数据交换 | 复用 `RCSlot`/`RCValue`/`RCFuncValue` | 与库 ABI 同一套（§1.3） |
| ⑥ 错误 | `RCContextLastError/LastErrorText/ErrorCount/ErrorAt` | 结构化 + 文本两路；多错误可遍历（§4.5 E1–E4） |
| 稳定入口 | `RCRuntimeGetApi(want_ver)` → `RCApi{size, abi_major, abi_minor, …}` | 只认一个符号；size 协商；扁平导出同实现（§1.6 A1–A5） |

### 2.2 现状形状

| 事实 | 证据 |
|---|---|
| 40 §1.2 的全部原型**已逐字写进公开头**（含 `RCApi`、`RCRuntimeGetApi`、`RCContextCall(argv: RCSlot* const*)`） | sdk/rccore.h:324-368 |
| 这些原型**在 src/ 零实现**：`RCContextCreate/Compile/Run/Call`、`RCRuntimeGetApi`、`struct RCCtx` 各 0 命中 | grep src/*.c src/*.h |
| 实际可用面是扁平 `RCProto_*`：`CompileFileWithHosts`/`ProgramFree`/`RcmWriteKind`/`RcmSeal`/`RunModule(From)`/`RunExitCode`/`PathSetRoot` | cli_main.c:9-25 |
| 程序对象是**调用者按值分配的结构体** `RCProgramObj`，不是不透明 `RCProgram*`；释放是 `RCProto_ProgramFree(&prog)` | src/proto_compiler.h:340-420 |
| 宿主能力靠**字符串数组声明**（`print`）+ 名字绑定，不是 API 对象 | cli_main.c:92、:594 |
| **无 call-by-symbol 入口**（40 §3.3 R2 无实现）；`SetStdout/Stderr/Progress/DebugHook` 全缺，只有 `PathSetRoot` | 同上 |

### 2.3 形状判定

- "编译与运行分离"**语义上已成立**（`RCProgramObj` 与 `RunModule` 分开），**ABI 形状上不成立**（无 ctx、无句柄、无所有权、无错误对象）。
- 40 §3.1 四条：P1（只读）、P2（可重跑）、P4（失败无半成品）可实现；**P3（程序绑定上下文）无载体**——根本没有上下文概念。
- 落地方向（只定形状）：`RCProgram` = 不透明持有 + 只读；`RCContext` = 符号表/根/回调/错误槽；`Run`/`Call` 共用一个执行入口；`RCApi` 只做"取表"，不做第二套逻辑（40 §1.6 A4）。

---

## 3. 产品族与发布树

### 3.1 可执行体（50 §1.2 + §13.0）

| 体 | 角色 | 设计出处 | 现网（F:\Code\RunCode） |
|---|---|---|---|
| `RunCodeCLI.exe` | 统一调度入口（不含语言逻辑） | 50 §1.2、40 §6 F4 | 无（只有 `RunCode.exe`） |
| `RunCodeCore.exe` | 内核本体入口 | 50 §1.2、40 §6.1 | 有 |
| `RunCodeDesktop.exe` | 桌面端 | 50 §1.2 | 有 |
| `RunCodeReader.exe` | 阅读器（只编译） | 50 §1.2、40 §6 F1 | 有 |
| `Installer.exe` | 安装/更新/卸载（无业务逻辑） | 50 §1.2、§5 I5 | 无 |
| `runcode.dll` | 内核依赖库 | 50 §1.2 | 无（Core 为静态 exe 形态） |
| `RunCodeScript.exe` | `-execute` 产物宿主（无子命令） | 50 §13.0 | 无；现由 Core 自解压承担（:284-337） |
| `rcbuild` / `rcpkg` | 库构建 / 打包（都不懂脚本） | 50 §4、§8.3 | 有 `_rcbuild`、`tools`（本审计不覆盖） |

### 3.2 核心根目录（50 §1.2 L1–L6）

| 目录 | 设计消费者 | 证据 / 现网偏差 |
|---|---|---|
| `stl/` | 内核装载；11 子库（§9.1） | **现网无 stl/**：标准库是 `stdlib/RunCodeSTL.dll` 单体 |
| `lib/` | 内核装载 | 白名单 `<root>/lib → <root>/stl`（rc_loader.c:1933）；现网 lib/ 空 |
| `modules/` | 内核装载 `.rcm` | 运行期依赖搜索第一站（rc_loader.c:2356-2360）；现网空 |
| `langs/` | **标准库读**（50 §1.2） | 核心实际读 `lang/<id>.rcp`（rc_langpack.c:327）；现网 `langs/{en,zh}.json`（C17） |
| `configs/` | 前端 / 库 | 现网无 |
| `data/` | `data/<库文件名>/` = `RC_PATH_DATA_DIR`（L2） | 现网 `data/<库名>/` 多目录，**一致** |
| `temp/` | 唯一可写（L5）；模块解压 `temp/rcm/<指纹>/` | 现网无；运行期按 `<exe 目录>\temp\core\<pid>` 建（:96-106） |
| `docs/` | canonical 落盘、Reader 渲染（40 §7） | 现网 docs/ 是开发文档，非产品帮助 |
| `extensions/` | 桌面端 | 有 |

### 3.3 标准库粒度

- 11 子库 / 211 条（50 §9.1）；G7 子库名不带前缀；G8 `stl/` 优先于第三方同名；G2a–G2d 依赖深度 ≤2、唯一第二层边 `Conc → Thread`。
- `Core` 仅 10 条（逻辑与比较 3 + 调试与转换 7），但**仍须显式 `#include "Core"`**；G9 要求"漏 include 的报错可操作"。
- 与现状差距：单体 DLL → 11 库、库名去前缀、`stl/` 目录全未落地，因此 `depends` 粒度与 `--embed-stl` 选择（§9.3）无法验证。

### 3.4 版本与更新

- 五类版本（产品 / ABI 主 / ABI 次 / 库 / 模块格式）；"布局自证格式版本"**已退役**（50 §2 末行）。
- `runcode --version` 必须输出全部 + 已装库清单（50 §2 V3）——实现**无 `version` 子命令**（C1）。
- 内核单独更新包（§10.4 V1–V5）以"只换 runcode.dll 且 ABI 主版本不变"为前提；该前提在 C16 下不成立。

---

## 4. C++ Core 必须保留的用户可见契约（只列语义）

| # | 语义 | 出处 |
|---|---|---|
| K1 | 成功 / 内容失败 / 用法失败 / 装载失败 / 中断 五类**可区分** | 40 §6.1.4 |
| K2 | 脚本 `exit(n)` 决定进程退出码，核心不吞不改 | 40 §6.1.2 + 实现 :608/:632 |
| K3 | 错误 = 码 + ≤3 个参数 + canonical 模板；宿主可只按 id+参数本地化；核心不翻译 | 40 §7 D7/D8、§7.1 |
| K4 | 错误文本单行摘要 + 位置（0 = 无位置），多行细节另置 | 40 §4.5 E1/E2 |
| K5 | 编译产物与执行分离：编译一次运行 N 次；失败不产出半成品 | 40 §3.1 P1/P2/P4 |
| K6 | 中断必须可返回：中断后仍可再次运行，不销毁上下文 | 40 §2.2 S2、§5 |
| K7 | 脚本 stdout 走宿主回调；`raw=1` 不补换行；GUI 未设回调则丢弃、不污染进程 stdout | 40 §4.2 O1/O2、§4.3 |
| K8 | 模块 vs 脚本的接受面：`.rcm` 可 include/depends、禁顶层语句、须 `#export`+`#module`；`.rcs` 允许顶层语句、禁 `#export`、不可被 include | 50 §13.1、§13.3 S1–S3 |
| K9 | 六种路径语义（DLL_NAME/PATH/DIR/DATA_DIR/ROOT/TEMP_DIR）；只有 `temp/` 可写 | 50 L2/L3/L5、§3.3 D9 |
| K10 | 文档产物 canonical、只有描述不含实现；`.rcd` 只从 `.rcm`/`.dll` 生成 | 50 §13.4、40 §7 D1–D6 |
| K11 | 库装载失败必须点名"哪个库 + 原始原因"，不得退化成"未定义符号" | 40 §1.5.1③、§4.5 detail |
| K12 | 核心零能力：`print` 不在核心（宿主或库给），`exit` 是核心关键字；不 include 就没有 `print` | 40 §1.5.2 #3、§6.1.5 #5 |

---

## 5. 与新值模型（无槽 / 16B 位置指针 / 类型表）冲突或需重定的点

> 前提：**取消槽池**，值 = 16 字节位置指针（位置 + 类型表条目），类型身份来自类型表。下表只判"该条契约能否按原文字继续成立"。

| # | 冲突点 | 证据 | 处置 |
|---|---|---|---|
| C1 | **CLI 子命令表三处不一致**：40 §6.1.2 六个、50 P2 六个、实现五个（含 3 个无文档的） | 40:423-432、50:87、cli_main.c:269-277 | 冲突：定唯一表，其余删/同步 |
| C2 | **退出码数值错位**：2=用法（应=编译）、3/4/130 缺失、编译与装载都落 1 | 40 §6.1.4 vs 本文 §1.3 | 重定：改实现，或重写 §6.1.4 |
| C3 | `exit(n)` 与分类码**同域**：脚本可产出 1/2/3/130，与失败分类不可分 | 实现 :608/:632；40 §6.1.4 未规定 | 重定：留保留带或前缀 |
| C4 | `--root`：40 文末"不提供"，实现 build 与 run 都吃 | 40:662 vs :409/:600 | 冲突：二选一 |
| C5 | build 输出形状：40 示例 `-o main.rcm`（实现会报 unknown option）；50 §13.2 要求模块落 `modules/`，实现按位置参数任意路径 | 40:428、50:660、:413-417 | 重定：定输出来源与默认落点 |
| C6 | `run` 收 `.rcm`：40 §6.1.2 说收，50 §13.1 与实现说拒 | 40:427、50:644、:601-604 | 冲突：40 未同步 |
| C7 | `-execute`：50 §13.2/S4 说未实现并应报错，实现已产出（`RCEXE` 尾标 + 自解压，:560-565）；50 §13.0 的 `RunCodeScript.exe` 不存在 | 50:652、:625-633、:560-565 | 冲突：产品族定案（Q6） |
| C8 | build **没有 API 形状**：50 §8.3 C1 点名 `RCContextBuild`，40 §1.2 六组里查无此函数 | 50:267 vs 40 §1.2 | 重定：补 API，或明说 build=compile+write 的 CLI 组合 |
| C9 | **内核 ABI 只有声明没有实现**：公开头 40 §1.2 全量原型，src 零命中 | sdk/rccore.h:324-368 vs grep=0 | phase0 首要裁决（Q8） |
| C10 | **值交换面绑定 `RCSlot`**：`RCContextCall(argv: RCSlot* const*, …, ret)`、`RCValue*` 系列、`RCFuncValue{slot, gen}` | 40 §1.2④⑤、§3.3 R3；rccore.h:345、:158、:250-261 | 重定：公开值面改"位置指针 + 类型 id"；**ABI 主版本必增** |
| C11 | **值种类是宿主分派依据**（`RC_VALUE_TEXT/F32/F64/I64/I32`、`RCSlotInfo`），类型表后种类 = type id，宿主不再拿得到"槽种类" | cli_main.c:45-71、rccore.h:178-184 | 重定：给宿主一条类型表查询（宽度/文本/浮点），否则 `print` 类宿主函数写不出来 |
| C12 | `sizeof(值)` / 内容字节数靠槽内省（文本=text_len、数组=count×元素）；16B 指针自身不含长度 | 40 §1.2⑤ 生命周期 + `RCProto_SlotGetText` 口径 | 重定：长度与布局一律问类型表；"算不出长度就报错、不猜"的语义保留 |
| C13 | **槽池是明写的内核子系统**（"段式槽池：槽分配与失效检测"），且宿主可见 API 也叫 `RCProto_Slot*` | 40 §1.5.3 末行、proto_vm.h:11-43 | 删该行，换"位置指针 + 类型表 + 代际"；`Slot*` 明确为非 ABI |
| C14 | `.rcm` **0x09 全局表持久化槽号**（`gslot`、`global_slots`），旧产物与新模型不兼容 | rc_rcm.c:1573、:1950-1962（SEG_COUNT=9） | 重定：模块格式版本递增，旧产物按版本**拒绝**（不做兼容读） |
| C15 | 16B 已是多种结构宽度（`RCStr`/`RCArr`/`RCFingerprint`/`RCLibMember`），新 16B 位置指针**同宽不同义** | rccore.h:380-384 静态断言、README:387 | 定：16B 只在类型表域内解释，禁止按内容跨域判等 |
| C16 | 40 §1.6 六前提（K1 同主版本 / K4 尾部追加 / K5 枚举冻结 / K6 无悬垂指针）要重新证；`RCError` 含 4 个 `RCStr` | 40 §1.6.1、§4.5 | 重定：错误对象与值表示解耦；热替换验收改为"无存活位置指针" |
| C17 | 语言包位置与格式：50 §1.2 `langs/`（"标准库读"）vs 核心 `lang/<id>.rcp`；现网 `langs/*.json` | 50:56 vs rc_langpack.c:327、现网目录 | 冲突：定目录名、定格式、定消费者（库 or Reader） |

---

## 6. 开放问题（≤10）

| # | 问题 | 影响面 |
|---|---|---|
| Q1 | 退出码以 40 §6.1.4 六档为准（改实现），还是重写该节（承认现状三档）？ | CLI 全部失败路径、脚本生态 |
| Q2 | `exit(n)` 与分类码冲突时保留哪些码？脚本能否 `exit(2)`？ | K2、CI 判定 |
| Q3 | `check`/`repl`/`selftest`/`version` 仍属 Core，还是并入 CLI 转发（40 F4 要求 CLI 只转发）？ | 40 §6.1.2 与 §6 自相矛盾 |
| Q4 | `docs`/`sign`/`verify` 升为正式子命令（补 40/50），还是从 Core 删掉？ | 5 个实现命令中 3 个无文档 |
| Q5 | `--root` 保留吗（40 文末明确"不提供"，实现两处使用）？ | 路径契约、K9 |
| Q6 | `-execute` 的宿主是谁：Core 自解压（现状）还是 `RunCodeScript.exe`（50 §13.0）？ | 产品族、发布树 |
| Q7 | `build` 输出落点：调用方路径（现状）还是强制 `modules/`（50 §13.2）？ | 依赖搜索、模块分发 |
| Q8 | phase0 是否落地 `RCContext`/`RCApi` 这一层，还是先让 CLI 只依赖 `RCProto_*` 的薄包装？ | 所有前端接入方式 |
| Q9 | 16B 位置指针的**有效域**归谁（调用期 / 帧 / 上下文）？宿主如何判"已失效"？ | 替代 40 §3.3 R4"返回后失效" |
| Q10 | 类型表归属：进程级（库类型共享）还是上下文级（40 §2.1"任何状态不共享"）？ | 40 §2.2 S3 跨程序符号表保留、§2.1 C4 各自 LoadLibrary |
