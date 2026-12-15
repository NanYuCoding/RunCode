# D37 RCS 字节码 ISA

> **状态**：**已确认 v1.1（2026-12-15）**——Compiler/Runner 字节码契约；L module 化；**未实现**
> **性质**：`.rcs` 的指令集/ABI 契约，不是 CPU 指令集，不是 Runtime API。
> **上游**：D04 执行模型、D36 Runner、D39 RCS-L。
> **范围**：编码、类型槽、栈帧、调用、globals、imports、异常、验证、版本。

---

## 0. 一句话

```text
Compiler 按本 ISA 生成 .rcs
Runner 按本 ISA 验证并 JIT
AOT 不使用本 ISA
```

```text
单份 .rcs
单份 ISA
无 target-specific opcode
无 Runtime API
```

---

## 1. 定位

| 项 | 说明 |
|---|---|
| 输入 | Compiler 的 JIT 后端 |
| 输出 | Runner JIT |
| 单位 | module 内的函数 |
| 不负责 | 容器/模块/链接（D39）、语言语义（D02–D05） |
| 不暴露 | 宿主 API、Runtime API、Context 函数表 |

```text
机器码不解释 ISA
ISA 在 JIT 时被翻译掉
```

---

## 2. 模块模型

```text
一个 RCS1 .rcs = 多个 module
每个 module 独立编译
Runner 按 target 选 module
链接后得到一个 Program
```

```text
Program 含：
  functions
  constants
  types
  globals
  imports
  debug
```

```text
函数是 ISA 的基本单位
指令以函数为单位连续存放
pc 以指令为单位
```

```text
每个 module 只有一份 CODE
不再有 target 1..4 的完整副本
```

```text
module 内的函数/类型/常量索引是 module-local
链接器把它们解析成 Program 索引
详见 D39。
```

---

## 3. 编码

```cpp
struct RCSInstr {       // 12B
    uint32_t op;        // opcode:8 | flags:8 | aux:16
    uint32_t a;         // 主操作数
    uint32_t b;         // 次操作数
};
```

```text
小端
12B 定长
pc = 指令索引
跳转目标 = 指令索引
```

| # | 规则 |
|---|---|
| I1 | 每条指令 12B；不得变长。 |
| I2 | `opcode` 8 位；`flags` 8 位；`aux` 16 位。 |
| I3 | `a`/`b` 各 32 位；含义由 opcode 决定。 |
| I4 | 跳转必须落在指令边界；中间/越界 = 验证失败。 |
| I5 | 操作数立即数按字段宽度解释；不得跨指令读取。 |
| I6 | 指令流不得依赖 target；无 target-specific opcode。 |

### flags

```text
bit0  signed 运算
bit1  checked 运算（溢出/除零检查）
bit2  wide 索引
bit3  tail 调用
bit4..7 保留，必须 0
```

```text
v1 只使用 bit0/bit1
其余保留
```

### aux

```text
小立即数
参数个数
局部槽号
短跳转偏移
```

```text
aux 的具体含义由 opcode 表定义
```

---

## 4. 类型槽

```text
求值栈按 8B 槽
```

| 类型 | 槽 |
|---|---|
| `char`/`short`/`int`/`bool` | 8B，符号/零扩展 |
| `long` | 8B |
| `float` | 8B（F32 值） |
| `double` | 8B |
| 指针/引用/函数值 | 8B |
| 记录/class | 内联，按类型大小 |
| 定长数组 | 内联，按类型大小 |

```text
.rcs JIT 的指针槽固定 8B
AOT 指针宽度按 target，另算
```

```text
栈 8B 对齐
每个值占 align_up(size, 8)
```

---

## 5. 操作码集

> 数值编号在 `rcs_isa.h` 冻结；任何重排 = ISA 主版本升级。
> 本节冻结**名字、分组、操作数角色、栈效果**。

### 5.1 栈/局部/全局

```text
NOP
PUSH_NULL
PUSH_CONST
LOAD_LOCAL
STORE_LOCAL
LOAD_GLOBAL
STORE_GLOBAL
DUP
POP
SWAP
LOAD_FUNC
```

### 5.2 算术/位/比较/逻辑

```text
ADD SUB MUL DIV MOD NEG
BAND BOR BXOR BNOT SHL SHR USHR
EQ NE LT GT LE GE
NOT
```

### 5.3 控制

```text
JMP JZ JNZ
RET RET_VOID
EXIT
```

### 5.4 调用

```text
CALL
CALL_METHOD
CALL_VIRTUAL
CALL_EXT
CALL_INDIRECT
```

### 5.5 对象/数组/地址

```text
NEW_OBJECT
NEW_ARRAY
LOAD_FIELD
STORE_FIELD
LOAD_ELEM
STORE_ELEM
LOCAL_ADDR
GLOBAL_ADDR
TEMP_ADDR
FIELD_ADDR
ELEM_ADDR
```

