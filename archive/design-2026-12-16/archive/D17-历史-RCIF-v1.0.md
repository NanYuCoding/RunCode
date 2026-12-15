> 状态：历史归档，不具规范效力
> 来源：重建前 D17 RCIF 规范
> 现行口径：D17 重建 v1.0（2026-12-01）
> 归档日期：2026-12-01

# D17 RCIF 二进制格式规范（已关闭）

> **状态**：**已关闭 v1.0（2026-12-01）**——DOCS/TARGETS/ALIASES 已并入；**未实现**。
> **范围**：`.rci` / `.rcl` 的统一二进制交换格式。
> **性质**：格式设计基线；可作为实现依据；不开始实现。
> **前置**：
> - `.rci` = 单文件 IR
> - `.rcl` = 多文件 IR + 接口
> - 两者只用于链接，不直接 JIT/AOT
> - `.rci` 不设 `EXPORTS` 段
> - AOT 产物不可导出模板

---

## 1. 术语

| 术语 | 含义 |
|---|---|
| RCIF | RunCode Interchange Format |
| unit | 一个源文件对应的 IR 单元 |
| module | 一个 `.rcl` 模块 |
| symbol | 函数/类型/全局/常量/模板组 |
| export | `.rcl` 对外接口 |
| import | 外部符号引用 |
| TypeId | 跨模块类型身份 |

规范性关键词：

```text
必须
禁止
应该
可以
```

## 2. 一致性

实现分三级：

```text
Level 1  能读
Level 2  能写
Level 3  能链接/互操作
```

只有 Level 3 才承诺跨编译器链接。

## 3. 文件类型

```text
.rci    kind = 1
.rcl    kind = 2
```

同一容器、同一段编码。

## 4. 字节序与对齐

```text
小端
8B 对齐
字符串 UTF-8
无裸指针
无内存布局直接转储
```

## 5. 头部

固定 64B。v1 取值：

```text
format_major = 1
format_minor = 0
abi_major    = 1
header_size  = 64
```

| 偏移 | 大小 | 字段 |
|---:|---:|---|
| 0 | 4 | magic `RCIF` |
| 4 | 2 | format_major |
| 6 | 2 | format_minor |
| 8 | 2 | abi_major |
| 10 | 2 | header_size = 64 |
| 12 | 1 | kind：1=rci，2=rcl |
| 13 | 1 | endian：1=LE |
| 14 | 2 | flags |
| 16 | 4 | segment_count |
| 20 | 4 | reserved |
| 24 | 8 | file_size |
| 32 | 8 | required_features |
| 40 | 8 | optional_features |
| 48 | 2 | target_id |
| 50 | 14 | reserved |
| 64 | … | segment table |

flags：

```text
bit0  target_specific
bit1  has_debug
bit2  signed
bit3..15 reserved
```

required_features / optional_features：

```text
bit0  core
bit1  templates
bit2  embed
bit3  debug
bit4  target_conditions
bit5  docs
bit6..63 reserved
```

target_id：

```text
0  portable
1  windows-x86
2  windows-x64
3  linux-x86
4  linux-x64
```

## 6. 段表

每项 32B：

| 偏移 | 大小 | 字段 |
|---:|---:|---|
| 0 | 2 | id |
| 2 | 2 | flags |
| 4 | 4 | reserved |
| 8 | 8 | offset |
| 16 | 8 | size |
| 24 | 8 | reserved |

段 flags：

```text
bit0  required
bit1  optional
bit2..15 reserved
```

规则：

```text
按 id 升序
不重复
不重叠
8B 对齐
落在 [header_size, file_size]
空段允许
DEBUG 必须最后
```

## 7. 段 ID

