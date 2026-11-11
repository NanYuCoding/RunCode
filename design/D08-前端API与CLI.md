# D08 前端 API 与 CLI

> **状态**：草案 v0.4（2026-11-12）——已改为任意线程 `Invoke` + Context 级中断；**待用户确认**
> **上游**：`D01-架构与技术基线.md`、`D04-执行模型.md`、`D06-模块与装载.md`、`D07-库ABI与宿主面.md`、`N01-执行引擎与并发模型.md`
> **下游**：D09 文档产物、D10 测试
> **本文件定「宿主/前端怎么用 Core、Core CLI 怎么调、退出码/诊断/JSON 怎么统一」**；库 ABI 在 D07，模块格式在 D06。

---

## 0. 一句话

**前端只认 `RCRuntimeGetApi` 一个入口拿函数表，其余全是扁平导出；Core CLI 是这张表的薄封装：`run / build / check / docs / sign / verify / version / help`，产物与退出码唯一、可脚本化、可 JSON。**

---

## 1. 公共 API 形态

| # | 规则 |
|---|---|
| A1 | 唯一必须存在的导出：`const RCApi* RCRuntimeGetApi(uint32_t want_ver)`；`want_ver` 与 `RC_ABI_MAJOR` 不符 → 返回 `NULL`。 |
| A2 | `RCApi` 首字段 `size`，前端先读 `size` 再决定用多少字段；新增函数只追加在尾部。 |
| A3 | 同时保留**扁平导出**（`RCContextCreate` 等），与函数表指向同一实现；禁止两套逻辑。 |
| A4 | 所有内核对象是不透明句柄：`RCCtx*`、`RCProgram*`、`RCLibrary*`；前端不得解引用。 |
| A5 | 所有 API 返回 `int32_t` 错误码或指针；错误详情走 `RCContextLastError`；不抛 C++ 异常。 |
| A6 | 公共头 `include/rc/rccore.h` 只放 C 类型；`RCValue`/`RCHost` 来自 `rcbase.h`（D07）。 |
| A6a | 所有导出函数与 `RCApi` 函数指针统一 `RC_CALL`（x86 `__cdecl`，x64 空）；x86 调用者清栈。 |

**`RCApi` 函数表（当前字段，按顺序；新增只追加）**

| # | 字段 | 对应 |
|---|---|---|
| 1 | `Abi` | `RCRuntimeAbi` |
| 2 | `Init` / `Shutdown` | 进程级 |
| 3 | `CtxCreate` / `CtxDestroy` | 上下文 |
| 4 | `CtxSetRoot` | 上下文 |
| 5 | `CtxCompile` / `CtxLoadModule` / `CtxLoadScript` / `ProgramFree` | 编译/装载 |
| 6 | `ProgramWrite` | 产物写出 |
| 7 | `CtxRun` / `CtxCall` / `CtxInvoke` | 执行 |
| 8 | `CtxLoadLibrary` / `CtxTrustNative` | 库装载/信任 |
| 9 | `CtxInterrupt` / `CtxClearInterrupt` | 中断 |
| 10 | `LastError` / `ErrorCount` / `ErrorAt` / `LastErrorText` | 诊断 |
| 11 | `CtxSetStdout` / `CtxSetStderr` / `CtxSetProgress` / `CtxSetDebugHook` | 回调 |

---

## 2. 运行时与上下文

### 2.1 进程级

| # | 规则 |
|---|---|
| A7 | `uint32_t RCRuntimeAbi(void)` 返回 ABI 主版本。 |
| A8 | `int32_t RCRuntimeInit(void)` 进程级初始化：幂等、线程安全；可重复调用。 |
| A9 | `void RCRuntimeShutdown(void)` 进程级清理：幂等；调用后仍可再次 Init。 |
| A10 | 进程级不保存 Context 列表；不持有用户回调；不加载库。 |

### 2.2 Context 选项

