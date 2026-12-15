> 状态：历史归档，不具规范效力
> 来源：原 D09 `.rcd` 文档格式版本
> 现行口径：D17 RCIF DOCS 段；D09 v0.58
> 归档日期：2026-11-30

# D09 文档产物与语言包

> **状态**：草案 v0.57（2026-11-29）——limits 归 ProjectModel；**待用户确认**
> **上游**：`D01-架构与技术基线.md`、`D02-类型系统.md`、`D05-编译器管线.md`、`D06-库与装载.md`、`D08-前端API与CLI.md`
> **下游**：D10 测试
> **本文件定「语言包长什么样、关键字怎么归一化、`//!` 怎么收集、`.rcd` 怎么生成/读取」**；执行语义在 D02–D04，容器在 D06。
> **注意**：`@function`/`@method`/`@type`/`@struct`/`@class` 是**文档 tag/符号分类**，不是语言关键字；语言关键字移除见 `D13`。

---

## 0. 一句话

**语言包只做「关键字别名 → ASCII canonical」的映射，不碰标识符、不进产物；`.rcd` 只存 canonical 文档，由消费方按语言包渲染；文档来源只有 `//!` 结构化注释。**

---

## 1. 语言包

### 1.1 物理格式

路径：`<root>/langs/<id>.json`；`id` 是 ASCII 小写/数字/短横线，不含路径分隔符。

```json
{
  "id": "zh",
  "settings": {
    "caseSensitive": false,
    "operatorWidthInsensitive": false
  },
  "words": {
    "int":    ["整数", "整型"],
    "if":     ["如果"],
    "bool":   ["布尔", "逻辑"],
    "true":   ["真"],
    "false":  ["假"],
    "null":   ["空"]
  },
  "directives": {
    "meta":    ["元数据"],
    "include": ["包含"]
  },
  "docTags": {
    "function":  ["函数"],
    "param":     ["参数", "parameter"],
    "return":    ["返回值", "returns"],
    "operator":  ["运算符"]
  }
}
```

| # | 规则 |
|---|---|
| L1 | `id` 必填、ASCII；`settings` 对象含 `caseSensitive`/`operatorWidthInsensitive` 布尔；`words`/`directives`/`docTags` 对象；**没有 `meta` 组**。 |
| L2 | `words` 的键 = **canonical 关键字**（ASCII 小写），值 = 别名数组（UTF-8 字符串）。 |
| L3 | canonical 必须在核心关键字表内；未知 canonical → 装载错误（不静默忽略）。 |
| L4 | 别名数组可为空（无别名）；非空时每条必须非空、全局唯一（同一别名不能映射到两个 canonical）；冲突 → 装载错误。 |
| L4a | `caseSensitive=false` 时，别名按 ASCII 大小写折叠后再做唯一性检查；折叠后冲突 → 装载错误；canonical 不参与该折叠。 |
| L5 | 别名必须是**单个词**（不能含空格/运算符）；中文与 ASCII 一样必须空格分隔（05 N4）。 |
| L6 | 关键字严格按语言包 `words` 映射；不做全角/半角折叠。canonical 拼写始终精确 ASCII 小写；`settings.caseSensitive=false` 只让**非 canonical 别名**匹配忽略 ASCII 大小写，不改变 canonical，也不改标识符身份。 |
| L6c | canonical 关键字本身不因 `caseSensitive=false` 接受大小写变体；需要大小写变体时必须显式写进 `words` 别名。 |
| L6a | `settings.operatorWidthInsensitive=true` 时，词法层把固定表中的全角 ASCII 标点/运算符折叠为 ASCII 再切 token；只作用于运算符/标点，不作用于关键字、标识符、字符串、注释、数字；不是 NFKC，不做兼容字符全折叠；默认 false。 |
| L6b | `directives` 的键 = canonical 预处理指令名（不含 `#`），值 = 单分别名；源码 `#` + 别名归一化为 canonical 指令。`#else if`/`#else ifdef`/`#else ifndef` **不是独立指令**，由 `else` + `if`/`ifdef`/`ifndef` 组合；`--lang` 不在 `directives` 内。 |
| L7 | `docTags` 可选；键 = canonical tag；值 = 别名。缺省只认 ASCII canonical tag。 |
| L8 | 语言包不影响标识符、字符串、注释文本、`.rcl` 产物字节、指纹、缓存键；`docTags` 只影响 `//!` 收集时的 tag 归一化，不进 `.rcl`。 |
| L9 | 包文件缺失/坏 JSON/字段类型错 → 错误；未知字段**忽略**（向前兼容，不产生诊断，因为没有 warning 通道）；未知 canonical/别名冲突/别名词形错 → 错误。 |
| L9a | `settings` 缺字段默认：`caseSensitive=true`、`operatorWidthInsensitive=false`；字段类型错 → 错误；`meta` 组不存在；不提供语言包 `version`。 |

