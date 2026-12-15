# RunCode Formats

> 格式版本：1。
> 魔数后缀：1。
> 未实现前不得升版。

## 1. 格式表

| 产物 | 角色 | 规范 |
|---|---|---|
| `.rc` | 源码 | `language/` |
| `.rcl` | tar 源码包 | 产品规范 |
| `.rci` | RCIF1 typed IR | 产品规范 |
| `.rcs` | RCS1 JIT 模块容器 | 本文件 |
| `.o` / `.obj` | AOT 目标文件 | 平台 ABI |
| `.exe` / `.dll` / `.so` | AOT 原生产物 | 平台 ABI |
| 磁盘缓存 | RCC1 最终机器码缓存 | 本文件/RUNNER |
| `.lang` | 语言包 JSON | 语言/产品边界 |
| `.builder` | 构建项目 JSON | Builder |

```text
不存在：
  RCS2
  .rcm
  .rcd
  .jcode
  .rco
  .rcir
```

## 2. `.rci` — RCIF1

```text
magic: RCIF1
format_major: 1
format_minor: 0
64B header
typed IR
```

```text
用途：
  前端输出
  JIT/AOT 后端输入
```

```text
不含：
  DOCS
  身份签名
  可执行入口
  调试运行时状态
```

```text
.gitignore 说明：
  .rci 是编译中间格式
  不作为公共交付 ABI
```

## 3. `.rcl` — 源码包

```text
tar 源码包
根 rcl-package.json
根 payload/
```

```text
.rcl 没有 RCIF1 magic
.rcl 不是 IR
.rcl 不进入运行期
.rcl 只能编译/import
```

## 4. `.rcs` — RCS1

```text
magic: RCS1
format_version: 1
64B header
6 sections
```

### 4.1 文件头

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
u32 isa_version    = 1
u32 reserved3
```

### 4.2 六段

```text
0x01 MODULES
0x02 MANIFEST
0x03 TARGETS
0x04 EXTINFO
0x05 EMBED
0x06 DEBUG      最后一段
```

### 4.3 ModuleEntry

```text
u32 module_id
u16 target_id      0 common / 1..4 exact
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
module blob 独立压缩
未选 module 不解压、不链接、不 JIT
```

### 4.4 Module

```text
magic: RCSM1
format_version: 1
64B header
9 sections
```

```text
模块段：
  CODE
  CONST
  TYPES
  GLOBALS
  NAMES
  SYMBOLS
  IMPORTS
  RELOCS
  DEBUG
```

```text
每个 module 只有一份 CODE
module 内函数/类型/常量/全局索引为 module-local
链接器把它们解析为 Program 索引
```

### 4.5 符号与链接

```text
符号种类：
  FUNC / TYPE / GLOBAL / CONST

绑定：
  LOCAL   only module
  WEAK    can be replaced by GLOBAL
  GLOBAL  strong definition
```

```text
解析：
  GLOBAL + GLOBAL → 错误
  GLOBAL + WEAK   → GLOBAL 胜
  WEAK + WEAK     → 错误
  import 先找 GLOBAL，再找 WEAK
```

```text
类型：
  按符号解析
  同 target 只能有一个选中布局
```

```text
重定位：
  FUNC / TYPE / GLOBAL / CONST / IMPORT
  写入最终 Program 索引
  不写机器地址
```

### 4.6 链接阶段

```text
读 RCS1
选 common + exact target modules
校验 module
解析符号
解析类型/布局
初始化顺序
应用重定位
合并函数/调试/展开信息
验证
JIT
```

```text
链接一次
不是每次执行
```

## 5. AOT 产物

```text
Compiler 输出 .o/.obj
Builder 调系统链接器
系统链接器输出 PE/ELF
机器码内不含 JIT/VM
```

```text
AOT 不使用 .rcs
AOT 不依赖 Runner
```

## 6. RCC1 缓存

```text
magic: RCC1
```

```text
内容：
  final machine code
  relocations
  imports
  function table
  unwind
  debug map
  checksums
```

```text
键：
  module graph
  target
  ISA
  JIT
  ABI
  flags
  CPU features
  link plan
```

```text
缓存是派生数据
损坏可重建
```

## 7. 签名

```text
未定项：
  .rcl detached signature format
  .rcs signature block format
```

```text
当前：
  RCS1 flags.bit0 仅保留
  签名块未定义
  不实现未定义签名格式
```

## 8. 版本锁

```text
.rci      RCIF1
.rcs      RCS1
module    RCSM1
cache     RCC1
```

```text
format_version = 1
ABI major = 1
magic suffix = 1
```

```text
不得出现 v2 / RCS2
```
