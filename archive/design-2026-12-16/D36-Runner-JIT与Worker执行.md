# D36 Runner JIT 与 Worker 执行模型

> **状态**：**已确认 v1.3（2026-12-15）**——Supervisor + Worker + D37 ISA + D38 cache + D39 L link；**未实现**
> **性质**：Runner 内部执行模型；不改变语言语义。
> **上游**：D04 JIT、D10 测试、D14 AOT、D34 执行路线、D35 Context、D37 ISA、D38 磁盘缓存、D39 RCS-L。
> **范围**：`.rcs` JIT、code cache、预热、Worker 执行、OS 回收、错误隔离。

---

## 0. 一句话

```text
Compiler：生成自包含 .rcs
Runner Supervisor：JIT + Code Cache + 预热
Worker：映射机器码 + 执行一次 + 退出
OS：回收 Worker 全部资源
```

```text
Runner 不限制 .rcs 的分配器
不向机器码暴露 Runtime API
```

---

## 1. 分工

| 角色 | 负责 |
|---|---|
| Compiler | `.rcs` 字节码；标准库/分配器/异常表由编译器决定 |
| Runner Supervisor | JIT、Code Cache、预热、Worker 调度 |
| Worker | 映射机器码、执行一次、退出 |
| OS | 回收 Worker 的堆/线程/句柄/模块/泄漏 |

```text
.rcs 可以：
  内嵌分配器
  调系统 malloc
  用自己的 arena
  调系统原生库
```

```text
Runner 不要求 .rcs 使用指定分配器
Runner 不向 .rcs 注入 allocator
Runner 不向机器码暴露 Runtime API
```

---

## 2. `.rcs` 自包含

```text
.rcs
├─ CODE
│    ├─ 用户函数
│    ├─ 标准库（如编译器选择内嵌）
│    ├─ 分配器（如编译器选择内嵌）
│    └─ 异常/析构 thunk
├─ CONST
├─ TYPES
├─ IMPORTS      系统原生库符号
├─ TARGETS
└─ DEBUG
```

```text
机器码只调用：
  1. .rcs 内其他机器码
  2. 系统原生库
```

```text
没有第三种：
  不调 Runner
  不调 Runtime API
  不调宿主
```

---

## 3. Supervisor

```text
Runner Supervisor（长期存活）
├─ JIT
├─ Code Cache
│    ├─ .rcs 指纹 → 机器码 image
│    ├─ target
│    ├─ 重定位表
│    └─ 函数表
├─ Worker Pool
└─ Job Scheduler
```

```text
Supervisor 不执行用户代码
只做 JIT/缓存/调度
```

---

## 4. JIT

```text
.rcs 字节码
  → 按 D37 ISA 验证
  → 每 opcode 固定机器码模板
  → patch 分支/函数/常量/系统 import
  → 生成 relocatable code image
```

```text
不插入：
  解释器
  逐指令分派
  运行时类型解析
  Runtime API 调用
```

```text
机器码可以：
  Context-relative
  RIP-relative
  系统 import 重定位
```

```text
这样 Code Cache 可在多个 Worker 间共享
```

---

## 4.1 RCS-L 模块链接

```text
.rcs RCS1
  → 选 common + exact target modules
  → 符号解析
  → 类型/布局解析
  → 重定位
  → 链接
  → D37 验证
  → JIT
```

```text
链接在 Supervisor 装载/预热阶段完成
每次执行不再链接
```

```text
详见 D39。
```

---

## 5. Code Cache

```text
磁盘 cache 的目录/entry/key/index/原子写/校验/LRU
见 D38。
```

```text
键：
  base/common module hashes
  + selected target module hashes
  + link plan
  + target
  + JIT 版本
  + ABI 版本
  + 编译选项
  + ISA 版本
```

```text
内容：
  机器码
  重定位表
  系统 import 表
  函数入口表
  调试映射（可选）
```

```text
加载：
  校验 key
  映射只读
  修复系统 import 地址
  标记 RX
```

```text
执行时不 JIT
```

---

## 6. 预热

```text
Supervisor 启动：
  扫描 .rcs
  全部函数 JIT
  写 Code Cache
```

```text
cache hit：
  映射机器码
  零 JIT 延迟

cache miss：
  JIT 全部函数
  写 cache
  再执行
```

```text
预热不是“第一次调用逐函数编译”
是在执行前完成翻译
```

```text
Code Cache 常驻 Supervisor
执行结束不释放
内存优化后置
```

---

## 7. Worker

```text
一个 Worker = 一次执行
```

```text
Worker 启动：
  映射只读 Code Cache
  创建执行内存（由 .rcs 自己决定）
  接收任务
  调机器码入口
```

```text
Worker 结束：
  正常返回 / 错误 / 崩溃 / 超时
  退出
  OS 回收全部
```

```text
Worker 不复用
```

```text
如果以后要优化：
  Worker 复用 + 每次 execution heap
  但会失去“进程退出全回收”
```

---

## 8. 执行流程

```text
1. Supervisor 收到执行请求
2. 确认 .rcs 已预热
3. 分配 Worker
4. Worker 映射 Code Cache
5. Worker 创建执行环境
6. Worker 调机器码入口
7. 结果写入 IPC/共享缓冲
8. Worker 退出
9. OS 回收
10. Supervisor 补充 Worker
```

```text
返回值必须序列化/拷贝
禁止把 Worker 内指针交给 Supervisor
```

---

## 9. 回收

```text
Worker 退出，OS 回收：
  .rcs 分配的内存
  malloc
  arena
  VirtualAlloc/mmap
  native 堆
  native static
  线程
  句柄
  模块
  崩溃/泄漏残留
```

```text
这是最稳的回收
```

```text
Supervisor 只保留：
  Code Cache
  JIT 状态
  Worker 池
```

```text
Code Cache 不随 Worker 回收
```

---

## 10. 错误与崩溃

```text
运行期错误：
  Worker 返回错误码/诊断
  Worker 退出
  Supervisor 继续
```

```text
未捕获异常：
  Worker 内展开/终止
  Worker 退出
  Supervisor 继续
```

```text
native crash / 超时：
  Supervisor kill Worker
  OS 回收
  补充 Worker
```

```text
不把 Worker 错误升级为 Supervisor 错误
```

---

## 11. Worker Pool

```text
池中 Worker：
  已启动
  已映射 Code Cache
  等待任务
```

```text
任务到达：
  取一个 Worker
  执行一次
  Worker 退出
  补一个新的
```

```text
目的：
  隐藏进程启动成本
  保持预热状态
```

```text
池大小、空闲超时、补充策略：
  实现参数，后定
```

---

## 12. 不做的事

```text
不向 .rcs 注入 allocator
不要求 .rcs 使用指定堆
不向机器码暴露 Runtime API
不在 Supervisor 内执行用户代码
不扫描 Worker 内存
不 free 未知指针
不让 Worker 复用导致泄漏跨执行
```

---

## 13. 不变式

```text
1. .rcs 自包含
2. Runner 不限制分配器
3. 机器码只调 .rcs/系统库
4. Code Cache 只读共享
5. Worker 一执行一进程
6. Worker 退出 OS 全回收
7. Supervisor 保留预热缓存
8. 结果跨进程序列化
9. 崩溃隔离在 Worker
10. 内存优化后置
```

---

## 14. 结论

```text
Compiler 决定 .rcs 内容
Runner 只 JIT/缓存/调度
Worker 执行一次
OS 回收全部
```

```text
这是同时满足：
  任意分配器
  无 Runtime API
  预热
  OS 全回收
  崩溃隔离
的唯一简单模型
```

未开始实现。
