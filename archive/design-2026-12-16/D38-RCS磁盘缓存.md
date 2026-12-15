# D38 RCS 磁盘缓存

> **状态**：**已确认 v1.0（2026-12-15）**——Runner 派生缓存；**未实现**
> **性质**：Runner 内部磁盘缓存；不是 `.rcs` 格式，不是语言语义。
> **上游**：D04 JIT、D36 Runner、D37 ISA、D39 RCS-L。
> **范围**：目录、entry、key、index、命中/重建、原子写、校验、LRU、并发、失败回退、安全。

---

## 0. 一句话

```text
cache 是派生数据
不是真相
不是 .rcs
丢了可以重建
```

```text
缓存的是：
  本机最终机器码
  重定位表
  import 表
  unwind/debug 映射
```

```text
不缓存：
  .rcs
  字节码
  中间 IR
```

---

## 1. 目录

```text
<root>/cache/rcs/
├─ index
├─ index.tmp
├─ entries/
│    ├─ <keyhash>.rcc
│    └─ ...
├─ tmp/
└─ lock
```

```text
<root>/cache/rcs 持久
不要放 temp 后每次删
temp 只作 scratch
```

```text
cache 目录不暴露给 .rcs
不暴露给机器码
不暴露给宿主 API
```

---

## 2. Cache Entry

```text
Entry =
  Header
  + Code
  + Relocs
  + Imports
  + Functions
  + Unwind
  + Debug
  + Checksums
```

### 2.1 Header

```text
magic              "RCC1"
cache_format       1
key[32]
base_hash[16]
module_graph_hash[16]
target
isa_version
jit_version
abi_version
flags
optimization
cpu_features
code_size
reloc_count
import_count
function_count
unwind_size
debug_size
body_checksum
```

```text
Header 自身带 checksum
body 再带 checksum
```

### 2.2 内容

```text
Code
  Context-relative / RIP-relative 机器码
  不含进程绝对地址

Relocs
  函数/常量/import 的相对重定位

Imports
  逻辑符号 → 系统库/符号

Functions
  入口偏移/签名/栈信息

Unwind
  native unwind/异常表

Debug
  行表/局部变量/源码映射
```

---

## 3. Cache Key

```text
key = hash(
  cache_format
  target
  isa_version
  jit_version
  abi_version
  optimization
  flags
  cpu_features
  base_module_hash
  target_module_hashes
  link_plan
)
```

```text
不含：
  路径
  时间
  用户名
```

```text
key 碰撞：
  再校验完整 Header
  不一致当 miss
```

---

## 4. 命中

```text
1. 读 .rcs
2. 选 target modules
3. 计算 key
4. 查 index
5. 校验 entry
6. map code
7. 应用 reloc
8. 解析 imports
9. 建 Program/Context
10. 执行
```

```text
命中：
  不链接
  不 JIT
  不验证字节码
```

---

## 5. 重建

```text
miss：
  选 modules
  符号解析
  重定位
  链接
  验证
  JIT
  写 entry
  更新 index
```

```text
entry 写失败：
  不执行半成品
  回退到内存代码
  可继续执行
```

---

## 6. Index

```text
index 是派生索引
不是真相
```

```text
IndexEntry {
  key[32]
  file_name
  stored_size
  raw_size
  entry_checksum
  target
  isa_version
  jit_version
  flags
  last_used
}
```

```text
index 可 mmap
index 可重建
index 损坏：
  扫描 entries/ 重建
```

```text
entry 文件是真相
index 只是加速查找
```

---

## 7. 原子写

```text
1. 写 tmp/<key>.<pid>.<seq>.tmp
2. 写 header/code/relocs/...
3. 计算 checksum
4. flush/fsync 文件
5. rename 到 entries/<key>.rcc
6. fsync 目录
7. 更新 index（tmp + rename）
```

```text
不允许：
  直接写最终路径
  写一半被读到
  边写边执行
```

```text
崩溃：
  tmp 残留
  启动 sweep
```

---

## 8. 校验

```text
1. magic/version
2. key
3. target
4. isa/jit/abi
5. flags
6. cpu_features
7. header checksum
8. body checksum
9. code/reloc 边界
10. import 表
11. function table
12. unwind/debug 边界
```

```text
失败：
  entry 丢弃
  重新链接/JIT
```

```text
不执行未校验 cache
```

---

## 9. LRU

```text
last_used
总大小上限
entry 数上限
单 target/单版本清理
```

```text
淘汰顺序：
  未被使用
  最久未用
  旧版本
```

```text
正在使用：
  不能删
  延迟删除
```

```text
Windows：
  mapped 文件不能直接删
  先关闭/解除映射
  或 rename 到 tombstone
  后续 sweep 删除
```

---

## 10. 并发

```text
多 Runner/Worker：
  entry 独立文件
  index 可重建
  写 entry 用 tmp+rename
  index 更新加锁
  读取先校验
```

```text
同一 key 并发写：
  一个成功
  其他检测已存在
  或丢弃自己的 tmp
```

```text
过期 index：
  扫描 entries 修正
```

---

## 11. 失败回退

```text
cache 不可用：
  权限不足
  磁盘满
  index 损坏
  entry 损坏
  版本不匹配
```

```text
回退：
  正常链接/JIT
  不阻止执行
  只记录诊断
```

```text
cache 失败不是程序失败
```

---

## 12. 安全

```text
cache 是机器码
不能执行不可信目录里的 cache
```

```text
要求：
  目录权限
  checksum
  可选签名
  W^X
  不执行半成品
  不信任 index
```

```text
cache dir 不可被普通用户写
```

---

## 13. 与 Worker

```text
Supervisor：
  cache 管理
  index
  LRU
  prewarm

Worker：
  map entry
  relocate
  执行
  退出
```

```text
Worker 退出不删除 cache
Supervisor 继续持有
```

---

## 14. 测试

```text
1. hit/miss
2. 损坏 entry
3. 截断 entry
4. 错误 key
5. 错误 target/ISA/JIT
6. 并发写
7. 崩溃后 tmp sweep
8. LRU
9. 磁盘满
10. 权限不足
11. ASLR 重定位
12. 多 Worker 并发 map
13. 旧版本清理
14. index 重建
```

---

## 15. 结论

```text
做：
  disk cache
  index
  hit/rebuild
  atomic write
  checksum
  LRU
```

```text
cache 是加速层
不是正确性依赖
```

```text
命中：
  映射 + 重定位 + Context 初始化

未命中：
  链接 + JIT + 写 cache

失败：
  正常执行，不阻断
```

未开始实现。
