# 5. 语句

## 5.1 语句模型

**设计意图**：控制流必须使用块；声明和语句有明确作用域；错误路径不自动销毁对象（`exit`/错误），正常作用域退出按规则析构。

**规则 RC-STM-01**

```text
语句：
  块
  声明语句
  表达式语句
  if / else
  while
  do / while
  for
  switch / case / default
  break / continue
  return
  exit
  throw
  try / catch / finally
```

```text
if / else / for / while 分支必须使用 {}
不接受单语句分支
```

**用法**

```rc
if (x > 0) {
    x--;
} else {
    x++;
}
```

**反例**

```rc
if (x > 0) x--;       // 不允许
```

## 5.2 条件

**设计意图**：条件使用语境 bool；`explicit operator bool` 可在语境转换中生效，但不能把任意类型隐式复制成 bool。

**规则 RC-STM-02**

```text
if / while / for 条件使用语境 bool
! / && / || / ?: 条件使用语境 bool
bool b = x; 不允许隐式转换
```

**用法**

```rc
if (p != nullptr) {
    use(p);
}
```

## 5.3 循环

**规则 RC-STM-03**

```text
while (cond) { }
do { } while (cond);
for (init; cond; step) { }

for 的三段均可省略
for (;;) 等价于条件恒真
init 的作用域限制在 for 内
break/continue 只能在循环/switch 内
```

**用法**

```rc
for (int i = 0; i < n; i++) {
    if (a[i] == target) {
        break;
    }
}
```

## 5.4 switch

**规则 RC-STM-04**

```text
switch 条件必须是整型或枚举
case 标签必须是编译期常量
同一 switch 内 case 值不可重复
default 最多一个
case 分支按顺序执行，不自动 break
需要离开时写 break
不引入新的 fallthrough 关键字
```

**用法**

```rc
switch (mode) {
case 1:
    step();
    break;
default:
    break;
}
```

## 5.5 break / continue / return

**规则 RC-STM-05**

```text
break：离开最近循环或 switch
continue：进入最近循环下一轮
return：返回表达式；返回类型必须匹配
```

```text
void 函数：
  return; 合法
  return 表达式; 非法

非 void 函数：
  return 表达式; 必须
  return; 非法

构造/析构：
  无返回类型、无返回值
  体内 return 表达式 → 错误
  裸 return; 允许
```

**用法**

```rc
int choose(int x) {
    if (x > 0) {
        return 1;
    }
    return 0;
}
```

**反例**

```rc
int x = 1;
return;          // 非 void 函数不合法
```

## 5.6 exit

**设计意图**：`exit` 是语言级终止；它不展开析构，不进入 catch，不依赖宿主结束进程。

**规则 RC-STM-06**

```rc
exit(3);
```

```text
exit(expr);
  expr 必须是整数
  退出码 0–255，超出取模
  终止当前执行
  不跑析构
  不能被 catch
```

**用法**

```rc
if (fatal) {
    exit(2);
}
```

**检查**

```text
exit 不是普通函数调用
exit 之后的代码不执行
exit 不进入 catch
```

## 5.7 异常

**规则 RC-STM-07**

```text
throw 表达式;
try { } catch (类型 名字) { } finally { }

catch 按书写顺序匹配
多个可匹配 → 第一个匹配
finally 总是执行
exit / 运行期错误不进入 catch
异常不跨线程、不跨 C ABI
在析构函数中 throw → RC_E_EXCEPTION_IN_DTOR
```

**用法**

```rc
try {
    risky();
} catch (Error e) {
    handle(e);
} finally {
    cleanup();
}
```

**反例**

```rc
try {
    exit(1);
} catch (Error e) {
    // exit 不进入 catch
}
```

---

