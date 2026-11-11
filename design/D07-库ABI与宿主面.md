# D07 库 ABI 与宿主面

> **状态**：草案 v0.4（2026-11-12）——已纳入 x86 cdecl、`RCInvoke` 多线程可重入；**待用户确认**
> **上游**：`D01-架构与技术基线.md`、`D02-类型系统.md`、`D03-值与内存模型.md`、`D04-执行模型.md`、`D06-模块与装载.md`、`N01-执行引擎与并发模型.md`
> **下游**：D08 前端 API、D09 文档产物、D10 测试
> **本文件定「库作者看到什么、核心给什么、跨 DLL 怎么传值、生命周期怎么走」**；模块容器在 D06，执行在 D04。

---

## 0. 一句话

**公共面只有 C ABI：不透明句柄 + 定宽 POD + `RCValue`（24B）+ `RCInvoke` + 版本化 `RCHost` 表；库用声明文本描述自己，核心建表、算布局、按名字绑定；分配与释放同侧，STL/异常/RTTI 不跨边界。**

---

## 1. 公共头与边界

| 头 | 内容 | 面向 |
|---|---|---|
| `include/rc/rcbase.h` | 定宽整数、`RCErrorCode`、`RCValue`、`RCStr`、ABI 版本宏、`RCPathKind` | 所有 |
| `include/rc/rccore.h` | 宿主/上下文/程序/编译/运行/错误/调试（D08） | 前端 |
| `include/rc/rclib.h` | 库作者：`RCLibLibrary`、`RCLibFunction`、`RCLibType`、`RCLibObject`、`RCLibEnum`、`RCLibConstant`、`RCLibVariable`、`RCLibOperator`、参数/返回、注册函数、`RCLIB_EXPORTS` | 库作者 |
| `include/rc/rclib.hpp` | 可选 C++11 封装（同名构造 + lambda + RAII，无模板 DSL） | C++ 库作者 |

| # | 规则 |
|---|---|
| A1 | 三个头都只放 C 类型/POD/不透明句柄；不出现 `std::` 类型、异常、RTTI、虚表。 |
| A2 | `RC_ABI_MAJOR=1`、`RC_ABI_MINOR=0`；主版本不一致拒绝装载；次版本向后兼容（库 minor ≤ 核心 minor）。`RCLibAbi()` 返回 **packed `(major<<16)|minor`**，装载器据此同时校验 major/minor。 |
| A3 | 所有导出函数 `extern "C"` + `RC_CALL` + `noexcept` 语义；返回 `int32_t` 错误码或 `void`；不抛 C++ 异常。 |
| A3a | `RC_CALL` 在 x86 展开为 `__cdecl`，x64 为空；`RCInvoke`/`RCHost` 函数指针同约定；调用者清栈（x86）。 |
| A4 | **除 `RCValue` 外**的公共结构体首字段 `uint32_t size`（`RCHost`/选项结构）；`RCValue` 固定 24B、**没有 size 字段**；只允许尾部追加。 |
| A5 | 枚举值冻结；新增只追加；错误码是稳定 `uint32_t`。 |
| A6 | 公共头不得 include 内部头；内部头不得进入安装面。 |

---

## 2. `RCValue`（24B）

```
typedef struct RCValue {       // 24 B，8B 对齐，POD
    uint32_t type_id;          // Context 内类型 id；0 = 未初始化/空值
    uint16_t kind;             // SCALAR/POSITION/FUNCTION/NULL
    uint16_t flags;            // CONST/BORROWED/TEMP
    uint64_t lo;               // 标量值 / 位置 id / 函数 code_id
    uint64_t hi;               // 位置 gen+offset / 函数 sig_id
} RCValue;
```

