# RunCode Runner

> 工具链版本：1。
> 遵守 `language/` 语言规范版本 1。
> 负责 RCS1 模块装载、链接、JIT、执行、缓存。
>
> 实现注记：当前有 M0 AST 解释器、D37 VM stage 2（完整 M0 正例集）与
> D37 JIT stage 2C（x86-64 aggregate/指针/函数值/完整 M0 正例集）与
> D37 pre-execution verifier；
> D37 ISA / D17 RCIF1 / D39 RCS1 的格式编码、RCS1 发射与 loader/linker stage 1
> 已实现；D37 VM/JIT 与 AOT 已支持 M1A-M1D-B2a 的 class/object 后端面及 M1D-B2b
> 非 class heap/new[]、class-object globals、fixed/heap class arrays、module teardown 与 local class copy init/assignment、class-typed fields、class-array fields、class-typed struct fields、class-array fields in structs、global class copy init、class-by-value params/returns、class move construction、class rvalue method calls、return-temporary global init、user copy/move assignment/=delete、M1D-B3 designated initializers、M1D-B4 operator overloading phase 1/phase 2a/phase 2b、M1D-B5 array decay、M1D-B6 pointer arithmetic、M1D-B2b full vtable/typeinfo、M1E string literals、M1F using/alias、M1G struct inheritance、M1H forward declarations、M1I out-of-line definitions、M1J countof/alignof（见 M1.md），
> 缓存与 Worker 调度尚未实现。
> AOT 不经过 Runner；AOT stage 2C 由 Compiler 产出原生 x64。

## 1. 结构

```text
Runner
├─ Supervisor
│  ├─ 模块选择
│  ├─ 符号解析
│  ├─ 重定位
│  ├─ 链接
│  ├─ JIT
│  ├─ Code Cache
│  ├─ 缓存索引
│  └─ Worker 调度
│
└─ Worker
   ├─ 映射机器码
   ├─ 执行上下文
   └─ 执行
```

```text
Supervisor 长期存活
Worker 每次执行一个
```

## 2. 装载与链接

```text
读 RCS1
选 common + exact modules
校验模块
解析符号
解析类型/布局
初始化顺序
应用重定位
生成 Program
验证
JIT
```

```text
当前 stage 1+2：读 RCS1 → target 选择 → 模块/CODE 解析 → 符号/imports →
init 顺序 → LoadedProgram；随后 D37 verifier 可预校验，D37 VM stage 2 与
D37 JIT stage 2C 均可执行完整 M0 正例集，并支持 M1D-B2a 的 class/object
后端面（隐藏成员函数、class-id dispatch、class-object heap new/delete）。
未做：重定位应用、M1D-B2b 
用户态 RTTI（typeof/typecast/typeinfo 库/typeid）、缓存、Worker。
```

```text
链接一次
后续执行不再链接/JIT
```

```text
模块：
  common：所有目标
  exact：当前目标
```

```text
不选模块：
  不解压
  不链接
  不 JIT
```

## 3. JIT

```text
输入：
  Program 字节码
  ISA 版本 1

过程：
  验证
  模板机器码
  修补分支/函数/常量/import
  生成可重定位代码

输出：
  本机机器码
```

```text
Runner 不含解释器
JIT 失败必须报错
JIT 失败不回退解释器
```

```text
机器码页面：
  先可写
  后执行
  不映射 RWX
```

## 4. 机器码边界

```text
机器码可以调用：
  Program 内代码
  系统原生库

机器码不可调用：
  Runner Runtime API
  Context API
  宿主函数表
```

```text
不向机器码暴露：
  allocator 注入
  Runtime 表
  Context 函数指针
```

```text
机器码可读取：
  Context/程序数据
```

```text
Context 数据指针是数据，不是 API
```

## 5. 执行上下文

```text
一次顶层调用 = 一个上下文
```

```text
上下文拥有：
  globals
  statics
  heap
  native 模块实例
  native static
  JIT 绑定
  栈/句柄
```

```text
上下文结束：
  释放执行资源
  下一次调用使用新上下文
```

```text
不共享：
  可写 globals/statics
  可写 native static
  可写 heap
```

```text
共享：
  只读 Program
  只读代码
  只读类型/常量
```

## 6. Worker 与回收

```text
Worker 启动：
  映射机器码
  创建执行上下文
  执行

Worker 结束：
  正常返回
  错误
  超时
  崩溃
  退出
```

```text
Worker 退出：
  OS 回收其全部资源
```

```text
Supervisor 保留：
  Code Cache
  缓存索引
  JIT 状态
```

```text
Worker 不复用，除非未来方案明确接受复用风险
```

## 7. 代码缓存

```text
RCC1
```

```text
entry：
  final machine code
  relocations
  imports
  function table
  unwind
  debug
  checksum
```

```text
命中：
  映射
  重定位
  import 解析
  执行
```

```text
未命中：
  链接
  JIT
  写 entry
  写 index
  执行
```

```text
缓存失败：
  不阻断执行
  回退内存代码
```

## 8. 缓存规则

```text
原子写：
  tmp → fsync → rename
```

```text
校验：
  magic/version/key/target/ISA/JIT/ABI
  header checksum
  body checksum
```

```text
索引：
  可重建
  entry 是真相
  index 是加速
```

```text
LRU：
  总大小/条目上限
  最久未用
  使用中的 entry 延迟删除
```

## 9. 原生库

```text
原生库：
  普通平台 DLL/SO
  C ABI
```

```text
原生库内部：
  malloc/new
  handles
  threads
  locks
  static
```

```text
归原生库所有
Runner 不扫描/释放
```

```text
Worker 退出：
  原生库资源随进程由 OS 回收
```

## 10. 不安全行为

```text
不：
  向机器码注入 Runtime API
  解释字节码
  在 JIT 失败时回退
  在 Worker 退出后复用其内存
  信任未校验缓存
```

## 11. 版本

```text
工具链版本：1
格式：RCS1 / RCSM1 / RCC1
ISA：1
```

```text
不得升 v2/RCS2
```

## 12. 待定

```text
签名格式
缓存精确字节布局/默认容量/锁协议
共享库线程模型
```

```text
见 toolchain/PENDING.md
```