### 1.2 选择与默认

| # | 规则 |
|---|---|
| L10 | 默认：**builtin canonical**（无包）；所有关键字用 ASCII canonical 写法。 |
| L11 | `--lang <id>` 必须位于**根入口文件第 1 行**；之前不得有空行/注释；BOM 可跳过。只有根入口 `.rc` 可声明；`.rcl`/被包含文件出现 → 编译错误。 |
| L11a | `--lang` 是语言包体系的**引导入口**，本身固定为 canonical ASCII，不受任何语言包 `words` 控制；必须先解析它才能加载包，因此不能本地化。 |
| L12 | **只支持入口文件首行 `--lang`**；不提供 CLI/Context 语言包覆盖；未声明 → 只能使用 canonical 关键字。命令行同名选项不存在。 |
| L13 | 只加载 `<root>/langs/<id>.json`；不允许绝对路径/`..`。 |
| L14 | 同一编译只用一个包；语言包切换必须重新编译（产物不依赖包，但词法结果依赖）。 |

### 1.3 归一化

| # | 规则 |
|---|---|
| L15 | 词法层扫描到标识符形状的 token 后，先查关键字别名表：命中 → canonical 关键字 token；未命中 → 用户标识符（原样保留）。 |
| L16 | 归一化只改 token 的 kind/text（canonical），不改源位置/长度。 |
| L17 | 类型词/修饰符/语句词/字面量词全部走同一张表；不维护第二套中文映射。 |
| L18 | 错误文本/`.rcl`/`.rcd` 一律 canonical；核心不输出中文/别名。 |
| L19 | canonical 关键字表由 `base` 库唯一维护；语言包只能引用，不能新增关键字。 |

---

## 2. 结构化注释 `//!`

### 2.1 语法

```
//! @tag [名字] > 说明
```

| # | 规则 |
|---|---|
| L20 | 只有 `//` 行注释与 `//!` 结构化注释；**不支持 `/* */`**（按语法错误处理，给明确提示）。 |
| L21 | `//!` 后必须是 `@tag`；`@` 后按 **UTF-8 单词**读到空格/`>`（ASCII canonical 与中文都可达），再查 `docTags` 归一化；名字取到顶层空格或顶层 `>`；`>` 后是说明文本。 |
| L21a | 名字可带**重载签名**：`名字(参数类型,...)`，后可跟 `const`；括号/模板尖括号内允许空格；按平衡扫描，顶层 `>` 才结束名字。 |
| L21b | 签名只写参数类型，不写形参名/返回类型/默认值；类型用 canonical 类型文本；`const` 算签名一部分。 |
| L22 | 名字可省略：省略时回落到“下一个声明”的名字（D05 的声明名）。 |
| L23 | 连续多行 `//!` 组成**一个文档块**，整体挂到下一行最近的声明；每条 `//!` 是一记录。 |
| L24 | 文档块不进行为语义、不进 `.rcl` 字节码；只进文档表。 |
| L25 | 元数据由 Builder 的 ProjectModel 提供；`//!` 不承载 name/version/author/license/description。 |