| # | 规则 |
|---|---|
| A7 | `kind` 只有四种：`RC_VALUE_SCALAR`（标量内联在 `lo`）、`RC_VALUE_POSITION`（`lo/hi` 是 16B 位置）、`RC_VALUE_FUNCTION`（`lo=code_id, hi=sig_id`）、`RC_VALUE_NULL`（空指针/空函数/空位置）。 |
| A8 | `type_id` 指向 Context 类型表；标量的宽度/符号/浮点由 type 决定；`lo` 中未用高位清零。 |
| A9 | 位置布局与 D03 §2.1 完全一致：`lo` 的低 32 位 = instance id，高 32 位 = generation；`hi` 的低 32 位 = offset，高 16 位 = region，末 16 位**必须为 0**（位置内 flags 不承载信息）。`RCValue.flags` 是**唯一的视图标志**（CONST/BORROWED/TEMP），位置内 flags 恒 0。 |
| A10 | 记录/对象/数组/指针/引用一律 `POSITION`；文本是库 `object`，也是 `POSITION`。函数值是 `FUNCTION`，不是位置。 |
| A11 | `argv` 只读借用：库不得改写 `RCValue`，不得保存 `RCValue` 超过调用期。 |
| A12 | `ret` 由核心提供：核心填 `type_id/kind`；库用 host setter 填值。记录返回值的 `ret` 是核心造好的临时记录位置，库用 host 字段访问器写。 |
| A13 | 空指针/空函数/空位置用 `RC_VALUE_NULL`；标量 `0` 不是 null。 |
| A13a | **不变式**：`kind=SCALAR` 时 `type_id` 必须是**标量类型或枚举类型**（枚举走 4B 整数路径）；`kind=POSITION` 必须是记录/对象/数组/指针/引用；`kind=FUNCTION` 必须是函数类型；`kind=NULL` 时 `type_id` **保留被指向的原类型**（不能为 0，除非类型未知），`lo/hi=0`。违反不变式 → 接收方返回 `RC_E_BAD_VALUE`。 |
| A14 | 参数/返回的标量宽度按 `type_id` 解释；`char/short/bool` 不得假定 4B。 |

---

## 3. `RCInvoke`

```
typedef int32_t (RC_CALL *RCInvoke)(
    const RCValue* self,        // 方法/运算符接收者；自由函数为 NULL
    const RCValue* argv,        // argc 个实参，只读借用
    int32_t argc,
    RCValue* ret,               // 核心提供；库填
    RCHost* host);              // 版本化宿主表
```

| # | 规则 |
|---|---|
| A15 | 四类调用（函数、方法、运算符、构造/析构）共用这一签名；`self` 只在方法/运算符/构造/析构非空。 |
| A16 | 返回值：`0` 成功；**负值 = 核心错误码**；**正值 = 库自定义错误**（必须 `host->set_error` 填详情）；核心原样上抛/转 `RC_E_LIB_FAILED`。 |
| A17 | `argv` 按声明顺序；`argc` 必须等于签名参数个数。 |
| A17a | **变长参数**（`argv/argc` 类型，D02 T17–T19）：跨边界打包为**连续的 `RCValue` 数组**，`argc` = 元素个数；每个元素按 `(T…)argv` 的元素类型 T 的 `RCValue` 形式（标量/位置/函数值）给出；库侧按 D02 T17–T19 解包，不再有第二套打包。 |
| A18 | 库不得保存 `self/argv/ret/host` 的**指针/视图**超过调用期；`RCValue`/位置可按值跨线程传递（D12 T19），但库不得缓存调用期借用指针；解引用前必须保证对象仍存活（D12）。 |
| A19 | 构造：`self` 是目标对象位置；库用 host 字段访问器写字段；返回 0。析构：`self` 是对象位置；返回 0。 |
| A20 | 运算符：成员形式 `self` 是左操作数，`argv[0]` 是右操作数；自由函数形式 `self=NULL`，`argv` 含左右操作数。 |
| A21 | 记录按值参数：`argv[i]` 是 `POSITION` 指向核心的临时副本；库只读。记录返回值：`ret` 是核心临时记录位置，库写字段。 |
| A22 | 文本参数/返回：`POSITION` 指向库 `object`；库不得假设 `char*` 在 `RCValue` 里。 |

---

## 4. `RCHost`（版本化宿主表）