```
typedef struct RCCtxOptions {   // 首字段 size
    uint32_t size;
    const char* root;           // 核心根；NULL = 可执行文件目录
    const char* langpack;       // 语言包 id；NULL = 默认
    const char* const* include_dirs; // 额外 include 目录（可空）
    uint32_t include_count;
    uint32_t engine;            // 0=auto, 1=vm, 2=native
    uint32_t flags;             // ALLOW_NATIVE/STRIP_DEBUG/JSON_ERRORS...
    RCWriteFn stdout_fn; void* stdout_user;
    RCWriteFn stderr_fn; void* stderr_user;
    RCProgressFn progress_fn; void* progress_user;
    RCDebugHook debug_hook; void* debug_user;
    const char* sign_key;       // 可选；签名密钥（HMAC）
} RCCtxOptions;
```

| # | 规则 |
|---|---|
| A11 | `size` 版本协商；新增字段只追加；旧前端传旧 size 仍可用。 |
| A12 | `root` 决定 `stl/lib/modules/langs/configs/data/temp`；NULL = 可执行文件目录。 |
| A13 | `langpack` 只影响词法关键字匹配；**CLI `--lang`/Context `langpack` 覆盖源码 `#lang`**（宿主显式选择优先，不报冲突）；产物与指纹不含语言包（D02/D06）。 |
| A14 | `engine`：`vm` 强制 VM；`native` 强制 native（不可用则创建失败，或按 `fallback` 标志回退）；`auto` = 按**构建/配置默认引擎**（发行版只有在 D10 G6 性能门槛通过后才把默认设为 native，否则默认 VM）。 |
| A15 | `flags.ALLOW_NATIVE` 默认 0；未允许时 NATIVE 段不执行、回退 VM（D06 M46）。 |
| A16 | 回调可在 Create 时给，也可后续 Set；`NULL` 表示丢弃/默认。 |

### 2.3 Context 生命周期

```
RCCtx* RCContextCreate(const RCCtxOptions*);
int32_t RCContextDestroy(RCCtx*);
int32_t RCContextSetRoot(RCCtx*, const char* root);
int32_t RCContextInvoke(RCCtx*, const RCValue* fn,
                        const RCValue* argv, int32_t argc, RCValue* ret);
int32_t RCContextInterrupt(RCCtx*);
int32_t RCContextClearInterrupt(RCCtx*);
```

| # | 规则 |
|---|---|
| A17 | Context 创建后**不绑定 owner 线程**；主线程调用 `Run`，任意 OS 线程可调用 `RCContextInvoke`（库线程执行脚本）。 |
| A18 | `RCContextInvoke` 每次调用建立临时 VM 状态（内部可复用 TLS），可嵌套；不要求 attach/detach，不提供线程句柄。 |
| A19 | `RCContextDestroy` 要求**没有活动 `RCContextInvoke`**（活动计数 0）；否则 `RC_E_BUSY`。主线程先停 Run、库先 join，再 Destroy。 |
| A20 | Context 拥有类型表/实例表/堆/已装载库/Program/全局区；Destroy 逆序释放（D03/D06）。 |
| A21 | Context 不可复制、不可跨进程传递；指针只在创建进程内有效；位置/`RCValue` 可跨线程传递。 |

### 2.4 状态机

| 状态 | 允许 |
|---|---|
| `live` | compile/load/run（主线程）/invoke（任意线程）/load library/set root/destroy（无活动 Invoke） |
| `running` | 主线程 `Run` 活动；库线程 `Invoke` 仍可并发；compile/load/setroot 返回 `RC_E_BUSY` |
| `destroyed` | 任何 API 返回 `RC_E_DESTROYED` |

| # | 规则 |
|---|---|
| A22 | 活动 `Invoke` 计数 >0 时，compile/load/setroot/destroy → `RC_E_BUSY`；`Run` 只允许主线程调用一次。 |
| A23 | `RCContextInterrupt` 任意线程可调；设置 Context 级原子标志，所有活动 Invoke/Run 在指令/安全点返回 `RC_E_INTERRUPTED`。 |
| A24 | `RCContextClearInterrupt` 清除标志后 Context 可再次 Run/Invoke；Program 仍有效（D04 E67）。 |

---

## 3. 编译、装载、运行

### 3.1 编译

```
RCProgram* RCContextCompile(RCCtx*, const char* source, const char* source_name,
                            const RCCompileOptions*);
int32_t RCProgramFree(RCProgram*);
```

