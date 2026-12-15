# D08 前端 API 与 CLI

> **状态**：草案 v0.59（2026-12-15）——root 增加 cache 目录；**待用户确认**
> **Context 模型**：以 `D35-Context模型.md` 为准；旧 `RCContextCompile/LoadScript` 属 Environment，API 重命名待完成。
> **上游**：`D01-架构与技术基线.md`、`D04-执行模型.md`、`D06-库与装载.md`、`D07-库ABI与宿主面.md`、`N01-执行引擎与并发模型.md`
> **下游**：D09 文档产物、D10 测试
> **本文件定「宿主/前端怎么用 Runner/Compiler、CLI 怎么调、退出码/诊断/JSON 怎么统一」**；宿主面在 D07，`.rcl` 格式在 D06。
> **CLI 裁决**：Runner 只消费 `.rcs`；`-run .rc` 由 Builder 调 Compiler 产 temp `.rcs` 再交 Runner；`-debug` 独立入口，不经 `-run`；`-library`、`-static/-dynamic`、`-release/-debug` 见 `D13-语言模板与关键字裁决.md`。

---

## 0. 一句话

**前端只认 `RCRuntimeGetApi` 一个入口拿函数表，其余全是扁平导出；CLI 是这张表的薄封装：`run / build / check / docs / sign / verify / version / help`，产物与退出码唯一、可脚本化、可 JSON。**

---

## 1. 公共 API 形态

| # | 规则 |
|---|---|
| A1 | 唯一必须存在的导出：`const RCApi* RCRuntimeGetApi(uint32_t want_ver)`；`want_ver` 与 `RC_ABI_MAJOR` 不符 → 返回 `NULL`。 |
| A2 | `RCApi` 首字段 `size`，前端先读 `size` 再决定用多少字段；新增函数只追加在尾部。 |
| A3 | 同时保留**扁平导出**（`RCContextCreate` 等），与函数表指向同一实现；禁止两套逻辑。 |
| A4 | 所有内核对象是不透明句柄：`RCCtx*`、`RCProgram*`；前端不得解引用。 |
| A5 | 所有 API 返回 `int32_t` 错误码或指针；错误详情走 `RCContextLastError`；不抛 C++ 异常。 |
| A6 | 公共头 `include/rc/rccore.h` 只放 C 类型；`RCValue`/裸指针也在 `rccore.h`；**没有** `rclib_c.h`/`rclib.hpp` 作者封装头。 |
| A6a | 所有导出函数与 `RCApi` 函数指针统一 `RC_CALL`（x86 `__cdecl`，x64 空）；x86 调用者清栈。 |

**`RCApi` 函数表（当前字段，按顺序；新增只追加）**