| id | 段 | `.rci` | `.rcl` |
|---:|---|---|---|
| `0x01` | IR | 必须 | 必须 |
| `0x02` | UNITS | 必须 | 必须 |
| `0x03` | STRINGS | 必须 | 必须 |
| `0x04` | CONST | 必须 | 必须 |
| `0x05` | TYPES | 必须 | 必须 |
| `0x06` | SYMBOLS | 必须 | 必须 |
| `0x07` | EXPORTS | **禁止** | 必须 |
| `0x08` | IMPORTS | 必须 | 必须 |
| `0x09` | DEPENDS | 必须 | 必须 |
| `0x0A` | GLOBALS | 必须 | 必须 |
| `0x0B` | TEMPLATES | 可选 | 可选 |
| `0x0C` | EMBED | 可选 | 可选 |
| `0x0D` | EXTINFO | 可选 | 可选 |
| `0x0E` | DOCS | 可选 | 可选 |
| `0x0F` | TARGETS | 可选 | 可选 |
| `0x10` | ALIASES | 可选 | 可选 |
| `0x11` | DEBUG | 可选，最后 | 可选，最后 |

未知段：

```text
optional → 跳过
required → 拒绝
```

## 8. 基本编码

```text
u8/u16/u32/u64   小端
varuint          LEB128
svarint          zigzag
f32/f64          IEEE
bool             u8 0/1
string           varuint 长度 + UTF-8
id               varuint
array            varuint 个数 + 元素
```

字符串不含 NUL 终止。

`.rci`/`.rcl` 中所有引用使用 **ID/索引**，不使用文件偏移或指针。

## 9. STRINGS 与 EXTINFO

### 9.1 STRINGS

唯一字符串表：

```text
u32 string_count
string[string_count]
```

string：

```text
varuint length
u8 bytes[length]
```

所有 `name_ref` / `media_type_ref` 指向 STRINGS。

### 9.2 EXTINFO

可选、单块、不透明：

```text
varuint media_type_ref
u8 encoding
varuint length
u8 bytes[length]
```

encoding：

```text
0  UTF-8
1  binary
```

规则：

```text
不存在 → 不影响使用
存在 → 不参与链接/类型/ABI
核心不解析
消费者可忽略
单块，不追加，不合并
```

`media_type` 示例：

```text
text/plain
application/json
application/vnd.run-code.extinfo+json
text/x-vendor
```

项目/限制约定：

```text
media_type = application/vnd.run-code.extinfo+json
encoding   = 0 (UTF-8)
bytes      = JSON
```

```json
{
  "project": {
    "name": "demo",
    "version": "1.0.0",
    "author": "",
    "license": "",
    "description": ""
  },
  "limits": {
    "max_call_depth": 512,
    "max_stack_bytes": 1048576,
    "max_frame_bytes": 65536
  }
}
```

规则：

```text
可选
不参与链接/ABI
无 META
核心不解析
```

## 9a. TARGETS 段

可选；声明本产物支持的目标。

```text
u16 target_count
u16 target_id[target_count]
```

规则：

```text
target_id 只能 1..4
升序、唯一
不含 0
header target_id=0 表示 portable
有 target 变体时必须存在
平台/位数条件在编译期展开为精确 target
段内不存平台/位数 mask
展开规则见 D20
```

## 9b. ALIASES 段

`.rci` / `.rcl` 均可选。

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

`target_ref`：

```text
.rci → symbol_id
.rcl → export_id
```

规则：

```text
.rci target_ref 必须指向 SYMBOLS
.rcl target_ref 必须指向 EXPORTS
alias 不分配 symbol_id
alias 不进 SYMBOLS
alias 不进 TypeId
alias 名唯一
不得与 export 名冲突
target_count >= 1
.rci alias 在链接时继承
仅目标最终导出的 alias 进入最终 .rcl
链接后解析并丢弃
不进入 .rcs / JIT / AOT 最终产物
```

## 10. IR 段

IR 头：

```text
u32 function_count
u32 block_count
u32 instruction_count
```

函数：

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

`target_id`：

```text
0     公共实现
1..4  目标实现
```

同一 `symbol_id` 可有：

```text
一个 target_id=0
每个 target_id 至多一个
```

变体规则：

```text
签名必须一致
target_id 必须在 TARGETS 中
同 symbol + target 重复 → 错误
选择：exact target > 0
无匹配 → 错误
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
0  value_id
1  const_id
2  symbol_id
3  block_id
4  field_id
5  immediate
```

约束：

```text
type_ref 必须在 TYPES 内
symbol_id 必须在 SYMBOLS 内
const_id 必须在 CONST 内
block_id 必须在本函数内
```

## 11. UNITS 段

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

