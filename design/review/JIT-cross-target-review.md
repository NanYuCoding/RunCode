# JIT 路线跨 target 可行性评审

> **状态**：评审记录 v1.1（2026-11-30）
> **对象**：D04 JIT 路线、`.rcs` TARGETS 变体、D17 TARGETS、D14 链接
> **结论**：**Builder 产出多 target 变体字节码；各平台 Runner 选择本 target 变体并 JIT。不存在跨 target 执行。**

---

## 1. 结论

```text
Builder 编译出 .rcs 多 target 变体
各平台 Runner 选择本 target 变体
JIT 只翻译本 target
```

```text
x64 Runner 不执行 x86 变体
x86 Runner 不执行 x64 变体
Windows Runner 不执行 Linux 变体
Linux Runner 不执行 Windows 变体
```

跨 target 是**打包与选择**，不是**同一进程执行外来代码**。

## 1.1 执行矩阵

| Runner | 选择变体 | JIT 产出 |
|---|---|---|
| windows-x64 Runner | windows-x64 | x64 PE 进程机器码 |
| windows-x86 Runner | windows-x86 | x86 进程机器码 |
| linux-x64 Runner | linux-x64 | x64 ELF 进程机器码 |
| linux-x86 Runner | linux-x86 | x86 进程机器码 |

## 2. 可行项

| # | 项 | 结论 |
|---|---|---|
| F1 | `.rcs` 含 TARGETS 变体 | 可行 |
| F2 | 宿主选择匹配变体 | 可行 |
| F3 | 公共字节码跨平台 | 可行 |
| F4 | 代码缓存按 target 区分 | 可行 |
| F5 | 公共签名/布局不变 | 必须 |
| F6 | 变体只改实现体 | 必须 |

## 3. 设计边界

| # | 项 | 结论 |
|---|---|---|
| N1 | x64 Runner 进程内执行 x86 JIT | **不存在** |
| N2 | Windows Runner 执行 Linux JIT | **不存在** |
| N3 | 一个变体覆盖不同指针宽度 ABI | 需独立变体 |
| N4 | 公共 struct 布局随 target 改变 | 禁止 |
| N5 | 公共导出签名随 target 改变 | 禁止 |

## 4. x86/x64

```text
x64 进程不能执行 x86 机器码
```

HelperX64/X86：

```text
当前只用于 native 库绑定
不是 JIT 执行器
```

若要在 x64 主机跑 x86 变体：

```text
独立 x86 Runner 进程
或 x86 helper 进程
或直接不支持
```

## 5. 跨 OS

```text
JIT 机器码绑定 OS/arch
```

所以：

```text
Windows Runner 只用 windows-* 变体
Linux Runner 只用 linux-* 变体
```

`.rcs` 可以同时携带，但不会跨 OS 执行。

## 6. ABI 风险

```text
指针宽度
对齐
调用约定
结构布局
```

要求：

```text
公共类型布局 target-invariant
公共签名 target-invariant
```

否则：

```text
拆成 target-specific .rcs
```

## 7. IMPORTS 风险

`.rcs` 无 DEPENDS。

IMPORTS 必须带：

```text
provider
或全限定名
```

否则同名符号无法解析。

## 8. 缓存

代码缓存键必须含：

```text
.rcs 指纹
target_id
变体哈希
JIT 版本
优化等级
ABI 版本
```

## 9. 校验

建议：

```text
先校验所选变体
可选校验全部变体
未选变体不得执行
```

## 10. 推荐

```text
.rcs 作为多 target 容器
宿主选择匹配变体
公共 ABI 不变
x86 变体用独立 Runner/helper
跨 OS 不执行
```

## 11. 边界

```text
不存在 x64 进程内 x86 JIT
不存在跨 OS JIT
公共布局不得随 target 变
IMPORTS 必须有 provider
```

## 12. 最终结论

```text
一个 .rcs 可包含多 target 变体
每个平台 Runner 只执行本 target
不存在跨 target 执行
```

未开始实现。