### 2.2 tag 集合（canonical）

| tag | 挂载对象 | 说明 |
|---|---|---|
| `@function` | 自由函数 | 必须带签名；签名后无 `>` = 只选中，不覆盖主说明 |
| `@method` | `class` 方法/构造/析构/运算符 | **推荐**用于构造/析构/运算符；必须带签名；无 `>` = 只选中；类内相对，类外 `C::` 限定 |
| `@operator` | 运算符 | 可选写法；类外 `C::+(sig)`（可命名空间限定）；类内 `+(sig)`；推荐改用 `@method operator<symbol>` |
| `@param` | 参数 | 名字 = 形参名；用于函数/方法/运算符；长名 `parameter` 默认不认，只能由语言包 `docTags` 显式映射 |
| `@return` | 返回值 | 无名字；写在文档块顶层；长名 `returns` 默认不认，只能由语言包 `docTags` 显式映射 |
| `@member` | `struct`/`class` 成员 | `struct`/`class` 体内用相对名；`type` 无成员，不能写 `@member` |
| `@type` | nominal 类型 | `type` 定义 |
| `@struct` | struct | 纯数据记录 |
| `@class` | class | 有行为对象 |
| `@enum` | enum | 枚举定义 |
| `@construction` | 构造函数 | 可选写法；类外 `C(sig)`，类内 `(sig)`；必须带签名 |
| `@destruction` | 析构函数 | 可选写法；类外 `C`，类内空名；无签名 |
| `@const` | 常量 | 只用于顶层/命名空间 `const` 变量；`@var` 也可用于该变量 |
| `@var` | 变量 | 长名 `variable` 默认不认，只能由语言包 `docTags` 显式映射 |
| `@namespace` | 命名空间 | — |