| # | 字段 | 对应 |
|---|---|---|
| 1 | `Abi` | `RCRuntimeAbi` |
| 2 | `Init` / `Shutdown` | 进程级 |
| 3 | `CtxCreate` / `CtxDestroy` | 上下文 |
| 4 | `CtxSetRoot` | 上下文 |
| 5 | `CtxCompile` / `CtxLoadScript` / `ProgramFree` | 编译/脚本装载 |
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
    const char* const* include_dirs; // 额外 include 目录（可空）
    uint32_t include_count;
    uint32_t prewarm;           // 0=none,1=verify,2=baseline-all,3=selected,4=background
    const uint32_t* prewarm_functions; // selected 模式：函数索引表
    uint32_t prewarm_count;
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
| A11a | `limits.*`（递归/栈/帧上限）由 ProjectModel 在构建期写入 Program；v1 不提供 Context/Invoke 级覆盖，宿主不通过 ABI 改这些值。 |
| A12 | `root` 决定 `stl/lib/libraries/langs/configs/data/cache/temp`；`rc`/`rcs` 依赖释放目录为 `<root>/temp/core/<pid>_<序号>/`；exe 为 `<exe_dir>/temp/<pid>_<序号>/`。 |
| A13 | 语言包只由根入口 `.rc` 第 1 行 `--lang <id>` 选择；无声明 → canonical；CLI/Context 不提供语言包覆盖；该指令不得出现在 `.rcl`/被包含文件。 |
| A14 | `prewarm`：`none` 懒 JIT；`verify` 只校验；`baseline-all` 装载期编译全部函数；`selected` 只编译 `prewarm_functions`；`background` 后台编译，未完成按需编译。预热不执行用户代码。 |
| A15 | `flags.ALLOW_NATIVE` 只控制原生库/原生依赖；JIT 代码由 Runner 生成，不需要该标志。JIT 缓存校验失败 → 重新编译，不改变语义。 |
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
| A18 | `RCContextInvoke` 每次调用建立临时 JIT 执行状态（内部可复用 TLS），可嵌套；不要求 attach/detach，不提供线程句柄。 |
| A19 | `RCContextDestroy` 要求**没有活动 `RCContextInvoke`**（活动计数 0）；否则 `RC_E_BUSY`。主线程先停 Run、库先 join，再 Destroy；Runner 不 join 库线程。 |
| A20 | Context 拥有类型表/堆/已装载库/Program/全局区；**全部是 Context 级**，不跨 Context 共享；Destroy 逆序释放（D03/D06）。 |
| A20a | Destroy 顺序：关闭入口 → Program → 全局区 → 类型表/名字池/字段表 → 外部表 → 库 Fini（逆序）→ FreeLibrary（逆序）→ 隔离目录 → Context 本体。 |
| A20b | Destroy **只释放内存，不补调用户析构**；正常作用域退出/`delete` 已析构；`exit`/错误路径不展开析构。 |
| A20c | Destroy 过程不提前返回：记录第一个错误，继续释放；返回错误码，但 Context 最终无效。 |
| A20d | native 缓存文件不是 Context 资源，不随 Destroy 删除；隔离目录删除失败留 sweep。 |
| A20e | 销毁后 Context 句柄不可再用；新 `Invoke/Run/Load/Compile` 返回 `RC_E_CONTEXT_DEAD`；二次 Destroy = UB。 |
| A21 | Context 不可复制、不可跨进程传递；裸指针只在创建进程内有效；`RCValue` 可跨线程传递。 |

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
    uint32_t kind;        // 0=library, 1=script
    uint32_t flags;       // STRIP_DEBUG / CHECK_ONLY / ...
} RCCompileOptions;
```

| # | 规则 |
|---|---|
| A25 | `source` 是 UTF-8 文本；`source_name` 用于诊断/行表；失败返回 `NULL`，错误进 Context。 |
| A26 | `kind=library` 的 name/version 属于项目/包层，不写入 `.rcl`；禁止顶层可执行语句；`kind=script` 允许顶层语句，禁止 `export`；源码不再写 `#meta`。 |
| A27 | 编译只依赖 `root`/`include_dirs`/入口首行 `--lang`/宿主符号；不加载 DLL（D07 的声明期查询除外）。 |
| A28 | 编译失败不产出半成品 Program；`Program` 只在全部检查/发码/自检通过后返回。 |
| A28a | `RCProgramFree` 只在没有活动 `Run`/`Invoke` 时调用；Context 销毁会释放其所有 Program。 |
| A29 | 同一 Context 可编译多个 Program；符号表跨程序保留（D04 E67），但 Program 绑定编译它的 Context。 |

### 3.2 装载已构建脚本

```
RCProgram* RCContextLoadScript(RCCtx*, const char* path);
```

| # | 规则 |
|---|---|
| A30 | **没有独立装载 API**：`.rcl` 只能被 `import`/`export import`，由 `RCContextCompile` 在编译期合并（D06 M88–M95）；`.rcl` 不能 run、不能独立装载。 |
| A30a | `LoadScript` 只接受 `.rcs`；按 D06 读容器（不重新编译），装载/校验/重定位后返回 Program；失败返回 NULL。 |
| A31 | 源码 `.rc` 由 `Compile` 编译（其中的 `.rcl` include 在编译期合并）；`.rcs` 由 `LoadScript` 读；两条路径分开。 |
| A32 | `RCProgram` 只读；同一 Program 可反复 Run/Call；不跨 Context。 |

