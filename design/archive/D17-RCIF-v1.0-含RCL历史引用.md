# D17 RCIF 二进制格式规范

> **状态**：**已关闭 v1.0（2026-12-01；2026-12-03 修订范围）**——保留 `.rci` RCIF；`.rcl` 已移出为源码包（D21）
> **范围**：`.rci` 单文件 IR；`.rcl` 章节仅历史，现行以 D21 为准
> **前置**：D02、D03、D04、D05、D06、D13、D14、D18、D19、D20、L0、L1
> **性质**：RCIF 是 IR 交换格式；`.rcl` 不再使用 RCIF。

---

## 1. 不变式

```text
RCIF = IR 交换格式
.rci = 单文件 IR
.rcl = 自包含生态库 IR
.rcl 构建时合并 .rcl 依赖
.rcl DEPENDS 只列标准库
无 META
无身份指纹
无 name/version 核心字段
无运行时 VFS
无核心签名
```

```text
.rc 源 import 图：允许 SCC
.rcl 产物：自包含，无 .rcl 依赖
初始化图：必须 DAG
export：唯一对外可见性
std_origin：不得进入最终 EXPORTS
```

## 2. 容器

| 容器 | kind | EXPORTS |
|---|---:|---|
| `.rci` | 1 | 禁止 |
| `.rcl` | 2 | 必须 |

`.rci` 隐式单 unit；`.rcl` 用 Function.unit_id 区分来源。

## 3. Header

64B，小端：

| 偏移 | 大小 | 字段 |
|---:|---:|---|
| 0 | 4 | magic `RCIF` |
| 4 | 2 | format_major = 1 |
| 6 | 2 | format_minor = 0 |
| 8 | 2 | reserved |
| 10 | 2 | header_size = 64 |
| 12 | 1 | kind |
| 13 | 1 | endian = 1 |
| 14 | 2 | flags |
| 16 | 4 | segment_count |
| 20 | 4 | reserved |
| 24 | 8 | file_size |
| 32 | 8 | required_features |
| 40 | 8 | optional_features |
| 48 | 2 | target_id |
| 50 | 14 | reserved |

flags：

```text
bit0 has_debug
bit1..15 reserved
```

features：

```text
bit0 core
bit1 templates
bit2 embed
bit3 debug
bit4 target_conditions
bit5 docs
bit6 aliases
bit7..63 reserved
```

target_id：

```text
0 portable
1 windows-x86
2 windows-x64
3 linux-x86
4 linux-x64
```

模块身份：

```text
不存 name
不存 version
不存 abi_major
不依赖文件名
```

```text
模块节点由依赖名/路径在编译期解析
RCIF 不声明自身身份
```

## 4. 段表

每项 24B：

```text
u16 id
u16 flags
u64 offset
u64 size
u32 reserved
```

flags：

```text
bit0 required
bit1 optional
```

规则：

```text
按 id 升序
不重复
不重叠
8B 对齐
DEBUG 最后
```

## 5. 段 ID

| id | 段 | `.rci` | `.rcl` |
|---:|---|---|---|
| 0x01 | IR | 必须 | 必须 |
| 0x02 | STRINGS | 必须 | 必须 |
| 0x03 | CONST | 必须 | 必须 |
| 0x04 | TYPES | 必须 | 必须 |
| 0x05 | SYMBOLS | 必须 | 必须 |
| 0x06 | EXPORTS | 禁止 | 必须 |
| 0x07 | IMPORTS | 必须 | 必须 |
| 0x08 | DEPENDS | 必须 | 必须 |
| 0x09 | GLOBALS | 必须 | 必须 |
| 0x0A | TEMPLATES | 可选 | 可选 |
| 0x0B | EMBED | 可选 | 可选 |
| 0x0C | EXTINFO | 可选 | 可选 |
| 0x0D | DOCS | 可选 | 可选 |
| 0x0E | TARGETS | 可选 | 可选 |
| 0x0F | ALIASES | 可选 | 可选 |
| 0x10 | DEBUG | 可选，最后 | 可选，最后 |

无 UNITS。

## 6. 编码

```text
u8/u16/u32/u64 小端
varuint LEB128，最多 10B
string_ref → STRINGS
id → varuint
```

## 7. STRINGS

```text
u32 string_count
string[string_count]

string:
  varuint length
  u8 bytes[length]
```

只放语义名称：

```text
符号名
导出名/别名
导入名/provider
依赖名/版本
DOCS tag/text
EMBED 虚拟路径
```

不放源文件路径；源路径只在 DEBUG。

## 8. IR

IR 头：

```text
u32 function_count
```

Function：

```text
varuint func_id
varuint symbol_id
u16 target_id
u32 unit_id
u16 flags
varuint local_count
varuint block_count
varuint exception_count
if flags.template_body:
  varuint template_id
  varuint member_index
Block[block_count]
Exception[exception_count]
```

