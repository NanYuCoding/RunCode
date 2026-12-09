# D22 Builder 构建策略

> **状态**：设计基线 v2.15（2026-12-09）——数组声明类型名后置；**未实现**
> **前置**：D21（`.rcl` 最小契约）、D06、D14、D17
> **性质**：编译器/Builder 可选择策略；不是语言格式要求。

---

## 1. 边界

```text
D21 只规定 .rcl 是 tar + 描述文件 + payload + .rc 入口
D22 规定 Builder 如何消费这些包
```

```text
依赖解析
递归解包
去重
重链接
混淆
最终单文件产物
```

均属于 Builder 策略。

## 2. 基线流程

```text
1. 读根 .rcl
2. 递归解析 import 的 .rcl/.rc
3. 建立依赖图/SCC
4. 计算指纹
5. 去重
6. 合并/重链接
7. 可选混淆
8. 生成单文件 .rcs/AOT
```

## 3. 递归解包

```text
Builder 可递归打开依赖 .rcl
可解包到虚拟文件系统
可缓存已打开包
```

```text
不要求 .rcl 自包含
不要求 .rcl 记录依赖
```

## 4. 指纹

指纹是**编译器内部策略**：

```text
不写入最终产物
不要求跨编译器统一
不要求格式层定义
```

```text
同一编译器 + 同一版本 + 同一输入 + 同一 target + 同一策略
→ 可复现
```

不同编译器可有不同指纹算法。

### package fingerprint

```text
fp_pkg = hash(canonical package tree / descriptor)
```

用途：

```text
包级去重
缓存
```

### body fingerprint

```text
fp_body = hash(
  canonical IR body
  signature
  target_id
  semantic flags
)
```

具体算法由编译器决定。

用途：

```text
函数/方法去重
混淆前后映射
```

```text
fp_body 不写入 .rcl/.rcs/AOT
```

### resource fingerprint

```text
fp_res = sha256(bytes)
```

## 5. 去重

Builder 可选择：

```text
package 去重
source tree 去重
body 去重
resource hash 去重
TypeId 去重
const/string 去重
template instance 去重
```

```text
同 fp 只保留一份
不同 fp 各保留
```

```text
不要求格式层去重
```

## 6. 循环

```text
依赖图可含 SCC
```

Builder 可选择：

```text
两阶段编译
SCC 整体编译
延迟绑定
显式拒绝
```

```text
循环不是 .rcl 格式错误
是否支持由 Builder 策略决定
```

如果支持：

```text
每包只编译一次
初始化图仍必须 DAG
```

## 7. 重链接

```text
符号表合并
TypeId 重映射
全局/初始化合并
导出面重链接
```

```text
最终只保留根 entry 的可见 export
```

## 8. 混淆

可混淆：

```text
内部符号名
局部名
字符串
调试名
```

不可混淆：

```text
最终 export 名
外部 ABI 名
typeid 稳定身份
```

### 混淆与指纹

指纹是编译器内部数据，不进入产物。

```text
先算 fp_body，再混淆
去重仍用 fp_body
```

```text
fp_body 不写入最终产物
跨编译器不要求一致
```

### 混淆种子

```text
project_seed = sha256(
  compiler version
  target
  canonical source graph
  build options
  obfuscation profile
)
```

```text
obf_seed = sha256(project_seed || "obfuscation-v1")
```

排除：

```text
时间戳
绝对路径
环境变量
随机数
文件系统顺序
```

结果：

```text
同编译器 + 同输入 + 同 target + 同选项
→ 同混淆输出
```

参考：

```text
javascript-obfuscator: seed
webpack: deterministic moduleIds/chunkIds
terser: nameCache
```

## 9. 最终产物

```text
单文件最终产物：
  .rcs
  Windows .exe
  Windows .dll
  Linux ELF executable
  Linux .so
```

```text
res 若指 .rcs，按 .rcs
若指资源包，需另定格式
```

```text
不含 .rcl 运行时
不要求 .rcl 随行
不含 body fingerprint
```

规则：

```text
export 可见性按根 entry + export 声明
内部符号可混淆
最终产物去重后只保留唯一 body/type/resource
```

### 产物导出面

```text
.rcs         无外部导出；根 entry 执行
.exe         无外部导出；根 entry 执行
.dll         只导出顶层自由函数
.so          只导出顶层自由函数
Linux exe    无外部导出；根 entry 执行
```

```text
export import 的符号可进入导出面
std_origin 不进导出面
模板成员不进 AOT 导出面
export 名不混淆
```

