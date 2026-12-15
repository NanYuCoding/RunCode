# C · ABI 与扩展面审计（Phase 0）

> **范围**：`Core/30-ABI与扩展.md`（4480 行，一级标题 §0–§12 + 附录 0/A/B/C/D/E/F 全读）、`Core/sdk/`（`rcbinary.h`、`rccore.h` 2463 行、`author/rccore.h` 756 行、`author/rclib.h`、`author/rclib.hpp` 225 行、`rclib_v3_impl.h`）、`src/proto_abi.h`、`src/proto_coreabi.h`、`src/rclib_v3_impl.c` 公开面、`src/rc_loader.c` 的装载路径、`examples/lib-author/`（README、checks/README、demo_lib.c 177 行、demo_lib.cpp 174 行、spec_reference.txt）、`examples/树协议.md`。
> **方法**：只读；以**代码为准**核对文档（文档 §2/§3 大面积停留在已退役模型）。未改源码，未运行 build/verify。
> **受众**：D07《库 ABI 与宿主面》的输入。D00 G1 已定「不承诺兼容旧库 ABI」，故本文只区分「必须保住的语义」与「可以丢掉的实现」。

## 0. 结论先行

1. **当前导出面是六个名字，不是文档写的三个**：`RCLibraryHead / Bind / Resolve / Init / Destroy / LastError`（`rc_loader.c:297-302`）。文档 §2.1 的 `RCLibraryGetHeader/GetLayout/Build` 与附录 C.1 已整体退役，但正文没删——按文档写库会造出装载器**读不到**的库。
2. **声明面是纯文本（树协议 v1），且只有两段**：Head 段 + Body 段，装载器唯一拼接点 `a1_text_join`（`rc_loader.c:254`）。跨 DLL 结构体只剩 `RCSlot / RCInvoke / RCCoreHost / RC_VALUE_*`（`sdk/rcbinary.h`，113 行）。
3. **实现面是「按名取址」**：`RCLibraryResolve(全限定名|签名)` 返回 `const void*`，建表期逐个校验「声明了必须有实现」（`rc_abi.c:5015`，报文 `declared but not implemented`）。
4. **类型注册的布局不在文本里**：作者只写结构（字段名/类型/顺序/继承），size/align/offset 由核心推算；库侧只能用 `static_assert` 自证。
5. **RCSlot 废除对作者面的直接影响可以接近零**（它是 §9.1 的不透明指针），真正要重设计的是**值语义的七条通道**（§3）与**失效/所有权**的表达方式。

## 1. 当前 ABI 的导出面

### 1.1 库导出名（一套，六个；改一个名字 = 造一个装载器读不了的库）

| 导出 | 必需 | 签名（`extern "C"`） | 语义 |
|---|---|---|---|
| `RCLibraryHead` | ✅ | `const char* (void)` | Head 段文本（ABI/META/DEPENDENCYS），UTF-8、NUL 结尾 |
| `RCLibraryBind` | ✅ | `const char* (void)` | Body 段文本（成员树），UTF-8、NUL 结尾 |
| `RCLibraryResolve` | ✅ | `const void* (const char*)` | 全限定名（或签名形）→ 实现地址；未知名 `NULL` |
| `RCLibraryInit` | ✅ | `int32_t (const void* host)` | 收 `RCCoreHost*`；非 0 = 装载失败 |
| `RCLibraryDestroy` | ✅ | `int32_t (void)` | 卸载前调用；**恒返回 0**（不吐历史错误） |
| `RCLibraryLastError` | ❌ | `const char* (void)` | 失败自述；只在 Init/Bind 失败时被问一次；无错回空串 |

生成方式：作者末尾写一行 `RCLIB_EXPORTS()`（C++ 下自动 `extern "C"`），宏同时落地 `RCErrorCode / RCCoreHostTable / RCArena / 静态 decl+inv`（`sdk/author/rccore.h:665-721`）。旧六名（`RCLibrarySpec / rc_bind / rc_bytes / RCLibraryFini / rc_last_error`）在 sdk 层已无声明——但 `examples/lib-author/README.md:232-291` 与 `rccore.h` 的 §6.5 注释仍写着它们，属**文档债**（§2.4）。