### 3.3 写出产物

```
int32_t RCProgramWrite(RCProgram*, const char* path, uint32_t kind, const RCWriteOptions*);
```

| # | 规则 |
|---|---|
| A33 | `ProgramWrite` 的 `kind` 必须等于 Program 的原始 kind：library→`.rcl`、script→`.rcs`；不匹配 → `RC_E_BAD_KIND`，不落盘。 |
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
| A36 | `Run` 只执行 **script Program**（`.rc` 编译或 `.rcs` LoadScript）；库 Program 没有顶层/入口，`Run` 它 → `RC_E_NO_ENTRY`，库只能用 `Call`。 |
| A36a | `Run` 返回 0 成功、负错误码、或脚本 `exit(n)` → `RC_E_SCRIPT_EXIT`（`n` 进 `exit_code`）。 |
| A37 | `Call` 按导出符号全名调用；`argv/ret` 用 D07 `RCValue`；参数/返回所有权按 D07；`.rcs` 无导出 → `RC_E_NO_EXPORT`。 |
| A38 | `Call` 要求 Program 已装载且符号可解析；未解析 → `RC_E_SYMBOL_UNRESOLVED`。 |
| A38a | `Invoke` 用函数值（D07 `FUNCTION`）调用，可从任意 OS 线程调用；每次调用独立 JIT 状态/错误槽；可嵌套；不要求 attach。库线程执行脚本只走 `Invoke`。 |
| A39 | 运行期错误立即终止（D04 E50）；错误对象含 code/args/span/调用栈；不展开析构。 |
| A40 | 脚本 `exit(n)` 设置 Context 终止标志（`n` 0–255，超出取模），所有活动 Run/Invoke 返回 `RC_E_SCRIPT_EXIT`；不跑析构；CLI/宿主读退出码后终止进程（Runner 不调 `ExitProcess`）。 |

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
| A43 | `SetRoot` 只在没有活动 `Run`/`Invoke` 且未装载任何 RCL/native 库时允许；否则 `RC_E_BAD_STATE`。 |
| A44 | 普通 DLL 按 Context 加载/引用计数；Runner 不调用 RC Init/Fini；库自己的全局状态由库负责；同一 Context 的多个线程可并发调用同一库实例，库必须可重入。 |
| A44a | `TrustNative` 把某个 16B `source_fp` 加入当前 Context 的信任集；只有 `ALLOW_NATIVE` + 该集合命中才执行 native 缓存（D06 M46）。 |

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

### 5.3 调试接口与钩子

```text
RCDebugEvent {
    size
    kind        // INSTR / ENTER / LEAVE / LINE / STOP / ERROR
    pc          // bytecode 指令索引
    func_id
    file_id
    line, column
    frame_depth
}

RCDebugHook(user, const RCDebugEvent*)
```

Debugger 通过 Runner 的调试接口工作：

```text
RCDebugAttach(program)
RCDebugDetach(program)
RCDebugSetBreakpoint(file_id, line)
RCDebugClearBreakpoint(file_id, line)
RCDebugSetStep(mode)        // none / into / over / out
RCDebugPause(program)
RCDebugContinue(program)
RCDebugWaitEvent(timeout)
RCDebugGetFrames()
RCDebugGetLocal(frame, name)
```

