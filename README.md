# RunCode

> 状态：设计阶段，零实现。
> 语言规范版本：1。产品族版本：1。格式/ABI/魔数版本：1。
> 历史设计稿已全部移入 `archive/`，不再具有规范效力。

## 仓库边界

```text
language/   语言规范（唯一规范源）
products/   产品族（语言规范的衍生实现）
libraries/  标准库/库层（不是语言原生规范）
archive/    历史设计与旧审计（非规范）
```

```text
language/ 不依赖 products/ 或 libraries/
products/ 必须声明并遵循 language/ 的版本
libraries/ 不是语言原生规范
archive/ 不参与实现、不参与规范引用
```

## 现行文档

| 目录 | 内容 |
|---|---|
| `language/` | 词法、语法、类型、语义、一致性、待定项 |
| `products/` | 产品族、编译器、Runner、格式、缓存、待定项 |
| `libraries/` | 标准库/库层、内存/目标层待定项 |
| `archive/` | 2026-12-16 以前的设计、审计、参考；只读 |

## 版本锁定

```text
.rcs        RCS1
.rcs module RCSM1
.rci        RCIF1
code cache  RCC1
```

```text
不存在 RCS2
不存在 v2 产物
未实现前不得升版本
```

## 权威顺序

```text
1. language/ 语言规范
2. products/ 产品族规范
3. libraries/ 库层规范
4. archive/ 仅历史参考
```

```text
产品实现与语言规范冲突：
  以 language/ 为准
  修改产品，不修改语言去迁就产品

语言规范与产品文档冲突：
  以 language/ 为准
  产品文档必须改写
```

## 当前状态

```text
设计先行
未开始实现
```

```text
待定项分散在：
  language/PENDING.md
  products/PENDING.md
  libraries/PENDING.md
```

## 历史

```text
原 design/、audit/phase0、reference/ 已归档到 archive/
原 README 归档到 archive/README-2026-12-15.md
```