### 1.2 调用约定（唯一出处 `sdk/rcbinary.h:64`）

```c
typedef int32_t (*RCInvoke)(RCSlot* self, const RCSlot* const* argv, int32_t argc, RCSlot* ret);
```

- `self` = 方法/运算符的接收者；自由函数 `NULL`；**借用**（不得存起来）。签名里**不含 self**（`30 §4.5.1 M1-M4`）。
- `argv` = 只读借用数组，长度 `argc`；**缺省参数在编译期补齐**（Y8），实现侧 `argc` 恒为完整形参数。变参场景下多余实参**打包成一个数组槽**放在 `argv` 末尾，`argc` 是槽数（`30 §4.8.3 W3`）。
- `ret` 由**核心**提供、库负责写；`void` 也照样给槽（`30 §4.5.1 R1`）。记录返回值由调用点在实参**之下**先造全零记录槽再传（WP30）。
- 返回 `0` = 成功、非 0 = 本次调用失败；库的码由 `OP_CALLEXT` 原样回调用点。**库与宿主共用同一签名**，无第二套、无强转（`rcbinary.h` 与 `proto_abi.h` 同源）。

### 1.3 类型注册（三段：文本 → 核心表 → 编译器符号表）

1. 库**不填任何跨边界结构体**：`proto_coreabi.h` 的 `RC*Spec` 已降为核心内部（`core_builder.c` / `rc_abi.c` 专用），文件头明写「A2 之后不再是 ABI」。
2. 装载器：`a1_probe`（查六导出）→ `a1_text_join` → `RCProto_AbiHold`（表由核心长期持有，条目字符串借用表内 arena）→ `RCProto_AbiBuildIntoSpec(builder, spec, bind, bytes)`。
3. 建表期逐条校验：`F` 无 Resolve → `declared but not implemented`（`rc_abi.c:5015`）；`MT/OP` 同（`4576/4643`）；变量访问器（`GV`）同（`4764`）。**没有「声明了、运行时再说」的路径**。
4. 布局：标量叶表由核心给（char1/short2/int4/bool1/long8/float4/double8）；`TYPE/OBJECT` 的成员 offset 按各自 align 累加、总 size 按最大 align 取整；空记录 1/1；**文本里永远没有 SIZE/ALIGN**（`examples/树协议.md §3.3.1`）。
5. 编译器侧：`RCProto_AbiSymAt` 交出可导入面（FUNCTION/CONSTANT/ENUM/MEMBER + 对象面 OBJECT/METHOD/OPERATOR/PARAMETER + `RC_ABI_SYM_FIELD=1001` 字段），`#include "x.dll"` 由 `RCProto_LibApi` 一次取全（`proto_abi.h:183-255`）。`G`（变量）与 `O/MT/OP` 的对象实例化仍是债（README §7.2/Y5-2）。

### 1.4 声明文本：树协议 v1（唯一格式）

- 词法：Tab 缩进（1 Tab = 1 层）、键 ASCII 大写、键值 1 个 Tab、字符串双引号单行、引号外禁止空格、**未知键报错**、子节点顺序固定、`DOC` 永远最后、产物无注释。
- Head：`HEAD{ABI{VERSION=1} META{NAME,VERSION,AUTHOR?,LICENSE?,DESCRIPTION?} DEPENDENCYS{DEPENDENCY*}}`。
- Body：`BODY` **就是根命名空间**，成员直接挂；只有 `NAMESPACE` 下才发 `MEMBERS`。成员节点 = NAMESPACE/FUNCTION/TYPE/OBJECT/ENUM/VARIABLE/CONSTANT/OPERATOR；`CONSTRUCTOR` 没有 NAME（按出现顺序）、`DESTRUCTOR` 只有 DOC。
- 三个「双重身份」键按父节点判定：`TYPE`（类型表达式 vs 类型声明）、`BASE`（标量底座 vs 继承容器）、`OBJECT`（基类全名 vs 对象声明）。
- `DEPENDENCY` 四形态：`名` / `>=主.次` / `=主.次` / `#<32 hex>`；版本限定与指纹**互斥**；同名同限定符重复即报错。
- 值字面量 JSON 式（null/nullptr/true/false/数字/字符串/`{k:v}`/`[...]`，嵌套 ≤32）；**记录/数组字面量不能跨库 ABI**——只是解析期合法，建表期被拒（`a record/array literal cannot cross the library ABI`），所以常量槽与默认值槽只承载标量与文本。