```
typedef struct RCCompileOptions {
    uint32_t size;
    uint32_t kind;        // 0=module, 1=script
    uint32_t flags;       // STRIP_DEBUG / CHECK_ONLY / ...
} RCCompileOptions;
```

| # | 规则 |
|---|---|
| A25 | `source` 是 UTF-8 文本；`source_name` 用于诊断/行表；失败返回 `NULL`，错误进 Context。 |
| A26 | `kind=module` 必须有 `#module` name+version，禁止顶层可执行语句；`kind=script` 允许顶层语句，禁止 `#export`。 |
| A27 | 编译只依赖 `root`/`include_dirs`/语言包/宿主符号；不加载 DLL（D07 的声明期查询除外）。 |
| A28 | 编译失败不产出半成品 Program；`Program` 只在全部检查/发码/自检通过后返回。 |
| A28a | `RCProgramFree` 只在没有活动 `Run`/`Invoke` 时调用；Context 销毁会释放其所有 Program。 |
| A29 | 同一 Context 可编译多个 Program；符号表跨程序保留（D04 E67），但 Program 绑定编译它的 Context。 |

### 3.2 装载已构建模块

```
RCProgram* RCContextLoadModule(RCCtx*, const char* path);
RCProgram* RCContextLoadScript(RCCtx*, const char* path);
```

| # | 规则 |
|---|---|
| A30 | `LoadModule` 只接受 `.rcm`；按 D06 完整装载（依赖/校验/重定位/初始化）；失败返回 NULL。 |
| A30a | `LoadScript` 只接受 `.rcs`；按 D06 读容器（不重新编译），装载/校验/重定位后返回 Program；失败返回 NULL。 |
| A31 | `.rcs` 不通过 `LoadModule` 装载；脚本容器由 `LoadScript` 读，源码 `.rc` 由 `Compile` 编译；三者路径分开。 |
| A32 | `RCProgram` 只读；同一 Program 可反复 Run/Call；不跨 Context。 |

### 3.3 写出产物

```
int32_t RCProgramWrite(RCProgram*, const char* path, uint32_t kind, const RCWriteOptions*);
```

| # | 规则 |
|---|---|
| A33 | `ProgramWrite` 的 `kind` 必须等于 Program 的原始 kind：module→`.rcm`、script→`.rcs`；不匹配 → `RC_E_BAD_KIND`，不落盘。 |
| A34 | 写盘前做容器自检（段/指纹/校验器）；失败不落盘（不产生半文件）。 |
| A35 | 输出路径可任意；CLI `build` 只做“编译 + 写盘”的组合。 |

### 3.4 运行与调用

```
int32_t RCContextRun(RCCtx*, const RCProgram*);
int32_t RCContextCall(RCCtx*, const char* symbol,
                      const RCValue* argv, int32_t argc, RCValue* ret);
int32_t RCContextInvoke(RCCtx*, const RCValue* fn,
                        const RCValue* argv, int32_t argc, RCValue* ret);
```

| # | 规则 |
|---|---|
| A36 | `Run` 只执行 **script Program**（`.rc` 编译或 `.rcs` LoadScript）；模块 Program 没有顶层/入口，`Run` 它 → `RC_E_NO_ENTRY`，模块只能用 `Call`。 |
| A36a | `Run` 返回 0 成功、负错误码、或脚本 `exit(n)` → `RC_E_SCRIPT_EXIT`（`n` 进 `exit_code`）。 |
| A37 | `Call` 按导出符号全名调用；`argv/ret` 用 D07 `RCValue`；参数/返回所有权按 D07；`.rcs` 无导出 → `RC_E_NO_EXPORT`。 |
| A38 | `Call` 要求 Program 已装载且符号可解析；未解析 → `RC_E_SYMBOL_UNRESOLVED`。 |
| A38a | `Invoke` 用函数值（D07 `FUNCTION`）调用，可从任意 OS 线程调用；每次调用独立 VM 状态/错误槽；可嵌套；不要求 attach。库线程执行脚本只走 `Invoke`。 |
| A39 | 运行期错误立即终止（D04 E50）；错误对象含 code/args/span/调用栈；不展开析构。 |
| A40 | 脚本 `exit(n)` 设置 Context 终止标志（`n` 0–255，超出取模），所有活动 Run/Invoke 返回 `RC_E_SCRIPT_EXIT`；不跑析构；CLI/宿主读退出码后终止进程（Core 不调 `ExitProcess`）。 |