```text
RC 源码导出面：
  可含非成员运算符（显式 export）
  成员运算符随 class 导出，按访问控制
  可含 stdlib 符号（语言不设限）

DLL/SO C ABI 导出面：
  不含运算符
  stdlib 符号由 stdlib_export 策略决定
    allow / warn / error
```

```text
可移植核心：export 不带调用约定
调用约定由 Builder/构建模板选择
```

```text
windows-x86 → CDECL
windows-x64 → WIN64
linux-x86   → CDECL
linux-x64   → SYSV64
```

```text
核心 Builder 策略：
  export CDECL/STDCALL/... → 策略拒绝
  错误不是格式错误，是构建策略限制
```

```text
第三方编译器可作为扩展允许：
  export CDECL int api(int);
  export STDCALL int f(int);
```

```text
显式导出约定属于非可移植扩展
核心 Builder 默认不启用
```

```text
内部符号：可混淆
导出符号：保留原名与可见性
```

### DLL/SO 导出限制

```text
只允许：顶层自由函数
参数/返回值：任意类型
```

```text
作者负责告知调用方：
  类型布局
  字段偏移
  对齐
  所有权/生命周期
  调用约定
```

禁止进入 DLL/SO **C ABI** 导出面：

```text
模板
类型
结构体
对象/类
方法
运算符
全局变量
```

```text
stdlib 符号：
  语言不禁止
  Builder 策略 allow / warn / error
  error 属策略拒绝
```

```text
RC 源码导出面不受此限
运算符可进入 RC 源码导出面
```

```text
export import 目标含上述符号
→ 编译错误
```

### 命名空间与导出名

语言层：

```text
export 只表示源码可见性
不规定 DLL/SO 的外部导出名
```

最终 C ABI 导出名由 Builder/目标策略决定。

```text
详细规则见 D23
```

策略：

```text
encoded    默认：_ 分隔 + _ 转义 + 调用约定修饰
qualified  源码全限定名 Namespace::SubNamespace::Name
flatten    导出函数裸名；重名 → 错误
mangle     其他命名空间编码；重名 → 错误
map        显式导出映射；未映射 → 错误
```

#### encoded

```text
namespace A::B {
    export int f(int);
}
```

第一步，转义 `_`：

```text
_ → __
```

第二步，命名空间分隔：

```text
:: → _
```

结果：

```text
A::B::f → A_B_f
A_B::f  → A__B_f
```

第三步，调用约定修饰：

```text
windows-x86 CDECL   → _A_B_f
windows-x86 STDCALL → _A_B_f@N
windows-x86 FASTCALL→ @A_B_f@N
windows-x64 WIN64   → A_B_f
linux-x86 CDECL     → A_B_f
linux-x64 SYSV64    → A_B_f
```

```text
N = 参数栈字节数
```

规则：

```text
先转义 _，再替换 ::
最后按 target + 约定加修饰
```

C 声明使用未修饰的基名：

```c
int __stdcall A_B_f(int, int);
```

x86 链接名由编译器生成：

```text
_A_B_f@8
```

与 Builder 导出一致。

冲突：

```text
转义后基名相同 → 错误
同一全限定名 → 错误
```

#### qualified

```text
namespace A::B {
    export int f(int);
}
```

```text
导出名 = A::B::f
```

规则：

```text
导出名 = 源码全限定名
命名空间用 :: 连接
顶层函数 = Name
```

冲突：

```text
A::B::f 与 A::B::f
→ 同一全限定名
→ 重定义/导出冲突错误
```

```text
不同命名空间不会冲突
```

说明：

```text
:: 不是 C 标识符字符
C 调用方用 GetProcAddress/dlsym 精确字符串
生成接口源用 #cmd 精确名
```

#### flatten

```text
namespace A::B {
    export int f(int);
}
```

```text
导出名 = f
```

冲突：

```text
A::f 和 B::f
→ 同名导出 f
→ 编译错误
```

解决：

```text
顶层包装函数
export int a_f(int x) { return A::f(x); }
```

#### mangle

```text
导出名 = A$B$f
或 A_B_f
```

```text
不同命名空间不会冲突
同一全限定名仍冲突 → 错误
```

#### map

```text
显式导出表：
  a_f = A::f
  b_f = B::f
```

```text
未映射的 export 不进入 DLL/SO
映射重名 → 错误
```

规则：

```text
同一编译必须使用固定策略
策略属于构建配置
同一编译器 + 同策略 → 可复现
```

```text
源码 import 仍用 A::f
C ABI 调用方用映射后的名字
```

### export import 限制

```text
只可重导出顶层自由函数
```

```text
目标模块 export 含类型/对象/模板/标准库
→ DLL/SO 下 export import 编译错误
```

