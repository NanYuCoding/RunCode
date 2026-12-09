# D21 RCL 源码包格式（最小契约）

> **状态**：**已关闭 v4.2（2026-12-04）**——entry 必须在 payload 根且唯一；编译策略见 D22
> **替代**：D17 中的 `.rcl` IR profile
> **范围**：`.rcl` 容器契约

---

## 1. 定位

```text
.rcl = 源码 tar 包
```

RC 只要求：

```text
1. 是一个 tar 包
2. 根目录存在 rcl-package.json
3. 根目录存在 payload/
4. payload 内至少一个 .rc 入口文件
```

```text
不规定：
  依赖如何解析
  是否自包含
  是否允许多版本
  是否允许循环
  如何去重/混淆
```

这些属于编译器/Builder 策略，见 D22。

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
    main.rc
    ...
```

```text
payload/ = 源码根
entry 在 payload 内
至少一个 .rc 入口
```

## 4. rcl-package.json

```text
位置：tar 根
名称：rcl-package.json
内容：UTF-8 JSON
```

```json
{
  "schema": 1,
  "entry": "main.rc",
  "files": [
    { "path": "main.rc", "sha256": "..." },
    { "path": "src/a.rc", "sha256": "..." }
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
schema 必填，仅格式版本
entry 必填
entry 相对 payload
entry 必须是 .rc
payload 内至少一个 .rc
files 覆盖 payload 文件
files 只有 path + sha256
files 路径相对 payload，不写 payload/ 前缀
无 stdlib 依赖表
无 dependencies
无 name/version/author/license/description
无 project/library
```

不规定：

```text
packages/
多版本
依赖图
包指纹
```

## 5. 入口

```text
entry 必须在 payload 根
entry 是 .rc
entry 只有文件名，不含 /
entry 是唯一主入口
其他 .rc 只能被 import
```

```text
payload/main.rc
entry = "main.rc"
```

```text
payload 至少一个 .rc
entry 必须在 files 中
entry 不允许位于 payload 子目录
```

## 6. 文件

```text
files 覆盖 payload 内文件
path 相对 payload
sha256 为文件字节
```

```text
可以包含 .rc
可以包含资源
可以包含其他文件
```

格式不规定 `.rcl` 是否嵌套。

## 7. 路径

```text
统一使用 /
拒绝空路径
拒绝 NUL/控制字符
拒绝绝对路径
拒绝盘符
拒绝 UNC
拒绝符号链接
拒绝硬链接
拒绝逃出 payload/
```

## 8. 确定性

```text
tar 路径排序
mtime 固定
uid/gid = 0
mode 固定
```

## 9. 错误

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
E_RCL_PATH_DUP
E_RCL_SYMLINK
E_RCL_HARDLINK
E_RCL_HASH_MISMATCH
```

## 10. 结论

```text
.rcl = tar
根 rcl-package.json + payload/
payload 至少一个 .rc 入口
依赖/循环/去重/混淆 → D22 Builder 策略
```

未开始实现。