---

## 4. 库与路径

```
int32_t RCContextLoadLibrary(RCCtx*, const char* name_or_path);
int32_t RCContextTrustNative(RCCtx*, const uint8_t fingerprint[16]);
int32_t RCContextSetRoot(RCCtx*, const char* root);
```

| # | 规则 |
|---|---|
| A41 | `LoadLibrary` 只在没有活动 `Run`/`Invoke` 时调用；走 D06/D07：白名单/声明/布局/绑定/Init；失败回滚。 |
| A42 | 名字按 D06 搜索顺序找；绝对路径默认拒绝（安全）。 |
| A43 | `SetRoot` 只在没有活动 `Run`/`Invoke` 且未装载任何模块/库时允许；否则 `RC_E_BAD_STATE`。 |
| A44 | 库实例按 Context；同一 DLL 不同 Context 各自 Init/Fini；同一 Context 的多个线程可并发调用同一库实例，库必须可重入（D07 A80）。 |
| A44a | `TrustNative` 把某个 16B `source_fp` 加入当前 Context 的信任集；只有 `ALLOW_NATIVE` + 该集合命中才执行 NATIVE（D06 M46）。 |

---

## 5. 错误、输出、进度、调试

### 5.1 错误

```
typedef struct RCError {
    uint32_t size;
    int32_t  code;          // RCErrorCode
    int32_t  argc;          // 0..3
    RCValue  args[3];
    uint32_t file_id;
    uint32_t line, column;
    uint32_t frame_count;   // 调用栈帧数
    uint32_t flags;
} RCError;

int32_t RCContextLastError(const RCCtx*, RCError* out);
int32_t RCContextErrorCount(const RCCtx*);
int32_t RCContextErrorAt(const RCCtx*, int32_t index, RCError* out);
int32_t RCContextLastErrorText(const RCCtx*, char* buf, int32_t cap);
```

| # | 规则 |
|---|---|
| A45 | 错误 = 码 + ≤3 参数 + 源位置 + 调用栈；核心不翻译，宿主渲染；错误对象按**调用线程**保存。 |
| A46 | 编译/主线程 `Run` 的诊断可积累（上限 D05 F77），`ErrorCount/At` 遍历；并发 `Invoke` 各自返回错误码，详情用当前线程 `LastError`。 |
| A47 | 错误文本单行摘要 + 详细多行；无位置用 `file_id=0`。 |
| A48 | 错误对象生命周期到**当前线程**下次编译/运行/Invoke；跨线程不共享。 |

### 5.2 输出/进度

```
typedef void (*RCWriteFn)(void* user, const char* bytes, uint64_t len);
typedef void (*RCProgressFn)(void* user, uint32_t phase, uint32_t percent);
```

| # | 规则 |
|---|---|
| A49 | 脚本 stdout 走 `stdout_fn`；未设置则丢弃（不污染进程 stdout）。`--json` 时 `stdout_fn` 指向捕获缓冲，不写进程 stdout。 |
| A50 | stderr 走 `stderr_fn`；未设置则丢弃。 |
| A51 | `raw=1` 语义：写函数原样接收字节，不补换行；换行由库/宿主决定。 |
| A52 | 进度回调在**调用线程**同步触发；`phase` 固定枚举，`percent` 0–100。 |
| A53 | 回调不得重入 Context API；不得抛 C++ 异常（A28）。 |

```
int32_t RCContextSetStdout(RCCtx*, RCWriteFn, void*);
int32_t RCContextSetStderr(RCCtx*, RCWriteFn, void*);
int32_t RCContextSetProgress(RCCtx*, RCProgressFn, void*);
int32_t RCContextSetDebugHook(RCCtx*, RCDebugHook, void*);
```

| # | 规则 |
|---|---|
| A53a | Set 回调只在没有活动 `Run`/`Invoke` 时允许；运行中改 → `RC_E_BUSY`。 |
| A53b | 传 `NULL` 关闭回调；关闭后行为回到默认（丢弃/不触发）。 |