```text
不能静默过滤
不能只重导出函数而忽略其他
```

```text
同一符号多路径 → 去重
不同符号同名 → 错误
链式重导出深度不限
导入/重导出环允许；初始化环错误
alias 不产生导出名
```

函数参数/返回值可为任意类型；布局契约由作者声明。ABI 结构体与生成 C 头详见 D24；绑定模式与导入库见 D27。

### 常量

```text
DLL/SO 导出面只含函数
常量/全局变量不导出
```

```text
export const int* p;      ❌
export const int& r;      ❌
export const char* s;     ❌
```

```text
export const int N = 1;       源码级可导出
export const char[4] S = "abc"; 源码级可导出
```

```text
字符串字面量类型 = const char[N]
是数组常量，不是指针常量
```

```text
DLL/SO 中仍不导出任何常量
```

### native 函数指针类型

```rc
CDECL int(int)*
STDCALL int(int)*
WIN64 int(int)*
SYSV64 int(int)*
DEFAULT int(int)*
```

```text
无 CC = RC 函数指针
有 CC = native C 函数指针
DEFAULT 编译期解析为目标实际约定
```

```text
windows-x86: DEFAULT = CDECL
windows-x64: DEFAULT = WIN64
linux-x86:   DEFAULT = CDECL
linux-x64:   DEFAULT = SYSV64
```

```text
解析后的 TypeId：
  同调用约定 + 同签名 → 相同
  任一不同 → 不同
```

```text
TypeId 不含：
  target_id
  指针宽度
  size/align
```

```text
native 指针宽度按 C 指针：
  x86 4B
  x64 8B
```

```text
RC 指针宽度按模式：
  .rcs 可移植字节码 → 8B
  AOT x86 → 4B
  AOT x64 → 8B
```

```text
CDECL int(int)* 在 win-x86/linux-x86
TypeId 相同，布局可不同
```

```text
DEFAULT 不进入 TypeId
解析为实际约定后再比较
```

### using / type

```rc
using Cb CDECL int(int)*;
type Callback CDECL int(int)*;
```

```text
using：透明别名
type：nominal 新身份
```

### 显式转换

```rc
CDECL int(int)* p =
    (CDECL int(int)*)&rc_fn;
```

```text
只允许非捕获 RC 自由函数
签名匹配
目标支持约定
生成静态 thunk
p 指向 thunk
同源转换缓存同一 thunk
```

### 捕获 lambda

```text
捕获 lambda 不能带 CC
捕获 lambda 不能直接作为 native 回调
```

```rc
CDECL [x]int(int) { ... }  // ❌
set_cb([x]int(int) { ... }); // ❌
```

```text
需要 callback bridge/context
```

### 生成接口源

不引入 `.rch`。

Builder 可选生成一个普通 `.rc` 接口源：

```rc
#cmd "lib.dll" CDECL int api(Point p);

struct Point {
    int x;
    int y;
}

//! @function api > ...
```

规则：

```text
普通 .rc
只含 #cmd 声明/类型/结构化注释
不含函数体
不含内部符号
target 相关
```

```text
#cmd 的导出名按 Builder 导出策略
调用约定用 Builder 预定义宏
```

调用约定不是语言原生能力；Builder 预定义宏：

```text
DEFAULT
CDECL
STDCALL
FASTCALL
WIN64
SYSV64
```

```text
只允许用于 #cmd
用户不可重定义
目标不支持 → 编译错误
省略 = DEFAULT
```

目标默认：

```text
windows-x86  → CDECL
windows-x64  → WIN64
linux-x86    → CDECL
linux-x64    → SYSV64
```

支持矩阵：

```text
windows-x86：DEFAULT/CDECL/STDCALL/FASTCALL
windows-x64：DEFAULT/WIN64
linux-x86：  DEFAULT/CDECL
linux-x64：  DEFAULT/SYSV64
```

不支持即错误。

```text
RC_CALL 是宿主 C ABI 宏
不是 #cmd 的调用约定宏
不得混用
```

接口源不写入 `.rcl`，也不是新格式。

## 10. 体积报告

```text
package_count
unique_package_count
unique_body_count
resource_dedup_bytes
final_size
```

## 11. 失败面

```text
依赖无法解析
SCC 策略不支持
指纹冲突
导出冲突
初始化环
混淆破坏 export
```

```text
显式错误，不静默复制/膨胀
```

## 12. 结论

```text
.rcl 只定源码包契约
依赖/循环/去重/混淆 = Builder 策略
指纹仅编译器内部
最终单文件产物不含指纹
export 可见性保持
```

未开始实现。