| # | 规则 |
|---|---|
| L26 | tag 一律 ASCII canonical 小写；中文 tag 由语言包 `docTags` 在**收集文档时**归一化（L7）；扫描器按 L21 读 UTF-8 单词，不把中文截掉。 |
| L26a | 默认只认 canonical 短名：`param`/`return`/`var`；`parameter`/`returns`/`variable` 默认不认，只有语言包 `docTags` 显式映射才生效。 |
| L26b | `@const` 只用于顶层/命名空间 `const` 修饰变量；顶层 `const` 变量可写 `@const` 或 `@var`；`const` 成员只能用 `@member`；函数/方法体内不收集结构化注释。 |
| L26c | 函数/方法体内出现 `//!` → 编译错误；不挂载、不静默忽略。 |
| L27 | `@method` 按名字推导 kind：`~` 前缀 → destructor；等于所属类型名 → constructor；`operator` 前缀 → operator；其它 → method。 |
| L27a | 构造/析构**推荐** `@method`：类内 `C(sig)`/`~C`/`~C()`、类外 `C::C(sig)`/`C::~C`/`C::~C()`；也可选 `@construction`（类内 ` (sig)`、类外 ` C(sig)`）与 `@destruction`（类内空名、类外 ` C`）。析构无参数但允许空 `()`；构造必须带签名；tag 与名字/签名之间必须有空格。 |
| L27b | `@method <name>` 与 `@construction`/`@destruction` 都保留；构造名=类型名、析构名=`~类型名`、运算符名=`operator<symbol>`；两套写法不得同时挂同一构造/析构/运算符。 |
| L28 | `@operator` 是可选写法：类内 `+(sig)`，类外 `C::+(sig)`（可命名空间限定）；成员运算符签名不含 this；不带签名/类外裸符号 → 编译错误。 |
| L28a | 非成员运算符也可写 `@function operator<symbol>`；kind 仍为 operator。成员运算符也可写 `@method operator<symbol>`。 |
| L28b | `operator` 有两个独立映射：tag 位的 `@operator` 走 `docTags`；名称位的 `operator<symbol>`/`operator` 走 `words`。两套映射互不兜底。 |
| L28c | tag 位与名称位分开扫描：`@运算符 +` = docTags 的 `operator` + 名称 `+`；`@method 运算符+` = tag `method` + words 的 `operator` + `+`。名称位 `operator+` 不插空格。 |
| L28d | `@operator`/`@method`/`@function`/`@construction` 一样：签名只含参数类型/const，不含返回类型/形参名；析构无参数但允许空 `()`；类外 operator/method/构造/析构用 `C::` 限定。 |
| L28e | 运算符**推荐**写 `@method`：类内 `@method operator+(sig)`，类外 `@method C::operator+(sig)`；`@operator C::+(sig)` 可选。 |
| L29 | `struct`/`class` 体内支持**相对注释**：`@member` 挂当前成员；`@method` 可相对 `f(sig)`；`@param` 挂当前方法参数。类外必须用限定名。 |
| L29j | `@method` 在类体内可写相对名 `f(sig)`；在类外必须写 `C::f(sig)`；类外裸名 `f(sig)` → 编译错误。`@member` 类外同理必须 `C::x`。 |
| L29a | `type` 不复制成员文档：`type` 无成员/方法，禁止在 `type` 块写 `@member`/`@method`；成员文档只属于 `struct`/`class`。 |
| L29b | `type` 覆盖名必须写**源成员全名**：`@member Point::x`、`@method Point::run(int)`、`@method Point::operator+(const Point&)`、`@method Point::Point(int)`、`@method Point::~Point()`；不得写相对名，不得写 `Name::x`。 |
| L29c | 覆盖目标必须存在于复制集合；错名/不存在/重复覆盖 → **编译错误**（不是忽略）；`type` 本身仍不新增语言成员/方法。 |
| L29d | `method`/成员运算符/构造/析构节点下的 `@param`/`@return` **不限定**：作用域是前一个节点；`@param` 写形参名，`@return` 无名字、只用于方法/运算符；构造/析构禁止 `@return`；参数名错/重复 → 错误。 |
| L29e | `type` 复制树中的成员运算符用 `@method Base::operator+(...)` 定位；kind 仍为 operator；`@operator` tag 保留给源码相对注释/非成员运算符，不在 `type` 复制树中另写一套。 |
| L29f | `@function`/`@method` **必须写签名**：`@method Base::run(int)` / `@function parse(StringView)` / `@method Base::run(int) const`；签名只含参数类型/const，不含返回类型/形参名；签名精确匹配一个重载。类外 `@method` 必须写 `C::` 限定。 |
| L29g | 只写名字的 `@function f` / `@method C::f` → **编译错误**；唯一重载也必须写签名，避免后续重载变化导致文档漂移。 |
| L29h | `@param` 属于前一个已选中的重载；参数名必须存在于该重载；不同重载可有不同参数文档。 |
| L29i | 覆盖签名无匹配/匹配多个 → 编译错误；不得用序号/声明顺序选重载。 |
| L29k | **所有 tag** 都支持不带 `>` 的**只选中**：不设置/不覆盖已有说明；带 `> 文本` 才覆盖；`>` 后为空或 `> ""` = 清空该目标说明（L33b）。 |
| L30 | `@return` 与函数/方法块同级，不得写在函数体内；`type` 文档块中跟在 `@method` 后即属于该方法。 |
| L31 | 文档块挂载目标：下一个声明（函数/type/struct/class/enum/成员/方法/构造/析构/运算符/常量/变量/命名空间）。找不到目标 → 编译错误（悬空文档）。 |
| L32 | 同一目标多条同 tag：按出现顺序保留；重复 `@return` → 错误；重复 `@param` 同名 → 错误。 |
| L33 | `>` 后说明默认 **raw text**：原样保留到行尾（UTF-8）；允许 `>`/`@`/空格；不处理转义；行尾换行由收集器统一 `\n`。 |
| L33a | `>` 后第一个非空字符是 `"` → 按字符串字面量解析（D05 F19）：支持 `\n \t \r \\ \" \' \xNN`；不支持 `\u`/raw string/相邻拼接；转义后必须合法 UTF-8；不允许未转义换行；闭合引号后只允许空白；`\0` 禁止用于文档。 |
| L33b | `>` 后为空 → **清空**该目标说明；`> ""` 同样清空；不是语法错误。不带 `>` 是只选中（L29k），两者不同。 |
| L34 | 文档注释不影响指纹/签名/执行；剥离 `.rcd` 不影响程序。 |