### 5.6 static

```text
LOAD_STATIC
STORE_STATIC
STATIC_ADDR
STATIC_GUARD
STATIC_DONE
STATIC_FAIL
```

### 5.7 值/生命周期

```text
COPY
MOVE
DESTROY
CONVERT
CHECK_NULL
LOAD_IND
STORE_IND
DELETE
SIZE_OF
```

---

## 6. 操作数角色

| 指令类 | `a` | `b` |
|---|---|---|
| `PUSH_CONST` | 常量索引 | 类型 id |
| `LOAD_LOCAL`/`STORE_LOCAL` | 局部槽 | 类型 id |
| `LOAD_GLOBAL`/`STORE_GLOBAL` | 全局索引 | 类型 id |
| `LOAD_FIELD`/`STORE_FIELD` | 字段 id | owner type id |
| `LOAD_ELEM`/`STORE_ELEM` | 元素 stride | 元素 type id |
| `JMP`/`JZ`/`JNZ` | 目标指令索引 | 0 |
| `CALL` | 函数 id | argc |
| `CALL_METHOD`/`CALL_VIRTUAL` | 方法 id | argc |
| `CALL_EXT` | import id | argc |
| `CALL_INDIRECT` | 函数值槽 | argc |
| `NEW_OBJECT` | type id | 0 |
| `NEW_ARRAY` | 元素 type id | count 槽 |
| `RET` | 返回 type id | 0 |
| `CONVERT` | 目标 type id | 源 type id |
| `SIZE_OF` | type id | 0 |

```text
未列出的 opcode：
  按 D04 语义
  a/b 由 opcode 表定义
```

---

## 7. 栈与帧

```text
求值栈：8B 槽
帧：
  fp
  参数区
  局部区
  临时区
```

| # | 规则 |
|---|---|
| I7 | 帧大小编译期常量；`fp` 指向帧基址。 |
| I8 | 参数在局部前；方法 `self` 是第 0 参数。 |
| I9 | 局部按类型对齐。 |
| I10 | `max_stack`/`max_locals` 在函数头。 |
| I11 | 栈下溢/上溢 = 验证失败。 |
| I12 | 帧销毁后 `&局部` 悬垂；不做运行期检测。 |

---

## 8. 调用约定

```text
CALL：
  分配被调用帧
  MOVE 实参
  执行
  返回值 MOVE 回调用者
  释放帧
```

```text
MOVE 只搬字节
不调拷贝/析构
```

```text
CALL_EXT：
  按 import id 调系统原生库
  参数/返回值按 ISA 槽
  不经过 Runner Runtime API
```

```text
CALL_INDIRECT：
  函数值 8B 槽
```

---

## 9. Globals / constants / imports

```text
GLOBALS：
  index，不写绝对地址
  JIT 用 Context base + index

CONST：
  索引，不重复存字符串

IMPORTS：
  符号名 + 可选 target 映射
  JIT/Worker 解析为系统库地址
```

```text
Program 只读
globals 属于 Context
```

---

## 10. 异常

```text
函数头含异常表：
  start_pc
  end_pc
  handler_pc
  catch_type
```

```text
handler 入口的栈状态必须由验证器给出
```

```text
JIT 生成 native unwind/landing pad
```

---

## 11. 验证

```text
结构验证：
  12B 边界
  opcode 合法
  跳转边界
  max_stack/max_locals

类型验证：
  栈类型序列
  局部类型
  调用签名
  字段/数组类型
  异常 handler 类型

控制流：
  CFG 所有入口可达/类型一致
```

```text
验证一次
JIT 信任
未验证函数不得 JIT
```

---

## 12. 版本

```text
ISA 版本：
  major.minor
```

```text
.rcs header 的 isa_version 字段记录
```

```text
Compiler/Runner major 不匹配：
  拒绝加载
```

```text
Code Cache 键必须含 isa_version
```

---

## 13. Target 独立性

```text
ISA 本身无 target-specific opcode
```

```text
每个 module 有 target_id：
  0 common
  1..4 exact
```

```text
target 差异由 module 选择表达：
  common module 共享
  exact module 只选当前 target
  Runner 链接后 JIT
```

```text
#if target：
  在编译期写入对应 target module
  不进入运行期分支
```

```text
详见 D39。
```

---

## 14. 不变式

```text
1. 12B 定长
2. 小端
3. 8B 槽
4. 每个 module 一份 CODE
5. 无 target opcode
6. 无 Runtime API
7. 验证一次
8. JIT 信任
9. ISA 版本参与 cache key
10. AOT 不使用本 ISA
11. module-local 索引由 D39 链接器解析
```

---

## 15. 结论

```text
.rcs 是容器
D37 是指令集契约
D39 是模块/链接契约
Runner 按 D37 验证/JIT
Compiler 按 D37 发码
```

```text
没有 D37
module 代码无法与 Runner 成立
```

未开始实现。