flags：

```text
bit0 template_body
bit1 specialization_body
```

Block：

```text
varuint block_id
varuint inst_count
Instruction[inst_count]
```

最后一条指令必须是 terminator。

Instruction：

```text
u16 opcode
u8 flags
varuint type_ref
varuint operand_count
Operand[operand_count]
```

Operand：

```text
u8 kind
varuint value
```

kind：

```text
0 value_id
1 const_id
2 symbol_id
3 block_id
4 field_id
5 immediate
6 import_id
```

Exception：

```text
varuint try_block
varuint catch_block
varuint cleanup_block
varuint catch_type
u16 flags
```

规则：

```text
try_block/catch_block/cleanup_block 必须在本函数
0 = 无
catch_type = 0 表示 catch-all
异常表是 try/catch 的权威元数据
TRY_BEGIN/TRY_END/CATCH 指令必须与表一致

target_id 必须 0 或 TARGETS
同 symbol+target 唯一
变体签名一致
exact target > 0
无匹配 → 错误
```

## 9. Opcode

| opcode | 名称 | 语义 |
|---:|---|---|
| 0x00 | NOP | 空操作 |
| 0x01 | CONST | 压常量 |
| 0x02 | ARG | 读参数 |
| 0x03 | LOCAL | 读局部 |
| 0x04 | GLOBAL | 读全局 |
| 0x05 | LOAD | 地址→值 |
| 0x06 | STORE | 值→地址 |
| 0x07 | ADDR_LOCAL | 局部地址 |
| 0x08 | ADDR_GLOBAL | 全局地址 |
| 0x09 | ADDR_FIELD | 字段地址 |
| 0x0A | ADDR_ELEM | 元素地址 |
| 0x0B | FIELD | 字段值 |
| 0x0C | ELEM | 元素值 |
| 0x0D | ADD | 加 |
| 0x0E | SUB | 减 |
| 0x0F | MUL | 乘 |
| 0x10 | DIV | 除 |
| 0x11 | MOD | 模 |
| 0x12 | NEG | 取负 |
| 0x13 | AND | 位与 |
| 0x14 | OR | 位或 |
| 0x15 | XOR | 位异或 |
| 0x16 | NOT | 位非 |
| 0x17 | SHL | 左移 |
| 0x18 | SHR | 右移 |
| 0x19 | EQ | 等于 |
| 0x1A | NE | 不等于 |
| 0x1B | LT | 小于 |
| 0x1C | LE | 小于等于 |
| 0x1D | GT | 大于 |
| 0x1E | GE | 大于等于 |
| 0x1F | LAND | 逻辑与 |
| 0x20 | LOR | 逻辑或 |
| 0x21 | LNOT | 逻辑非 |
| 0x22 | CAST | 转换 |
| 0x23 | BITCAST | 位重解释 |
| 0x24 | CALL | 直接调用 |
| 0x25 | CALL_INDIRECT | 函数指针调用 |
| 0x26 | CALL_METHOD | 方法调用 |
| 0x27 | CALL_NATIVE | native 调用 |
| 0x28 | RET | 返回 |
| 0x29 | BR | 跳转 |
| 0x2A | COND_BR | 条件跳转 |
| 0x2B | SWITCH | 多路跳转 |
| 0x2C | UNREACHABLE | 不可达 |
| 0x2D | NEW | 分配 |
| 0x2E | DELETE | 释放/析构 |
| 0x2F | CONSTRUCT | 构造 |
| 0x30 | DESTRUCT | 析构 |
| 0x31 | COPY | 值拷贝 |
| 0x32 | MOVE | 值移动 |
| 0x33 | MAKE_RECORD | 构造记录 |
| 0x34 | EXTRACT | 取成员 |
| 0x35 | MAKE_ARRAY | 构造数组 |
| 0x36 | THROW | 抛出 |
| 0x37 | TRY_BEGIN | try 开始 |
| 0x38 | TRY_END | try 结束 |
| 0x39 | CATCH | catch |
| 0x3A | CLEANUP | 清理 |
| 0x3B | TYPEID | 取 typeid |

调用操作数：

```text
CALL          symbol_id
CALL_NATIVE   import_id
CALL_INDIRECT value_id
CALL_METHOD   symbol_id
```

## 10. CONST

```text
u32 const_count
Const {
  varuint const_id
  u8 kind
  varuint type_ref
  payload
}
```

kind：

```text
0 i64
1 u64
2 f64
3 string
4 bytes
5 type_ref
6 null
```

## 11. TYPES

```text
u32 type_count
Type {
  varuint type_id
  u8 kind
  u16 flags
  varuint name_ref
  varuint base_type_id
  varuint item_count
  TypeItem[item_count]
}
```

TypeItem 公共头：

```text
u8 role
u16 flags
```