---

## 3. `.rcd` 格式

### 3.1 顶层

```json
{
  "Format": 3,
  "Meta": {
    "Source": "math.rcl",
    "Library": "math",
    "Version": "1.2.0",
    "Fingerprint": "…32 hex…"
  },
  "Members": [ … ]
}
```

| # | 规则 |
|---|---|
| D1 | `.rcd` 是纯 UTF-8 JSON 文档树，**没有 magic/二进制头**；顶层键固定 `Format`/`Meta`/`Members`，可选 `Signature`；`Format` 整数（本设计 3）；写侧 PascalCase，读侧大小写不敏感。 |
| D2 | `Meta` 至少含 `Source`/`Library`/`Version`/`Fingerprint`；`Source` 只用库名或相对 basename（**不写绝对路径**）；可选 `Author/License/Description`。 |
| D3 | `Members` 是根命名空间的成员数组；顶层符号直接挂根，不额外套 namespace。 |
| D4 | 全名不写进产物；消费方用 `::` 连接 namespace 路径。 |
| D5 | `.rcd` 只从 `.rcl` 生成；`.rcs`/`.rc` 不生成 `.rcd`；普通 DLL 不生成 `.rcd`。 |
| D6 | `.rcd` 是 canonical 文档：不随语言包变化；Reader/Desktop 按包渲染标签/类型词。 |

### 3.2 Desktop 消费视图

`.rcd` 本身就是完整 JSON 文档树；Desktop 可直接消费，不需要额外 snapshot 格式。

| # | 规则 |
|---|---|
| D6a | `build <lib.rcl> -docs` 输出完整 JSON 文档树；`--format events` 输出增量事件流。 |
| D6b | `events` = NDJSON，一行一个事件，UTF-8/LF；事件顺序确定；无签名。 |
| D6c | 事件集：`begin`（namespace/type/struct/class/enum/function/method/operator）、`decl`、`param`、`return`、`doc`、`alias`、`end`；每个声明带 `DeclId`。 |
| D6d | 每个声明带 `Span`：`file`/`line`/`column`/`endLine`/`endColumn`；用于编辑器跳转/局部刷新。 |
| D6e | `DeclId` 在单次 `.rcd`/events 内稳定；Desktop 用它做增量更新；不保证跨版本/跨文件永久稳定。 |
| D6f | `.rcd`/events 只含声明/别名/`//!`；不含函数体/实现/字节码/布局；events 不做文件签名。 |
| D6g | events 的 `begin` 对 function/method/operator 带 `Overload`（参数类型序列 + `Const`），用于区分同名重载；不写返回类型/形参名。 |

### 3.2 成员节点

| Kind | 字段 |
|---|---|
| `namespace` | `Kind`, `Name`, `Doc?`, `Members`（不出现 `Parameters`/`Returns`） |
| `function` | `Kind`, `Name`, `Doc?`, `Parameters[]`, `Returns`, `Aliases?`, `Access?` |
| `method` | 同上 + `Const?` + `Pure?`；构造/析构用 `Kind=constructor/destructor` |
| `operator` | `Kind`, `Symbol`, `Doc?`, `Parameters[]`, `Returns`, `Member?` |
| `type` | `Kind`, `Name`, `Doc?`, `Base?`, `Members`（来自 Base 的复制文档，不是语言声明）, `Access?` |
| `struct` | `Kind`, `Name`, `Doc?`, `Members`, `Access?` |
| `class` | `Kind`, `Name`, `Doc?`, `Base{Name,Access}?`, `Abstract?`, `Members`, `Access?` |
| `enum` | `Kind`, `Name`, `Doc?`, `Members[{Name,Value,Doc?}]` |
| `constant` | `Kind`, `Name`, `Type`, `Value`, `Doc?` |
| `variable` | `Kind`, `Name`, `Type`, `Doc?`, `Access?` |
| `member` | `Kind`, `Name`, `Type`, `Doc?`, `Access?` |