### 1.5 库生命周期（两条，不能混）

| | 编译期查询（`#include "x.dll"`） | 运行期装载 |
|---|---|---|
| 入口 | `RCProto_LibApi / RCProto_LibExportsLoad`（`rc_loader.c:3010+`） | `lib_load`（`rc_loader.c:1590+`） |
| 干了什么 | LoadLibrary → probe → parse → BuildInto（**会逐条调 Resolve**）→ 取 FUNCTION 名 → **FreeLibrary** | probe → `abi_accept`（库 ≤ 核心）→ AbiHold → 容量协商 → `RC-LIB` 身份指纹 → builder → BuildInto → register_items → **`RCLibraryInit(host)`** |
| host 表 | ❌ 不给 | ✅ `RCProto_HostTable()` |
| 卸载 | 立即 | 常驻（注册表里的名字指向库静态数据）；只在 graph 卸载时 `lib_dtor` |

不变式：**声明与实现的全部校验都在建表期、Init 之前完成**；Init 失败 = 装载失败（-107，带库名+返回码+自述）；`DllMain`/C++ 静态构造里禁止调任何 ABI（`30 §2.2 H5`）。隔离：运行期把 dll 复制成唯一文件名再加载（L2），卸载时删副本，静态数据段因此独立；原始路径另表记录，供 `RCPathGet` 不受副本影响。

### 1.6 错误码通道（三层，别合并）

| 层 | 载体 | 谁写 | 形状 |
|---|---|---|---|
| 调用返回码 | `RCInvoke` 的 `int32_t` | 库 | `0` 成功；负/非 0 = 本次调用失败，VM 原样回调用点 |
| 库自述 | `RCLibraryLastError()`（可选） | 库 | 只在 Init/Bind 失败时问一次；`NULL`/空串 = 无话可说 |
| 装载器分类 | `err_id` + canonical 模板 + 参数 | 核心 | `RC_LD_INIT_FAILED=1171` / `INIT_NO_REASON=1172` / `UNKNOWN_CAP=1175` / `DECL_REJECTED=1179`；负码 `-102/-107/-108/-109/-111` |

- 库级 `RCErrorCode` 是 **TU 全局、第一个错误胜出**：`RCLibraryInit` 宏先 `RCErrorReset()` 再调作者函数，返回 `RCError()`；`RCLibraryDestroy` 恒返回 0（历史错误只走 LastError）。
- 注册期错误段 **-20…-35** 表示"库在登记描述符时就被拒了"，文案走**自由文本通道**（不塞 64 字节参数格），其余返回码走 `library init failed: <库> (init returned <码>): <自述>` 定长模板。
- 运行期**不累积**：出错即返回码；原因经核心错误 id 渲染（宿主自己渲染，核心不翻译）。

### 1.7 服务面：`RCCoreHost`（核心 → 库，17 条）

`{ abi, entry_count, alloc, dealloc, slot_kind, get_{i64,f64,bool,text,ptr}, set_{i64,f64,bool,text,ptr}, array_count, array_at, array_push, slot_type_id }`（`rcbinary.h:71-99`，`RC_HOST_ENTRIES=17`）。

- **字段序即契约**，只能尾部追加；旧库按自身 `entry_count` 只读前缀；库自己判够不够（demo 要 9，`demo_lib.c:164`）。
- 库**不链接核心 DLL**，只用这张表（`examples` 用 `nm` 证明无 `librccore` 依赖）。因此核心 API 的 `RCValueGet/Set` 那套带结构体的入口**不是**库作者面。
- `array_at` 同时是**记录字段**入口（记录与数组共用「元素/字段各是一个槽」），库方法读写接收者字段不占表条目（`rc_abi.c:5104-5126`）。

## 2. 库作者面（C 与 C++）的实际形状

### 2.1 作者要写的六件事