| # | 规则 |
|---|---|
| A54 | 事件：指令前/函数进/函数出/行变化/停止/错误；字段含 pc、函数名、源位置、帧深度。 |
| A55 | 钩子在**调用线程**同步触发；不得改栈/重入 Runner；不得在钩子里 `RCContextInvoke`/销毁 Context。 |
| A56 | 钩子不改变执行语义；release 构建不生成调试检查，关闭后零开销。 |
| A57 | Debugger 加载 Runner，并通过 `api_debugger` 使用调试接口；只接受 `-debug` 构建的 `.rcs`（`has_debug=1`）。线程调试语义见 D32。 |
| A57a | 默认 all-stop；`SUSPEND_ALL` / `SUSPEND_EVENT_THREAD` 可配；线程表/safepoint/native 标记按 D32。 |
| A58 | 断点表按 `file_id + line` / bytecode pc 记录；debug JIT 在**语句边界**生成 `debug_check`，命中断点/step 时停；不依赖改写 JIT 代码页。 |
| A59 | step：`into` 下一个语句边界停；`over` 当前帧内下一个语句边界停；`out` 在返回地址/调用者下一语句设临时停点。 |
| A60 | `pause` 设置 Context/Program 级原子停止请求；执行线程在下一个语句边界进入 STOP 并等待；`continue` 唤醒。UI 在调试器线程消费事件，不阻塞执行线程做长任务。 |
| A61 | 暂停时读取栈/局部变量只通过调试接口；变量被优化掉/无位置信息 → `RC_E_NO_DEBUG_INFO` 或明确“不可用”。 |
| A62 | 断点/step 状态属于 Runtime/Program，不写入 JIT 代码缓存；缓存可复用，断点不持久化到 `.rcs`。 |
| A63 | Detach 要求无活动 Invoke（或先停止）；Detach 后清除断点/step/暂停状态。 |

---

## 6. CLI

> **2026-11-17 CLI 裁决**：Runner 只消费 `.rcs`；`-run .rc` 由 Builder 调 Compiler 产 temp `.rcs`；`-debug` 独立入口；`-library`、`-static/-dynamic`、`-release/-debug` 见 `D13`。
> **2026-11-19 调试裁决**：**Debugger 只对 `-debug` 构建的 `.rcs` 生效**；`-release` 构建的 `.rcs` 无 DEBUG 段，拒绝调试（`RC_E_NO_DEBUG_INFO`）。

### 6.1 命令表（唯一）

```
RunCodeCLI run   <file.rc|file.rcs> [options] [-- args...]
RunCodeCLI debug <file.rc|file.rcs> [options] [-- args...]
RunCodeCLI build <file.rc|file.rcl> (-library|-script|-shared|-execute|-normalize) [path] [options]
RunCodeCLI docs  <file.rcl> [--format json|events]
RunCodeCLI sign  <file.rcl> --key <keyfile> [-o <out>]
RunCodeCLI verify <file.rcl> [--key <keyfile>]
RunCodeCLI config <key> [value]
RunCodeCLI config <key> -delete
RunCodeCLI version
RunCodeCLI help [command]
```