### 5.3 调试钩子

```
typedef struct RCDebugEvent {
    uint32_t size;
    uint32_t kind;        // INSTR/ENTER/LEAVE/LINE/ERROR
    uint64_t pc;          // 指令索引
    uint32_t func_id;
    uint32_t file_id;
    uint32_t line, column;
    uint32_t frame_depth;
} RCDebugEvent;

typedef void (*RCDebugHook)(void* user, const RCDebugEvent*);
```

| # | 规则 |
|---|---|
| A54 | 事件：指令前/函数进/函数出/行变化/错误；字段含 pc、函数名、源位置、帧深度。 |
| A55 | 钩子在**调用线程**同步触发；不得改栈/重入；实现可选择忽略。 |
| A56 | 钩子不改变执行语义；关闭后零开销（分支预测友好）。 |

---

## 6. Core CLI

### 6.1 命令表（唯一）

```
RunCodeCore.exe run    <file.rc|file.rcs> [options] [-- args...]
RunCodeCore.exe build  <file.rc> (-module|-script|-execute) <output> [options]
RunCodeCore.exe check  <file.rc> [options]
RunCodeCore.exe docs   <file.rcm|file.dll> -o <out.rcd> [options]
RunCodeCore.exe sign   <file.rcm|file.rcd> --key <keyfile> [-o <out>]
RunCodeCore.exe verify <file.rcm|file.rcd> [--key <keyfile>]
RunCodeCore.exe version
RunCodeCore.exe help [command]
```

| # | 规则 |
|---|---|
| A57 | 命令词**不带前导横线**；`run/build/check/docs/sign/verify/version/help` 是唯一集合。 |
| A58 | `run` 只接受 `.rc`/`.rcs`；**不接受 `.rcm`**（模块只能作为依赖被装载）。 |
| A58a | `run x.rc` = 编译并执行；`run x.rcs` = 按 D06 读容器（不重新编译）并执行；两条路径分开。 |
| A59 | `build` 必须显式给种类：`-module`→`.rcm`、`-script`→`.rcs`、`-execute`→自包含 exe；**不做自动推断**；`-execute` 只接受 `-script`。 |
| A60 | `build` 的输出是**位置参数**（不是 `-o`）；缺输出/多输出 → 用法错。 |
| A61 | `check` 只编译不写盘；返回诊断/退出码。 |
| A62 | `docs` 接受 `.rcm` **或 `.dll`**，生成 `.rcd`；脚本 `.rcs` 不生成 `.rcd`。 |
| A63 | `sign/verify` 接受 `.rcm` **或 `.rcd`**（按 magic 分派）；密钥不落盘到产物；签名格式 D06 §3.2 / D09 D19。 |
| A64 | 不提供 `-c/-t/-e` 短选项；所有选项英文长名、双横线（`-module` 等种类开关是唯一单横线例外）。 |
| A65 | 不提供 REPL/selftest 子命令：REPL 属前端产品（Desktop/Reader），selftest 属 D10 构建期目标。 |

### 6.2 选项

| 选项 | 作用 |
|---|---|
| `--root <dir>` | 核心根（stl/lib/modules/langs/configs/data/temp） |
| `--lang <id>` | 语言包 id（只影响词法） |
| `--include <dir>` | 额外 include 目录（可重复） |
| `--engine vm|native|auto` | 执行引擎；默认 auto |
| `--allow-native` | 允许 NATIVE 段执行（默认否） |
| `--trust-native <fp>` | 追加信任的 16B source_fp（十六进制） |
| `--strip-debug` | 写产物时剥离 DEBUG |
| `--json` | 诊断/结果输出 JSON（§6.3） |
| `--quiet` / `--verbose` | 输出级别（互斥） |
| `--color auto|always|never` | 彩色输出 |
| `--key <file>` | sign/verify 的 HMAC 密钥 |
| `-o <file>` | docs/sign 的输出 |
| `--` | 其后全部作为脚本 `argv` |

