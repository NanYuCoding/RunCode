# D07 宿主面与公共 C ABI

> **状态**：草案 v2.34（2026-12-10）——Environment/Program/Context 分层；**待用户确认**
> **Context 模型**：以 `D35-Context模型.md` 为准；本文 §4 是 API 摘要。
> **上游**：`D01-架构与技术基线.md`、`D02-类型系统.md`、`D03-值与内存模型.md`、`D04-执行模型.md`、`D06-模块与装载.md`、`N01-执行引擎与并发模型.md`
> **下游**：D08 前端 API、D09 文档产物、D10 测试
> **文件名说明**：`D07-库ABI与宿主面.md` 是历史文件名；内容已不含 RC 库 ABI。

> **本文件只定「宿主怎么用 Runner/Compiler」**；不再定「库作者怎么实现 RC 库」。原生库在 D06 的 `#cmd` 绑定中按普通 C ABI 调用。

---

## 0. 一句话

**保留两类 ABI：**

1. **原生 C ABI**：`#cmd` 调系统/第三方 DLL/SO 的机器 ABI；
2. **宿主 C ABI**：`rccore.h` 给宿主嵌入 Runner/Compiler。

**永久取消：** RC 库 ABI（六导出、声明树、`RCLib*`、`RCInvoke` 库导出、`RCHost` 表）。`.rcl` 是编译期源码包，不是运行期 ABI。

**RC 生成的 DLL/SO 导出面：** 只允许顶层自由函数；参数/返回值可为任意类型，布局/所有权由作者告知调用方；导出名默认 `_` 分隔 + `_` 转义（`_`→`__`、`::`→`_`）后再按目标加调用约定修饰，也可由 Compiler/Builder/构建模板选择 qualified/flatten/mangle/map；调用约定由 Builder/模板决定；可移植核心的 `export` 不携带调用约定，显式约定是编译器扩展；类型/对象/模板/方法/运算符不进 C ABI；stdlib 符号由 Builder 策略 `allow/warn/error` 决定。详见 D22 §9。

---

## 1. 边界

| 面 | 形态 |
|---|---|
| Runner/Compiler ↔ 宿主 | C ABI：不透明句柄 + 定宽 POD + `RCValue` + 裸指针 |
| Runner/Compiler ↔ `.rcl` | 编译期源码包；不是 DLL ABI |
| Runner ↔ 原生 DLL | **普通 C ABI**：`LoadLibrary`/`dlopen` + 导出符号；由 RC 封装层 `#cmd` 绑定 |
| 原生 DLL ↔ RC | 不直接交互；封装层负责类型/内存/错误转换 |

- 原生 DLL 不知道 RC；
- **不向原生 DLL/SO 作者提供任何 RC 头文件、SDK、类型别名或构建宏**；
- `rccore.h` 只给宿主/前端嵌入使用，不属于 DLL/SO 作者面；
- 原生 DLL 不包含 RC 头、不导出 `RCLib*`；
- 原生 DLL 不需要声明树/布局自证；
- 原生 DLL 不接收 `RCValue`/`RCHost`（除非作者自己选择普通 C 结构体）；
- 所有跨边界转换在 RC 封装层完成。

## 1.1 DLL/SO 作者面

```text
无 RC 头文件
无 RC SDK
无 RC 类型
无 RC 宏
无 RC 运行时依赖
```

作者只负责：

```text
按自己的语言/工程方式写库
导出普通 C ABI 符号
保持调用约定与符号名可被 #cmd 声明匹配
```

RC 侧负责：

```text
#cmd 声明
参数/返回值转换
生命周期/错误映射
```

---

## 2. 公共头

| 头 | 用途 | 状态 |
|---|---|---|
| `include/rc/rccore.h` | 宿主 C ABI：句柄、错误码、`RCValue`、Context/Program/Compile/Run/Invoke | **保留** |
| `include/rc/rclib_c.h` | 旧 C11 库作者封装 | **删除** |
| `include/rc/rclib.hpp` | 旧 C++11 库作者封装 | **删除** |

规则：

