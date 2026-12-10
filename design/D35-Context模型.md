# D35 Context 模型

> **状态**：**已确认 v1.1（2026-12-10）**——Program/Context 隔离 + Worker 执行；**未实现**
> **性质**：Context 语义的权威定义；与 D03/D04/D06/D07/D08/D12 冲突时以本文件为准。
> **范围**：AOT、Runner、Program、Context、globals、heap、native 模块、JIT 代码、API 命名。

---

## 0. 一句话

```text
Program = 只读代码镜像
Context = 一次顶层调用的全部可变状态
```

```text
每次顶层调用新建 Context
Context 结束全部销毁
下一次调用重新新建
```

```text
多次调用不共享 globals
不共享 statics
不共享 heap
不共享 native static
不共享 JIT 实例
```

---

## 1. 三层

```text
Environment / Process
  └─ Program（.rcs，只读、可共享）
       └─ Context（一次顶层调用）
```

### 1.1 Environment

```text
进程级
  root / 配置
  Program 缓存
  Compiler / Loader
  native 库源
```

```text
不持有任何调用的 globals
不执行脚本
```

### 1.2 Program

```text
一个 .rcs 的只读镜像
```

```text
拥有：
  code
  types
  constants
  imports
  DEBUG
```

```text
不拥有：
  globals
  静态局部变量
  heap
  native 模块实例
  JIT 代码实例
```

```text
Program 可被多个 Context 同时引用
Program 只读
```

### 1.3 Context

```text
一次顶层调用
```

```text
拥有：
  globals
  静态局部变量
  init guard
  heap
  JIT code
  native 模块实例
  thread group
  handle table
  call stack / frames
  error / exit 状态
```

```text
Context 结束：
  全部销毁
```

---

## 2. AOT

```text
进程
  └─ Program
       └─ Context（唯一）
            └─ globals（唯一）
```

```text
AOT 进程只有一个 Context
一个全局区
main 在该 Context 执行
```

```text
AOT 不提供多 Context API
AOT DLL/SO 被宿主多次调用时：
  仍是一个 Context
  共享 globals
  由作者同步
```

```text
如果 AOT DLL/SO 需要多 Context
  那是另一个设计
  不属于当前 AOT 模型
```

---

## 3. Runner

```text
Runner Environment
  ├─ Program A（a.rcs）
  │    ├─ Context A1 → globals A1
  │    ├─ Context A2 → globals A2
  │    └─ Context A3 → globals A3
  │
  └─ Program B（b.rcs）
       └─ Context B1 → globals B1
```

```text
同一个 .rcs 被调用三次：
  三个 Context
  三份 globals
  互不影响
```

```text
不同 .rcs 的 Context
也互不影响
```

---

## 4. 所有权

| 资源 | 归属 | 生命周期 |
|---|---|---|
| `.rcs` 字节 | Program | 加载到卸载 |
| code/types/constants | Program | 加载到卸载 |
| globals | Context | 一次调用 |
| 静态局部变量 | Context | 一次调用 |
| init guard | Context | 一次调用 |
| heap | Context | 一次调用 |
| JIT code | Context | 一次调用 |
| native 模块实例 | Context | 一次调用 |
| thread group | Context | 一次调用 |
| handle table | Context | 一次调用 |
| stack/frames | Context | 一次调用 |
| Program 缓存 | Environment | 进程 |

```text
Program 不含任何可写状态
Context 不含任何跨调用共享状态
```

---

## 5. Context 生命周期

```text
1. 创建 Context
2. 分配 globals / statics
3. 零初始化
4. 执行全局初始化
5. 加载 native 模块实例
6. 初始化静态局部 guard
7. JIT 编译（或绑定 Context-relative 代码）
8. 执行顶层调用
9. 析构 Context 内对象/全局
10. 释放 heap / JIT / 模块 / 句柄 / 线程
11. 销毁 Context
```

```text
下一次调用：
  从 1 重新开始
  全新 globals
```

```text
禁止复用旧 Context 的 globals
禁止把旧 Context 的 heap 指针带入新 Context
```