1. `#include "rclib.h"`（C，转手 `sdk/author/rccore.h`）或 `"rclib.hpp"`（C++，另加 `RCValue` 重载与 `rc::RCLibrary`）；两者都只经 `rccore.h → ../rcbinary.h` 看见二进制契约。
2. `RCLibHead`：填 `meta.name/version`（必需）+ author/license/description（可选）+ `dependencys`。
3. `RCLibBind`：用**静态描述符树**（`RCA*` 结构体常量）+ `RCValue(...)` 装箱 + `RCArray(...)` 拼集合 + 各自 `.parent` 指针（短名，全名由 binder 按层级拼）。`own()` 记账（demo 12 格）保证集合在 Destroy 时释放。
4. 实现函数：`RCInvoke` 签名；读/写值只走 `h->get_*/set_*`；方法用 `h->array_at(self, i)` 拿字段槽。
5. `RCLibInit`：`h->abi == RC_ABI_MAJOR`、`h->entry_count >= 自己用到的最大条目`，失败 `RCErrorSet(-xx)`。
6. `RCLibDestroy` + 末尾 `RCLIB_EXPORTS()`。

**没有注册调用序列**：声明是数据，绑定是取址；深拷贝在 `RCLibAddMember_` 建树时完成，所以作者可以在 `RCLibBind` 里用栈上临时对象（`checks/deepcopy.c` 建完即 `memset 0xAA` 仍逐字节正确）。

### 2.2 C 与 C++ 的实际差异（只有形状，没有语义）

| 项 | C（`demo_lib.c`） | C++（`demo_lib.cpp`） |
|---|---|---|
| 作者函数签名 | `RCLibHead(RCLibLibrary*)` | `RCLibHead(RCLibLibrary&)`，由 `RC_LIBREF_` / `RC_LIB_ATTACH_` 拉平 |
| 值装箱 | `RCValue(x)` = `_Generic` 派发到 `RCValueI64/F64/Str/...` | `RCValue(x)` 真重载（`rclib.hpp:96-124`） |
| 集合 | `RCArray(...)` 复合字面量 + `sizeof` 计数 | `RCArray(...)` → `RCArrayOf({...})`（`malloc` 同一实现） |
| 描述符 | 静态结构体 + 位置初始化 | 同名字段、同名结构体 |
| 声明文本产物 | —— | **与 C 侧逐字节相同**（本仓冻结锚：`build_example.sh` 三指纹、checks 的 C/C++ 对照） |

C++ 侧还有 `rc::RCMemory`（RAII 掩码/回滚）与查表缓存（`unordered_map`，只作实现细节）。**封装层只改形状不改语义**（`30 §0.2 H3`）。

### 2.3 稳定契约 vs 可自由重排

| 冻结（改了就是主版本变更 / 装载器立刻坏） | 可重排（只影响作者源码兼容） |
|---|---|
| 六个导出名与签名；`extern "C"` | `RCA*` / `RCLib*` 结构体的字段顺序与命名 |
| `RCInvoke` 签名与 `self/argv/argc/ret` 的所有权 | `RCValue`/`RCArray` 宏的实现（`_Generic` ↔ 重载 ↔ 函数） |
| `RCCoreHost` 字段序、`RC_HOST_ENTRIES`、`abi`/`entry_count` 语义 | 作者函数个数（四 → N）、`RCLibLibrary` 是否纯数据 |
| `RC_ABI_MAJOR=1`；树协议 `ABI/VERSION=1` 与全部节点名/顺序 | binder 内部（发射器、索引表、arena 容量） |
| 全名拼接（`::`；`<对象全名>::<成员>`；构造 `/序号`；析构 `~名`） | 文档/诊断文案（id + 模板不变即可） |
| 符号索引键（签名形 `int top::add(int,int)`） | 作者面 arena 的块大小与扩容策略 |
| 「声明了必须有实现」在**建表期**报错 | 声明树遍历实现、深拷贝实现 |
| 深拷贝即建树；C/C++ 文本逐字节相同 | —— |

### 2.4 作者面现状债（文档与实现分叉，直接影响 D07 选材）