```
typedef struct RCHost RCHost;   // 前置声明：C 头里成员可写 RCHost*

struct RCHost {
    uint32_t size;             // sizeof(RCHost)；版本协商
    uint32_t abi_major;
    uint32_t abi_minor;
    void*    user;             // 核心私有
    // 分配
    void*  (*alloc)(RCHost*, uint64_t n);
    void   (*dealloc)(RCHost*, void* p);
    // 值读取
    int32_t (*value_i64)(const RCValue*, int64_t* out);
    int32_t (*value_u64)(const RCValue*, uint64_t* out);
    int32_t (*value_f64)(const RCValue*, double* out);
    int32_t (*value_bool)(const RCValue*, uint8_t* out);
    int32_t (*value_position)(const RCValue*, uint32_t* inst, uint32_t* gen, uint32_t* off, uint16_t* region);
    // 值写入
    int32_t (*set_i64)(RCValue*, int64_t);
    int32_t (*set_u64)(RCValue*, uint64_t);
    int32_t (*set_f64)(RCValue*, double);
    int32_t (*set_bool)(RCValue*, uint8_t);
    int32_t (*set_null)(RCValue*);
    int32_t (*set_position)(RCValue*, uint32_t inst, uint32_t gen, uint32_t off, uint16_t region);
    // 类型查询
    int32_t (*type_name)(RCHost*, uint32_t type_id, char* buf, int32_t cap);
    int32_t (*type_size)(RCHost*, uint32_t type_id, uint32_t* out);
    int32_t (*type_kind)(RCHost*, uint32_t type_id, uint32_t* out);
    // 记录/数组
    int32_t (*field_get)(RCHost*, const RCValue* obj, uint32_t field_index, RCValue* out);
    int32_t (*field_set)(RCHost*, const RCValue* obj, uint32_t field_index, const RCValue* v);
    int32_t (*array_len)(RCHost*, const RCValue* arr, uint32_t dim, uint32_t* out);
    int32_t (*array_at)(RCHost*, const RCValue* arr, uint32_t index, RCValue* out);
    // 错误/路径/日志
    void    (*set_error)(RCHost*, int32_t code, int32_t argc, const RCValue* args);
    int32_t (*path_get)(RCHost*, uint32_t kind, char* buf, int32_t cap);
    void    (*log)(RCHost*, int32_t level, const char* text);
    // 回调
    int32_t (*invoke_value)(RCHost*, const RCValue* fn, const RCValue* argv, int32_t argc, RCValue* ret);
};
```

| # | 规则 |
|---|---|
| A23 | `size` 是版本协商：核心传自己的表大小，库只看 ≤ 该大小的字段；新增字段只能追加在尾部。 |
| A24 | 所有访问器返回 `0` 成功、非 0 错误码；库不得直接解引用 `RCValue` 内部位置（除 `type_id/kind` 外）。 |
| A25 | `alloc/dealloc` 是跨 DLL 唯一内存通道；库自己 `malloc` 的内存不得交给核心释放，反之亦然。 |
| A26 | `field_get/field_set` 的 `field_index` 是**声明顺序**（不是字节偏移）；偏移由核心查表。 |
| A27 | `array_at` 返回元素副本/位置；写入用 `array_at` + 字段 setter 或 `field_set`；数组扩容由核心完成，库不得 realloc。 |
| A28 | `invoke_value` 允许库回调脚本函数值；签名校验/空值检查由核心做；库不得跨线程调用。 |
| A29 | 表指针只在本次调用有效；库不得缓存 `RCHost*` 超过调用期。`RCLibrary*` 生命周期内可通过 `lib->host` 取当前实例的 host 表（见 A37a）。 |
| A29a | `RCHost` 的函数可被多个库线程并发调用；核心实现必须线程安全；库的 `user` 指针也需由库/宿主保证线程安全。 |
| A30 | 访问器失败（越界/类型不符/空）返回错误码并 `set_error`；库必须原样返回，不得吞掉。 |

---

## 5. 库导出与生命周期

