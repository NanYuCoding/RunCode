# D31 .rcs 格式规范

> **状态**：历史归档，不具规范效力
> **来源**：原 D31 `.rcs` 格式规范（RCS1 fat）
> **现行口径**：D39 RCS-L 模块与链接（RCS1，L 模块）
> **归档日期**：2026-12-15
> **说明**：本文件只保留旧 RCS1 fat 方案记录；Runner 不支持旧 fat。当前 RCS1 magic 由 D39 使用。

---

## 1. 定位

```text
.rcs = fat 容器
```

```text
每个 target 存完整 block
Runner 直接选择
不做合并/特化
不保留 #if
```

```text
不是 target overlay
不是 runtime if
不是函数级增量
```

---

## 2. 文件头

```text
64B，小端，定宽
```

```text
magic[4]          = "RCS1"
u16 format_version = 1
u16 kind           = 1
u16 abi_major
u16 abi_minor
u32 flags          = bit0 保留（签名；块格式未定义）
u32 header_size    = 64
u32 seg_count      = 9
u32 reserved
u64 file_size
u8  fingerprint[16]
u32 compiler_version
u32 isa_version    = 0x00010000  // 1.0，见 D37
u32 reserved3
```

```text
禁止依赖 C++ 结构体 padding
```

---

## 3. 段表

```text
9 × 28B = 252B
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
落在 [64+252, file_size - 签名]
```

```text
size = section 载荷总大小
hash = 整个 section 载荷的 FNV-1a-64
```

### 3.1 段

```text
0x01 CODE
0x02 CONST
0x03 TYPES
0x04 IMPORTS
0x05 GLOBALS
0x06 EMBED
0x07 EXTINFO
0x08 TARGETS
0x09 DEBUG      永远最后
```

```text
CODE/CONST/TYPES/IMPORTS/GLOBALS：必需
EMBED/EXTINFO/TARGETS/DEBUG：可选
空段允许 size=0，但必须有段表项
```

---

## 4. Section 载荷

```text
section payload =
  block table
  + block data
```

```text
block table 不压缩
block data 可压缩
```

### 4.1 Block table

```text
u16 block_count
u16 reserved
BlockEntry[block_count]
```

```text
BlockEntry = 40B:
  u16 target_id
  u16 codec
  u32 reserved
  u64 offset
  u64 stored_size
  u64 raw_size
  u64 checksum
```

```text
target_id:
  0    common
  1..4 exact
```

```text
offset      相对 section payload 起点
stored_size 落盘字节
raw_size    解压后字节
checksum    raw 字节的 FNV-1a-64
```

规则：

```text
target_id 升序、唯一、不重叠
codec 0 none / 1 zstd / 2 lz4
```

---

## 5. 完整 target block

```text
每个 section 的每个 target 存完整数据
```

```text
不是：
  函数级增量
  common + diff
  加载期合并
```

```text
如果所有 target 内容完全相同
  只写 target_id=0 一个 block
否则
  每个 target 一个完整 block
```

```text
TARGETS / EXTINFO
  单个 target_id=0 block
```

---

## 6. Runner 选择

```text
对每个 section：
  exact target block
  > common block
  > 无匹配错误
```

```text
只选一个 block
不合并
不拼接
```

```text
未选 block：
  不解压
  不 JIT
```

---

## 7. 压缩

```text
每个 block 独立压缩
```

```text
codec:
  0 none
  1 zstd
  2 lz4
```

```text
stored_size / raw_size / checksum 在 block table
```

```text
不支持的 codec
→ RC_E_RCS_CODEC_UNSUPPORTED
```

```text
解压失败/长度不符
→ RC_E_RCS_COMPRESSION_INVALID
```

```text
checksum 失败
→ RC_E_RCS_CHECKSUM
```

---

## 8. EXTINFO

```text
只承载编译器额外信息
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
  },
  "meta": {}
}
```

```text
不承载 debug
不承载压缩参数
不参与执行/ABI
```

---

## 9. DEBUG

```text
独立 0x09 段
必须最后一段
按 target block 存
```

```text
行表/变量位置/名字
不放入 EXTINFO
```

---

## 10. Runner 加载

```text
1. 读头
2. 校验 magic/version/abi/size
3. 读段表
4. 读 TARGETS
5. 对每个 section：
     exact > common
     解压选中 block
     校验 checksum
6. 校验段 hash
7. 构建 Program
8. JIT
```

```text
加载过程不改写 block
不跨 target 执行
```

---

## 11. 构建规则

```text
Compiler 对每个 target 编译完整 block
Builder/打包器：
  生成 block table
  压缩 block
  计算 checksum/hash
  写 TARGETS/EXTINFO/DEBUG
```

```text
不做函数级去重
不做加载期特化
```

---

## 12. 约束

```text
ABI / 类型布局 / 签名 / 导出集
必须 target-invariant
```

```text
#if 不得改变这些
只允许实现体/初始化/常量/native 差异
```

```text
TARGETS 1..4 升序、唯一、不含 0
```

---

## 13. 错误

```text
RC_E_RCS_CODEC_UNSUPPORTED
RC_E_RCS_COMPRESSION_INVALID
RC_E_RCS_CHECKSUM
RC_E_RCL_SEG_LAYOUT
RC_E_RCS_TARGET_MISSING
RC_E_RCS_ABI_MISMATCH
```

---

## 14. 与 PE/ELF/.class 的边界

```text
参考结构原则
不照搬加载器布局
```

### 14.1 可借鉴

```text
magic / version / header size
段表 offset / size / flags
段对齐
符号表 / 字符串表
可选属性
调试信息独立段
压缩标记
校验 / 签名
验证元数据
```

### 14.2 不引入

```text
PE：
  DOS header / stub
  COFF optional header
  RVA / VA
  Data Directory
  IAT
  512/4096 页对齐
  OS 加载器语义

ELF：
  Program Header / Segment
  虚拟地址映射
  动态链接器
  .rela / .reloc
  GOT / PLT
  DT_* 动态表

.class：
  Big-endian
  JVM 常量池作为唯一元数据
  JVM 指令集/属性名
  ClassLoader 语义
```

### 14.3 当前格式保留

```text
64B 固定头
9 段固定 ID
每段 block table
target_id 0/1..4
block 级压缩
section hash + block checksum
DEBUG 永远最后
little-endian
```

```text
这些比 PE/ELF 更适合 fat 多目标
不为了“像 PE/ELF”改掉
```

### 14.4 对齐

```text
CODE block 至少 8B 对齐
其余 block 按 8B
不引入 512/4096 页对齐
```

```text
Runner 不做 mmap 页映射
对齐只为访问效率/一致性
```

### 14.5 可选属性与验证元数据

```text
未来可增加：
  VERIFY
  STACK_MAP
  SOURCE_MAP
  ORIGIN
```

```text
不得放入 EXTINFO
EXTINFO 只放 project/limits/meta
```

```text
若 JIT 需要栈图/验证信息：
  在 CODE block 内加可选子块
  或新增独立段
当前不定义
```

### 14.6 结论

```text
参考结构，不参考加载器
参考属性，不参考常量池
参考对齐，不参考页映射
```

---

## 15. 结论

```text
fat 完整 block
每段独立选择
每块独立压缩
EXTINFO 只放编译器信息
DEBUG 独立段
Runner 零特化
```
