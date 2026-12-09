> 状态：历史归档，不具规范效力
> 来源：RCIF 重建初稿（17 段，含 UNITS）
> 现行口径：D17 v1.0 优化版（2026-12-01，16 段）
> 归档日期：2026-12-01

# D17 RCIF 二进制格式规范（重建）

> **状态**：**已关闭 v1.0（2026-12-01）**——按当前语言/模块设计重建；**未实现**
> **范围**：`.rci` 单文件 IR、`.rcl` 可合并生态库 IR
> **前置**：D02、D03、D04、D05、D06、D13、D14、D18、D19、D20、L0、L1
> **性质**：RCIF 是 IR 交换格式，不是运行时库格式；`.rcl` 合并进 Program，不进入传统链接器。

---

## 1. 设计不变式

```text
RCIF = IR 交换格式
.rci = 单文件 IR 中间产物
.rcl = 生态库 IR，合并进 Program
无 META
无身份指纹
无 name/version 核心字段
无运行时 VFS
```

合并：

```text
import 图：允许 SCC
初始化图：必须 DAG
```

可见性：

```text
export      对外可见
无 export   文件内
```

标准库：

```text
std_origin 符号可项目内再导出
std_origin 符号不得进入最终 .rcl EXPORTS
```

## 2. 容器

| 容器 | kind | EXPORTS | UNITS |
|---|---:|---|---|
| `.rci` | 1 | 禁止 | 恰好 1 |
| `.rcl` | 2 | 必须 | >= 1 |

`.rcl` 不是 link input；先合并进 Program。

## 3. Header

64B，小端：

| 偏移 | 大小 | 字段 |
|---:|---:|---|
| 0 | 4 | magic `RCIF` |
| 4 | 2 | format_major = 1 |
| 6 | 2 | format_minor = 0 |
| 8 | 2 | abi_major |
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
bit0 target_specific
bit1 has_debug
bit2 signed
bit3..15 reserved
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

规则：

```text
header_size 必须 64
file_size 必须等于实际文件大小
format_major/minor 必须 1.0
未知 required feature → 拒绝
未知 optional feature → 跳过
```

## 4. 段表

每项 32B：

```text
u16 id
u16 flags
u32 reserved
u64 offset
u64 size
u64 reserved
```

段 flags：

```text
bit0 required
bit1 optional
bit2..15 reserved
```

规则：

```text
按 id 升序
不重复
不重叠
8B 对齐
落在 [64 + segment_count*32, file_size]
DEBUG 必须最后
```

## 5. 段 ID

| id | 段 | `.rci` | `.rcl` |
|---:|---|---|---|
| 0x01 | IR | 必须 | 必须 |
| 0x02 | UNITS | 必须 | 必须 |
| 0x03 | STRINGS | 必须 | 必须 |
| 0x04 | CONST | 必须 | 必须 |
| 0x05 | TYPES | 必须 | 必须 |
| 0x06 | SYMBOLS | 必须 | 必须 |
| 0x07 | EXPORTS | 禁止 | 必须 |
| 0x08 | IMPORTS | 必须 | 必须 |
| 0x09 | DEPENDS | 必须 | 必须 |
| 0x0A | GLOBALS | 必须 | 必须 |
| 0x0B | TEMPLATES | 可选 | 可选 |
| 0x0C | EMBED | 可选 | 可选 |
| 0x0D | EXTINFO | 可选 | 可选 |
| 0x0E | DOCS | 可选 | 可选 |
| 0x0F | TARGETS | 可选 | 可选 |
| 0x10 | ALIASES | 可选 | 可选 |
| 0x11 | DEBUG | 可选，最后 | 可选，最后 |

未知段：

```text
optional → 跳过
required → 拒绝
```

## 6. 基本编码

```text
u8/u16/u32/u64  小端
varuint         无符号 LEB128，最多 10 字节
string_ref      STRINGS 索引
id              varuint
```

所有跨段引用用 ID/索引，不用偏移/指针。

## 7. STRINGS

```text
u32 string_count
string[string_count]

string:
  varuint length
  u8 bytes[length]
```

规则：

```text
UTF-8
唯一
顺序确定
所有 name_ref/tag_ref/text_ref/media_type_ref 指向 STRINGS
EXTINFO JSON 内的字符串不强制入表
```

## 8. IR

IR 头：

