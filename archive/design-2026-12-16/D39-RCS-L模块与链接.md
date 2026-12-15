# D39 RCS-L 模块与链接

> **状态**：**已确认 v1.0（2026-12-15）**——L 方案正式规范；**未实现**
> **性质**：`.rcs` RCS1 容器（L 模块格式）、target modules、符号/重定位/链接；不是 `.rci`，不是 AOT。
> **上游**：D04 执行模型、D20 TARGETS、D37 ISA、D38 磁盘缓存。
> **下游**：D33 格式总表、D36 Runner。
> **关系**：旧 RCS1 fat 已归档；当前 RCS1 magic 由本文件的 L 模块格式使用。

---

## 0. 一句话

```text
一份 .rcs
= MANIFEST
+ target bytecode modules
Runner 选 target modules
符号解析
重定位
链接
验证
JIT
```

```text
不再 fat：
  不复制完整 target CODE
  只按 target 选择模块
```

---

## 1. 定位

```text
Compiler：
  每个 module 独立生成字节码

Builder：
  打包 module 到一份 .rcs
  计算 hash/校验余

Runner：
  选 module
  链接
  JIT
```

```text
module：
  独立编译单元
  有 target
  有符号/重定位
  有 CODE/CONST/TYPES/GLOBALS
```

```text
Program：
  Runner 链接后的内存只读镜像
```

```text
link：
  只在 Runner 装载/预热时做一次
  不是每次调用
```

---

## 2. 文件头

```text
64B，小端
```

```text
magic[4]           = "RCS1"
u16 format_version = 1
u16 kind           = 1
u16 abi_major
u16 abi_minor
u32 flags
u32 header_size    = 64
u32 section_count  = 6
u32 reserved
u64 file_size
u8  fingerprint[16]
u32 compiler_version
u32 isa_version    = 0x00010000
u32 reserved3
```

```text
flags.bit0：
  签名保留；签名块格式未定义
```

```text
所有 module 的 isa_version 必须等于 header
```

---

## 3. 段表

```text
6 × 28B = 168B
```

```text
SectionEntry {
  u16 id
  u16 flags
  u64 offset
  u64 size
  u64 hash
}
```

```text
id 升序
互不重叠
hash = section payload FNV-1a-64
```

### 3.1 六段

```text
0x01 MODULES
0x02 MANIFEST
0x03 TARGETS
0x04 EXTINFO
0x05 EMBED
0x06 DEBUG      永远最后
```

```text
必需：
  MODULES
  MANIFEST
  TARGETS

可选：
  EXTINFO
  EMBED
  DEBUG
```

---

## 4. MODULES 段

```text
MODULES payload =
  u32 module_count
  ModuleEntry[module_count]
  module blobs
```

```text
ModuleEntry = 56B：
  u32 module_id
  u16 target_id
  u16 codec
  u64 offset
  u64 stored_size
  u64 raw_size
  u64 checksum
  u32 symbol_count
  u32 reloc_count
  u32 init_rank
  u32 flags
```

```text
offset 相对 MODULES payload
stored_size 落盘字节
raw_size 解压后字节
checksum 解压后 module 的 FNV-1a-64
codec 0 none / 1 zstd / 2 lz4
```

```text
module_id 唯一
target_id 0 common / 1..4 exact
init_rank 初始化次序
```

```text
module blob 8B 对齐
```

---

## 5. MANIFEST 段

```text
manifest_version = 1
link_flags
dependency_count
DependencyEntry[dependency_count]
```

```text
DependencyEntry {
  u32 from_module
  u32 to_module
}
```

```text
from_module 依赖 to_module
```

```text
初始化顺序：
  依赖拓扑排序
  init_rank 作为 tie-breaker
  环 → 链接错误
```

```text
link_flags：
  bit0 允许 weak 覆盖
  bit1 允许死代码裁剪
  其余保留
```

---

## 6. TARGETS 段

```text
target_count
TargetEntry[target_count]
```

```text
TargetEntry {
  u16 target_id
  u16 pointer_size
  u32 os
  u32 arch
  u32 abi
  u32 feature_bits
  u32 reserved
}
```