| # | 规则 |
|---|---|
| A57 | 命令词**不带前导横线**；`run/build/debug/docs/sign/verify/config/version/help` 是唯一集合；检查走 `build -check`，文档走 `docs`。 |
| A58 | `run` 只接受 `.rc`/`.rcs`；**不接受 `.rcl`**（库只能作为依赖被装载）。 |
| A58a | `run x.rc` = 编译并执行；`run x.rcs` = 按 D06 读容器（不重新编译）并执行；两条路径分开。 |
| A59 | `build` 必须显式给种类：`-library`→`.rcl`、`-script`→`.rcs`、`-shared`→原生 DLL/SO、`-execute`→原生 AOT exe；**不做自动推断**；`-execute` 只接受 script 输入。 |
| A59a | `build` 的输出参数是位置参数；`-check` 必须无输出，其他 kind 缺输出 → 用法错。 |
| A59b | 扩展名规则：`-library`→`.rcl`；`-script`→`.rcs`；`-shared`→Windows `.dll` / Linux `.so`；`-execute`→Windows `.exe` / Linux 无后缀；`-normalize`→`.rc`。 |
| A59c | `-shared`/`-execute` 必须给 `--target`；缺 target → 用法错误；`-library`/`-script`/`-normalize` 不需要 target。 |
| A60 | `build` 的输出是**位置参数**（不是 `-o`）；非 check/normalize 缺输出/多输出 → 用法错；check 不得有输出；normalize 缺输出 → 原地。 |
| A61 | `build ... -check` 只做完整编译检查，不写盘；成功 0，编译错 1，用法错 2。 |
| A61a | `-check` 位置：library/script 在 kind 后；shared/execute 在 `--target <target>` 后；**`-check` 必须是最后一项**。 |
| A61b | `-check` 不得给 path，不得带 `-static/-dynamic/-debug/-release`；shared/execute 只允许 `--target`。 |
| A61c | `-check` 跑完整编译/校验：library/script 到字节码+校验器；shared/execute 到目标 AOT 代码生成/重定位/链接检查；不保留产物。 |
| A91 | `build <src.rc> -normalize [out.rc]`：只做词法归一化；输入/输出都必须是 `.rc`；不做语义检查/编译；不递归 include。 |
| A91a | 无 path → 原地归一化：读原文件、写同目录临时文件、fsync、rename 覆盖；失败不破坏原文件；无变化不写盘、不改 mtime。 |
| A91b | 归一化只改：关键字别名→canonical、全角运算符→ASCII、doc tag→canonical、入口 `--lang` 行；保留标识符/字符串/注释/缩进/换行/权限。 |
| A91c | 写回前检查大小/mtime/hash；外部修改 → 放弃写入并报错；只读/无权限 → 错误；默认不备份，`--backup` 才生成 `.bak`。 |
| A62 | `docs <file.rcl> [--format json|events]`：只读 `.rcl` 源码注释；不生成文件、不编译；`.rci` 无 DOCS。 |
| A62a | `.rcl` 必须先通过格式/校验器；失败不输出，不读 `.rc`。 |
| A62b | `--format json`：完整 JSON 文档树，写 stdout；`--format events`：NDJSON 增量事件，写 stdout。 |
| A62c | Desktop 编辑场景先由 Builder 产 `.rcl`，再 `docs lib.rcl --format events`；不直接读 `.rc`。 |
| A62d | docs 不签名；签名走独立 `sign` 命令；`--sign` 不是 docs 选项。 |
| A62e | `json` 是完整树；`events` 是增量事件（begin/decl/param/returns/doc/alias/end），适合 Desktop 局部刷新。 |
| A63 | `sign/verify` 只接受 `.rcl`；密钥不落盘到产物；签名格式**待定**（detached，D21 未定义）。 |
| A64 | 不提供 `-c/-t/-e` 短选项；所有选项英文长名、双横线（`-library` 等种类开关是唯一单横线例外）。 |
| A65 | 不提供 REPL/selftest 子命令：REPL 属前端产品（Desktop/Reader），selftest 属 D10 构建期目标。 |

### 6.1a 配置命令

全局：

```text
RunCodeCLI config <key>
RunCodeCLI config <key> <value>
RunCodeCLI config <key> -delete
```

分支：

```text
RunCodeCLI run config <key> ...
RunCodeCLI build config <key> ...
RunCodeCLI debug config <key> ...
```

| # | 规则 |
|---|---|
| A65a | 全局 `config` 只读写 `configs/cli.json`；不提供 `--branch`。 |
| A65b | `run config` → `configs/runner.json`；`build config` → `configs/builder.json`；`debug config` → `configs/debugger.json`；不提供 `--global`。 |
| A65c | 分支只覆盖自己写明的 key；缺失继承 `cli.json`/默认；删除 key 即取消覆盖。 |
| A65d | 读默认返回有效合并值；`--raw` 只读目标文件原值。 |
| A65e | 写/删原子操作：临时文件 + fsync + rename；失败不破坏原文件。 |
| A65f | key 路径：成员用 `.`，数组用 `[n]`；`[]` 表示追加。 |
| A65g | 写值类型推断：`true/false`、整数、小数、字符串；数组/对象不通过 CLI 整体写。 |
| A65h | 优先级：默认 < `cli.json` < 分支 json < CLI 显式参数。 |
| A65i | `--config <file>` 替换全局配置文件；与 `config` 子命令语义不同。 |

### 6.2 选项

