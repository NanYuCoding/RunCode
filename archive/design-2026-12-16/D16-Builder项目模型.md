# D16 Builder 项目模型（后置）

> **状态**：**已关闭 v1.1（2026-12-09）**——设计基线；未实现
> **性质**：Builder 项目文件设计；**未冻结**。
> **前置**：`#meta` 已从语言移除；项目信息归 Builder。

---

## 1. 文件

```text
扩展名：.builder
内容：UTF-8 JSON
性质：Builder 约定，不是 RC 核心格式
```

## 2. 结构

```text
ProjectFile {
    schema_version
    project { name, version, author, license, description }
    variables { ... }
    config { ... }
    targets[] { name, cmd }
}
```

没有：

```text
build
artifacts
templates
kind
sources
output
link
```

## 3. 示例

```json
{
  "schema_version": 1,

  "project": {
    "name": "demo",
    "version": "1.0.0",
    "author": "",
    "license": "",
    "description": ""
  },

  "variables": {
    "rc": "rc",
    "out": "build",
    "src": "src",
    "target": "windows-x64"
  },

  "config": {
    "build_type": "debug",
    "limits": {
      "max_call_depth": 512,
      "max_stack_bytes": 1048576,
      "max_frame_bytes": 65536
    }
  },

  "targets": [
    {
      "name": "core",
      "cmd": [
        ["${rc}", "build",
         "--kind", "rci",
         "--out", "${out}/rci/core.rci",
         "${src}"]
      ]
    },
    {
      "name": "win64",
      "cmd": [
        ["${rc}", "build",
         "--kind", "execute",
         "--target", "${target}",
         "--out", "${out}/win64/demo.exe",
         "${src}"]
      ]
    }
  ]
}
```

## 4. variables

```json
"variables": {
  "out": "build",
  "src": "src"
}
```

类型：

```text
string
string[]
number
bool
```

引用：

```text
${name}
```

规则：

```text
未定义 → 错误
循环 → 错误
$${name} → 字面量
```

## 5. config

```json
"config": {
  "build_type": "debug",
  "limits": {
    "max_call_depth": 512,
    "max_stack_bytes": 1048576,
    "max_frame_bytes": 65536
  }
}
```

性质：

```text
Builder/Desktop 配置
不自动注入 cmd
cmd 只引用 variables
```

## 6. targets

```text
name   唯一
cmd    string[] 或 string[][]
```

单命令：

```json
"cmd": ["${rc}", "build", "--out", "${out}/demo.rcs"]
```

多命令：

```json
"cmd": [
  ["${rc}", "build", "--out", "${out}/core.rci", "${src}"],
  ["${rc}", "build", "--kind", "rcs", "--out", "${out}/demo.rcs", "${src}"]
]
```

规则：

```text
最多两级
内层 = 一个 argv
外层 = 顺序命令
三级 → 错误
空命令 → 错误
```

## 7. 变量展开

```text
${var} 整个 argv 元素：
  string → 一个参数
  string[] → 多个参数
  嵌入字符串 → 只允许 string
  number/bool → 字符串
```

## 8. 执行

```text
按 targets 声明顺序
每个 target 内按 cmd 顺序
cwd = .builder 所在目录
stdout/stderr 透传
非零退出 → 失败
失败停止后续命令/target
```

没有：

```text
增量
依赖图
并行
输出追踪
```

## 9. project 去向

```text
.rci      → EXTINFO（编译器额外信息）
.rcs      → EXTINFO
execute   → 平台程序清单
shared    → 平台程序清单
```

## 10. 决策

| # | 结论 |
|---|---|
| B1 | `.builder` UTF-8 JSON |
| B2 | 不定义工作区 |
| B3 | project 字段：name 必填，其余可选 |
| B4 | variables 字符串/数组/数字/布尔 |
| B5 | config 只作 Builder/Desktop 配置 |
| B6 | target = name + cmd |
| B7 | cmd 最多两级 |
| B8 | project 不进 RCIF 核心；进 EXTINFO/程序清单 |
| B9 | CLI 可按 target 名执行 |
| B10 | 包格式不纳入 RC |
| B11 | 变量引用 `${name}` |
| B12 | 无 template/build/artifacts |

## 11. 闭合规则

```text
schema_version = 1
targets 至少 1 个
target.name 唯一
cmd 非空，最多两级
cmd argv 展开后必须全为字符串
project.name 必填
未知顶层字段 → 错误
未知 variable 类型 → 错误
variables 未定义/循环 → 错误
targets 顺序执行，失败停止
```

## 12. 结论

```text
variables
config
targets[{ name, cmd }]
cmd 最多两级数组
调整 variables 即调整构建
无增量/依赖图/并行
```

未开始实现。
