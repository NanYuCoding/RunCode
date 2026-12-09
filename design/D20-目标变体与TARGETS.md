# D20 目标变体与 TARGETS

> **状态**：设计基线 v1.5（2026-12-09）——`.rcs` 格式细节见 D31；**未实现**
> **关联**：D04 JIT、D06 `.rcs`、D17 RCIF、D05 target 宏

---

## 1. target ID

```text
0  portable / common
1  windows-x86
2  windows-x64
3  linux-x86
4  linux-x64
```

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

宏由编译器预定义；RC 推荐统一命名。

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

## 4. 编译

```text
.rcs 构建：编译所有 target
  1 windows-x86
  2 windows-x64
  3 linux-x86
  4 linux-x64
```

```text
target 宏按各自 target 定义
条件分支展开
每个 target 得到完整函数体/全局/常量/native 表
```

```text
.rci / AOT 单 target 构建：
  只展开该 target
```

不保留：

```text
#if
#ifdef
#ifndef
平台 mask
位数 mask
```

## 5. 产物

`.rci` / `.rcl`：

```text
TARGETS 0x0F
```

`.rcs`：

```text
TARGETS 0x08
```

```text
u16 target_count
u16 target_id[target_count]
```

规则：

```text
1..4 全部写入（fat 容器）
升序、唯一
不含 0
common block 由各 section 的 block table 表达
```

## 6. 完整 target block

每个 section 按 target 存**完整 block**：

```text
target_id = 0    common block
target_id = 1..4 exact target block
```

选择：

```text
每个 section 只选一个 block：
  exact target
  > common
  > 无匹配错误
```

```text
不合并 common + target
不是函数级增量
```

```text
Runner 不做加载期特化
直接选 block 并 JIT
```

## 7. 公共 block 合并

如果所有 target 的同一 section 内容完全相同：

```text
只写 target_id=0 一个 block
```

否则：

```text
每个 target 一个完整 block
```

```text
不做函数级去重
```

## 8. 缺失 block

```text
某 section 对某 target 既无 exact 也无 common
→ 编译错误
```

不允许运行期才发现。

## 9. 公共 ABI

```text
签名一致
类型布局一致
导出符号集一致
```

只允许：

```text
函数体
全局初始化
常量
native 依赖
```

不同。

```text
#if 改变类型布局/签名/导出集
→ 编译错误
```

```text
fat 变体只承载代码/全局/常量/native 差异
不承载 ABI 差异
```

## 10. JIT

```text
Runner 只选本 target
JIT 只翻译本 target
```

不存在：

```text
x64 Runner 执行 x86 JIT
Windows Runner 执行 Linux JIT
```

## 11. AOT

```text
AOT 链接时选择 target
输出该 target 原生产物
```

## 12. 示例

```rc
#if WINDOWS
int f() { return 1; }
#else
int f() { return 2; }
#endif
```

产物：

```text
windows-x86 → 1
windows-x64 → 1
linux-x86   → 2
linux-x64   → 2
```

## 13. 非目标

```text
不做运行期 mask
不做跨 target 执行
不做单一 target 体覆盖不同 ABI
```

## 14. 体积

```text
.rcs = fat 变体容器
```

```text
体积 ≈
  所有 target 相同：1 份 common
  不同：每个 target 完整 block
```

```text
缓解：
  block 压缩
  只加载选中 block 到内存
  未选 block 不解压
  未选 block 不 JIT
```

```text
这是“单文件跨平台 + 零加载期特化”的代价
```

## 15. 压缩与额外信息

```text
.rcs fat 容器 + 可选 block 压缩 + EXTINFO
```

### 15.1 压缩

```text
codec = none / zstd / lz4
```

```text
每个 section 的 block table：
  target_id
  codec
  offset
  stored_size
  raw_size
  checksum
```

```text
每个 block 独立压缩
Runner 只解压选中 block
```

```text
每个 section 只解压一个 block：
  exact target
  > common
```

```text
未选 block 不解压
不整体解压
```

```text
不支持的 codec → 明确错误
不静默回退
```

### 15.2 额外信息

```text
EXTINFO 只承载编译器额外信息：
  project
  limits
  meta
```

```text
不承载 debug
不承载压缩参数
```

```text
debug 走独立 DEBUG 段
按原方案
```

```text
EXTINFO 不参与执行语义
但参与完整性校验/诊断
```

```text
debug/line table 走独立 DEBUG 段
按原方案
不放入 EXTINFO
```

## 16. 结论

```text
.rcs 是 fat 变体容器
所有 target 已展开
Runner exact > common
不做加载期特化
可选 section 压缩
EXTINFO 只放编译器额外信息
DEBUG 段按原方案
```

未开始实现。
