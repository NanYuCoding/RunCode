# D18 embed 资源机制（设计基线）

> **状态**：设计基线 v1.1（2026-12-08）——未实现
> **性质**：`embed` 关键字语义；不是实现依据之外的运行时设计。
> **前置**：
> - `.rci` 为 RCIF 二进制 IR；`.rcl` 为 tar 源码包
> - 资源只内嵌，不做运行时 VFS
> - `#cmd` 库来源支持 `embed("vpath")`

---

## 1. 定位

```text
函数式关键字
编译期内建
资源进入产物
无运行时 VFS
```

## 2. 形式

| 形式 | 作用 | 返回 |
|---|---|---|
| `embed(vpath, spath)` | 注册文件 | 无 |
| `embed(vdir/, sdir)` | 注册目录 | 无 |
| `embed(vpath)` | 编译期文件字节 | `const unsigned char[N]` |
| `embed<T>(vpath)` | 编译期构造 | `T` |
| `embed(vfile, data, size)` | 运行期字节 | `bool` |
| `embed<T>(vfile, out)` | 运行期构造 | `bool` |

## 3. 注册文件

```rc
embed("res/logo.png", "assets/logo.png");
```

```text
vpath 不以 / 结尾
spath 是普通文件
构建期读取
写入 EMBED
```

## 4. 注册目录

```rc
embed("res/", "assets");
```

```text
vpath 以 / 结尾
spath 是目录；尾 / 可选
递归普通文件
virtual = vpath + relative
```

目录注册只批量加入文件，不提供目录视图。

## 5. 编译期访问

```rc
const unsigned char[] data = embed("res/logo.png");
```

```text
vpath 必须是字面量
返回 const unsigned char[N]
失败 = 编译错误
```

## 6. 编译期构造

```rc
Image img = embed<Image>("res/logo.png");
```

要求：

```text
T 是 class
T(const unsigned char* data, long size)
```

## 7. 运行期字节

```rc
const unsigned char* p;
long n;

if (embed(vfile, p, n)) {
    ...
}
```

签名：

```rc
bool embed(
    vfile,
    const unsigned char*& data,
    long& size
);
```

失败：

```text
false
data = null
size = 0
```

## 8. 运行期构造

```rc
Image img;

if (embed<Image>(vfile, img)) {
    ...
}
```

签名：

```rc
bool embed<T>(vfile, T& out);
```

要求：

```text
T 可赋值/移动赋值
```

失败：

```text
false
out 不变
```

构造异常：

```text
原样传播
```

## 9. 不支持

```rc
embed("res/")             // 目录视图
embed("res/", fn)         // 运行期枚举
embed("res/*.png")        // 通配符
embed(runtime_path)       // 编译期数组
```

## 10. 路径

```text
/ 分隔
区分大小写
禁止 . 和 ..
禁止绝对路径
禁止反斜杠
禁止通配符
```

```text
embed("res/logo.png")   ✅
embed("res")            ❌ 歧义
embed("res/")           ✅ 目录注册
```

## 11. 冲突

```text
同一 vpath 只能注册一次
目录与单文件不能重叠
两个目录不能产生同一 vpath
跨模块默认隔离
```

## 12. 作用域

```text
注册：顶层/命名空间
访问：表达式
资源：模块私有
默认不 export
```

## 13. `#cmd`

```rc
#cmd embed("native/foo.dll") int foo(int);
```

语义：

```text
编译期内嵌 native 库
运行时释放/加载
不是 embed<T> 运行期查找
```

## 14. RCIF

```text
EMBED
  resource_count
  resource[]
    resource_id
    path_ref
    size
    bytes
```

只存内嵌资源。

无目录段。

## 15. 错误

```text
源文件不存在
源目录不存在
文件/目录类型不匹配
路径非法
重复 vpath
空目录
符号链接
访问未注册路径
构造不存在
```

全部编译错误。

## 16. 语言包

```text
embed 关键字可本地化
embed("...") 内路径不本地化
```

## 17. L0 影响

```text
embed 是关键字级能力
L0 v4.42 需重开
补充 embed 语法/语义/案例
```

## 18. 结论

```text
embed 注册/访问/构造/运行期查询
资源始终内嵌
无 VFS
无目录视图
无运行期枚举
```

未开始实现。
