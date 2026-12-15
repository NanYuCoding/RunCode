# D06 历史：RCS1 fat 头部与段表

> 状态：历史归档，不具规范效力
> 来源：原 D06《库与装载》§2–§4
> 现行口径：D39 RCS-L（RCS1 模块格式）
> 归档日期：2026-12-15

---

## 2. 头部（64B）

> 本节仅描述 `.rcs` 头部；`.rcl` 是 tar 源码包，没有 RCIF 头；`.rci` 头部见 D17。
> 下列旧 `.rcl` 字段为历史引用，已失效。

```
struct RcmHeader {              // 64 B，小端
    uint8_t  magic[4];          // .rcs="RCS1"; .rcl 无此头; .rci 见 D17
    uint16_t format_version;    // 1
    uint16_t kind;              // .rcs=1
    uint16_t abi_major;         // 核心 ABI 主版本
    uint16_t abi_minor;
    uint32_t flags;             // bit0 有签名, bit1 保留, bit2 有内嵌依赖, ...
    uint32_t header_size;       // 64
    uint32_t seg_count;         // .rcs 固定 9
    uint32_t reserved;
    uint64_t file_size;         // 含头/段表/签名尾
    uint8_t  fingerprint[16];   // 历史：.rcs 身份指纹；.rci 见 D17
    uint32_t compiler_version;  // 编译器构建号
    uint32_t reserved2;
    uint32_t reserved3;
};
```

| # | 规则 |
|---|---|
| M7 | `.rcs` 的 `seg_count` 必须等于 9；`.rcl` 无 RCIF 头；`.rci` 按 D17；不匹配 → `RC_E_RCL_SEG_COUNT`；不猜、不兼容。 |
| M8 | `header_size` 必须 64；`file_size` 必须与实际文件长度一致；越界/截断 → `RC_E_RCL_TRUNCATED`。 |
| M9 | `format_version` 必须是 1；不认识 → `RC_E_RCL_BAD_VERSION`（点名期望/实际）。 |
| M10 | `abi_major` 必须与核心 ABI 主版本一致；`abi_minor` 核心向后兼容（核心 minor ≥ 产物 minor）。 |
| M11 | `fingerprint` 是**身份指纹**（§3）；装载时实算比对，不一致 → `RC_E_RCL_FINGERPRINT`。 |
| M12 | 头部字段全部小端、定宽；禁止依赖 C++ 结构体 padding（用显式读写函数）。 |

---

## 3. 历史指纹与签名（已归档）

```text
原 §3 的 .rcl RCIF 指纹/签名字段已失效
已归档到：
  archive/D06-历史-RCL指纹与签名.md
```

```text
.rcl = tar 源码包（D21）
.rci = RCIF IR（D17）
.rcs = JIT 容器（D39）
```

```text
当前 .rcs 的签名块尚未定义
只保留 flags.bit0 语义
```

---

## 4. `.rcs` 段表

> `.rcl` 为源码包，格式见 `D21-RCL源码包格式.md`。
> `.rci` 的 RCIF 段表见 `D17-RCIF二进制格式规范.md`。
> 本节表仅适用于 `.rcs`。

| 段 | id | 内容 | 是否进指纹 |
|---|---|---:|---|
| CODE | 0x01 | 字节码（12B 指令流，D04） | ✅ |
| CONST | 0x02 | 常量池（整数/浮点/字符串/类型描述引用） | ✅ |
| TYPES | 0x03 | 类型表（D02；字段/布局/指纹） | ✅ |
| IMPORTS | 0x04 | 外部符号表（库/native/host） | ✅ |
| GLOBALS | 0x05 | 全局变量表（类型/索引/初值种类/初值） | ✅ |
| EMBED | 0x06 | 内嵌资源字节（按索引） | ❌ |
| EXTINFO | 0x07 | 编译器额外信息（可选，UTF-8 JSON；project/limits/meta） | ❌ |
| TARGETS | 0x08 | 目标变体列表（可选） | ❌ |
| DEBUG | 0x09 | 调试信息（行表/变量位置/名字）；**永远最后一段** | ❌ |

| # | 规则 |
|---|---|
| M21 | 段表紧跟头部：9 项 × **28B** = 252B；每项 `{uint16 id; uint16 flags; uint64 offset; uint64 size; uint64 hash;}`。 |
| M21a | 每个 section 载荷 = **block table + block data**；block 是完整 target 数据，不是增量。 |
| M21b | block table：`u16 block_count; u16 reserved; BlockEntry[block_count]`；`BlockEntry = {u16 target_id; u16 codec; u32 reserved; u64 offset; u64 stored_size; u64 raw_size; u64 checksum;}`，40B。 |
| M21c | `target_id`：0=common，1..4=exact；同一 section 内升序、唯一、不重叠；offset 相对 section 载荷起点。 |
| M21d | `codec`：0 none / 1 zstd / 2 lz4；`stored_size` 是落盘字节，`raw_size` 是解压后字节；`checksum` 是 raw 字节的 FNV-1a-64。 |
| M21e | Runner 对每个 section 只选 **exact target block > common block**；不合并 common + target；无匹配 → 错误。 |
| M22 | 段必须按 id 升序、互不重叠、落在 `[64+252, file_size - (flags.bit0 ? 40 : 0)]` 内；否则 `RC_E_RCL_SEG_LAYOUT`。 |
| M23 | `DEBUG` 必须是最后一段；**`.rci`/`.rcs` 不含 NATIVE 段**；`.rcs` 无 EXPORTS、无 TEMPLATES、无 DEPENDS、无 META。 |
| M23a | `.rcs` 的 CODE block 带 target_id；选择 exact target > 0；无匹配 → 错误。 |
| M24 | `EXTINFO` 为单一 JSON 对象；只承载编译器额外信息，约定顶层键 `project`、`limits`、`meta`；未知键忽略；核心执行字段、debug 信息不得放入。 |
| M24a | `limits` 必含 `max_call_depth`、`max_stack_bytes`、`max_frame_bytes`；装载时写入 Program；值必须与指纹输入一致。 |
| M24b | `EXTINFO`、`TARGETS` 是全局 section，使用单个 target_id=0 block；不受 target 选择影响。 |
| M24c | Runner 只解压选中 block；未选 block 不解压；不得整体解压后执行。 |
| M25 | 必需段：CODE/CONST/TYPES/IMPORTS/GLOBALS；可选段：EMBED/EXTINFO/TARGETS/DEBUG。空段允许（size=0），但必须有段表项和 block table。 |
| M26 | 段哈希对**整个 section 载荷**（block table + 落盘 block）计算；解压后用 block `checksum` 校验 raw 字节；DEBUG 只做完整性校验（有签名时由签名覆盖）。 |

### 4.1 `.rcs` EXTINFO

```text
varuint media_type_ref
u8 encoding
varuint length
u8 bytes[length]
```

```text
media_type_ref → CONST 中的字符串
encoding 0 = UTF-8
encoding 1 = binary
```

项目/限制约定：

```text
media_type = application/vnd.run-code.extinfo+json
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
  },
  "meta": {}
}
```

规则：

```text
可选
不参与指纹
不参与执行/ABI
无 META 段
```

### 4.2 `.rcs` TARGETS

```text
u16 target_count
u16 target_id[target_count]
```

```text
target_id 1..4
升序、唯一
不含 0
```

规则：

```text
跨平台 .rcs = fat 容器
target_count 通常为 4
每个 target 有完整变体
Runner 选 exact target > 0
无匹配 → 错误
展开规则见 D20
```

---

