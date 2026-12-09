# RunCode C++ 工具链重构工作区

> **状态**：设计阶段（零实现）
> **建立**：2026-11-12
> **当前门槛**：D00、D03 已确认；D01–D17 + L0 文档全部确认前，不建工程骨架、不写构建脚本、不写代码。

---

## 1. 这是什么

这里是 RunCode **工具链产品族**的 C++ 重构工作区：Compiler / Runner / Builder / Debugger / CLI。不做 Desktop / Reader / Installer，也不提供 Helper 产品。

- 目标语言：C++（标准与工具链在 D01 定）
- 参考设计：归档中的 `Core/00–50` 与 `20 §4.6` 新值模型
- 兼容性：**不承诺**兼容旧实现、旧 `.rcl`、旧库 ABI、旧脚本行为
- 方法：**先完成全部核心设计并逐份确认，再实现**；每次实现前重读对应设计，实现后由独立子代理复核

## 2. 目录

```
RunCodeCpp\
├─ README.md                 本文件
├─ design\                   设计文档（D00–D30 + notes/N01、N02）
│  ├─ D00-总纲.md            流程、范围、真相层级、确认顺序
│  ├─ D13-语言模板与关键字裁决.md  模板/struct/class、关键字移除、STL 源码
│  ├─ D14-独立编译与AOT后端.md      Compiler AOT / Builder 系统链接
│  ├─ D15-生态库分发模型.md         已关闭；旧 NML1 模型归档
│  ├─ D16-Builder项目模型.md        项目信息/构建选项（后置）
│  ├─ D17-RCIF二进制格式规范.md     `.rci` 单文件 IR（已关闭）
│  ├─ D18-embed资源机制.md          embed 资源机制（设计基线）
│  ├─ D19-Lambda与闭包.md           lambda/闭包（设计基线）
│  ├─ D20-目标变体与TARGETS.md      目标条件展开/选择
│  ├─ D21-RCL源码包格式.md          `.rcl` tar 源码包
│  ├─ D22-Builder构建策略.md       构建编排/Compiler 调用/链接策略
│  ├─ D29-错误与诊断.md            错误模型/分类/上限
│  ├─ D30-实现限制与语言上限.md    语言不设上限/实现限制
│  ├─ D31-RCS格式规范.md           fat block/压缩/EXTINFO/DEBUG
│  ├─ D32-Debugger线程调试.md      all-stop/线程表/safepoint
│  ├─ D33-文件格式与产物总表.md    格式索引/产物流向
│  ├─ L0-类型信息与虚函数.md      L0 RTTI/virtual 语法语义
│  ├─ AUDIT-2026-12-08.md         废旧口径审计（当前）
│  ├─ review\JIT-cross-target-review.md  JIT 跨 target 评审
│  ├─ review\RCIF-rebuild-review.md      RCIF 重建评审
│  ├─ review\RCIF-coverage-review.md     RCIF 语义覆盖评审
│  ├─ FREEZE.md             设计状态索引（当前不可冻结）
│  ├─ archive/              历史归档（含旧 IP-00）
│  └─ D11-决策台账.md        决策、冲突、实现阶段
├─ audit\phase0\             Phase 0 只读审计（已完成）
│  ├─ A-language.md          00/05/10 语言与执行规范
│  ├─ B-runtime.md           20/31 + 实例草稿
│  ├─ C-abi.md               30 + sdk 作者面
│  ├─ D-code.md              现有 C Core 与 verify.sh
│  └─ E-frontend.md          40/50 + CLI/API
└─ reference\                只读参考入口（见 reference/README.md）
```

**没有 `src/`、没有构建脚本、没有工程骨架**——按 D00 §1 G3。

## 3. 归档位置

两个旧版本已迁入：

```
D:\NanYu\Desktop\RunCode-Archive-2026-11-12\
├─ v1-RunCode-legacy\        旧 C++ 产品（原 F:\Code\RunCode）
├─ v2-RunCode-完整设计稿\    设计稿 + C 内核（原 D:\NanYu\Desktop\RunCode 完整设计稿）
└─ v1-RunCode-归档\          旧 v1 文档归档（原 F:\Code\RunCode-归档）
```

归档 README（含校验值、恢复方法、待办）在归档根目录。

> 注：`v2-RunCode-完整设计稿` 的归档副本已完整校验；原目录 `D:\NanYu\Desktop\RunCode 完整设计稿` 已于 2026-11-12 删除，归档副本是唯一副本。

## 4. 现在做到哪了