```text
u32 function_count
u32 block_count
u32 instruction_count
```

Function：

```text
varuint func_id
varuint symbol_id
u16 target_id
varuint signature_type
varuint unit_id
u16 flags
varuint local_count
varuint block_count
varuint instruction_count
Block[block_count]
```

Block：

```text
varuint block_id
varuint inst_count
u8 terminator_kind
Instruction[inst_count]
```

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

规则：

```text
type_ref 必须在 TYPES
symbol_id 必须在 SYMBOLS
const_id 必须在 CONST
block_id 必须在本函数
import_id 必须在 IMPORTS
target_id 必须在 TARGETS 或为 0
同一 symbol + target 至多一个
变体签名必须一致
选择 exact target > 0
无匹配 → 错误
```

terminator_kind：

```text
0 fallthrough
1 ret
2 br
3 cond_br
4 switch
5 throw
```

## 9. IR opcode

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

```text
0x3C–0x7F 保留
0x80–0xFF 扩展
```

## 10. UNITS

```text
u32 unit_count
Unit[unit_count]
```

Unit：

```text
varuint unit_id
varuint source_id
varuint debug_file_id
u64 ir_offset
u64 ir_size
```

规则：

```text
.rci 恰好 1 个 unit
.rcl 至少 1 个 unit
source_id/debug_file_id 指向 STRINGS
ir_offset 相对 IR 段
```

## 11. CONST

```text
u32 const_count
Const[const_count]
```

Const：

```text
varuint const_id
u8 kind
varuint type_ref
payload
```

kind：

```text
0 i64
1 u64
2 f64
3 string
4 bytes
5 type_ref
```

string payload：

```text
varuint length
u8 bytes[length]
```

## 12. TYPES

```text
u32 type_count
Type[type_count]
```

Type：

```text
varuint type_id
varuint type_key_len
u8 type_key[type_key_len]
u8 kind
u16 flags
varuint name_ref
varuint base_type_id
varuint member_count
Member[member_count]
```

Member：

```text
varuint name_ref
varuint type_id
u8 visibility
u16 flags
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
```

flags：

```text
bit0 std_origin
bit1..15 reserved
```

TypeId：

```text
canonical semantic bytes
owner + qualified name + kind + base + members/params
不含 target 相关 size/align/offset
```

规则：

```text
TypeId 目标无关
布局由 target 重算
type 是 nominal，必须区别于 Base
alias/using 不产生 TypeId
跨模块只认 TypeId
```

## 13. SYMBOLS

```text
u32 symbol_count
Symbol[symbol_count]
```

Symbol：

```text
varuint symbol_id
varuint name_ref
u8 kind
u8 visibility
u16 flags
varuint signature_ref
varuint definition_ref
```

kind：

```text
0 function
1 type
2 global
3 constant
4 template_group
```

visibility：

```text
0 file-local
1 exported
```

flags：

```text
bit0 exported
bit1 const
bit2 thread_local
bit3 std_origin
bit4 template_member
bit5..15 reserved
```

规则：

```text
visibility=1 ⇔ flags.bit0=1
name_ref 为全限定名
.rci 可带 exported 意图，无 EXPORTS
.rcl 最终接口在 EXPORTS
file-local 符号保留 IR，不可跨模块命名
std_origin 不得进入最终 EXPORTS
```

## 14. EXPORTS

只在 `.rcl`：

```text
u32 export_count
Export[export_count]
```

Export：

```text
varuint export_id
varuint symbol_id
varuint name_ref
u8 kind
varuint signature_ref
```

规则：

```text
symbol_id 必须存在
visibility 必须 1
std_origin 必须 0
export 名唯一
kind 与符号一致
```

## 15. IMPORTS

```text
u32 import_count
Import[import_count]
```

Import：

```text
varuint import_id
varuint name_ref
varuint provider_ref
u8 kind
varuint signature_ref
u16 flags
```

规则：

```text
provider_ref 指向 STRINGS
仅 native/host/external
.rcl 依赖不写 IMPORTS；依赖走 DEPENDS 并合并
import_id 供 IR OPERAND kind=6 使用
```

## 16. DEPENDS

```text
u32 depend_count
Depend[depend_count]
```

Depend：

```text
varuint depend_id
varuint name_ref
varuint version_ref
u16 abi_major
u16 flags
```

规则：