`.rci` 必须正好 1 个 unit。
`.rcl` 至少 1 个 unit。

## 12. CONST 段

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
0  i64
1  u64
2  f64
3  string
4  bytes
5  type_ref
```

## 13. TYPES 段

```text
u32 type_count
Type[type_count]
```

Type：

```text
varuint type_id
u8 kind
u16 flags
varuint name_ref
u32 size
u16 align
varuint member_count
Member[member_count]
varuint base_type_id
varuint type_id_len
u8 type_id[type_id_len]
```

Member：

```text
varuint name_ref
varuint type_id
u32 offset
u8 visibility
u16 flags
```

kind：

```text
0  void
1  bool
2  char
3  int
4  float
5  record
6  class
7  enum
8  pointer
9  array
10 function
11 method
12 type_param
13 alias
```

TypeId：

```text
canonical structural bytes
全限定名 + 布局 + 成员 + 基类
```

跨模块只认 TypeId，不认本地 `type_id`。

## 14. SYMBOLS 段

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

flags：

```text
bit0 exported
bit1 const
bit2 thread_local
```

kind：

```text
0 function
1 type
2 global
3 constant
4 template_group
```

`.rci` 用 `exported` 标记导出意图。
`.rcl` 的最终接口在 `EXPORTS`。

## 15. EXPORTS 段

只在 `.rcl` 出现：

```text
u32 export_count
Export[export_count]
```

Export：

```text
varuint export_id
varuint symbol_id
varuint export_name_ref
u8 kind
varuint signature_ref
```

约束：

```text
symbol_id 必须存在
exported 必须为 true
export 名唯一
```

## 16. IMPORTS 段

```text
u32 import_count
Import[import_count]
```

Import：

```text
varuint import_id
varuint name_ref
u8 kind
varuint signature_ref
u16 flags
```

## 17. DEPENDS 段

```text
u32 depend_count
Depend[depend_count]
```

Depend：

```text
u8 module_id[32]
varuint name_ref
varuint version_ref
u16 abi_major
u16 flags
```

## 18. GLOBALS 段

```text
u32 global_count
Global[global_count]
```

Global：

```text
varuint global_id
varuint symbol_id
varuint type_ref
u16 flags
varuint init_ref
```

## 19. TEMPLATES 段

可选；存在时：

```text
u32 group_count
Group[group_count]
```

Group：

```text
varuint group_id
varuint param_count
Param[param_count]
varuint member_count
Member[member_count]
```

Param：

```text
u8 kind
varuint name_ref
varuint default_ref
```

Member：

```text
varuint symbol_id
u8 kind
varuint signature_ref
varuint body_ref
varuint specialization_count
Specialization[specialization_count]
```

Specialization：

```text
varuint pattern_ref
varuint body_ref
```

约束：

```text
模板实例不写入
实例由导入方生成
```

## 20. EMBED 段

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
只存 embed 资源
path_ref 指向 STRINGS
不存源路径
不存目录条目
```

## 20a. DOCS 段

可选。

```text
u32 doc_count
Doc[doc_count]
```

Doc：

```text
varuint symbol_id
varuint tag_ref
varuint text_ref
```

规则：

```text
DOCS 不参与链接
DOCS 不参与 ABI
DOCS 不影响执行
.rci/.rcl 可保留
.rcs/exe/shared 过滤
```

## 21. DEBUG 段

可选，最后：

```text
u32 source_file_count
SourceFile[source_file_count]
u32 line_map_count
LineMap[line_map_count]
u32 local_map_count
LocalMap[local_map_count]
```

发布版可完全省略。

## 22. 身份与完整性

RCIF 不定义身份指纹，也不存 name/version。

```text
abi_major 必需
name      项目/包层
version   项目/包层
```

```text
本地链接身份 = 路径/文件名
包身份       = 项目/包配置
TypeId       = 全限定名 + 结构
```

`.rcl` 文件名只用于本地定位；包管理器负责 name/version。

没有显式 version：

```text
项目/包层默认 0.0
不写入 .rcl
```

TypeId 不依赖 module name。

同名 nominal 类型冲突：

```text
链接期报错
```

哈希/指纹是编译器内部实现，不写入 RCIF，不作为跨编译器身份。