| # | 规则 |
|---|---|
| A1 | 只保留 `rccore.h`；不再有库作者头。 |
| A2 | `rccore.h` 只放 C ABI/POD/不透明句柄；不含 C++ 类型/STL/异常/RTTI/虚表。 |
| A2a | RC 多态对象（含 vptr/typeid）不得进入 C ABI；C ABI 只传不透明句柄/`void*`/POD。 |
| A3 | `RC_ABI_MAJOR`/`RC_ABI_MINOR` 只描述 **Runner/Compiler 宿主 API**，不描述原生 DLL。 |
| A4 | 原生 DLL 没有 RC ABI 版本；封装层负责匹配 DLL 的实际 C 签名。 |
| A4a | RC AOT 产物指针按 target：x86 4B、x64 8B；native 指针按 C 宽度；`.rcs` 不生成 DLL，其 8B 槽由 Runner 在边界转 C 宽度。 |

---

## 3. `RCValue` / 裸指针

`RCValue` 仍是 Runner/Compiler 的宿主调用边界值块；语言指针/引用是裸地址，不再有 `RCRef`：

| 类型 | 大小 | 用途 |
|---|---:|---|
| `RCValue` | 24B | 宿主调用/线程库回调的通用值块 |
| `T*` / `void*` | 8B 语言槽 | 裸目标地址；x64 8B，x86 有效 4B、高 32 位 0 |

规则：

| # | 规则 |
|---|---|
| A5 | `RCValue` 24B 原始块：偏移 0 `type_id`、4 `kind`、8 `lo`、16 `hi`；无 `size` 字段。 |
| A6 | 指针/引用 kind 在 `lo` 存裸地址（x86 零扩展）；`hi` 为 0；**无 `RCRef`、无实例/偏移**。 |
| A7 | 宿主用访问器读写，不直接解引用内部指针；布局冻结在 Runner/Compiler ABI major 1。 |
| A8 | 原生 DLL **不要求**使用 `RCValue`；封装层把它转成普通 C 参数/结构体。 |
| A8a | `limits.*`（递归/栈/帧上限）是 Program 级构建配置，不进入 `RCValue`/DLL ABI；宿主通过编译产物读取，不通过库 ABI 传递。 |

---

## 4. 宿主 API

```text
RCEnvironmentCreate / Destroy / SetRoot
RCEnvironmentCompile / LoadScript
RCProgram*（只读、可共享、引用计数）
RCContextCreate(env, program) / Destroy
RCContextInvoke / Call
RCValue accessors
```

```text
Environment：进程级加载/编译/Program 缓存
Program：.rcs 只读镜像（code/types/constants）
Context：一次顶层调用；拥有 globals/statics/heap/modules/JIT/stack
```

```text
每次顶层调用新建 Context
Context 结束销毁
下一次调用重新新建 Context
```

- 详细签名/生命周期在 D08；
- 宿主 API 是 C ABI；
- 不提供 `RCInvoke` 作为“库导出函数指针”；
- 线程库/网络库作为普通 DLL，通过宿主 API 调 `RCContextInvoke`。
- `RCContext` 不再负责加载/编译/Program 缓存；这些属于 Environment。

---

## 5. 原生 DLL 绑定

### 5.1 普通 C ABI

```c
// math.dll
int add(int a, int b);
```

```text
#cmd 加 "math" 整数 add(整数,整数)
```

- `#cmd` 声明签名；
- 编译器生成 `GetProcAddress("add")` / `dlsym("add")`；
- 调用走 C ABI；
- 封装层把 RC 值转成 `int`；
- 返回值转回 RC 值。

### 5.1a 符号名与 RC 别名

```text
#cmd [RC名] <库来源> [调用约定] 返回类型 导出名(参数...)
```

```text
RC名 可省略
RC名 省略 = 导出名
RC名 ≠ 导出名 = RC 别名
```

```rc
#cmd "foo.dll" STDCALL int add(int, int);
```

```text
RC 名：add
导出名：add
最终符号：按 STDCALL 生成 _add@8
```

```rc
#cmd rc_add "foo.dll" STDCALL int add(int, int);
```

```text
RC 名：rc_add
导出名：add
最终符号：_add@8
```

规则：

```text
RC 名只影响 RC 源码查找
导出名决定 DLL 符号
调用约定命令由编译器预定义
约定决定 ABI，并生成修饰后的完整符号
最终符号必须与 DLL 导出表一致
不先试裸名再试修饰名
缺失 → 运行期错误
```