| # | 规则 |
|---|---|
| A66 | 选项解析：双横线长名；`--opt=value` 与 `--opt value` 都接受；未知选项 → 退出 2。 |
| A67 | `--root` 必须在编译/装载前给；运行中改 → 退出 2。 |
| A68 | `--json` 时 stdout 只输出最终 JSON；脚本 stdout/stderr 被捕获进 JSON 的 `stdout`/`stderr` 字段（字符串），不写原始字节；人类日志走 stderr。 |
| A69 | `--quiet` 抑制进度/提示，不抑制错误；`--verbose` 打阶段/计时。 |

### 6.3 JSON 输出

```json
{"ok":true,"command":"run","exit_code":0,"engine":"vm","elapsed_ms":12}
{"ok":false,"command":"build","exit_code":1,
 "diagnostics":[{"code":1179,"severity":"error","file":"main.rc","line":3,"column":5,
                 "message":"...","args":["..."]}]}
```

| # | 规则 |
|---|---|
| A70 | `--json` 至少含 `ok/command/exit_code`；错误含 `diagnostics[]`；成功可含 `engine/elapsed_ms/artifacts[]`。 |
| A71 | JSON 字段名固定 **snake_case**，与 C API 一致；不得混用大小写风格。 |
| A72 | JSON 必须可被单行解析；不输出人类装饰；错误文本走 `message`（canonical 模板渲染）。 |

---

## 7. 退出码

| 码 | 含义 |
|---:|---|
| 0 | 成功 |
| 1 | 内容失败：编译错/运行错/装载错/校验失败 |
| 2 | 用法错：参数、文件打不开、`#` 指令错、未知命令 |
| 3 | 内部/工具错：断言、I/O、签名密钥不可用、native 后端初始化失败 |
| 130 | 被中断（Ctrl+C / Interrupt） |
| 其他 0–255 | 脚本 `exit(n)` 原样透出 |

| # | 规则 |
|---|---|
| A73 | 0–3 与 130 是工具码；脚本 `exit(n)` 可与之碰撞，这是**进程退出码的固有语义**；需要区分时用 `--json` 的 `ok/command/diagnostics`。 |
| A74 | `build` 成功 0；编译/写盘失败 1；用法/路径 2；内部 3。 |
| A75 | `check` 有 error → 1；无 error → 0（无 warning 通道，D05 Q15=A）。 |
| A76 | `sign/verify` 签名失败 → 1；密钥/用法 → 2；内部 → 3。 |
| A77 | 中断优先于内容失败：已收到 Interrupt → 130。 |

---

## 8. `-execute` 自包含产物

| # | 规则 |
|---|---|
| A78 | `build <src> -execute <out.exe>` 产出 PE：`RunCodeCore.exe` 的副本 + 尾部附加载荷；**载荷只允许 `.rcs`（script）**，`.rcm` + `-execute` 编译期拒绝。 |
| A79 | 载荷格式：magic `RCEXE1` + `{kind, offset, length, fingerprint, flags}` + 字节；偏移 8B 对齐。 |
| A80 | 启动时若检测到自身尾部载荷：解到 `<root>/temp/<pid>/`，校验指纹，按 **script** 运行；结束删除；失败 → 退出 1。 |
| A81 | 自包含产物不依赖源码/模块目录；仍需要核心根下的库（stl/lib）除非载荷内嵌。 |
| A82 | 签名可选；未签名 exe 由 OS/发布策略负责；载荷指纹必须校验。 |
| A83 | `-execute` 不是“原生机器码”：它打包 VM/native 引擎 + 载荷；与 N01 的 native 后端是两件事。 |

---

## 9. 安全与并发

| # | 规则 |
|---|---|
| A84 | 任意线程可 `Invoke`（D12）；CLI 主线程单线程；线程库自己创建/join；Core 不提供 attach/detach。 |
| A85 | `--allow-native` 默认关；未允许或未 `TrustNative` 该 source_fp 时，NATIVE 回退 VM；签名/信任策略见 D06 M46。 |
| A86 | 路径白名单：库/模块只在 root 的子目录；`..`/绝对路径拒绝（D06 M55）。 |
| A87 | 回调不得重入；API 重入返回 `RC_E_BUSY`，不阻塞。 |

---

## 10. 决策表（本稿已定，待你确认）