### 5.1 六个导出（`extern "C"`）

| 导出 | 签名 | 作用 |
|---|---|---|
| `RCLibAbi` | `uint32_t RCLibAbi(void)` | 返回 packed `(major<<16)|minor` |
| `RCLibHead` | `int32_t RCLibHead(RCLibLibrary* lib)` | 填元数据 + 声明文本；装载期调用 |
| `RCLibBind` | `int32_t RCLibBind(RCLibLibrary* lib)` | 登记实现/类型/对象/枚举/常量/变量/运算符；装载期调用 |
| `RCLibInit` | `int32_t RCLibInit(RCLibrary* lib)` | 每 Context 运行期初始化；可失败 |
| `RCLibFini` | `void RCLibFini(RCLibrary* lib)` | 每 Context 销毁；只对 Init 成功的库调用 |
| `RCLibLastError` | `const char* RCLibLastError(void)` | 最近一次 Head/Bind/Init 的库自述原因（静态缓冲，调用期有效） |

| # | 规则 |
|---|---|
| A31 | 六个名字固定、不修饰；`RCLIB_EXPORTS()` 宏在文件末尾接线，作者不手写 `__declspec(dllexport)`。 |
| A32 | 装载器只按这六个名字 `GetProcAddress`；缺任一 → `RC_LD_MISSING_EXPORT`，点名库与符号。 |
| A33 | `RCLibHead/Bind` 在 `LoadLibrary` 后、`Init` 前调用；`Head` 必须在 `Bind` 前；两者失败 → 卸载，不调 `Init/Fini`。 |
| A34 | `RCLibInit` 对每个 Context 调一次；`RCLibFini` 只对 Init 成功且未 Fini 的实例调一次；顺序逆于 Init。 |
| A35 | `RCLibLastError` 只用于**装载期单线程**的 Head/Bind/Init 失败；运行期错误走返回码 + `host->set_error`。它返回库内静态/TLS 缓冲，下次调用覆盖。 |

### 5.2 库句柄

| # | 规则 |
|---|---|
| A36 | `RCLibLibrary` 是**声明期**库对象（纯数据：meta/dependencys/members）；`RCLibrary` 是**调用期**实例句柄（每 Context 一份）。 |
| A37 | `RCLibrary` 暴露 `decl`（声明文本）与 `host`（该实例的 `RCHost*`，Init 前由核心填好）；`self` 是核心私有不透明指针，库不得依赖其内部布局。 |
| A37a | `RCLibrary.host` 的生命周期 = 该 Context 的库实例生命周期（Init 前已填，Fini 后失效）；库可以保存 `RCLibrary*`，但**不得**把 `host` 指针另存到实例外。 |
| A38 | 同一 DLL 在两个 Context 各自 `Init/Fini`；库必须能承受多实例（静态状态自持锁或改为实例字段）。 |
| A39 | 库不得在 `DllMain`/静态构造里调用任何 `RC*`/host 表、分配核心内存、`LoadLibrary`；所有注册/绑定在 `Head/Bind/Init` 里做（D01 A38a）。 |

### 5.3 声明期注册

| # | 规则 |
|---|---|
| A40 | 作者用 `RCLibLibrary` + `RCLibAddMember` 描述库；`RCLibHead` 产出声明文本（§6）。 |
| A41 | 声明是唯一契约：类型/字段/函数/参数/返回/访问/基类/构造/析构/运算符/枚举/常量/变量/别名/文档都在文本里。 |
| A42 | `RCLibBind` 按全名/签名登记实现指针；声明了但未 Bind → `RC_LD_DECLARED_NOT_IMPLEMENTED`；Bind 了未声明 → `RC_LD_UNDECLARED_IMPL`。 |
| A43 | 同一全名同签名重复 Bind → `RC_LD_DUP_IMPL`；同名不同签名按重载登记。 |
| A44 | 声明文本的语法/节点由 §6 定；作者面结构体只是构造文本的便捷层，不是第二套契约。 |

---

## 6. 声明文本（树协议 v1）

### 6.1 两段结构

