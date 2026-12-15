# D20 目标变体与 TARGETS

> **状态**：**已确认 v2.0（2026-12-15）**——L 模块化目标变体；**未实现**
> **关联**：D04 JIT、D06 装载、D17 RCIF、D37 ISA、D39 RCS-L
> **说明**：旧 fat target 方案已归档；当前 RCS1 使用 D39 L 模块格式。

---

## 1. target ID

```text
0  portable / common
1  windows-x86
2  windows-x64
3  linux-x86
4  linux-x64
```

---

## 2. 推荐宏

```text
WINDOWS
LINUX
X86
X64
BITS32
BITS64
WINDOWS_X86
WINDOWS_X64
LINUX_X86
LINUX_X64
```

```text
宏由编译器预定义；RC 推荐统一命名。
```

---

## 3. 条件展开

```text
WINDOWS     → {1,2}
LINUX       → {3,4}
X86         → {1,3}
X64         → {2,4}
BITS32      → {1,3}
BITS64      → {2,4}
WINDOWS_X86 → {1}
WINDOWS_X64 → {2}
LINUX_X86   → {3}
LINUX_X64   → {4}
```

---

## 4. 编译

```text
L 模式：
  编译器按模块生成目标字节码
  module.target_id = 0 或 1..4

common module：
  所有 target 共享
  只含 target 无关代码/类型/常量

exact module：
  只含一个 target
  target 宏在该模块内展开
```

```text
#if target 在编译期折叠
进入对应 target module
不保留到运行期
```

```text
.rci / AOT：
  单 target 构建
  只展开该 target
```

```text
.rcs L：
  包含 common + 若干 exact modules
  不是每个 target 完整复制
```

---

## 5. 产物

```text
.rci / .rcl：
  TARGETS 0x0F
```

```text
.rcs RCS1：
  MODULES（common + exact）
  MANIFEST
  TARGETS
```

---

## 6. 模块选择

```text
Runner 按宿主 target 选：
  所有 common module
  + 所有 target_id == 宿主 target 的 exact module
```

```text
不选：
  其他 target module
```

```text
未选 module：
  不解压
  不链接
  不 JIT
```

```text
不合并 fat block
不选 section
```

```text
module 符号解析/链接见 D39。
```

---

## 7. 差异表达

```text
代码差异：
  exact module 的函数

类型布局差异：
  exact module 的 TYPES

常量差异：
  exact module 的 CONST

global 差异：
  exact module 的 GLOBALS

native 差异：
  exact module 的 IMPORTS

初始化差异：
  exact module 的 init
```

```text
common 模块可提供弱 fallback
exact 模块可提供强定义
```

---

## 8. 缺失模块

```text
某符号在当前 target 无定义：
  链接错误
```

```text
不运行期才发现
不回退其他 target
```

---

## 9. 公共 ABI

```text
导出名字：
  target 间稳定

函数签名：
  target 间稳定

类型 layout：
  按 target 的选中定义
  不做跨 target 二进制相等假设
```

```text
指针宽度/ABI：
  由 target module 决定
```

```text
不能假设同一 type 在所有 target 大小相同
```

```text
host/宿主按目标平台 ABI 调用
```

---

## 10. JIT

```text
Runner 只链接本 target 模块
JIT 只翻译链接结果
```

```text
不存在：
  x64 Runner 执行 x86 JIT
  Windows Runner 执行 Linux JIT
```

---

## 11. AOT

```text
AOT 在编译期选择 target
输出该 target 原生产物
```

```text
AOT 不使用 .rcs / L module linker
```

---

## 12. 示例

```rc
#if WINDOWS
int f() { return 1; }
#else
int f() { return 2; }
#endif
```

```text
win-x64 module：f = 1
linux-x64 module：f = 2
common：无 f
```

```text
Runner win-x64 选 win 模块
Runner linux-x64 选 linux 模块
```

---

## 13. 非目标

```text
不做运行期 target mask
不做跨 target 执行
不做单 target 覆盖不同 ABI
不做 fat 完整复制
```

---

## 14. 体积

```text
.RCS RCS1：
  所有 common 模块
  + 所有 exact 模块
```

```text
比 fat 小：
  不复制完整 common 代码
  只存每个 target 真正差异
```

```text
如果每个模块都 target-specific：
  体积可能接近 fat
```

```text
压缩：
  每个 module 独立压缩
  未选模块不解压
```

---

## 15. 压缩与额外信息

```text
module entry：
  target_id
  codec
  offset
  stored_size
  raw_size
  checksum
```

```text
codec = none / zstd / lz4
```

```text
未选 module：
  不解压
  不链接
```

```text
EXTINFO：
  project / limits / meta
  不承载 debug
```

```text
DEBUG：
  独立
```

---

## 16. 结论

```text
L：
  一份 RCS1
  common + exact modules
  Runner 选 module
  D39 链接
  JIT
```

```text
不再：
  fat target 完整 block
  exact > common section 选择
```

未开始实现。