| 选项 | 作用 |
|---|---|
| `--target <target>` | `build -execute`/`-shared` 目标：`win-x86`/`win-x64`/`linux-x86`/`linux-x64`；决定格式/位数/后缀 |
| `--root <dir>` | 核心根（stl/lib/libraries/langs/configs/data/cache/temp） |
| `--config <file>` | 替换全局配置文件；与 `config` 子命令不同 |
| `--raw` | `config` 读取目标文件原值，不合并 |
| `--include <dir>` | 额外 include 目录（可重复） |
| `--prewarm none|verify|baseline-all|selected|background` | Runner JIT 预热模式；默认 none |
| `--allow-native` | 允许原生库/原生依赖（默认否；不影响 JIT） |
| `--trust-native <fp>` | 追加信任的 16B source_fp（十六进制） |
| `--strip-debug` | 写产物时剥离 DEBUG |
| `--json` | 诊断/结果输出 JSON（§6.3） |
| `--quiet` / `--verbose` | 输出级别（互斥） |
| `--color auto|always|never` | 彩色输出 |
| `--key <file>` | sign/verify 的 HMAC 密钥 |
| `-o <file>` | sign 输出；docs 不用 `-o`，输出走位置 path 或 stdout |
| `--format json|events` | docs 输出视图；默认 `json` |
| `--backup` | `-normalize` 原位写前生成 `.bak` |
| `-check` | 只检查可编译性；必须是最后一项；不得给 path |
| `--` | 其后全部作为脚本变参 |

| # | 规则 |
|---|---|
| A66 | 选项解析：双横线长名；`--opt=value` 与 `--opt value` 都接受；未知选项 → 退出 2。 |
| A67a | `--target` 只对 `build -execute`/`-shared` 有效；`-library`/`-script` 给 target 只作诊断；`run/check` 给 target → 退出 2。 |
| A67c | **不提供跨位数代理**：产物只带匹配位数的原生库；跨位数由作者提供独立服务。 |
| A67 | `--root` 必须在编译/装载前给；运行中改 → 退出 2。 |
| A68 | `--json` 时 stdout 只输出最终 JSON；脚本 stdout/stderr 被捕获进 JSON 的 `stdout`/`stderr` 字段（字符串），不写原始字节；人类日志走 stderr。 |
| A68a | `build lib.rcl -docs`：无 path 时 stdout 是 UTF-8 JSON 文档树；`--format events` 是 NDJSON；失败只写 stderr，不写半截正文。 |
| A69 | `--quiet` 抑制进度/提示，不抑制错误；`--verbose` 打阶段/计时。 |

### 6.3 JSON 输出