```
HEAD {
  ABI { VERSION 1 }
  META { NAME "..." VERSION "..." [AUTHOR "..."] [LICENSE "..."] [DESCRIPTION "..."] }
  DEPENDENCYS { DEPENDENCY { NAME "..." FINGERPRINT "..." } … }
}
BODY {
  <成员节点>…
}
```

| # | 规则 |
|---|---|
| A45 | `HEAD` 只放 ABI/元数据/依赖；`BODY` 就是根命名空间，成员直接挂（不再套 `MEMBERS`）。 |
| A46 | 节点 = `名字 { 子节点… }` 或 `名字 值`；字符串用双引号；TAB/换行只作分隔；产物无注释。 |
| A47 | 叶子值类型：`null`/`nullptr`/`true|false`/裸数字/字符串/`{k:v}`/`[v,…]`；类型文本一律全限定名。 |
| A48 | 默认不写 `SIZE`/`ALIGN`（核心按 D02 推算）；**库定义类型可写 `LAYOUT { SIZE n ALIGN n }` 供自证**；不写 `i64:/f64:/text:` 前缀；不写注释。 |
| A49 | 布尔/空/别名/访问/继承方式都按 canonical 小写；中文本地化不进产物。 |

### 6.2 节点表

| 节点 | 子节点/值 | 说明 |
|---|---|---|
| `NAMESPACE` | `NAME`, `MEMBERS` | 命名空间；不嵌套、同名合并 |
| `TYPE` | `NAME`, `BASE`, `MEMBERS{MEMBER…}`, `LAYOUT?`, `ACCESS` | 结构体型；`BASE` 是叶子（底座标量/别名目标） |
| `OBJECT` | `NAME`, `BASE{NAME,ACCESS}`, `MEMBERS{MEMBER/METHOD/OPERATOR…}`, `LAYOUT?` | 有行为类型；单继承，访问必须显式 |
| `ENUM` | `NAME`, `MEMBERS{ENUM_MEMBER{NAME,VALUE}}` | unscoped，底层 int |
| `MEMBER` | `NAME`, `TYPE`, `ACCESS`, `DOC?` | 数据字段；**私有字段也必须出现**（核心布局/拷贝/析构需要） |
| `LAYOUT` | `SIZE`, `ALIGN` | 仅库定义类型；核心推算不一致 → drift |
| `FUNCTION` | `NAME`, `RETURNS{TYPE,DOC}`, `PARAMS{PARAM{NAME,TYPE,VALUE?,DOC}}`, `DOC`, `ACCESS` | 自由函数 |
| `METHOD` | `NAME`, `RETURNS`, `PARAMS`, `DOC`, `ACCESS`, `CONST?` | 对象方法；构造名=类型名，析构=`~类型名` |
| `OPERATOR` | `SYMBOL`, `FORM{member\|free}`, `RETURNS`, `PARAMS`, `DOC`, `ACCESS` | 成员/自由函数两种；成员含隐含 self |
| `VARIABLE` | `NAME`, `TYPE`, `ACCESS` | 不写初值 |
| `CONSTANT` | `NAME`, `TYPE`, `VALUE`, `DOC` | 值必填 |
| `ALIAS` | `NAME`, `TARGET` | `#define` 别名；可见性随目标 |
| `DOC` | 字符串 | 文档；不参与指纹/执行 |
| `DEPENDENCY` | `NAME`, `FINGERPRINT` | 库依赖锁 |

| # | 规则 |
|---|---|
| A50 | 节点名/字段名是 canonical ASCII；大小写不敏感读侧可接受，但写侧必须 canonical。 |
| A51 | 未知节点：读侧跳过整棵子树（向前兼容）；已知节点缺必填字段 → 报错。 |
| A52 | 声明文本必须含**全部数据字段**（含私有，标 `ACCESS`）；只隐藏方法体/实现细节/局部变量。 |
| A53 | 布局由核心按 D02 推算；库在 `LAYOUT` 节点给 size/align，必须与推算一致，否则 `RC_LD_LAYOUT_DRIFT`。 |
| A54 | 文档 `DOC` 只进 `.rcd`，不影响指纹/执行；换行/反斜杠必须转义（`\n`/`\\`/`\"`）。 |

