> 状态：历史归档，不具规范效力
> 来源：RCL bundle 方案（packages/ 多版本）
> 现行口径：D21 v3.0 嵌套 .rcl 原样存储
> 归档日期：2026-12-03

# D21 RCL 源码包格式

> **状态**：**已关闭 v2.1（2026-12-03）**——多版本嵌套；体积膨胀后果已记录；**未实现**
> **替代**：D17 中的 `.rcl` IR profile
> **范围**：`.rcl` 源码包、`rcl-package.json`、`payload/`、`packages/`

---

## 1. 定位

```text
.rcl = 单文件源码包
可含根项目 + 若干依赖包
不是 RCIF
不是 IR
不是二进制库
```

```text
两种形态：
  library.rcl  只有 root payload
  bundle.rcl   root payload + packages/
```

```text
RCL 源码包格式属于语言核心
由 Builder/Packager 从源码根生成
不是从 .rci/.rcs 编译产物反推
rcl-package.json 由打包阶段生成
用户不手写、不编辑
```

```text
import "lib.rcl" = 编译包的 entry
```

## 2. 容器

```text
.rcl = ustar tar
不压缩
```

传输层：

```text
.rcl.gz = 压缩传输
解压后仍是合法 .rcl tar
```

## 3. 结构

```text
lib.rcl
  rcl-package.json
  payload/
    main.rc          // root entry
    src/
      util/
        a.rc
    assets/
      icon.bin
  packages/
    <pkg-id-1>/
      main.rc
      ...
    <pkg-id-2>/
      main.rc
      ...
```

```text
payload/        根项目
packages/<id>/  依赖项目
entry           根项目入口
```

```text
资源不得越出各自包根
```

## 4. rcl-package.json

```text
位置：tar 根
名称：rcl-package.json
内容：UTF-8 JSON
文件名固定
打包阶段生成
用户不编辑
输入 source_root / entry / files
不是从编译产物生成
```

```json
{
  "schema": 1,
  "entry": "main.rc",
  "files": [
    {
      "path": "main.rc",
      "sha256": "..."
    },
    {
      "path": "src/util/a.rc",
      "sha256": "..."
    },
    {
      "path": "assets/icon.bin",
      "sha256": "..."
    }
  ],
  "packages": [
    {
      "id": "sha256:...",
      "root": "packages/<id>",
      "entry": "main.rc",
      "files": [
        {
          "path": "main.rc",
          "sha256": "..."
        },
        {
          "path": "src/a.rc",
          "sha256": "..."
        }
      ]
    }
  ],
  "extinfo": {
    "media_type": "application/vnd.run-code.extinfo+json",
    "encoding": "utf-8",
    "data": {}
  }
}
```

规则：

```text
schema 必须支持
schema 仅表示格式版本
无 stdlib 依赖表
无 dependencies
<std/...> import 即标准库声明
entry/files 路径相对 payload 根
不写 payload/ 前缀
payload/ 是根项目内容根
entry 必须是 files 中的 .rc
files 覆盖 payload 全部文件
files 只有 path + sha256
packages 可选
package.id = sha256(canonical package tree)
package.root = packages/<id>
package.entry 必须在包根
package.files 相对 package.root
同一 id 只出现一次
不同 id 可同时存在（多版本）
无 kind
无 resources
无 project
无 library
无 name
无 version
无 author
无 license
无 description
```

## 5. entry

```text
root entry 必须在 payload 根
dependency package entry 必须在 package root
entry 只有文件名，不含目录分隔符
保留原文件名
不重命名
其他文件保持原项目相对目录
```

```text
payload/main.rc
entry = "main.rc"

packages/<id>/main.rc
package.entry = "main.rc"
```

资源/import：

```text
相对当前包根的 entry
归一化后必须在当前包根内
不得越出当前包根
```

## 6. payload

```text
source_root = 原项目根
payload/ 镜像 source_root
entry 相对 source_root
资源相对源文件
```

```text
payload/ = 原项目根
保留原项目目录结构
资源保持原相对关系
```

规则：

```text
打包输入 = source_root + entry
不是 .rci/.rcs 输出目录
编译产物无法还原源码树/资源关系
```

示例：

```text
source_root/
  main.rc
  src/util/a.rc
  assets/icon.bin
```

```text
payload/
  main.rc
  src/util/a.rc
  assets/icon.bin
```

## 7. import 语义

```rc
import "lib.rcl"
```

```text
打开 tar
校验 rcl-package.json
挂载 payload/ 为项目根
编译 entry
只暴露 entry 的 export
```

```rc
export import "lib.rcl"
```