1. `30 §2.1/§3/§4.5/§7.3/附录 B/C/D` 仍写「三个导出 + `RC*Spec` 结构体 + 布局自证文本」；§2.5 有退役横幅，但 §2.1/§3/附录 C.1 没有——**按它们实现会得到装载器读不了的库**。
2. `examples/lib-author/README.md §3/§4` 仍写 `rc_bind`、`rc_last_error`、`RCLibraryInit(const RCCoreHost*)`：与六导出、`const void*`、`RCLibraryLastError` 不符（examples 是冻结锚，改它要同步 verify 行数/哈希）。
3. `README §11` 描述 Y4 的 `RCCreateXxx + lib.bind()` 形状（已整体删除）；`checks/README` 已声明"三套形状只留一套"。
4. **CAP 是死通道**：`proto_abi.h` 的 `RCProto_AbiCap*`、`rc_loader.c` 的 `caps_accept`、`RC_LD_UNKNOWN_CAP=-108` 都在，但树协议没有 `CAP` 节点、解析器从不产生 `CAP` 声明条目 → 永远不会触发。
5. `30 §9.8 G5 / §5.4 Q6` 说"回调内运行期错误立即终止程序"，实现是**返回码原样回传**——两种口径必须裁决一个。
6. `30 §4.5.1 P4`（"非必填只能尾部连续省略"）已被 Y8 推翻（默认值任意位置 + `f(,5)` 空位），正文与 `proto_coreabi.h:29-30` 注释都还写旧口径。
7. 记录返回值只通了**库函数**（调用点造槽）；库方法/运算符未做（蹦床路径）；跨 `.rcm` 模块调用记录返回值不持久化 `ret_rec`。
8. 对象面残缺：库对象之间无继承链、脚本继承库对象报 1278、`self` 已由 `OP_CALLEXT_SELF=0x33` 交付。

## 3. 因 RCSlot 废除而必须重设计的部分

现状（`src/rc_vm.c:28-44`）：`RCSlot` 是胖结构体（14 个字段），内联 `kind/gen/i32/i64/f32/f64/text+len+cap/elems+count+cap/type_id/own`，单段池 + 代际（注释自认是"31 的分段池简化版"）。作者面只经 `RCInvoke` 与 17 条 host 函数触碰它 —— **所以签名可以不变，变的是每条通道的语义表达能力**。

| 通道 | 现在靠什么表达 | 废除后必须重新回答 |
|---|---|---|
| 实参 | `const RCSlot* const* + argc` | 位置与只读性怎么保证；变参打包成数组槽是否保留 |
| 返回值 | 核心提供的可写 `RCSlot*` | 谁分配、`void` 怎么表示、写错类型谁报错 |
| 文本 | `get_text(buf,cap,&len)` + 内部 `char*+len` | 长度是否继续显式；借用/拥有怎么区分 |
| 数组 | `array_count/array_at/array_push`，元素是槽指针 | 元素同构假设、连续缓冲诉求、增长后失效 |
| 对象/方法/运算符 | 声明条目 + Resolve 实现 + 编译期蹦床 + `array_at(self,i)` | 对象模型是否仍是"命名字段序列 + 方法表" |
| self | `RCSlot* self`（三态） | 值语义/引用语义、借用、字段绝对下标 |
| 回调 | `RCFuncValue{slot,gen}` + `RCValueCall` + `RCValueBox` | 句柄失效检测、跨上下文、重入 |

### 3.1 实参（argv/argc）

必须保住：第 i 个形参 = `argv[i]`；`argc` == 形参数（默认值已补齐）；元素**只读借用**（库写它应失败而非静默改）；变参把多余实参打包为一个数组槽放末尾（否则标准库的 `argv/argc` 签名无载体）。
选项：**A** 保留 `const Value* const* + int32_t`（迁移最省，C 侧天然）；**B** 传 `(ptr, count)` 的 POD 视图结构（一个参数，跨语言友好）；**C** C++ `span`（**不能**作为 ABI：布局随 STL 变）。影响：B 改所有实现签名但不改语义；C 只能作库内包装。

### 3.2 返回值（ret）

必须保住：核心提供、库写、调用点读；`void` 也有槽（或等价的"无返回值"显式约定）；**写错类型必须报错**（现状靠槽的 kind 与声明类型对不上就失败）；记录返回值只有"调用点先造全零记录、库逐字段填"这一个拷贝点（WP30，零新操作码）。
选项：**A** 保留 `Value* ret` 出参；**B** 返回 `Result`（错误码 + 值），C 侧退化成出参；**C** 直接返回 `Value`（小值友好，但 record/array 需要移动语义与同分配器——跨 DLL 危险）。影响：C 会把分配器契约绑进 ABI，不建议。