```json
{"ok":true,"command":"run","exit_code":0,"engine":"jit","elapsed_ms":12}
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

## 8. `-execute` 原生 AOT 产物

| # | 规则 |
|---|---|
| A78 | `build <src> -execute <out>` 产出**原生可执行体**（Windows PE / Linux ELF）：源码/typed IR → native x64/x86 → object → 链接 runtime → exe。**真 AOT**：产物是可执行机器码，不是把 JIT 和 `.rcs` 打包。 |
| A79 | `-execute` 是**纯 AOT**：不嵌入 JIT/解释器，不做逐 opcode 分派，不靠运行时解释；入口 = **`main` + 全局初始化**；退出码/错误走原生 runtime。 |
| A80 | 每 target 一份（`win-x86`/`win-x64`/`linux-x86`/`linux-x64`），不跨 OS/arch；外部 `#cmd` DLL/SO 仍按 target 动态加载。 |
| A81 | AOT 不支持的构造/未解析符号/无 native 后端 → **编译期拒绝**，不回退 JIT。 |
| A82 | 签名/指纹覆盖原生代码 + 数据；调试信息可选；入口/重定位/栈展开由链接器与 runtime 负责。 |
| A83 | `.rcs` 是**可移植 JIT 字节码**：`run .rcs` 由 Runner JIT 成本机码执行；`-execute` 是独立 AOT 产物，不是 `.rcs` 内嵌。 |
| A84 | 发行版只带与 Runner 匹配位数的原生库；**不提供跨位数代理**；跨位数由作者提供匹配库或独立进程服务。 |
| A84a | 单文件 `-execute` 只打包自身位数可加载的库；不得内嵌另一位数代理。 |
| A84b | 位数由 loader 读 PE/ELF 头判定；不匹配 → 明确错误。 |
| A83a | `-execute` **不链接 `.lib`、不内置静态库**；外部 native 依赖随 exe 放 DLL/SO；AOT 产物本身包含程序代码+runtime。 |
| A83b | `-shared` 产出**原生 AOT 共享库**：Windows `.dll` / Linux `.so`；不是 `.rcl` 改名，不是 JIT/VM 包装，也不是 `.rcs` 内嵌。 |
| A83c | `-shared` 输入为 `.rc` 库源码或 `.rcl`；**禁止 RC `main`**；禁止顶层执行语句；只导出 `export` 的 C ABI 函数；输入 `.rcl` 时也必须先 AOT 成机器码，运行期不解释字节码。 |
| A83d | `-shared` 必须给 `--target`；每 target 一份，不跨 OS/arch。 |
| A83e | `-shared` 与 `-script`/`-execute` 互斥；标准库不再有 `-standard` 构建。 |
| A83f | `-shared` 的导出面不要求 RC 库 ABI；导出函数必须是 C ABI 可调用；x86 调用约定明确，x64 统一。 |
| A83g | `-shared` 支持 `-release/-debug`；`-static/-dynamic` 只影响原生依赖/CRT，不改变 DLL/SO 本质。 |
| A90 | `-debug <src.rc>` 由 Builder 以 `-debug` 构建临时 `.rcs`；`-debug <file.rcs>` 要求该 `.rcs` 带 DEBUG 段；release `.rcs` → `RC_E_NO_DEBUG_INFO`。 |
| A90a | Runner 可运行 debug/release `.rcs`；Debugger 只接受 debug `.rcs`。AOT 的 debug/release 不经过 Debugger，使用目标平台调试信息。 |
| A90b | Desktop 按产物选择调试路径：`.rcs` → RCDebugger；AOT exe/dll/so → 平台调试器（PDB/DWARF）。两条路径互斥，不统一 attach 同一进程。 |
| A90c | 不承诺“RC + 原生全链路栈”：`.rcs` 调原生库时，RCDebugger 只显示 RC 侧；原生帧由原生调试器负责。需要全链路时另建 DebugSession，不属于本设计。 |
| A90d | 未捕获异常 → `RC_E_UNCAUGHT`；finally 内异常 → `RC_E_EXCEPTION_IN_FINALLY`；析构内异常 → `RC_E_EXCEPTION_IN_DTOR`；不 abort 进程，Context 保持可用。 |
| A83h | `-shared`/`-execute` 产物**不得包含 JIT/VM、字节码分派循环或 `.rcs`/`.rcl` 载荷**；所有 RC 函数必须编译为 native code。 |
| A83i | 无 native 后端、未支持构造、未解析符号 → **编译期错误**；禁止回退 JIT/VM、禁止“先打包再解释”。 |
| A83j | 性能门槛：`-shared`/`-execute` 必须达到 native 级；D10 G9 以 AOT 门槛验收，不得以 JIT 性能作为达标线。 |
| A83k | `-shared` **不注入、不保留任何固定 RC 初始化/清理导出名**；导出面只有用户 `export` 的 C ABI 函数，名称任意。 |
| A83n | `#cmd` 是外部导入声明，**不能 export**；`export #cmd` 非法。要暴露原生函数，必须写 RC 固定签名包装函数并 `export` 该包装。 |
| A83l | `DllMain`/ELF init 仍只做 POD；RC 不在加载器入口自动跑全局构造。 |
| A83m | 需要初始化的库由作者自己导出任意名称的 init 函数，由宿主调用；调用顺序/幂等/线程安全由作者与宿主约定，RC 不规定。 |

