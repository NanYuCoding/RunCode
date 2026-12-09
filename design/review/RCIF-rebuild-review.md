# RCIF 重建评审

> **状态**：评审记录 v1.0（2026-12-01）
> **范围**：D00、D02、D03、D04、D05、D06、D13、D14、D15、D17、D18、D19、D20、L0、L1
> **结论**：D17 v1.0 已按当前语言/模块设计重建；未发现阻塞矛盾。

---

## 1. 已纳入的语言约束

| 约束 | 来源 | D17 落点 |
|---|---|---|
| 无 META | D06/D15 | 段表无 META |
| 无身份指纹/name/version | D06/D15 | header/EXTINFO |
| 顶层只有 export / 无 export | D05/D13 | SYMBOLS.visibility |
| 无顶层 public/private | D13 | 不设字段 |
| import/export import | D05 | 构建期合并 |
| `.rc` 源 import 环允许 | D05/D06 | 源图 SCC |
| `.rcl` 自包含 | D06 | 无 `.rcl` 依赖 |
| 初始化环禁止 | D05/D06 | 合并期 init 图 |
| std 不进最终导出 | D05 | std_origin |
| `.rci` 单文件 IR | D06 | kind=1, 1 unit |
| `.rcl` 合并库 | D06 | kind=2, merge |
| 无链接器 | D14 | merge 语义 |
| TARGETS 精确 target | D20 | TARGETS/target_id |
| alias 不分配 symbol_id | D13 | ALIASES |
| `.rci` alias 继承 | D06 | ALIASES symbol_id |
| DOCS/EMBED/EXTINFO | D09/D18 | 段 |
| TypeId canonical | D02/D14 | TYPES |
| 模板不实例化导出 | D14/D15 | TEMPLATES |
| AOT 不导出模板 | D14 | EXPORTS 约束 |
| 无 VFS | D18 | EMBED 仅字节 |

## 2. 关键修正

```text
.rcl 从“链接输入”改为“合并进 Program”
.rci 的 exported 是意图，不生成 EXPORTS
.rcl EXPORTS 只允许 export 且 !std_origin
TypeId 不含 target 相关 size/align/offset
visibility 只保留 local/export
```

## 3. 残余

```text
D05/D06/D01/D07/D08/D10 仍为草案
L1 仍为草案
AOT 跨 target 边界见 JIT-cross-target-review
Builder 未实现
```

## 4. 结论

```text
D17 v1.0 重建完成
无阻塞矛盾
未开始实现
```