### 3.3 文本

必须保住：**长度显式**（不得假设 NUL 结尾）；UTF-8；不含裸 `\0`；不静默截断（容量不足要给真实长度）；借用与拥有可区分（`set_text` 复制、`get_text` 拷入调用者缓冲）。
选项：**A** `(ptr,len)` 双参（现状语义）；**B** ABI 级 POD `RcStr{const char* p; uint32_t len;}`（一个参数，跨语言/跨编译器都稳）；**C** `std::string_view`（**禁止**进 ABI）。影响：B 会让所有文本入口换形，但能让 `.rcd/doc`、日志、诊断共用一条表示；建议 B + 库内 string_view 包装。

### 3.4 数组

必须保住：下标 0 起、越界返回错误不终止、**按值读元素**、增长后旧视图失效、元素类型由值自带（不靠 `elem_size` 猜）。
选项：**A** 保留"元素槽指针数组"（记录与数组同构，`array_at(self,i)` 读字段免费）；**B** 连续缓冲 + `elem_size`（C 友好，但要求定长同构，记录字段就退化）；**C** 迭代器/游标对象（C++ 友好，跨 DLL 需 vtable → 风险）。影响：选 B 会丢掉 3.5 的免费字段通道；若确有连续缓冲需求，应作为**额外只读视图**（只给整块、不给元素地址）。

### 3.5 对象、方法、运算符

必须保住：声明（MT/OP 条目）与实现（Resolve）分离；方法参数表**不含 self**；构造/析构以"impl 非空"判定存在；构造的返回值是**被构造的那个对象**；成员运算符的左操作数按**接收者**传（自由函数形式按声明类型传）；继承时字段表 = 基类在前 + 自有字段（方法内 `array_at(self,i)` 的 i 是**派生对象字段表绝对下标**）。
选项：**A** 保留"对象 = 命名字段序列 + 按名方法表"（现状口径）；**B** 引入 C++ 类/虚表作为对象表示（**禁止**跨 DLL：vtable/RTTI/异常模型全绑定编译器）；**C** 对象只作为不透明 handle，字段访问全走访问器函数（多一层但最稳）。影响：B 与 D00 P5 冲突；A/C 差异只在"字段槽由谁持有"。

### 3.6 self

必须保住：三态（方法=接收者、运算符=左操作数、自由函数=NULL）；**借用**（不得保存）；库只通过字段入口读写（不得知道布局）；"写穿"与否由语言侧值语义决定，库不感知。
选项：**A** 保留首参 `self`；**B** 并入 `argv[0]`（少一个参数，但破坏"签名不含 self"的声明口径）；**C** 独立 `Receiver*` 类型（类型上禁止误用，但要新 ABI）。影响：A 零迁移；C 最能在编译期挡住误用，建议在 D07 里二选一。

### 3.7 回调（函数值）

必须保住：函数值 **≠** 符号引用（前者运行期瞬时、后者装载期永久）；失效可检测（现状 `gen`）；实参由核心按目标签名转换；可重入；跨上下文只能经值容器（`RCValueBox`，K4：函数值不可跨上下文）。
选项：**A** 不透明 `{u64 id, u32 gen}` 句柄（现状）；**B** `std::function`（**禁止**：跨 DLL 分配器 + 类型擦除）；**C** 核心侧注册表 + 单调 id（简单但失去失效检测）。影响：C 会复活"调错函数却静默成功"的老 bug。

### 3.8 一句话的最小公分母

新 Core 内部随便用什么（`std::variant`、GC 堆、arena、句柄表），边界只应暴露：**一个不透明值句柄 + 一族按 kind 的访问函数 + 一个错误码返回**。RCSlot 废除如果只换类型名而保住这层不透明性，作者面与 D07 的成本才可控。

## 4. 建议保留的「语义」而非「实现」