可选签名扩展负责完整性；核心不要求哈希算法。

## 23. 校验

```text
magic
format_major
abi_major
header_size
segment_count
段表范围/重叠/对齐
段哈希
DEBUG 最后
required 段存在
EXPORTS 与 kind 匹配
IR 引用有效
类型引用有效
符号引用有效
TypeId 有效
模板 feature
```

## 24. 链接语义

```text
SYMBOLS 提供定义
IMPORTS 引用外部
EXPORTS 是对外接口
DEPENDS 是模块依赖
```

```text
重复强符号 → 错误
未解析 import → 错误
TypeId 不同 → 不同类型
.rci 的 exported 标记 → 候选
.rcl 的 EXPORTS → 最终接口
```

## 25. 版本与能力

```text
format_major 不同 → 拒绝
format_minor 更高 → 尝试读
abi_major 不同 → 拒绝
required_feature 不支持 → 拒绝
optional_feature 不支持 → 忽略
```

## 26. 一致性测试

```text
读 .rci
写 .rci
读 .rcl
写 .rcl
round-trip
多 .rci → .rcl
.rcl + main → .rcs
模板实例化
符号冲突
未解析符号
截断
段重叠
未知 required feature
major 不匹配
```

## 27. 规范细化项

以下不阻塞 RCIF 核心格式，属于实现/后续规范细化：

| ID | 项 | 状态 |
|---|---|---|
| RCIF-12 | DEBUG 段格式 | 待细化 |
| RCIF-13 | 压缩 | 不纳入 v1 |
| RCIF-14 | 签名 | 可选扩展 |
| RCIF-15 | 资源 manifest | 待细化 |
| RCIF-16 | 未知段策略 | 可选忽略 |
| RCIF-17 | opcode 操作数编码 | 按指令族细化 |
| RCIF-12 | DEBUG 格式 | 否 |
| RCIF-13 | 压缩 | 否 |
| RCIF-14 | 签名 | 否 |
| RCIF-15 | 资源 manifest | 否 |
| RCIF-16 | 未知段处理策略 | 否 |

### 27.1 必须先冻结

```text
RCIF-01 IR opcode 表
RCIF-02 TypeId
RCIF-03 mangling
RCIF-04 模板编码
RCIF-05 版本矩阵
RCIF-06 一致性测试
```

### 27.2 可后置

```text
DEBUG
压缩
签名
资源 manifest
未知段策略
```

## 28. 核心规则（已定）

### 28.1 IR opcode 表

所有运算通过 `type_ref` 决定类型，不为每种类型复制 opcode。

| opcode | 名称 | 语义 |
|---:|---|---|
| `0x00` | NOP | 空操作 |
| `0x01` | CONST | 压常量 |
| `0x02` | ARG | 读参数 |
| `0x03` | LOCAL | 读局部 |
| `0x04` | GLOBAL | 读全局 |
| `0x05` | LOAD | 地址→值 |
| `0x06` | STORE | 值→地址 |
| `0x07` | ADDR_LOCAL | 局部地址 |
| `0x08` | ADDR_GLOBAL | 全局地址 |
| `0x09` | ADDR_FIELD | 字段地址 |
| `0x0A` | ADDR_ELEM | 元素地址 |
| `0x0B` | FIELD | 字段值 |
| `0x0C` | ELEM | 元素值 |
| `0x0D` | ADD | 加 |
| `0x0E` | SUB | 减 |
| `0x0F` | MUL | 乘 |
| `0x10` | DIV | 除 |
| `0x11` | MOD | 模 |
| `0x12` | NEG | 取负 |
| `0x13` | AND | 位与 |
| `0x14` | OR | 位或 |
| `0x15` | XOR | 位异或 |
| `0x16` | NOT | 位非 |
| `0x17` | SHL | 左移 |
| `0x18` | SHR | 右移 |
| `0x19` | EQ | 等于 |
| `0x1A` | NE | 不等于 |
| `0x1B` | LT | 小于 |
| `0x1C` | LE | 小于等于 |
| `0x1D` | GT | 大于 |
| `0x1E` | GE | 大于等于 |
| `0x1F` | LAND | 逻辑与 |
| `0x20` | LOR | 逻辑或 |
| `0x21` | LNOT | 逻辑非 |
| `0x22` | CAST | 显式/隐式转换 |
| `0x23` | BITCAST | 位重解释 |
| `0x24` | CALL | 直接调用 |
| `0x25` | CALL_INDIRECT | 函数指针调用 |
| `0x26` | CALL_METHOD | 方法调用 |
| `0x27` | CALL_NATIVE | native 调用 |
| `0x28` | RET | 返回 |
| `0x29` | BR | 无条件跳转 |
| `0x2A` | COND_BR | 条件跳转 |
| `0x2B` | SWITCH | 多路跳转 |
| `0x2C` | UNREACHABLE | 不可达 |
| `0x2D` | NEW | 分配 |
| `0x2E` | DELETE | 释放/析构 |
| `0x2F` | CONSTRUCT | 构造 |
| `0x30` | DESTRUCT | 析构 |
| `0x31` | COPY | 值拷贝 |
| `0x32` | MOVE | 值移动 |
| `0x33` | MAKE_RECORD | 构造记录 |
| `0x34` | EXTRACT | 取成员 |
| `0x35` | MAKE_ARRAY | 构造数组 |
| `0x36` | THROW | 抛出 |
| `0x37` | TRY_BEGIN | try 开始 |
| `0x38` | TRY_END | try 结束 |
| `0x39` | CATCH | catch |
| `0x3A` | CLEANUP | 清理 |
| `0x3B` | TYPEID | 取 typeid |