| # | 规则 |
|---|---|
| D7 | 参数 = `{Name, Type, Doc?, Required}`；`Required` 布尔（默认值/可省规则见 D05 F54a–F54e，即 Y8）；有默认值 = 非必填。 |
| D7a | 重载身份 = `Parameters[].Type` 顺序 + `Const`；不另存签名字段；同 Kind 同名节点按该键区分。 |
| D7b | `Pure?` 表示纯虚方法；`Abstract?` 表示抽象类；缺省省略/false。 |
| D8 | 返回 = `{Type, Doc?}`；`void` 也写。 |
| D9 | `Type` 用 canonical 类型文本（全限定名或语言标量词）；数组/指针/引用后缀保留。 |
| D10 | `Access` = `public/protected/private`；缺省 public（D02 T33）。 |
| D11 | `Aliases` 是别名数组（`#define` 目标可见时）；没有则省略。 |
| D12 | 文档 `Doc` 可为空串；不写 `null`；说明内的 `\n`/`"`/`\\` 按 JSON 转义。 |
| D13 | 未知 Kind：读侧跳过整节点（向前兼容）；已知 Kind 缺必填字段 → 解析错误。 |

### 3.3 生成规则

| # | 规则 |
|---|---|
| D14 | 只导出 `export` 的符号进 `.rcd`；私有符号不进。 |
| D14a | `.rcd` 不含 `limits.*` 运行期配置；配置属于 Program/ProjectModel，文档产物只描述符号。 |
| D15 | 输出顺序分三层：①根/命名空间 `Members`：namespace → type → struct → class → enum → constant → variable → function；②type/struct/class `Members`：member → method → operator → constructor → destructor；③enum `Members`：按声明顺序。同层按名字稳定排序；同名重载再按参数类型序列 + `Const` 排序。 |
| D16 | `.rcd` 只来自 `.rcl` 的声明信息、`alias` 别名与 `//!` 结构化注释；函数体/实现/字节码/布局偏移不进 `.rcd`。 |
| D17 | `.rcl` 生成前跑校验器；失败不生成。 |
| D18 | 输出 JSON 稳定：固定键序、2 空格缩进、LF 行尾、UTF-8 无 BOM；同一输入两次逐字节相同。 |
| D19 | 签名是 `.rcd` 顶层可选 `Signature` 对象：`{Alg:1, Mac:"hex"}`；签名域 `"RC-RCD"`，覆盖“去掉 `Signature` 字段后的 canonical JSON”；`sign` 重写文件加入该字段，`verify` 去掉该字段后重算；无签名时省略 `Signature`。算法与 D06 M17/M18 相同。 |
| D20 | 剥离 `DEBUG` 不影响 `.rcd`；`.rcd` 不含实现/字节码/布局偏移。 |

---

## 4. 语言包与 `.rcd` 的消费边界

| # | 规则 |
|---|---|
| D21 | Core 只产出 canonical `.rcd`；不按语言包翻译字段名/种类词/类型词。 |
| D22 | Reader/Desktop 渲染时按包映射标签（`Name/Type/Doc/...`）、种类词、类型词；映射失败原样显示 canonical。 |
| D23 | 语言包不参与 `.rcd` 的生成/指纹/签名；同一 `.rcl` 用不同包编译出的 `.rcd` 必须逐字节相同。 |
| D24 | `.rcd` 读侧大小写不敏感（键名），写侧 PascalCase；未知键忽略。 |
| D25 | 错误文本不翻译（D01 A31）；`.rcd` 是文档面，不承载错误模板。 |

---

## 5. 校验与失败