1. **库隔离**：每次装载用唯一文件名的副本（L2），卸载即删；作者 `static` 不跨执行残留；`RCPathGet` 返回原始路径而非副本路径。→ 保住"同一 DLL 多份实例互不污染"。
2. **按名绑定**：声明与实现只用全限定名对上（`Resolve`），**没有**结构体跳转表、没有序号绑定、没有函数指针数组。→ 保住"加一个函数不改任何表序号"。
3. **声明即契约**：作者不填跨边界结构体；文本是唯一声明面；结构体只作二进制契约（`RCSlot/RCInvoke/RCCoreHost`）。→ 保住"库与核心可以不同编译器"。
4. **布局派生自证**：作者只写结构，核心算 layout；库侧用 `static_assert` 自证；布局**不进**身份指纹，改对齐 = 抬 ABI 主版本。→ 保住"改实现细节不换身份"。
5. **身份 = 指纹，名字只用于查找**：`RC-LIB` 域；`DEPENDENCY` 的 `#` 与 `>=` 互斥；符号 id 确定性派生。→ 保住可缓存、可复现。
6. **单调追加的演进**：`RC_ABI_MAJOR` 相等、`RCCoreHost.entry_count` 只增、六导出名冻结、树协议节点只加不删。→ 保住旧库可装载。
7. **错误三段式**：返回码 → 库自述 → 装载器 id + canonical 模板（宿主渲染，核心不翻译）。→ 保住"错误可诊断、可本地化"。
8. **借用 + 可检测失效**：值句柄不透明、回调返回即失效、谁建谁放、深拷贝即建树。→ 保住"库不能悄悄持有悬垂指针"。
9. **C/C++ 同构**：同一份声明文本逐字节相同；封装层只改形状。→ 保住"两种语言一个 ABI"。
10. **拒绝而非适配**：ABI 主版本不符、未知能力、声明/实现不配对 → 拒绝装载，**不做**语义适配层。→ 保住"不会静默算错"。

## 5. 开放问题（≤15）

| # | 问题 | 选项 | 影响 |
|---|---|---|---|
| Q1 | 值句柄的 ABI 形态 | A 不透明句柄+访问函数（现状语义）/ B POD 值直传 / C C++ 类型直传 | A 迁移最省；C 跨 DLL 不可行；B 要重定所有权 |
| Q2 | `ret` 的所有权与 `void` 表示 | A 出参 / B `Result` / C 按值返回 | 决定调用点与"记录返回值造槽"机制 |
| Q3 | 记录跨边界是否仍只有"调用点造槽 + 库填字段"一个拷贝点 | A 保留 / B 允许库返回记录句柄 | A 保住零新操作码；B 要新生命周期 |
| Q4 | 文本是否升为 ABI 级 `RcStr{ptr,len}` | A 现状双参 / B POD / C string_view | B 统一 doc/日志/诊断；C 禁入 ABI |
| Q5 | 数组是否保留"元素槽指针数组" | A 保留 / B 连续缓冲 / C 游标对象 | A 让 record 字段通道免费；B 丢字段下标 |
| Q6 | `self` 是否并入 `argv[0]` | A 保留首参 / B 并入 / C 独立 `Receiver*` | 影响声明口径（签名不含 self）与蹦床形态 |
| Q7 | 回调句柄是否保留代际失效检测 | A 保留 `{id,gen}` / B 裸 id / C `std::function` | B/C 复活"调错却静默成功" |
| Q8 | 库对象/方法在脚本侧何时可用（Y5-2 债） | A D07 就定完整对象面 / B Phase 2 | A 牵动继承链、构造析构、记录返回值三块 |
| Q9 | CAP 通道：恢复还是删除 | A 树协议加 `CAP` 节点 / B 删 `proto_abi.h` 的 Cap 面与 -108 | 现在是死代码；B 让"能力协商"叙事诚实 |
| Q10 | 编译期查询是否要 Init（现在不 Init、即用即卸） | A 保持 / B 也走 Init | B 让"声明要运行期信息"的库可行，但要 host 表 |
| Q11 | 声明树的 arena 归属（作者面 bump 区） | A 作者记账到 Destroy（现状）/ B 建树后核心接管 | A 要求作者写 `own()`；B 更省心但要所有权转移 |
| Q12 | 「回调内运行期错误」终止还是返回码 | A 返回码（实现现状）/ B 终止（`30 §9.8 G5`） | 二者只能一个；影响 `OP_CALLEXT` 与库写法 |
| Q13 | 六个导出名是否冻结为新 ABI 的 v1 名字 | A 冻结 / B 重新命名 | B 要新装载器探针；A 省一次迁移但背历史 |
| Q14 | 无 host 表模式（静态链接/内建库）是否保留 | A 保留 `RC_STATIC_CORE` / B 只做 DLL | 影响 `RC_API` 装饰与 17 条表的存在性 |
| Q15 | 作者面是否允许多个库实例/多上下文各自 Init | A 允许（现状口径，库须自持多实例）/ B 全进程单例 | A 要库自己加锁；B 简化库但限制宿主 |