role：

```text
0 field
1 parameter
2 return
3 enum_value
4 type_param
5 capture
6 method
7 constructor
8 destructor
9 operator
10 nested_type
```

role 子记录：

```text
field:
  name_ref, type_id, visibility

parameter:
  name_ref, type_id, default_kind, default_ref

return:
  type_id

enum_value:
  name_ref, value_bits

type_param:
  name_ref, param_kind

capture:
  name_ref, type_id

method:
  name_ref, symbol_id, signature_ref, visibility, slot

constructor:
  symbol_id, signature_ref, visibility

destructor:
  symbol_id, signature_ref, visibility

operator:
  symbol_id, signature_ref, visibility

nested_type:
  name_ref, type_id, visibility
```

kind：

```text
0 void
1 bool
2 char
3 int
4 float
5 record
6 class
7 enum
8 pointer
9 array
10 function
11 method
12 type_param
13 nominal
14 group
15 pack
```

flags：

```text
bit0 std_origin
bit1 const
bit2 virtual
bit3 override
bit4 final
bit5 thread_local
bit6 vtable
```

TypeId：

```text
canonical semantic bytes
owner + qualified name + kind + base + items
不含 target size/align/offset
不含默认参数
```

规则：

```text
TypeId 目标无关
布局按 target 重算
方法 slot 参与 TypeId
默认参数不参与 TypeId
alias/using 不产生 TypeId
跨模块只认 TypeId
method.slot = 0xFFFF 表示非虚/无槽位
vtable 槽位由 class 的 method 项按 slot 排序
```

TypeId canonical：

```text
TypeId = RCIF-TYPE-v1 的 canonical bytes
不落盘；由 TYPES + SYMBOLS 计算
相等判断 = 完整 bytes 相等
```

编码原语：

```text
u8/u16/u64 小端
varuint LEB128
string   = varuint length + UTF-8 bytes
TypeRef  = tag u8 + payload
  tag 0 = NominalRef(owner, name)
  tag 1 = varuint len + TypeId bytes
```

TypeId 头：

```text
domain = "RCIF-TYPE-v1\0"
u8 kind
u16 semantic_flags
```

semantic_flags 只含：

```text
bit0 const
bit1 virtual
bit2 override
bit3 final
bit4 vtable
```

不参与：

```text
local type_id
target size/align/offset
std_origin
默认参数
source location
symbol_id
```

nominal：

```text
owner string
name string
base TypeRef (0 表示无)
item_count varuint
item[item_count]
```

structural：

```text
pointer:  pointee TypeRef
array:    element TypeRef + rank/bounds
function: return TypeRef + param TypeRef[]
method:   return TypeRef + param TypeRef[] + const flag
group:    item TypeRef[]
pack:     item TypeRef[]
type_param: index + name
```

item 编码：

```text
role u8
flags u16
name string
slot u16
visibility u8
param_kind u8
value_bits u64
TypeRef / signature TypeRef
```

规则：

```text
字段按声明顺序
参数按声明顺序
枚举值按声明顺序
方法按 slot 升序，再按 name
组/包按声明顺序
禁止哈希表顺序
```

递归：

```text
nominal 类型在嵌套位置只写 NominalRef(owner,name)
不展开完整 TypeId
因此 Node -> Node* -> NominalRef(Node) 可终止
```

方法项：

```text
method:
  name_ref
  symbol_id
  signature_ref
  visibility
  slot        // u16；0xFFFF = 无

constructor/destructor/operator:
  symbol_id
  signature_ref
  visibility
```

## 12. SYMBOLS

```text
u32 symbol_count
Symbol {
  varuint symbol_id
  varuint name_ref
  u8 kind
  u16 flags
  varuint signature_ref
  varuint definition_ref
}
```

kind：

```text
0 function
1 type
2 global
3 constant
4 template_group
5 template_member
```

flags：

```text
bit0 exported
bit1 const
bit2 thread_local
bit3 std_origin
bit4 template_member
bit5 static_local
bit6 operator
bit7 method_const
```

规则：

```text
.rci 可带 exported 意图，无 EXPORTS
.rcl 最终接口在 EXPORTS
无 export → file-local
签名统一由 SYMBOLS.signature_ref 提供
```

## 13. EXPORTS

只在 `.rcl`：

```text
u32 export_count
Export {
  varuint export_id
  varuint symbol_id
  varuint name_ref
  u8 kind
}
```

规则：

```text
symbol flags.exported = 1
std_origin = 0
name 唯一
kind 一致
签名取 SYMBOLS.signature_ref
```

## 14. IMPORTS

```text
u32 import_count
Import {
  varuint import_id
  varuint name_ref
  varuint provider_ref
  u8 kind
  varuint signature_ref
  u16 flags
}
```

规则：