| # | 规则 |
|---|---|
| D26 | 语言包：JSON 语法、字段类型、canonical 在表、别名唯一、别名单词、包 id 安全；任一失败 → 编译/装载错误。 |
| D27 | 首行 `--lang` 非法/包不存在/设置字段错 → 错误，带 id/路径。 |
| D28 | `//!`：未知 tag、悬空文档、重复 return/param、`type` 覆盖错名/重复、参数名找不到 → 编译错误；错误带文件:行。 |
| D29 | `.rcd`：`.rcl` 坏/指纹不符/校验失败 → 不生成；读侧坏 JSON → 解析错误，不半读。 |
| D30 | 所有文档/包错误不得影响已生成产物；失败不写半文件（临时文件 + rename）。 |

---

## 6. 决策表（本稿已定，待你确认）

| # | 问题 | 选项 | 决定 |
|---|---|---|---|
| Q1 | 语言包格式 | A JSON（id/settings/words/directives/docTags）；B 文本行；C 二进制 | **A**：可读、可版本化 |
| Q2 | 包目录 | A `<root>/langs/<id>.json`；B `lang/`；C 任意路径 | **A**：固定布局 |
| Q3 | 默认包 | A builtin canonical；B zh；C en | **A**：无包即 canonical |
| Q4 | 归一化范围 | A 仅关键字；B 关键字+标识符；C 全部 | **A**：05 §1.4 |
| Q5 | case/width | A 包开关；B 固定；C 不支持 | **A**：只作用关键字 |
| Q6 | 别名冲突 | A 报错；B 后者覆盖；C 忽略 | **A**：不静默 |
| Q7 | 未知 canonical | A 报错；B 忽略；C 警告 | **A**：防拼写漂移 |
| Q8 | docTags | A 可选映射；B 不做；C 只 ASCII | **A**：中文 tag 可用 |
| Q9 | 注释种类 | A `//` + `//!`；B 加块注释；C 只 `//` | **A**：块注释不支持 |
| Q10 | 文档挂载 | A 下一声明；B 前一声明；C 手动 | **A**：自然 |
| Q11 | 悬空文档 | A 报错；B 丢弃；C 警告 | **A**：防丢文档 |
| Q12 | 重复 tag | A 报错；B 后者覆盖；C 保留全部 | **A**：return/param 唯一 |
| Q13 | `//!` 元数据 | A 不支持（Builder ProjectModel）；B 支持；C 可选 | **A**：D00 |
| Q14 | `.rcd` 格式 | A JSON PascalCase；B YAML；C 二进制 | **A**：v300 口径 |
| Q15 | `.rcd` 来源 | A 只 `.rcl`；B `.rc`/`.rcl`；C 任意 | **A**：D08/D09 |
| Q16 | 文档合并 | A 脚本优先、库兜底；B 库优先；C 报冲突 | **A**：更具体优先 |
| Q17 | 输出确定性 | A 固定键序/排序/2 空格/LF；B 随意；C 压缩 | **A**：可 diff/可签名 |
| Q18 | `.rcd` 签名 | A 可选域签名；B 必须；C 不做 | **A**：D06 |
| Q19 | 渲染职责 | A 消费方按包渲染；B Core 渲染；C 不渲染 | **A**：核心不翻译 |
| Q20 | 旧行式/旧 tag | A 不兼容；B 兼容；C 迁移层 | **A**：新格式 |

---

## 7. 确认清单（全部有决定）

| # | 事项 | 决定 |
|---|---|---|
| C1 | §6 Q1–Q20 的决定 | 全按决定；逐条改请指出编号 |
| C2 | 语言包 JSON/目录/默认（§1） | 按决定 |
| C3 | `//!` 语法/tag/挂载（§2） | 按决定 |
| C4 | `.rcd` 结构/生成/确定性（§3） | 按决定 |
| C5 | 渲染边界/失败（§4–§5） | 按决定 |

> 确认后本文件升为 **v1.0 已确认**，写入 D11；然后进入 D10（测试与验收）。