---

## 6. 隔离规则

### 6.1 必须隔离

```text
globals
静态局部变量
init guard
heap
JIT 代码（含 globals 绝对地址时）
native 模块 static
handle table
thread group
error/exit 状态
```

### 6.2 可以共享

```text
.rcs 字节
类型元数据
常量
import 表
只读 IR
Context-independent JIT 模板
```

```text
共享内容必须不可变
不得含 Context 指针/globals 地址
```

---

## 7. native 模块

```text
默认每 Context 一份模块实例
```

```text
原因：
  native static 是模块级
  多 Context 共享会污染
```

```text
做法：
  复制 DLL/SO 到 Context 临时目录
  LoadLibrary / dlopen
  Context 结束 FreeLibrary / dlclose
  删除副本
```

```text
无状态库可以共享
但必须显式声明并可证明
```

```text
原生库内部 malloc/句柄
仍由库自己负责
RC 不扫描、不 free
```

---

## 8. JIT

```text
JIT code 实例绑定 Context
```

```text
如果代码含 Context globals 绝对地址：
  每 Context 一份
  不能共享
```

```text
如果代码 Context-relative：
  可共享只读模板
  每个 Context 绑定自己的 globals base
```

```text
磁盘缓存只存模板/字节码
不存带绝对地址的 Context 实例
```

```text
Runner 可在 Worker 进程中执行单个 Context
Code Cache 留在 Supervisor
Worker 退出由 OS 回收
详见 D36。
```

---

## 9. 返回值

```text
Context 关闭后：
  globals/heap/JIT/modules 全部失效
```

```text
返回值必须在关闭前拷出：
  RCValue 按值
  String/数组/记录深拷贝
  或明确所有权转移
```

```text
禁止：
  把 Context heap 裸指针交给宿主长期持有
  把 Context 内对象指针传给另一个 Context
```

---

## 10. API 命名

```text
RCEnvironmentCreate / Destroy / SetRoot
RCEnvironmentCompile / LoadScript

RCProgram*
RCProgramFree

RCContextCreate(env, program)
RCContextInvoke / Call
RCContextDestroy
```

```text
Environment：加载/编译/缓存
Program：只读镜像
Context：一次调用
```

```text
旧 API 的 RCContextCompile / RCContextLoadScript
属于 Environment
需要重命名/迁移
```

---

## 11. 错误与 exit

```text
Context 错误：
  只影响该 Context
  其他 Context 继续
```

```text
未捕获异常：
  展开该 Context
  Program 不受影响
```

```text
exit：
  结束当前 Context
  不结束 Environment
  不销毁其他 Context
```

```text
AOT：
  exit 语义按进程/Program 另定
```

---

## 12. 当前文档迁移

| 文档 | 需要 |
|---|---|
| D03 | `§0.2` 已对齐；globals/statics/heap 明确归 Context |
| D04 | JIT code 已标 Context；缓存只能存模板 |
| D06 | Program 只读；Context 初始化 globals/modules |
| D07 | API 改为 Environment/Program/Context |
| D08 | 旧 `RCContextCompile/LoadScript` 迁移到 Environment；`RCContext` 改为一次调用 |
| D12 | 多线程模型按“每调用新 Context”重写 |
| D10 | 增加多 Context 隔离/污染测试 |
| D34 | 执行路线补 Context 模型 |

```text
未完成项：
  D08 API 重命名
  D12 线程模型重写
  D10 隔离测试
```

---

## 13. 不变式

```text
1. Program 只读
2. Context 一次性
3. 每次顶层调用新建 Context
4. globals 不跨 Context
5. statics 不跨 Context
6. heap 不跨 Context
7. native static 不跨 Context
8. JIT 实例不跨 Context
9. Context 结束全部销毁
10. 共享只读
```

---

## 14. 结论

```text
AOT：
  1 进程 = 1 Program = 1 Context = 1 globals

Runner：
  1 Environment
  N Program
  每次调用 1 个新 Context
  每个 Context 1 份 globals
```

```text
多次调用绝不共享 globals
```

未开始实现。