```text
0x3C–0x7F  保留
0x80–0xFF  扩展
```

### 28.2 TypeId

```text
TypeId = canonical structural bytes
```

nominal：

```text
domain "RCIF-TYPE-v1"
nominal_owner
qualified_name
kind
layout
base_key
members[]
```

结构：

```text
pointer / array / function / method
→ kind + element/params
```

模板实例：

```text
instance
template_key
arg_keys[]
```

规则：

```text
alias 不产生新 TypeId
type 是 nominal，必须区别于 Base
TypeId 为可变长 canonical bytes
跨模块只认 TypeId
```

### 28.3 mangling

```text
RC1_<kind>_<parts>_<sig>
```

kind：

```text
F function
M method
T type
G global
C constant
O operator
```

parts：

```text
<十进制长度><名字>
```

示例：

```text
RC1_F_3foo_3add_<sig>
RC1_M_3Foo_3get_<sig>
RC1_T_3Foo_<sig>
```

`<sig>` = 参数/返回类型 TypeId 的 canonical 编码；不 hash。

导出名不进 mangling；`EXPORTS` 保留源名字。

### 28.4 模板编码

参数 kind：

```text
0 type
1 value
2 group_pack
```

模式：

```text
0 param
1 concrete TypeId
2 pointer
3 array
4 group_pack
```

结构：

```text
group
  params[]
  members[]
    symbol_id
    body_ref
    specializations[]
      pattern
      body_ref
```

规则：

```text
实例不写入
导入方实例化
实例键 = H(template_key, arg_keys...)
AOT 不导出模板
```

### 28.5 版本矩阵

```text
format 1.0
abi 1.0
language 1.0
```

| 生产者 | 消费者 | 结果 |
|---|---|---|
| 1.0 | 1.0 | 可读 |
| 1.1 | 1.0 | 仅 optional 可用 |
| 1.0 | 1.1 | 可读 |
| 2.0 | 1.x | 拒绝 |
| 1.x | 2.0 | 可读/迁移 |

规则：

```text
format_major 不同 → 拒绝
abi_major 不同 → 拒绝
required feature 不支持 → 拒绝
minor 新增必须 optional
```

### 28.6 一致性测试

```text
C-001 header
C-002 segment table
C-003 IR read/write
C-004 TypeId
C-005 mangling
C-006 template
C-007 link
C-008 errors
C-009 fuzz
C-010 cross-compiler
```

通过条件：

```text
round-trip 字节稳定
链接结果一致
错误码一致
golden 文件匹配
```

## 29. 结论

```text
RCIF 统一 .rci/.rcl
二进制
段表
Version/Capability
.rci 无 EXPORTS
.rcl 有 EXPORTS
```

未开始实现。