## 6. 跨 DLL 的 C++ 风险

| # | 风险 | 具体后果 | 处置 |
|---|---|---|---|
| 1 | **分配器/CRT** | 库 `malloc` 的内存被核心 `free`（或反之）→ 两个堆，直接崩 | 跨边界内存只走 `host->alloc/dealloc`；库不得把自己 `malloc` 的指针交给核心；`/MT` vs `/MD` 只要不交叉释放就无碍 |
| 2 | **STL 容器进 ABI** | `std::string/vector` 布局随实现、`_ITERATOR_DEBUG_LEVEL`、`_GLIBCXX_USE_CXX11_ABI` 变 | 禁止出现在导出签名与结构体字段；只作库内部实现（现 `rclib.hpp` 的 `unordered_map` 是内部缓存，合规） |
| 3 | **异常** | 穿过 C 回调边界是未定义行为（MSVC 下可能直接终止） | 作者函数边界必须 `noexcept` 语义：`catch(...)` 后转错误码；核心也不得向库抛 |
| 4 | **RTTI / type_info** | 跨 DLL 的 `dynamic_cast`/`typeid` 依赖相同 RTTI 实现与导出符号 | 禁止；类型判别只用 `kind` / `type_id` / 声明里的类型文本 |
| 5 | **虚表与继承** | vtable 跨 DLL 可用但绑定同一编译器、同一 STL、同一异常模型；多继承/虚继承还会改偏移 | 禁止把 C++ 多态对象当 ABI 类型；RC 的"对象"是命名字段表（§3.5） |
| 6 | **头文件内联 ABI** | 头里的 `inline` 函数 ODR 与 `/GR`、`/EHsc`、`/std:` 必须一致 | SDK 头只放 POD + `extern "C"` 函数；作者面 header-only 是允许的（现状如此） |
| 7 | **静态初始化顺序** | 库全局构造在 `DllMain` 期跑，此时不能调 ABI/分配 | 硬规则：`DllMain`/静态构造禁调 ABI（`30 §2.2 H5`） |
| 8 | **名字修饰** | C++ 导出名被修饰 → `GetProcAddress` 找不到 | 六个导出必须 `extern "C"`（`RCLIB_EXPORTS` 已保证）；实现函数可 C++ 链接，但只能经 `Resolve` 以函数指针交出 |
| 9 | **布局/对齐** | 不同编译器/选项的 padding 不同 | 声明不写布局；库侧 `static_assert` 自证；禁 `#pragma pack`、虚函数、多继承、空基类、位域、引用成员 |
| 10 | **多实例与静态状态** | 同进程多上下文各自 Init/Fini，作者 `static` 共享 | L2 副本隔离；文档要求库能承受"同进程多份实例"，全进程唯一状态须自持锁 |
| 11 | **平台宽度** | `long double`、`wchar_t`、`long`（LP64/LLP64）随编译器 | ABI 只用定宽整数 + `float/double`；`long` 恒 8 字节由语言层定义，不由 C 的 `long` 决定 |
| 12 | **按值传结构体** | 传参寄存器/返回约定随 ABI（尤其结构体返回值） | `RCInvoke` 只有指针参数；结构体只按指针/句柄过界 |

**三条硬规则**（建议写进 D07）：① 公共边界只 C ABI；② 跨边界只 POD + 不透明句柄；③ 分配与释放必须同侧（谁分配谁释放，或统一走 host 表）。