```text
0 common
1 windows-x86
2 windows-x64
3 linux-x86
4 linux-x64
```

```text
TARGETS 只描述目标能力
不存函数/类型
```

---

## 7. Module

### 7.1 Module header

```text
64B，小端
```

```text
magic[4]           = "RCSM1"
u16 format_version = 1
u16 target_id
u32 module_id
u32 flags
u32 section_count  = 9
u32 header_size    = 64
u64 module_size
u32 init_rank
u32 symbol_count
u32 reloc_count
u64 checksum
u32 isa_version
u64 reserved2
```

```text
module_size 解压后总大小
checksum 对整个 module blob
```

### 7.2 Module 段

```text
0x01 CODE
0x02 CONST
0x03 TYPES
0x04 GLOBALS
0x05 NAMES
0x06 SYMBOLS
0x07 IMPORTS
0x08 RELOCS
0x09 DEBUG
```

```text
每个 module 只有一份 CODE
```

```text
CODE：
  函数表
  指令流
  函数头
  异常表

CONST：
  常量

TYPES：
  类型定义/布局

GLOBALS：
  全局定义/初始化

NAMES：
  字符串池

SYMBOLS：
  定义符号

IMPORTS：
  外部符号引用

RELOCS：
  符号重定位

DEBUG：
  行表/局部变量/源码映射
```

### 7.3 SymbolEntry

```text
name_off
name_len
u16 kind       // FUNC / TYPE / GLOBAL / CONST
u16 binding    // LOCAL / WEAK / GLOBAL
u32 type_id
u32 def_section
u32 def_offset
u32 flags
```

```text
LOCAL：
  仅 module 内可见

WEAK：
  可被 GLOBAL 覆盖
  多个 WEAK 冲突 → 链接错误

GLOBAL：
  强定义
  多个 GLOBAL 冲突 → 链接错误
```

```text
name 全名 = 命名空间::名字
name_off/name_len 指向 module 的 M_NAMES
```

### 7.4 ImportEntry

```text
name_off
name_len
u16 kind
u16 flags
u32 expected_type
```

```text
import 只存名字/种类
不存最终 id
```

### 7.5 RelocEntry

```text
u32 site_func
u32 site_pc
u16 site_field    // a / b / aux
u16 kind          // FUNC / TYPE / GLOBAL / CONST / IMPORT
u32 target_kind   // SYMBOL / IMPORT / ABSOLUTE
u32 target_index
u32 addend
```

```text
site 只写 module-local 索引
链接时改写成最终 Program 索引
target_index 指向 module 的 SYMBOLS 或 IMPORTS
```

---

## 8. 目标选择

```text
每次链接选：
  所有 target_id = 0 的 common module
  + 所有 target_id = 宿主 target 的 exact module
```

```text
不选：
  其他 target module
```

```text
common module：
  所有 target 共享
  可含平台无关代码/类型/常量

exact module：
  只在该 target 使用
  可含平台代码/类型/imports/初始化
```

```text
同一 target 多个 module：
  允许
  用符号解析消歧
```

```text
未选 module：
  不解压
  不链接
  不 JIT
```

---

## 9. 符号解析

```text
同一符号：
  GLOBAL + GLOBAL → 错误
  GLOBAL + WEAK   → GLOBAL 胜
  WEAK + WEAK     → 错误
  LOCAL           → 不参与
```

```text
import 解析：
  先找 GLOBAL
  再找 WEAK
  找不到 → 链接错误
```

```text
函数：
  名字 + kind + signature
  签名不一致 → 链接错误

类型：
  名字 + kind
  layout 由选中定义决定
  layout 不一致 → 链接错误
```

```text
类型布局可以 target-specific：
  common 类型可被 target 模块覆盖
  最终以选中定义为准
```

---

## 10. 类型布局

```text
每个 type 符号：
  一个名字
  一个选中定义
  该 target 下一份 layout
```

```text
跨模块引用：
  通过 type 符号
  不存绝对 offset
```