```text
源码调用 add(1,2) → 绑定 RC 名 add
native 绑定 → _add@8
修饰名不得写回 RC 符号表/调用点
```

导出名两种形式：

```rc
#cmd "foo.dll" int add(int, int);          // 标识符：按 DEFAULT 修饰
#cmd "foo.dll" int "add"(int, int);        // 字符串：精确 add，不修饰
#cmd "foo.dll" STDCALL int "add"(int,int); // 精确 add，ABI=STDCALL
```

```text
省略 CC = DEFAULT ABI
字符串名只决定查找名，不改变 ABI
```

```text
同 RC 名可重载
每个重载独立导出名
不同重载不得共享同一 native 符号
默认值编译期补齐，不进签名
不写 arch，位数由 loader 判定
```

```text
DEFAULT/CDECL/STDCALL/FASTCALL/WIN64/SYSV64
不是语言关键字
```

### 5.1b 架构限制

```text
同一进程只加载同位数原生库
32 位 Runner → x86
64 位 Runner → x64
位数不匹配 → 明确错误
```

- `#cmd` 不写 `arch`；位数由 loader 读 PE/ELF 头判定；
- **不自动跨位数路由**；
- 需要跨位数时由作者提供匹配位数的库，或独立进程服务；
- `#file` 嵌入的库必须匹配 Runner 位数。

### 5.2 不再有

- `RCLibAbi` / `RCLibHead` / `RCLibBind`；
- `RCLibInit` / `RCLibFini` / `RCLibLastError`；
- `RCLibLibrary` / `RCLibrary`；
- 声明文本/树协议；
- 六导出检查；
- `RCInvoke` 库 ABI；
- `RCHost` 表；
- `rclib_c.h` / `rclib.hpp`。

### 5.3 生命周期

| 项 | 责任 |
|---|---|
| DLL 加载 | Runner 的 `#cmd` 绑定/loader |
| 符号解析 | `GetProcAddress`/`dlsym` |
| 初始化 | DLL 自己的 `DllMain`/显式 init 函数；RC 不强制 |
| 每 Context 状态 | 封装层/库自己管理 |
| 堆/句柄/线程 | **原生库自己分配、自己释放**；RC 不追踪、不 `free`；DLL 卸载不清理库内泄漏堆 |
| 卸载 | Context 销毁时；必须确保无活动调用 |
| 线程 | 库自己 join；Runner 不 join |

---

## 6. 跨版本

- Runner/Compiler 宿主 API：`RC_ABI_MAJOR`/`RC_ABI_MINOR`；
- `RCValue` 布局冻结在 major 1；
- 原生 DLL：无 RC ABI；由封装层/Binding 版本保证；
- `.rci`/`.rcs`：D06/D17 容器版本/指纹；
- 不要求原生 DLL 报 RC ABI。

---

## 7. 线程/网络库

- 线程库是普通 DLL，内部可用 `std::thread`/OS 线程；
- 线程入口调 `RCContextInvoke`（宿主 API）；
- 网络库是普通 DLL，内部 socket/事件循环；
- 回调脚本走 `RCContextInvoke`；
- Runner/Compiler 不提供线程/网络 ABI，也不管理其句柄；
- 跨平台：每 OS/arch 一份普通 DLL；RC 封装层按 `#cmd` 选择。

---

## 8. 决策

| # | 决策 |
|---|---|
| Q1 | 取消 RC 库 ABI |
| Q2 | 原生 DLL 是普通 C ABI |
| Q3 | 公共头只保留 `rccore.h` |
| Q4 | 不再有六导出/声明树/`RCLib*`/`RCInvoke` 库 ABI/`RCHost` |
| Q5 | `#cmd` 负责签名/绑定/转换 |
| Q6 | 原生 DLL 不要求 RC 版本；封装层负责兼容 |
| Q7 | 线程/网络库是普通 DLL，用宿主 API 回调 |

---

## 9. 影响

- D01 A24/A26/Q3 已改：1 个头、无库 ABI；
- D06 已删除六导出/声明文本/Init/Fini 相关规则；
- D08 已删除库 ABI 描述；
- D09 DOCS 只从 `.rcl` 读取，不再从 `.rc`/DLL 声明生成；
- D10 已删除库 ABI/声明文本测试，改为普通 C DLL 绑定测试。
