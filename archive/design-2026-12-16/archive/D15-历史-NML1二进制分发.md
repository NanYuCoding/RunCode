# D15 生态库分发模型（待讨论）

> **状态**：**已关闭 v2.4（2026-12-04）**——`.rcl` 最小契约；编译策略归 D22
> **性质**：记录生态作者库的分发/可见性/资源模型；不是施工依据。
> **前置**：STL 已定为源码分发（见 D06/D13）；本文只讨论 NML1 生态库。

---

## 1. 背景

生态作者希望：

```text
写库代码
可调用底层/标准库
用户看不到源码
用户能看到用法（签名/文档）
依赖资源可选内嵌
```

这与 C++ 头文件模式冲突：

```text
头文件暴露声明
模板/inline 暴露实现
```

## 2. 候选形态

### A. NML1 `.rcl` 二进制 IR 模块

```text
RCIF 容器
EXPORTS：export 签名/类型
TEMPLATES：模板 body IR
EMBED：可选资源
EXTINFO：可选外部信息
```

导入方只看到 `EXPORTS`，不读源码。

### B. 源码接口 + 二进制实现

```text
DOCS + .rcl IR
```

`.rci` 不是接口文件；它是单文件 IR。

### C. 源码分发

```text
.rc 源模块
```

源码可见；只适合开源库/STL。

## 3.1 模板导出（已定）

```text
模板组本身不可 export
组内声明可 export
导出签名保留模板参数
TEMPLATES 段存 body IR（二进制）
实例不导出
AOT 产物不可导出模板
```

```rc
template<T> {
    export class Box { T value; }
    export T get(Box<T> b);
}
```

导出面：

```text
Box<T>
get<T>(Box<T>) -> T
```

不是：

```text
template<T> { ... }
Box<int>
```

## 4. 待讨论问题

| # | 问题 | 候选/状态 |
|---|---|---|
| Q1 | `.rcl` 导入可见性 | **已定**：entry export-only |
| Q2 | 模板 | **已定**：源码包；模板由源码编译；AOT 不导出模板 |
| Q3 | inline | **已定**：无 inline 关键字；源码包内由编译器处理 |
| Q4 | 资源 | **已定**：embed 打进 payload；路径相对源文件 |
| Q5 | 依赖 | **已定**：`.rcl` 只定 tar 契约；依赖/循环/去重/混淆由 Builder 策略处理（D22） |
| Q6 | 源码隐藏强度 | **已定**：源码包默认可见；强保护用 AOT |
| Q7 | 文档 | **已定**：源码注释；无独立 `.rcd` |
| Q8 | 版本/签名 | **已定**：无 name/version/abi 模块身份；无指纹/核心签名；extinfo 进 rcl-package.json |
| Q9 | AOT | **已定**：AOT 不导出模板 |
| Q10 | 闭源许可 | **已定**：源码包不承载许可声明；需要时放 extinfo |

## 5. 暂定原则

```text
NML1 只暴露 EXPORTS
STL 源码分发
embed 必内嵌
模板组不可 export；组内成员可 export
模板实例不导出
AOT 不导出模板
无 .rcd；DOCS 随 .rcl
外部信息进 EXTINFO
```

## 6. 结论

```text
STL 源码分发已定
NML1 模板成员可导出
Q1–Q10 全部已定
DOCS 已并入 RCIF v1.0
许可声明不进入 RCIF；需要时放 EXTINFO
不开始实现
```