```text
最终 Program：
  所有 type 已落到选中 layout
```

```text
不允许：
  同一 target 选中两个同名 type 强定义
  任何模块引用未解析 type
```

---

## 11. 全局与初始化

```text
global 符号：
  一个选中定义
  初始化代码属于定义 module
```

```text
初始化顺序：
  dependency 拓扑排序
  可同时初始化的模块按 init_rank 升序
  init_rank 相同按 module_id 升序
  环 → 链接错误
```

```text
common 模块不自动先于 target 模块
顺序只由 dependency/init_rank 决定
```

```text
module init：
  不执行用户顶层语句
  只初始化 globals/statics
```

```text
初始化失败：
  链接/装载错误
  不执行后续 module
```

---

## 12. 重定位

```text
链接器：
  读取 RELOCS
  解析目标符号
  改写 CODE/数据中的 module-local 索引
  生成最终 Program
```

```text
重定位对象：
  FUNC
  TYPE
  GLOBAL
  CONST
  IMPORT
```

```text
重定位不写机器地址
机器地址只在 JIT 后生成
```

```text
要求：
  site 在 CODE 指令边界
  site_field 在指令操作数范围内
  target 可解析
```

---

## 13. 链接结果

```text
Program：
  所有选中 module 的代码/类型/常量/全局
  最终函数表
  最终类型表
  最终 import 表
  合并 unwind/debug
  只读
```

```text
链接结果不写回 .rcs
只在 Runner 内存中
```

```text
函数/类型/全局最终 id：
  由链接器按确定性顺序分配
  不依赖哈希表遍历
```

```text
Code Cache：
  缓存链接后的最终机器码
  见 D38
```

---

## 14. 验证

```text
module 级：
  容器
  ISA
  栈/类型
  reloc
  symbol

链接级：
  选中模块齐全
  符号可解析
  类型 layout 一致
  import 可解析
  初始化无环
  reloc 合法
```

```text
未通过：
  不 JIT
  不执行
```

---

## 15. 错误

```text
RC_E_RCS_MODULE_DUP
RC_E_RCS_MODULE_MISSING
RC_E_RCS_TARGET_MISSING
RC_E_RCS_SYMBOL_DUP
RC_E_RCS_SYMBOL_UNDEFINED
RC_E_RCS_TYPE_MISMATCH
RC_E_RCS_LAYOUT_MISMATCH
RC_E_RCS_RELOC_INVALID
RC_E_RCS_INIT_CYCLE
RC_E_RCS_MODULE_HASH
RC_E_RCS_ISA_MISMATCH
```

```text
错误发生在链接/装载阶段
不是运行期
```

```text
以上是错误类别；具体 err_id/模板由 D29 注册
```

---

## 16. 与旧 RCS1 fat 的关系

```text
旧 RCS1 fat：
  fat target block
  common/exact section 选择
  已归档，不具规范效力
```

```text
D39 RCS1（L）：
  target modules
  符号/重定位/链接
```

```text
当前只有一个 RCS1：
  L 模块格式
```

```text
旧 fat 文件在 design/archive/
Runner 不支持旧 fat
```

---

## 17. 与 AOT 的关系

```text
AOT 不使用 .rcs/RCS1
AOT：
  .rci → .o → 系统链接器 → PE/ELF
```

```text
目标选择在 AOT 编译期
符号/重定位在系统链接器
```

---

## 18. 不变式

```text
1. 一份 .rcs 多个 module
2. 每个 module 只有一份 CODE
3. common 全选，exact 只选当前 target
4. 不选不链接
5. 符号解析 GLOBAL > WEAK
6. 类型 layout target-specific
7. 重定位是字节码索引，不是机器地址
8. 链接结果只在内存
9. 链接一次，JIT 一次，cache 复用
10. 旧 RCS1 fat 已归档
```

---

## 19. 结论

```text
L：
  一份 RCS1
  base/common + target modules
  Runner 选模块
  符号解析
  重定位
  链接
  JIT
```

```text
一个 .rcs
多个 module
一个选定 target 的 Program
```

未开始实现。