---

## 9. 安全与并发

| # | 规则 |
|---|---|
| A84 | 任意线程可 `Invoke`（D12）；CLI 主线程单线程；线程库自己创建/join；Runner 不提供 attach/detach。 |
| A85 | `--allow-native` 默认关，只控制原生库/原生依赖；JIT 代码由 Runner 生成，不走该开关；签名/信任策略见 D06。 |
| A86 | 路径白名单：RCL/native 库只在 root 的子目录；`..`/绝对路径拒绝（D06 M55）。 |
| A87 | 回调不得重入；API 重入返回 `RC_E_BUSY`，不阻塞。 |

---

## 10. 决策表（本稿已定，待你确认）

| # | 问题 | 选项 | 决定 |
|---|---|---|---|
| Q1 | API 入口 | A 函数表 + 扁平导出；B 只有扁平；C 只有表 | **A**：`RCRuntimeGetApi` + 同名扁平 |
| Q2 | Context 并发 | A 任意线程 Invoke/每调用 JIT 状态；B attach/detach；C 全局锁 | **A**：D12 |
| Q3 | 编译/运行分离 | A Program 只读、可反复运行；B 每次重编；C 进程级缓存 | **A**：D04 E65 |
| Q4 | 脚本/库接受面 | A `run` 只 .rc/.rcs；B 也 .rcl；C 只 .rc | **A**：库只作依赖 |
| Q5 | build 种类 | A `-library/-script/-shared/-execute` 显式；B 自动推断；C 只 .rcl | **A**：显式、单横线 |
| Q6 | build 输出 | A 位置参数；B `-o`；C 固定目录 | **A**：位置参数 |
| Q7 | 退出码 | A 0/1/2/3/130 + 脚本透出；B 全 0/1；C 自定义 | **A**：A73 说明碰撞 |
| Q8 | JSON | A 支持 `--json`；B 不支持；C 只 JSON | **A**：脚本化/CI |
| Q9 | JIT 预热 | A `none/verify/baseline-all/selected/background`；B 只 none；C 全量 | **A**：默认 none |
| Q10 | JIT 代码缓存 | A 默认开、校验失败重编译；B 默认关；C 禁止 | **A**：D06 M43–M47 |
| Q11 | docs | A `.rcl` 源码注释；B 只 `.rc`；C 不输出 | **A**：D09 |
| Q12 | sign/verify | A `.rcl`；B 不做；C 只外部工具 | **A**：`.rcl`；签名格式待定 |
| Q13 | `-execute` | A 原生 AOT exe；B 不做；C 依赖外部打包器 | **A**：A78–A83；只接受 script |
| Q13a | `-shared` | A 原生 DLL/SO；B 打包 `.rcl`；C 不做 | **A**：A83b–A83g；AOT 共享库 |
| Q14 | REPL | A 不在 CLI；B 内置；C 独立 exe | **A**：前端产品职责 |
| Q15 | selftest | A 不在 CLI；B 内置；C 隐藏命令 | **A**：D10 构建期 |
| Q16 | 语言包 | A 入口首行 `--lang`；B 自动；C 不支持 | **A**：只影响词法，无 CLI/Context 覆盖 |
| Q17 | 错误对象 | A 码+参数+位置+栈；B 只有文本；C 只有码 | **A**：D07/D04 |
| Q18 | 回调线程 | A 调用线程同步；B 后台线程；C 可重入 | **A**：D12 |
| Q19 | API 版本 | A 主/次 + size；B 每次主版本；C 不版本化 | **A**：A1–A3 |
| Q20 | 路径安全 | A root 白名单；B 任意；C 沙箱 | **A**：D06 M55 |
| Q21 | `--` 脚本参数 | A 其后全给变参；B 不支持；C 只能字符串 | **A**：与 `...` 对齐 |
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
| C6 | `-execute` 原生 AOT（§8） | 按决定 |

> 确认后本文件升为 **v1.0 已确认**，写入 D11；然后进入 D09（文档产物与语言包）。
