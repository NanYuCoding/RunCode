# RCIF 语义覆盖与优化评审

> **状态**：评审记录 v1.3（2026-12-02）
> **对象**：D17 v1.0（16 段）
> **结论**：**G1–G5 已补；G7/G8 已定；`.rcl` 自包含；O1–O5 已应用；语义覆盖通过。**

---

## 1. 缺口关闭

| 缺口 | 处理 | 状态 |
|---|---|---|
| G1 类型成员角色 | role 6–10：method/ctor/dtor/operator/nested_type | CLOSED |
| G2 异常元数据 | Function.Exception 表 + catch_type | CLOSED |
| G3 static 局部 guard | Global.flags bit2 init_guard | CLOSED |
| G4 模板 target | TemplateMember/Specialization body 数组 | CLOSED |
| G5 vtable slot | method.slot + TypeId 纳入 | CLOSED |
| G7 TypeId canonical | domain/编码/排序/NominalRef | CLOSED |
| G8 同名依赖 | 构建期 `.rcl` 解析分层/同层报错；最终 `.rcl` 自包含，DEPENDS 只列标准库 | CLOSED |

## 2. 优化应用

| 优化 | 结果 |
|---|---|
| O1 签名去重 | Function/Export 不再带签名；统一 SYMBOLS.signature_ref |
| O2 计数去重 | IR 头只留 function_count；Block 留 inst_count |
| O3 TypeItem 拆分 | 按 role 子记录 |
| O4 type_key 去重 | 删除 type_key；TypeId 由 TYPES 计算 |
| O5 EMBED id | 删除 resource_id；path 唯一 |
| O6 段表 | 32B → 24B |

## 3. 覆盖确认

```text
标量/记录/类/枚举
nominal/指针/数组/函数/方法
组/包
默认参数
类字段/方法/构造/析构/运算符/嵌套类型
vtable slot
模板声明/成员/体/target 变体/特化
lambda 捕获
异常表
static 局部 guard
thread_local
native/host import
.rcl 依赖环
alias/重载
std 过滤
DOCS/EMBED/EXTINFO
TARGETS
DEBUG
```

## 4. 残余风险

```text
R1 TypeId 已给 canonical 规则，工具实现必须逐字节一致
R2 依赖解析只发生在构建期；最终 `.rcl` 自包含，DEPENDS 只列标准库
R3 vtable slot 由编译器分配，跨模块必须同序
R4 AOT 仍不得导出模板
R5 无 DEBUG 时诊断只有 unit_id，无源文件名
```

## 5. 结论

```text
D17 v1.0 关闭
RCIF 可承载当前 RC 语言语义
未开始实现
```