```text
编译 entry
把 entry export 加入当前导出面
```

## 8. 包内 import

允许：

```rc
import "util/a.rc"
import "../common/b.rc"
import "other.rcl"
import <std/vector>
```

规则：

```text
.rc 相对当前源文件
.. 归一化后必须仍在当前包根
.rcl 在 bundle 构建时重写为 pkg:<id>/<entry>
<std/...> 走系统标准库源码
```

## 9. 依赖与多版本

```text
library.rcl = 只有根项目
bundle.rcl  = 根项目 + packages/
```

```text
bundle 不递归复制 .rcl
依赖包以 packages/<id>/ 目录存在
跨包 import 重写为 pkg:<id>/<entry>
```

```text
id = sha256(canonical package tree)
同 id 只存一份
不同 id 可同时存在 = 多版本嵌套
```

```text
不按 name/version 合并
不识别“同项目不同版本”
不同 id 一律视为不同包
```

包图：

```text
包图允许 SCC
编译两阶段
初始化图必须 DAG
```

体积规则：

```text
bundle 体积 = 所有唯一 package id 的源码之和
同一 id 只算一次
不同 id 各算一次
```

多版本演进：

```text
A0 → B0
A1 → B0
A2 → B1
```

如果同时引用：

```text
A0 + A1 + A2 + B0 + B1
```

各自保留，不会自动替换。

```text
相互演进 + 相互依赖
→ 旧版本和新版本同时进入 bundle
→ 体积持续增长
```

这是允许多版本嵌套的明确代价。

构建必须报告：

```text
package_count
unique_package_count
total_source_bytes
```

不得静默生成体积膨胀的 bundle。

## 10. embed

```rc
embed("assets/icon.bin")
```

规则：

```text
相对当前源文件
归一化后必须在当前包根内
不得越出当前包根
必须命中当前包的 files
不单独列资源表
不写绝对路径
```

## 11. 路径规则

```text
统一使用 /
拒绝空路径
拒绝 NUL/控制字符
拒绝绝对路径
拒绝盘符
拒绝 UNC
拒绝符号链接
拒绝硬链接
拒绝设备/FIFO
拒绝大小写不敏感重复
拒绝逃出当前包根
```

`..`：

```text
import：允许，归一化后必须在当前包根
embed：允许，归一化后必须在当前包根
```

```text
依赖包之间通过 pkg:<id>/<entry> 引用
不得用 .. 跨包根
```

## 12. 模块边界

```text
root .rcl = 根模块
payload entry = 根模块入口
packages/<id> = 依赖模块
包 API = 根 entry 的 export
```

```text
依赖模块只通过 pkg:<id> 引用
不自动暴露给 .rcl 消费方
内部文件的 export 不自动对外
只有 entry export/export import 才对外
```

## 13. 标准库

```text
<std/...> = 系统源码
编译期合并
不链接
不进 payload
```

## 14. 确定性

```text
tar 路径排序
mtime 固定
uid/gid = 0
mode 固定
无 pax 时间戳
files 顺序固定
```

## 15. 缓存

```text
package_hash = sha256(tar bytes)
cache_key = package_hash + target + compiler version
```

不存 name/version。

## 16. 错误

```text
E_RCL_TAR
E_RCL_PACKAGE
E_RCL_SCHEMA
E_RCL_NO_ENTRY
E_RCL_ENTRY_NOT_RC
E_RCL_ENTRY_NOT_LISTED
E_RCL_FILE_UNLISTED
E_RCL_PATH_ABSOLUTE
E_RCL_PATH_ESCAPE
E_RCL_RESOURCE_ESCAPE
E_RCL_PATH_DUP
E_RCL_SYMLINK
E_RCL_HARDLINK
E_RCL_RESOURCE_MISSING
E_RCL_HASH_MISMATCH
```

## 17. 示例

```text
lib.rcl
  rcl-package.json
  payload/
    main.rc
    src/
      util/
        a.rc
    assets/
      icon.bin
```

`main.rc`：

```rc
import "src/util/a.rc"
embed("assets/icon.bin")

export import "src/util/a.rc"
```

`src/util/a.rc`：

```rc
export int api(int x) {
    return x + 1;
}
```

消费：

```rc
import "lib.rcl"

api(1);
```

## 18. 结论

```text
.rcl = tar 源码包
rcl-package.json = 入口/文件/扩展信息
payload = 原项目树
entry = payload 根的原入口
import rcl = 编译 entry
资源相对源文件
包不自包含依赖
编译期递归解析 .rcl
最终 Program 自包含
```

未开始实现。