```text
name_ref/version_ref 指向 STRINGS
无指纹
import 图允许 SCC
依赖递归合并
初始化图必须 DAG
```

## 17. GLOBALS

```text
u32 global_count
Global[global_count]
```

Global：

```text
varuint global_id
varuint symbol_id
varuint type_id
u8 init_kind
varuint init_ref
u16 flags
```

init_kind：

```text
0 zero
1 const
2 function
```

规则：

```text
无顶层 static
初始化依赖在合并期建图
初始化环 → 编译错误
```

## 18. TEMPLATES

```text
u32 template_count
Template[template_count]
```

Template：

```text
varuint template_id
u8 kind
varuint name_ref
varuint param_count
TemplateParam[param_count]
varuint pattern_ref
varuint body_ref
varuint specialization_count
Specialization[specialization_count]
```

kind：

```text
0 primary
1 partial
2 full
```

规则：

```text
只存模板定义/体 IR
不存实例
模板组本身不可 export
组内声明可 export
AOT 不导出模板
```

## 19. EMBED

```text
u32 resource_count
Resource[resource_count]
```

Resource：

```text
varuint resource_id
varuint path_ref
u64 size
u8 bytes[size]
```

规则：

```text
path_ref 为虚拟路径
不存源路径
```

## 20. EXTINFO

```text
varuint media_type_ref
u8 encoding
varuint length
u8 bytes[length]
```

encoding：

```text
0 UTF-8
1 binary
```

约定：

```text
media_type = application/vnd.run-code.extinfo+json
bytes = project/limits JSON
```

规则：

```text
可选
不参与合并/类型/ABI
无 META
```

## 21. DOCS

```text
u32 doc_count
Doc[doc_count]
```

Doc：

```text
varuint doc_id
varuint symbol_id
varuint tag_ref
varuint text_ref
```

规则：

```text
可选
不参与合并/ABI
最终 JIT/AOT 过滤
```

## 22. TARGETS

```text
u16 target_count
u16 target_id[target_count]
```

规则：

```text
1..4
升序、唯一
不含 0
有 target 变体时必须存在
平台/位数条件编译期展开为精确 target
段内不存 mask
```

## 23. ALIASES

```text
u32 alias_count
Alias[alias_count]
```

Alias：

```text
varuint alias_name_ref
varuint target_count
varuint target_ref[target_count]
```

target_ref：

```text
.rci → symbol_id
.rcl → export_id
```

规则：

```text
alias 不分配 symbol_id
alias 不进 SYMBOLS
alias 不进 TypeId
alias 名唯一
不得与 export 名冲突
target_count >= 1
.rci alias 合并时继承
仅最终导出的目标进入 .rcl
std_origin 目标不得进入最终 ALIASES
合并后丢弃
不进入 .rcs/JIT/AOT
```

## 24. DEBUG

```text
u32 source_file_count
SourceFile[source_file_count]
u32 line_map_count
LineMap[line_map_count]
u32 local_map_count
LocalMap[local_map_count]
```

规则：

```text
可选
必须最后
发布版可省略
```

## 25. 合并语义

```text
1. 读 .rci/.rcl
2. 校验 header/段表
3. 选 target 变体
4. 递归读 DEPENDS；允许 SCC
5. 注册 TYPES/SYMBOLS/TEMPLATES
6. TypeId 去重
7. 解析 IMPORTS
8. 合并 IR/GLOBALS/EMBED/DOCS
9. 建初始化图；环 → 错误
10. 建 EXPORTS：visibility=1 且 std_origin=0
11. 解析 ALIASES；丢弃
12. 输出 Program 给 JIT/AOT
```

不经过：

```text
传统链接器
符号重定位
运行时库装载
```

## 26. 校验

```text
magic/格式版本
header_size/file_size
段表对齐/重叠/顺序
DEBUG 最后
varint 越界
ID 越界
target_id 合法
同 symbol+target 唯一
变体签名一致
visibility/export 一致
std_origin 不进 EXPORTS/ALIASES
初始化环
别名目标存在
```

## 27. 版本

```text
format 1.0
不升版本
DOCS/TARGETS/ALIASES 已并入 1.0
无 META
```

## 28. 结论

```text
.rci = 单文件 IR
.rcl = 合并型生态库 IR
import 环允许
初始化环禁止
std 不进最终导出
alias 合并后丢弃
无链接器
```

未开始实现。
