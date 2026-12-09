> 状态：历史归档，不具规范效力
> 来源：RCL 嵌套 .rcl 方案
> 现行口径：D21 v4.0 最小 tar 契约 + D22 Builder 策略
> 归档日期：2026-12-04

# D21 RCL 源码包格式

> **状态**：**已关闭 v3.3（2026-12-03）**——最终产物资源/类型/函数/模板分池去重；**未实现**
> **替代**：D17 中的 `.rcl` IR profile
> **范围**：`.rcl` 源码包、`rcl-package.json`、`payload/`

---

## 1. 定位

```text
.rcl = 单文件源码包
不是 RCIF
不是 IR
不是二进制库
```

```text
可包含：
  根项目源码
  依赖 .rcl 文件（原样嵌套）
  内嵌资源
```

```text
import "lib.rcl" = 编译根 entry
```

## 2. 容器

```text
.rcl = ustar tar
不压缩
```

```text
.rcl.gz = 压缩传输
解压后仍是合法 .rcl tar
```

## 3. 结构

```text
lib.rcl
  rcl-package.json
  payload/
    main.rc              // 根 entry，必须在 payload 根
    src/
      util/
        a.rc
    vendor/
      dep.rcl            // 依赖 .rcl，原样嵌套
    assets/
      icon.bin
```

```text
payload/ = 原项目根
依赖 .rcl 保持在原相对路径
不拆包
不合并依赖源码
```

## 4. rcl-package.json

```text
位置：tar 根
名称：rcl-package.json
内容：UTF-8 JSON
打包阶段生成
用户不编辑
输入 source_root / entry / files
不是从 .rci/.rcs 编译产物生成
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
      "path": "vendor/dep.rcl",
      "sha256": "..."
    },
    {
      "path": "assets/icon.bin",
      "sha256": "..."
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
entry 必须在 payload 根
entry 只有文件名，不含 /
entry 必须是 files 中的 .rc
files 覆盖 payload 全部文件
files 只有 path + sha256
files 可包含 .rcl
无 kind
无 resources
无 packages
无 project
无 library
无 name
无 version
无 author
无 license
无 description
无 stdlib 依赖表
无 dependencies
```

## 5. entry

```text
payload/main.rc
entry = "main.rc"
```

```text
根 entry 必须在 payload 根
保留原文件名
不重命名
其他文件保持原项目相对目录
```

## 6. 包内源码

```rc
// payload/main.rc
import "src/util/a.rc"
embed("assets/icon.bin")
```

规则：

```text
.rc 相对当前源文件
.. 归一化后必须在当前包根
资源必须在当前包根
不得越出当前包根
```

## 7. 依赖 .rcl

```rc
// payload/main.rc
import "vendor/dep.rcl"
```

规则：

```text
路径相对当前源文件
必须命中 files
文件原样保存
不拆包
不合并进当前源码树
```

编译：

```text
打开 vendor/dep.rcl
读它的 rcl-package.json
以它的 payload/ 为包根
编译它的 entry
```

## 8. 原有目录结构

```text
根项目目录结构原样保存
依赖 .rcl 的存放路径原样保存
依赖 .rcl 内部结构也原样保存
```

```text
不扁平化
不重命名
不重写依赖内部路径
```

## 9. 依赖闭包

```text
每个依赖 .rcl 必须自包含
```

```text
依赖 .rcl 自身引用的 .rcl
必须在它自己的 payload 内
```

否则：

```text
E_RCL_DEP_NOT_SELF_CONTAINED
```

打包器不自动展开依赖 `.rcl`。

## 10. 多版本

```text
不同路径的 dep.rcl 可同时存在
不同版本原样保存
不按 hash 去重
不自动替换
```

```text
vendor/dep-1.rcl
vendor/dep-2.rcl
```

各自保存。

## 11. 体积膨胀

```text
外层 .rcl 体积 =
  根项目源码
  + 每个嵌套 .rcl 的完整字节
```

```text
嵌套 .rcl 又包含它自己的依赖 .rcl
```

所以：

```text
A 含 B
B 含 C
C 含 B 的旧版本
```

体积按嵌套层累加。

规则：

```text
同一 .rcl 文件只算一次字节
不同路径/不同版本各算一次
不递归解包去重
```

构建必须报告：

```text
file_count
total_source_bytes
nested_rcl_count
```

## 11.1 最终产物合并去重

```text
.rcl 文件体积不缩小
最终编译产物只含唯一源码包的代码
```

```text
最终 .rcs
最终 AOT .exe/.dll/.so
最终 Program
```

身份：

```text
file_hash   = sha256(.rcl bytes)       // 完整性
source_key  = sha256(canonical tree)   // 编译/产物去重
```

```text
source_key 相同 → 同一源码包
source_key 不同 → 不同包/不同版本
```

算法：

