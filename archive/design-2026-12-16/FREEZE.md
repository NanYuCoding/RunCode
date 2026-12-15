# 设计状态索引（原 FREEZE 已重写）

> **状态**：**不可冻结**（2026-11-21）
> **原因**：RTTI/虚函数的 L0 语法语义已定，但 vtable 布局、对象布局、`.rcl` 类型表、C ABI 边界尚未设计完。
> **本文件不再保存旧版一页决策摘要**；现行口径以各 D 文档 + L0 文档为准。

---

## 1. 文档状态

| 文档 | 版本 | 状态 | 备注 |
|---|---|---|---|
| D00 总纲 | v1.30 | **已确认** | D39 RCS-L |
| D01 架构与技术基线 | v1.41 | **已确认** | Runner RCS-L link |
| D02 类型系统 | v1.83 | **已确认** | struct 值切片 |
| D03 值与内存模型 | v2.4 | 草案 | Worker 执行模型 |
| D04 执行模型 | v2.21 | 草案 | D39 RCS-L |
| D05 编译器管线 | v1.25 | 草案 | runtime allocation/static 术语 |
| D06 库与装载 | v0.86 | 草案 | Program/Context 隔离 |
| D07 宿主面与公共 C ABI | v2.34 | 草案 | Environment/Program/Context |
| D08 前端 API 与 CLI | v0.59 | 草案 | root cache 目录 |
| D09 文档产物与语言包 | v1.5 | 设计基线（未实现） | DOCS 只来自 `.rcl` 源码注释 |
| D10 测试与验收 | v0.33 | 草案 | root cache 目录 |
| D11 决策台账 | v1.587 | 记录 | 最新决策 |
| D12 库线程与共享内存 | v0.13 | 草案 | Context 重写待完成 |
| D13 语言模板与关键字裁决 | v3.42 | **已关闭**（未实现） | struct 值切片 |
| D14 独立编译与AOT后端 | v1.6 | 目标设计（未实现） | Q1–Q10 已定 |
| D15 生态库分发模型 | v2.5 | **已关闭**（未实现） | 旧 NML1 模型归档 |
| D16 Builder项目模型 | v1.1 | **已关闭**（未实现） | project 去向修正 |
| D17 RCIF二进制格式规范 | v1.3 | **已关闭**（未实现） | `.rci` 不保留 DOCS |
| D18 embed资源机制 | v1.1 | 设计基线（未实现） | `.rci`/`.rcl` 口径重扫 |
| D19 Lambda与闭包 | v1.4 | 设计基线（未实现） | 捕获边界/Function 语义 |
| D20 目标变体与TARGETS | v2.0 | **已确认**（未实现） | L 模块化目标变体 |
| D21 RCL源码包格式 | v4.3 | **已关闭**（未实现） | 签名不进入格式 |
| D22 Builder构建策略 | v2.15 | 设计基线（未实现） | 数组声明类型名后置 |
| D23 导出名编码 | v1.2 | 设计基线（未实现） | Builder 构建策略命名同步 |
| D24 ABI结构体与接口头 | v2.1 | 设计基线（未实现） | class pack/工具链输出同步 |
| D25 语法速查 | v1.37 | 设计基线（未实现） | struct 值切片 |
| D26 RC示例 | v1.8 | 设计示例（未实现） | 数组声明类型名后置 |
| D27 导入库生成 | v2.3 | 设计基线（未实现） | AOT 一律系统链接器 |
| D28 stdptr | v1.3 | 设计基线（未实现） | TP 解引用/前后缀/nullptr |
| D29 错误与诊断 | v1.7 | 设计基线（未实现） | struct 切片/赋值删除错误 |
| D30 实现限制与语言上限 | v1.0 | 设计基线（未实现） | 语言不设上限；实现限制可配 |
| D32 Debugger线程调试 | v1.0 | 设计基线（未实现） | all-stop/线程表/safepoint |
| D33 文件格式与产物总表 | v1.3 | 设计基线（未实现） | RCS1/L；`.rcl` 签名待定 |
| D34 完整执行路线 | v1.5 | 设计索引（未实现） | 补 D39 RCS-L |
| D35 Context 模型 | v1.1 | **已确认**（未实现） | Worker 执行 |
| D36 Runner JIT与Worker执行 | v1.3 | **已确认**（未实现） | Supervisor/Worker + D37 ISA + D38 cache + D39 L |
| D37 RCS字节码ISA | v1.1 | **已确认**（未实现） | 字节码 ISA + module |
| D38 RCS磁盘缓存 | v1.0 | **已确认**（未实现） | 磁盘缓存 |
| D39 RCS-L模块与链接 | v1.0 | **已确认**（未实现） | L 模块/链接 |
| L0 类型信息与虚函数 | v1.0 | L0 冻结 | 语法/语义 |
| N01 执行引擎与并发模型 | v7 | 历史附注 | VM 条款作废 |
| N02 x86 JIT 后端 | v0.4 | 历史附注 | VM 条款作废 |

---

## 2. 现行核心路线

```text
产品族：Compiler / Runner / Builder / Debugger / CLI
执行：.rcs 跨平台 JIT 字节码；Runner JIT；Compiler AOT；Builder 系统链接
容器：.rci IR / .rcl 源码包 / .rcs 脚本 / DOCS 在 .rcl 源码注释
无 VM 解释器
```

语言：

```text
55 keywords
main 上下文入口名
virtual/override/final 上下文说明符
typeid 内建类型
typeof 静态 + 投影
typecast 安全转型（失败 nullptr）
cast 标准库 is/as
```

内存：

```text
C++ 路线
值语义/引用/裸指针/new-delete
stdmem：Unique/Shared/Weak
应用代码不推荐裸 new/delete
```

异常：

```text
显式 try/catch/finally/throw
无匹配 RC_E_UNCAUGHT
不跨 C ABI/线程/Context
```

---

## 3. 当前阻塞项

```text
D03：多态对象 vptr 布局
D04：virtual 调用、TypeInfo 查找
D06：.rcl 类型表/vtable/typeinfo
D07：C ABI 多态边界
D10：RTTI/virtual 测试
D13：typecast/cast 完整契约
```

---

## 4. 冻结条件

```text
[ ] 所有 D 文档无“待定/首版不做”空洞
[ ] vtable/对象布局/ABI 冻结
[ ] typecast/cast 语义完整
[ ] RTTI 测试映射完整
[ ] D11 记录确认版本
```

---

## 5. 确认方式

```text
全部按决定
逐份确认
按编号改
```

未满足第 4 节前，不创建工程骨架、不写代码。

---

## 6. 历史说明

旧 FREEZE（2026-11-18）中的模块计数、RTTI、语言包字段、`.rcd` 来源、VM/native 摘要均已过期；不要据此施工。历史细节只以 D11 日志和归档为准。