---

## 7. 类型注册与布局自证

| # | 规则 |
|---|---|
| A55 | 核心建表时解析声明文本 → 类型表（D02）；字段身份 = `(类型全名, 字段名)`；字段顺序 = 声明顺序。 |
| A56 | 标量叶子 size/align 由核心内建表（D02 §2.1）；库结构体必须在 `LAYOUT` 给 size/align，核心不猜；给值 ≠ 推算 → 拒绝装载。 |
| A57 | 数组/指针/引用/函数类型由声明文本描述；动态维只描述形状，不进布局大小。 |
| A58 | 访问控制/继承必须显式；缺省公开（D02 T33/T36）；`type` 不允许方法/构造/析构。 |
| A59 | 构造/析构/拷贝构造必须与类型名/签名匹配；`type` 声明构造/析构 → 拒绝。 |
| A60 | 布局自证是**装载期**一次；运行期不再探测；字段偏移重定位见 D06 §7。 |

---

## 8. 作者面（C / C++）

### 8.1 C

```
#include "rclib.h"

static int32_t 加(const RCValue* self, const RCValue* argv, int32_t argc,
                  RCValue* ret, RCHost* host) {
    int64_t a, b;
    if (host->value_i64(&argv[0], &a)) return -1;
    if (host->value_i64(&argv[1], &b)) return -1;
    return host->set_i64(ret, a + b);
}

static void head(RCLibLibrary* lib) {
    RCLibMeta(lib, "示例", "1.0.0", "作者", "MIT", "示例库");
    RCLibFunction(lib, "加", "int", "int a, int b", 加, "两数相加");
}
RCLIB_EXPORTS(head, bind, init, fini)
```

### 8.2 C++（`rclib.hpp`，C++11）

| # | 规则 |
|---|---|
| A61 | C++ 封装只做“同名构造 + lambda + RAII”，不引入模板 DSL；底层仍产出 §6 声明文本。 |
| A62 | `rclib.hpp` 允许 C++11；内核 C++20；两者不混编（D01 A15a）。 |
| A63 | 作者面结构体（`RCLibFunction` 等）字段可增（尾部），但**声明文本才是契约**；结构体只是构造器。 |
| A64 | 作者不得在声明期分配核心内存/调用 host 表；`Head/Bind` 只做纯数据登记；运行期资源在 `Init/Fini`。 |

---

## 9. 值语义与所有权（跨边界）

| # | 规则 |
|---|---|
| A65 | `argv` 只读借用；库要保存值必须 `host->alloc` 复制，并在 `Fini` 释放。 |
| A66 | 记录/数组按值参数是核心的临时副本；库写入不影响调用者；要写回必须通过返回位置/引用参数。 |
| A67 | 返回记录：核心造临时记录位置，库逐字段写；返回后核心按值拷贝给调用者。 |
| A68 | 文本是库 `object`；库返回文本对象位置，核心按值拷贝/析构；不得返回栈上 `char*`。 |
| A69 | 库不得把核心位置/`RCValue` 存进全局缓存；需要长期引用时用库自己的句柄/索引，并在 `Fini` 清理。 |
| A70 | 例外：`RCLibrary*` 句柄由核心持有，库可在 `Init` 保存到实例字段，`Fini` 失效。 |

---

## 10. Native `#DLL` 扩展（普通 Win32 DLL）

| # | 规则 |
|---|---|
| A71 | 除“RC 库”外，核心允许 `#DLL` 直接调用普通 Win32 DLL 导出（无 RC host 表、无声明文本）。 |
| A72 | `#DLL` 的签名在编译期登记：`{dll 名, 导出名, 返回类型, 形参类型列表}`；只允许标量/文本/记录（按值）/记录指针（按 D07 §9 的 marshal）。 |
| A73 | 装载期白名单：只允许 `<root>/lib`、`<root>/stl` 下的裸文件名；绝对路径/`..` 拒绝。 |
| A74 | 调用走 `RCNative_Call` 汇编/ marshal 层（N01 的 runtime helper）；失败返回 `RC_E_NATIVE_*`，不崩栈。 |
| A75 | `#DLL` 与 RC 库是两条通道：RC 库走 `RCInvoke`，`#DLL` 走原生 ABI；不得混用声明文本。 |