```text
provider_ref 指向 STRINGS
仅 native/host/external
.rcl 依赖构建期合并，不进 IMPORTS
.rcl 依赖不写入最终产物
```

## 15. DEPENDS

```text
u32 depend_count
Depend {
  varuint name_ref
  u16 flags
}
```

规则：

```text
只记录标准库模块
禁止记录 .rcl 依赖
不记录 version
不记录 abi
不记录指纹
name_ref 指向 STRINGS
标准库不链接
标准库已编译进当前 .rcl
DEPENDS 仅用于构建/溯源/缓存
```

## 16. GLOBALS

```text
u32 global_count
Global {
  varuint global_id
  varuint symbol_id
  varuint type_id
  u8 init_kind
  varuint init_ref
  u16 flags
}
```

init_kind：

```text
0 zero
1 const
2 function
```

flags：

```text
bit0 static_local
bit1 thread_local
bit2 init_guard
```

规则：

```text
无顶层 static
局部 static → 隐藏 global + static_local + init_guard
初始化图合并期计算
环 → 错误
```

## 17. TEMPLATES

```text
u32 template_count
Template {
  varuint template_id
  u8 kind
  varuint name_ref
  varuint param_count
  TemplateParam[param_count]
  varuint member_count
  TemplateMember[member_count]
  varuint specialization_count
  Specialization[specialization_count]
}
```

TemplateParam：

```text
varuint name_ref
u8 kind        // type / value / pack
varuint type_ref
```

TemplateMember：

```text
varuint symbol_id
u8 kind
varuint body_count
TemplateBody[body_count]
u16 flags
```

TemplateBody：

```text
u16 target_id
varuint func_id
```

Specialization：

```text
varuint pattern_ref
varuint body_count
TemplateBody[body_count]
u16 flags
```

规则：

```text
只存声明/成员/体 IR
不存实例
模板组 symbol 不可 export
成员 template_member 可 export
AOT 不导出模板
模板体可变体：target_id 0 或 TARGETS
exact target > 0
```

## 18. EMBED

```text
u32 resource_count
Resource {
  varuint path_ref
  u64 size
  u8 bytes[size]
}
```

```text
path_ref 虚拟路径
path 唯一
不存源路径
```

## 19. EXTINFO

```text
varuint media_type_ref
u8 encoding
varuint length
u8 bytes[length]
```

约定：

```text
application/vnd.run-code.extinfo+json
project/limits
```

不参与合并/类型/ABI。

## 20. DOCS

```text
u32 doc_count
Doc {
  varuint symbol_id
  varuint tag_ref
  varuint text_ref
}
```

不参与合并/ABI；最终过滤。

## 21. TARGETS

```text
u16 target_count
u16 target_id[target_count]
```

```text
1..4
升序、唯一
不含 0
有变体时必须存在
```

## 22. ALIASES

```text
u32 alias_count
Alias {
  varuint alias_name_ref
  varuint target_count
  varuint target_ref[target_count]
}
```

```text
.rci target_ref = symbol_id
.rcl target_ref = export_id
target_count >= 1
alias 名唯一
std 目标不得进最终 ALIASES
合并后丢弃
```

## 23. DEBUG

```text
u32 source_count
Source {
  varuint source_id
  varuint path_len
  u8 path[path_len]
}
u32 line_map_count
LineMap[...]
u32 local_map_count
LocalMap[...]
```

规则：

```text
可选
最后
路径相对/规范化
不进入 STRINGS
```

## 24. 合并

```text
1. 读 .rci/.rcl
2. 校验 header/段表
3. 选 target 变体
4. 构建 .rcl 时：递归合并导出的 .rcl 依赖
5. 注册 TYPES/SYMBOLS/TEMPLATES
6. TypeId 去重
7. 解析 IMPORTS
8. 合并 IR/GLOBALS/EMBED/DOCS
9. 建初始化图；环 → 错误
10. 建 EXPORTS：exported 且 !std_origin
11. 解析 ALIASES；丢弃
12. 输出自包含 .rcl 或 Program
```

规则：

```text
.rcl 产物自包含
.rcl 不记录 .rcl 依赖
.rcl DEPENDS 只列标准库
标准库编译期合并，不链接
```

不经过链接器。

## 25. 校验

```text
magic/版本
header_size/file_size
段表对齐/重叠/顺序
DEBUG 最后
varint/ID 越界
target_id 合法
同 symbol+target 唯一
变体签名一致
异常表 block 合法
export/std_origin
初始化环
alias 目标
DEPENDS 仅标准库
```

## 26. 版本

```text
format 1.0
16 段
无 UNITS
无 signed
无 visibility
无 terminator_kind
```

## 27. 结论

```text
.rci = 单文件 IR
.rcl = 合并型生态库 IR
import 环允许
初始化环禁止
std 不进最终导出
alias 合并后丢弃
```

未开始实现。
