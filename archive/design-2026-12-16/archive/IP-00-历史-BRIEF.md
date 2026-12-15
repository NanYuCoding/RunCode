> 状态：历史归档，不具规范效力
> 来源：原 `design/IP-00-BRIEF.md`
> 现行口径：`D01`（产品/模块）、`D07`（公共头）、`D16`（Builder）
> 归档日期：2026-11-29

# IP-00 工程骨架 — 执行简报（未执行）

> **已过期（2026-11-21）**：本文件的 16 模块、`vm`、3 个公共头等口径与 D01（17 模块、Runner/Builder/Debugger/CLI/Helper）和 D07（仅 `rccore.h`）冲突；冻结后必须重写，当前不可执行。
> **状态**：待用户确认设计冻结后重写
> **前置**：D00–D13 + L0 已确认/冻结；本文件只是施工计划，**当前不存在任何 `src/`、构建脚本或骨架**。
> **目标**：一次只做“能构建、能跑 `version`、能跑测试 harness”的空骨架；不实现词法/语法/VM/native。

---

## 1. 完成后应有什么

```
RunCodeCpp/
├─ CMakeLists.txt
├─ CMakePresets.json
├─ cmake/
│  ├─ RunCodeOptions.cmake        # C++20 / -fno-rtti / 警告 / 输出目录
│  └─ RunCodeModules.cmake       # 16 模块 + 依赖方向检查
├─ include/rc/
│  └─ rccore.h                   # 宿主 C ABI：POD/句柄/RCValue/裸指针/Context/调用
├─ src/
│  ├─ base/ types/ front/ sema/ codegen/ bytecode/ rcl/ rcd/
│  ├─ runtime/ vm/ native/ loader/ abi/ platform/ api/ cli/
│  │  └─ 每模块 include/ + src/（IP-00 只放最小 .cpp）
├─ tests/
│  ├─ harness.hpp                # 自写 header-only（D10）
│  ├─ CMakeLists.txt
│  └─ smoke/                     # version/ABI/harness 自检
├─ tools/
│  └─ check_deps.sh              # 依赖方向/公共头自足扫描（G0）
└─ README.md
```

**不出现**：lexer/parser 实现、VM、native codegen、库实现、`.rcl` 读写、`.rcd` 生成。

---

## 2. 施工步骤（按顺序，每步可独立回滚）

| 步 | 内容 | 验收 |
|---|---|---|
| IP-00.1 | 冻结文档：D11 写确认日期；打 `design-freeze-v1` | tag 存在；D11 状态=已确认 |
| IP-00.2 | `CMakeLists.txt` + `CMakePresets.json` + `cmake/*`；16 模块 target（INTERFACE 或 STATIC）；x64/x86 两套 preset | `cmake --preset dev-x64` 与 `dev-x86` 成功 |
| IP-00.3 | `include/rc/*.h` 三个公共头（只放 D07/D08 已定类型/函数声明；`RC_CALL`） | 每个头可单独 C/C++ 编译（x86/x64） |
| IP-00.4 | `src/<module>/` 最小 .cpp + 模块依赖表 | 16 个 target x64/x86 全部构建；依赖扫描 0 违例 |
| IP-00.5 | `RunCodeCLI` 只实现 `version` / `help`；`api` 填 `RCRuntimeAbi` 桩 | `RunCodeCLI version` 输出 arch，退出 0 |
| IP-00.6 | `tests/harness.hpp` + smoke（版本/ABI/头自足/依赖扫描） | `ctest` 全绿 |
| IP-00.7 | `tools/check_deps.sh` + CI 脚本（G0） | 零警告、依赖 0 违例 |
| IP-00.8 | 独立子代理复核 IP-00（对照 D01/D07/D08/D10） | 复核报告 PASS/FAIL |

---

## 3. 验收（IP-00 的 G0）

| # | 检查 | 判据 |
|---|---|---|
| A1 | 配置/构建 | `dev-x64` 与 `dev-x86` 都成功；零警告（D01 A19/A58） |
| A2 | 标准/开关 | C++20；`-fno-rtti`；异常仅库异常（D01 A15/A16） |
| A3 | 公共头 | `rccore.h` 单独 C 与 C++ 编译（x86/x64）；无 STL/异常/虚表；无作者封装头 |
| A4 | 模块 | 16 个 target（两架构）；依赖只向下；`rcl`/`vm`/`native` 不依赖 `codegen`（D01 A6/A9） |
| A5 | CLI | `RunCodeCLI version` 输出 ABI/编译器/架构，退出 0（D08 A1） |
| A6 | 测试 | `ctest` 全绿；harness 自检；失败输出用例 ID |
| A7 | 无实现泄漏 | 没有 lexer/parser/VM/native/.rcl 读写；没有线程库；没有 `.cpp` 业务逻辑 |
| A8 | 可回滚 | 每个 IP-00.x 一个提交/可 revert |

---

## 4. 依赖方向（IP-00 就要可检查）

```
cli → api → {loader, vm, native, rcl, rcd}
loader → {rcl, abi, platform, bytecode, types, base}
vm/native → {bytecode, runtime, types, base}
rcl/rcd → {bytecode, types, base}
codegen → {sema, bytecode, types, base}
sema → {front, types, base}
front → {types, base}
types/runtime → base
```

规则：只允许箭头方向；`vm`/`native` 不 include `loader`；`rcl`/`vm`/`native` 不 include `codegen`；公共头不进内部头。

---

## 5. 明确不做（IP-00 边界）

- 不实现词法/语法/AST/类型检查/发码。
- 不实现 VM 指令、帧、校验器。
- 不实现 native x64/x86 后端。
- 不实现线程库（线程是库，D12；IP-00 只出 Core 的 `RCContextInvoke` 声明桩）。
- 不实现 `.rcl`/`.rcs`/`.rcd` 读写。
- 不实现 RC 库 ABI（已取消）；普通 DLL/SO 绑定逻辑也不在 IP-00。
- 不实现 CLI 的 `run/build/check/docs/sign/verify`（只 `version/help` 桩）。

这些从 **IP-01（lexer/parser/AST）** 开始按 D10 闸门逐包实现；每包先重读设计、后独立复核。

---

## 6. 风险与对策

| 风险 | 对策 |
|---|---|
| 16 个空 target 造成“假模块” | 每个 target 至少一个 `module.cpp` 提供 `rc_<module>_version()`，不空链接 |
| 公共头 C/C++ 双兼容出问题 | IP-00.3 先写 `rccore.h` 并用 C 编译器单测；无作者封装头 |
| 依赖扫描误报 | 扫 `#include "..."` 与 CMake target_link_libraries 两处，白名单只认公开头 |
| 过早写业务逻辑 | IP-00 验收 A7 硬检查；发现即拆到 IP-01+ |
| MinGW/CMake 版本差异 | 预设锁定 g++ 16.2/CMake ≥4.0；CI 冒烟 g++13/14 |

---

## 7. 完成定义

- 你在 FREEZE 回「全部按决定」。
- 我按本简报执行 IP-00.1–IP-00.8。
- 独立复核 PASS 后，才进入 IP-01。