---

## 11. 错误与诊断

| # | 规则 |
|---|---|
| A76 | 库返回非 0 → 核心把它当 `RCErrorCode`（负值）或转 `RC_E_LIB_FAILED`；运行期详情必须 `set_error` 填，装载期才用 `RCLibLastError`。 |
| A77 | 库必须 `set_error(code, argc, args)` 填结构化参数；只返回码不填参数 = 诊断不完整（核心补“库未提供详情”）。 |
| A78 | 核心不翻译库错误；canonical 模板 + 参数由宿主渲染（D01 A31）。 |
| A79 | 装载失败必须点名“哪个库 + 哪个阶段 + 原始原因”（D06 M87）。 |

---

## 12. 线程、隔离、安全

| # | 规则 |
|---|---|
| A80 | 库实例按 Context；同一 DLL 多 Context 各自 `Init/Fini`；**同一 Context 的多个库线程可并发调用同一库实例**，库必须可重入，mutable static 必须自持锁或改为实例字段。 |
| A80a | `LoadLibrary`/`RCLibHead`/`RCLibBind`/`RCLibInit`/`RCLibFini` 只在**没有活动 `RCContextInvoke`** 时执行；库必须在 `Init` 前完成加载，`Fini` 在库线程 join 后。 |
| A81 | `RCInvoke` 可从任意 OS 线程调用（D12）；库不得缓存 `RCHost*` 超过调用期，不得跨线程保存 `self/argv/ret`；库内部共享状态自行加锁。 |
| A81a | 库线程访问脚本内存（字段/数组/全局）与脚本数据竞争同口径：库必须与脚本/其他库线程同步；Core 只保证元数据线程安全（D12 T16/T17）。 |
| A82 | `DllMain`/静态构造禁调 ABI/分配核心内存/`LoadLibrary`（A39）。 |
| A83 | 库不得把 STL 容器/异常/RTTI 对象放进 `RCValue`/公共结构体；内部实现可用，但不得跨边界。 |
| A84 | 装载前校验库 ABI 主版本、六导出、声明文本、布局；失败拒绝装载并回滚。 |
| A85 | 库签名/来源校验由 D06 的签名与宿主策略提供；未签名库默认允许（开发模式）或按配置拒绝（D08）。 |

---

## 13. 版本与兼容

| # | 规则 |
|---|---|
| A86 | ABI 主版本变更 = 不兼容；次版本只增不改；结构体尾部追加 + `size`；`RCLibAbi` 的 packed major/minor 同时校验。 |
| A87 | 声明文本 `ABI{VERSION 1}` 与 `RC_ABI_MAJOR` 必须一致；不一致拒绝。 |
| A88 | 库依赖锁用指纹（D06 M36）；改 DOC/描述不改变指纹；改声明面/实现签名改变指纹。 |
| A89 | 六导出名字冻结为 ABI v1 的正式名字；改名 = 新 ABI 主版本。 |
| A90 | 旧库不承诺兼容；D07 只定义 v1。 |

---

## 14. 决策表（本稿已定，待你确认）