| 项 | 状态 |
|---|---|
| Phase 0 五路审计 | 已完成，报告在 `audit\phase0\` |
| D00 总纲 | **已确认 v1.24**（Debugger/跨位数边界） |
| D01 架构与技术基线 | **已确认 v1.38**（DOCS 模块同步修正） |
| D02 类型系统 | **已确认 v1.81**（Q1/Q3/Q12 参考 C++；类型系统基线） |
| D03 值与内存模型 | **草案 v2.0**（AOT+JIT 重扫；淘汰运行期类型树/RCArray） |
| D04 执行模型 | **草案 v2.16**（runtime allocation registry） |
| D05 编译器管线 | **草案 v1.25**（runtime allocation/static 术语） |
| D06 库与装载 | **草案 v0.83**（`.rci` 不保留 DOCS） |
| D07 宿主面与公共 C ABI | **草案 v2.32**（跨位数代理边界） |
| D08 前端 API 与 CLI | **草案 v0.56**（docs 只读 `.rcl`） |
| D09 文档产物与语言包 | **设计基线 v1.5（未实现）**（DOCS 只来自 `.rcl` 源码注释） |
| D10 测试与验收 | **草案 v0.30**（跨位数代理边界） |
| D11 决策台账 | **v1.481**（指针布局/归档清理） |
| D12 库线程与共享内存 | **草案 v0.12**（旧产品术语重扫） |
| D13 语言模板与关键字裁决 | **已关闭 v3.41（未实现）**（runtime allocation/static 术语） |
| D14 独立编译与AOT后端 | **目标设计 v1.6（未实现）**（Q1–Q10 已定） |
| D15 生态库分发模型 | **已关闭 v2.5（未实现）**（旧 NML1 模型归档） |
| D16 Builder项目模型 | **已关闭 v1.1（未实现）**（project 去向修正） |
| D17 RCIF二进制格式规范 | **已关闭 v1.3（未实现）**（`.rci` 不保留 DOCS） |
| D18 embed资源机制 | **设计基线 v1.1（未实现）**（`.rci`/`.rcl` 口径重扫） |
| D19 Lambda与闭包 | **设计基线 v1.4（未实现）**（捕获边界/Function 语义） |
| D20 目标变体与TARGETS | **设计基线 v1.5（未实现）**（`.rcs` 格式细节见 D31） |
| D21 RCL源码包格式 | **已关闭 v4.2（未实现）**（entry 必须在 payload 根） |
| D22 Builder构建策略 | **设计基线 v2.15（未实现）**（数组声明类型名后置） |
| D23 导出名编码 | **设计基线 v1.2（未实现）**（Builder 构建策略命名同步） |
| D24 ABI结构体与接口头 | **设计基线 v2.1（未实现）**（class pack/工具链输出同步） |
| D25 语法速查 | **设计基线 v1.36（未实现）**（引用折叠） |
| D26 RC示例 | **设计示例 v1.8（未实现）**（数组声明类型名后置） |
| D27 导入库生成 | **设计基线 v2.3（未实现）**（AOT 一律系统链接器） |
| D28 stdptr | **设计基线 v1.3（未实现）**（TP 解引用/前后缀/nullptr） |
| D29 错误与诊断 | **设计基线 v1.6（未实现）**（新增 explicit/转换错误码） |
| D30 实现限制与语言上限 | **设计基线 v1.0（未实现）**（语言不设上限；实现限制可配） |
| D31 RCS格式规范 | **设计基线 v1.1（未实现）**（PE/ELF/.class 边界） |
| D32 Debugger线程调试 | **设计基线 v1.0（未实现）**（all-stop/线程表/safepoint） |
| D33 文件格式与产物总表 | **设计基线 v1.1（未实现）**（`.rci` 不保留 DOCS；消费边界） |
| L0 语言层检查清单 | **已关闭 v4.53**（import/初始化环已检；STL/VAL deferred） |
| L0 语法语义示例 | **对照草案 v0.53**（98 项规则+正反例；L0 关闭） |
| L0 正反例文件 | **98 组**（positive 90/8 deferred；negative 92/6 deferred） |
| L0 类型信息与虚函数 | **L0 v1.5**（语法/语义；ABI 后置） |
| L1 前端检查清单 | **草案 v0.58**（import 环/初始化环） |
| N01 执行引擎与并发模型 | **v7 历史附注**（JIT 后端细节；VM 条款作废） |
| N02 x86 JIT 后端 | **v0.4 历史附注**（x86 后端细节；VM 条款作废） |
| 实现 | **未开始**（按规则，设计全部确认前不开始） |

## 5. RC 格式体系

| 格式 | 性质 |
|---|---|
| `.rc` | 源码 |
| `.lang` | 语言包；UTF-8 JSON；RC 标准格式 |
| `.rci` | RCIF IR；单文件；无 EXPORTS |
| `.rcl` | RCIF IR；库/多文件；必须有 EXPORTS |
| `.rcs` | JIT 字节码；magic `RCS1` |
| `.exe` / `.dll` / `.so` | AOT 原生产物 |

不是 RC 格式：

```text
项目文件：Builder 约定 .builder（UTF-8 JSON）
工作区文件：未定义
```

## 6. 下一步

> FREEZE 已重写为“设计状态索引”，当前**不可冻结**；一页摘要不再作为真相。旧工程骨架简报已归档：[IP-00-历史-BRIEF.md](design/archive/IP-00-历史-BRIEF.md)。

1. D00 已确认（v1.20）；
2. D03 已确认（v1.0 + v1.1 补充）；
3. D01、D02、D04–D17 仍为草案/裁决记录；
4. L0 类型信息文档 v1.0 已落，但 ABI/布局未闭合；
5. 全部确认后创建工程骨架，按 D10 闸门实施。

## 7. 铁律（本工作区）

1. **设计先行**：D02–D17 + L0 + N01/N02 全部确认前，零实现（D00/D03 已确认）。
2. **设计完整**：每份设计必须有完整决策表；不允许「首版不做 / 以后再说 / 待定」留洞；实现分期 ≠ 设计分期。
3. **单一真相**：用户决策 > 已确认 D 文档 > 归档旧文档 > 归档旧实现。
4. **实现前重读**：每个实现包开工前重读对应设计全文，登记版本与规则编号。
5. **实现后独立复核**：复核者不得是实现者；逐条规则 PASS/FAIL/缺口。
6. **不边写边定**：发现设计缺口 → 停 → 补设计 → 用户确认 → 再继续。