```text
1. 打开根 .rcl
2. 递归扫描 payload 内嵌套 .rcl
3. 对每个 .rcl 计算 file_hash/source_key
4. 按 source_key 去重
5. 每个唯一 source_key 只编译一次
6. 合并 IR/TYPES/SYMBOLS/TEMPLATES
7. TypeId/常量/模板实例去重
8. 建初始化图；环 → 错误
9. 只导出根 entry 的 export
10. 生成最终 .rcs/AOT
```

最终产物：

```text
同一 source_key 的函数/类型/全局/模板/字符串只出现一次
嵌套 .rcl 中的重复副本不进入最终产物
不同 source_key 的多版本各进入一次
```

```text
最终产物大小按唯一 source_key 计
不按嵌套 .rcl 字节数计
```

冲突：

```text
同全限定名、不同 source_key → 符号冲突
同 TypeId、不同结构 → 类型冲突
file-local 符号同名 → 允许
```

报告：

```text
package_count
unique_source_count
final_saved_bytes
```

注意：

```text
去重发生在最终 Program/编译产物
不回写 .rcl
不改变嵌套文件的体积
```

## 11.2 细粒度产物去重

最终产物不是只按 `source_key` 整包去重，而是分池去重。

### 资源

```text
resource_hash = sha256(bytes)
```

```text
同 hash → 同一个 blob
embed 路径表只保留一份字节
```

### 字符串/常量

```text
string_key = (encoding, bytes)
const_key  = (type, payload)
```

```text
同 key → 同一池项
```

### 类型/结构/对象

```text
type_key = TypeId
```

```text
同 TypeId → 合并类型记录
字段/方法/基类必须一致
vtable 内容一致 → 合并 vtable
RTTI/typeinfo 一致 → 合并
```

```text
同 TypeId、结构不一致 → 冲突
```

### 函数

```text
func_key =
  canonical symbol
  signature TypeId
  target_id
  canonical body hash
```

```text
同 func_key → 合并
```

```text
同 body、不同 symbol → 可共享 code blob
但保留独立 symbol 入口
```

```text
函数指针/地址身份需要区分时不合并入口
```

### 全局

```text
同 source_key + 同 symbol → 合并
不同 source_key 的全局不按内容合并
```

```text
全局地址身份必须保留
```

### 模板

```text
instance_key =
  template_id
  arg TypeId[]
  target_id
```

```text
同 key → 合并实例
```

### 文档/调试

```text
DOCS 按 symbol 合并
DEBUG 行号/局部映射保留
```

### 合并顺序

```text
1. 资源/字符串/常量池
2. TypeId 类型池
3. vtable/RTTI
4. 函数 body 池
5. symbol 表重映射
6. 全局/初始化
7. 模板实例
8. DOCS/DEBUG
```

### 报告

```text
resource_dedup_bytes
string_dedup_bytes
type_dedup_count
function_dedup_count
template_dedup_count
final_saved_bytes
```

## 12. 循环

```text
A.rcl 内含 B.rcl
B.rcl 内含 A.rcl
```

无法形成有限 tar。

检测：

```text
E_RCL_NESTED_CYCLE
```

禁止。

## 13. 模块边界

```text
一个 .rcl = 一个模块
payload/entry = 模块根
包 API = entry 的 export
```

```text
嵌套 .rcl 是独立模块
通过 import 引用
不自动暴露给外层 .rcl 消费方
```

## 14. 标准库

```rc
import <std/vector>
```

```text
系统源码
编译期合并
不链接
不嵌套进 .rcl
```

## 15. embed

```rc
embed("assets/icon.bin")
```

```text
相对当前源文件
归一化后必须在当前包根
不得越出当前包根
必须命中当前包的 files
```

## 16. 路径规则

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

## 17. 确定性

```text
tar 路径排序
mtime 固定
uid/gid = 0
mode 固定
无 pax 时间戳
files 顺序固定
```

## 18. 缓存

```text
package_hash = sha256(tar bytes)
cache_key = package_hash + target + compiler version
```

不存 name/version。

## 19. 错误

```text
E_RCL_TAR
E_RCL_PACKAGE
E_RCL_SCHEMA
E_RCL_NO_ENTRY
E_RCL_ENTRY_NOT_ROOT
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
E_RCL_DEP_NOT_SELF_CONTAINED
E_RCL_NESTED_CYCLE
E_RCL_HASH_MISMATCH
```

## 20. 示例

```text
lib.rcl
  rcl-package.json
  payload/
    main.rc
    src/
      util/
        a.rc
    vendor/
      dep.rcl
    assets/
      icon.bin
```

`main.rc`：

```rc
import "src/util/a.rc"
import "vendor/dep.rcl"
embed("assets/icon.bin")

export import "src/util/a.rc"
```

`vendor/dep.rcl` 内部：

```text
dep.rcl
  rcl-package.json
  payload/
    main.rc
    ...
```

## 21. 结论

```text
.rcl = tar 源码包
entry 在 payload 根
依赖 .rcl 原样嵌套
保持原目录结构
不拆包
不合并
多版本原样保存
体积按嵌套字节累加
嵌套循环禁止
```

未开始实现。