| # | 问题 | 选项 | 决定 |
|---|---|---|---|
| Q1 | 公共边界 | A 只 C ABI；B C++ ABI；C 混合 | **A**：C ABI + 可选 `rclib.hpp` |
| Q2 | `RCValue` 大小 | A 24B；B 32B；C 16B | **A**：type+kind+flags+16B 位置/值，8B 对齐 |
| Q3 | 位置装法 | A `lo/hi` 两个 u64；B 独立 16B 字段；C 指针 | **A**：与 D03 16B 一一对应 |
| Q4 | `RCInvoke` | A `(self,argv,argc,ret,host)`；B `(ret,argv,argc,user)`；C C++ 虚接口 | **A**：统一四类调用 |
| Q5 | Host 表 | A 版本化 POD 表；B 全局函数；C C++ 接口 | **A**：`size` 协商、只追加 |
| Q6 | 六个导出 | A `Abi/Head/Bind/Init/Fini/LastError`；B 单一 Spec；C 旧名 | **A**：名字固定、`RCLIB_EXPORTS` 接线 |
| Q7 | 声明格式 | A 树协议 v1；B 行式；C 二进制描述符 | **A**：作者可读、可校验、可文档化 |
| Q8 | 类型布局 | A 核心推算 + 库叶子自证；B 库给全布局；C 运行期探测 | **A**：D02 推算、装载期自证 |
| Q9 | 值传递 | A `RCValue` 24B；B 裸指针；C 槽 | **A**：标量内联、聚合位置 |
| Q10 | 文本 | A 库 object；B 核心 `char*`；C `RcStr` POD | **A**：核心零特判（D02 Q1=A） |
| Q11 | 记录返回 | A 核心造临时位置、库写字段；B 库返回句柄；C 调用者缓冲 | **A**：一个拷贝点、生命周期清楚 |
| Q12 | 内存 | A host alloc/dealloc；B 谁分配谁释放；C CRT 共享 | **A**：跨 DLL 唯一通道 |
| Q13 | 错误 | A 返回码 + `set_error`；B 异常；C 全局 last error | **A**：结构化、跨边界安全 |
| Q14 | 线程 | A 任意线程 Invoke + 每调用 VM 状态 + 库可重入；B 库自己加锁；C 全局锁 | **A**：D12 |
| Q15 | DllMain | A 禁调 ABI；B 允许；C 只允许 POD | **A**：硬规则 |
| Q16 | 多实例 | A 每 Context 一份；B 进程单例；C 不允许 | **A**：隔离，库自持静态状态 |
| Q17 | ABI 版本 | A 主/次 + 尾部追加；B 每次改主版本；C 不版本化 | **A**：D01 A26 |
| Q18 | 依赖锁 | A 指纹；B 名字+版本；C 路径 | **A**：D06 M36 |
| Q19 | 签名 | A 可选；B 必须；C 不做 | **A**：D06 §3.2 |
| Q20 | `#DLL` | A 独立通道；B 并入 RC 库；C 禁止 | **A**：两条通道、各自 ABI |
| Q21 | 库作者面 | A C + 可选 C++11 封装；B 只 C++；C 只 C | **A**：C 是底线，C++ 是糖 |
| Q22 | 声明文本未知节点 | A 跳过；B 报错；C 忽略整库 | **A**：向前兼容 |
| Q23 | 文档 | A 声明文本 DOC；B 独立文件；C 不生成 | **A**：`.rcd` 从声明生成 |
| Q24 | 安全 | A 白名单 + 可选签名；B 任意路径；C 沙箱 | **A**：D06 搜索边界 + 签名策略 |
| Q25 | 旧库兼容 | A 不承诺；B 兼容；C 迁移层 | **A**：新 ABI v1，不背旧库 |

---

## 15. 确认清单（全部有决定）

| # | 事项 | 决定 |
|---|---|---|
| C1 | §14 Q1–Q25 的决定 | 全按决定；逐条改请指出编号 |
| C2 | `RCValue` 24B / `RCInvoke` / `RCHost`（§2–§4） | 按决定 |
| C3 | 六导出 + 生命周期（§5） | 按决定 |
| C4 | 声明文本树协议（§6） | 按决定 |
| C5 | 类型/布局自证（§7） | 按决定 |
| C6 | 跨 DLL 内存/错误/线程/DllMain（§9–§12） | 按决定 |
| C7 | `#DLL` 独立通道（§10） | 按决定 |

> 确认后本文件升为 **v1.0 已确认**，写入 D11；然后进入 D08（前端 API 与 CLI）。