| # | 问题 | 选项 | 决定 |
|---|---|---|---|
| Q1 | API 入口 | A 函数表 + 扁平导出；B 只有扁平；C 只有表 | **A**：`RCRuntimeGetApi` + 同名扁平 |
| Q2 | Context 并发 | A 任意线程 Invoke/每调用 VM 状态；B attach/detach；C 全局锁 | **A**：D12 |
| Q3 | 编译/运行分离 | A Program 只读、可反复运行；B 每次重编；C 进程级缓存 | **A**：D04 E65 |
| Q4 | 脚本/模块接受面 | A `run` 只 .rc/.rcs；B 也 .rcm；C 只 .rc | **A**：模块只作依赖 |
| Q5 | build 种类 | A `-module/-script/-execute` 显式；B 自动推断；C 只 .rcm | **A**：显式、单横线 |
| Q6 | build 输出 | A 位置参数；B `-o`；C 固定目录 | **A**：位置参数 |
| Q7 | 退出码 | A 0/1/2/3/130 + 脚本透出；B 全 0/1；C 自定义 | **A**：A73 说明碰撞 |
| Q8 | JSON | A 支持 `--json`；B 不支持；C 只 JSON | **A**：脚本化/CI |
| Q9 | 引擎选择 | A vm/native/auto（auto 按构建默认）；B 只 vm；C 只 native | **A**：未过 D10 G6 性能门槛时 auto=vm；显式 native 失败可回退 |
| Q10 | NATIVE | A 默认关、显式允许；B 默认开；C 禁止 | **A**：安全默认 |
| Q11 | docs | A 从 `.rcm`/库 `.dll` 生成 `.rcd`；B 从源码；C 不生成 | **A**：D09 |
| Q12 | sign/verify | A 支持 `.rcm`/`.rcd`；B 不做；C 只外部工具 | **A**：D06/D09 签名 |
| Q13 | `-execute` | A 自包含 exe（Core 副本+`.rcs` 载荷）；B 不做；C 依赖外部打包器 | **A**：A78–A83；只接受 script |
| Q14 | REPL | A 不在 Core CLI；B 内置；C 独立 exe | **A**：前端产品职责 |
| Q15 | selftest | A 不在 CLI；B 内置；C 隐藏命令 | **A**：D10 构建期 |
| Q16 | 语言包 | A `--lang`；B 自动；C 不支持 | **A**：只影响词法 |
| Q17 | 错误对象 | A 码+参数+位置+栈；B 只有文本；C 只有码 | **A**：D07/D04 |
| Q18 | 回调线程 | A 调用线程同步；B 后台线程；C 可重入 | **A**：D12 |
| Q19 | API 版本 | A 主/次 + size；B 每次主版本；C 不版本化 | **A**：A1–A3 |
| Q20 | 路径安全 | A root 白名单；B 任意；C 沙箱 | **A**：D06 M55 |
| Q21 | `--` 脚本参数 | A 其后全给 argv；B 不支持；C 只能字符串 | **A**：与 `argv/argc` 对齐 |
| Q22 | 产物写盘 | A 先自检再落盘；B 直接写；C 临时文件+rename | **A**：不产生半文件 |
| Q23 | 中断 | A 原子标志 + 安全点；B 强制终止；C 不支持 | **A**：N01/D04 |
| Q24 | 签名密钥 | A 文件/选项；B 内置；C 不要 | **A**：不写进产物 |
| Q25 | 旧 CLI | A 不兼容，重新定义；B 兼容；C 迁移层 | **A**：命令表唯一 |

---

## 11. 确认清单（全部有决定）

| # | 事项 | 决定 |
|---|---|---|
| C1 | §10 Q1–Q25 的决定 | 全按决定；逐条改请指出编号 |
| C2 | API 形态/上下文/状态机（§1–§2） | 按决定 |
| C3 | 编译/装载/运行/写出（§3） | 按决定 |
| C4 | 错误/输出/调试（§5） | 按决定 |
| C5 | CLI 命令/选项/退出码/JSON（§6–§7） | 按决定 |
| C6 | `-execute` 自包含（§8） | 按决定 |

> 确认后本文件升为 **v1.0 已确认**，写入 D11；然后进入 D09（文档产物与语言包）。
