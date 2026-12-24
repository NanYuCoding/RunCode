# RunCode Standard Library Design

> 标准库线：设计及实现。
> 版本：1。
> 未实现。
> 范围见 `stdlib/SCOPE.md`。

## 1. 定位

```text
标准库不是语言原生规范
标准库不是工具链内部实现
标准库是独立的设计及实现线
```

```text
三条线：
  language/   语言原生
  stdlib/     标准库
  toolchain/  工具链
```

## 1.1 规范与实现

```text
标准库 = API/调用形态 + 实现
```

```text
标准库线同时负责：
  标准库 API
  调用形态
  .rc 实现
```

```text
标准库不是：
  只给调用形态
  让编译器内置实现
  由语言规范附带实现
```

```text
实现位置：
  API：stdlib/<name>.rc
  实现：stdlib/src/<name>.rc
  编译期选择并编译
  不是预编译二进制库
```

```text
C++ 风格：
  API 文件类比头文件
  模板/inline 定义可见
  非模板实现放 src
  工具链选择实现
  API 不 import 普通 src 实现
```

```text
参考 C++：
  标准规定 API/语义/复杂度要求
  实现由标准库提供
  编译器提供语言/ABI/intrinsics
  编译器不提供整套 STL 语义
```

```text
stdarg 例外：
  stdarg 是 ABI intrinsic 标准库
  VaList 表示与 va_* 降级由编译器/ABI 提供
  API/调用形态/约束仍由 stdlib/stdarg 定义
  编译器不实现其他标准库语义
```

```text
调用形态是 API 层约定
不是二进制 ABI 约定
ABI 由工具链/平台决定
```

## 2. 依赖方向

```text
stdlib/ → language/ + 系统原生库
toolchain/ → language/ + stdlib/（作为库）
```

```text
禁止：
  stdlib/ → Runner/Context/缓存/JIT
  stdlib/ → toolchain 内部结构
  language/ → stdlib/

唯一例外：
  typeof<TypeInfo>(T) = TypeInfo(typeof(T))
  language 只通过该形式使用 TypeInfo 名字和 const (void*) 构造
  不读取 TypeInfo 字段，不依赖它的内部结构
```

```text
工具链可以编译/装载标准库
不能重新定义标准库 API
不能把工具链内部状态注入标准库
```

```text
标准库可以对工具链/运行期提出 ABI 约定
例如 typeinfo 描述符字段与布局
工具链必须实现这些约定，否则该标准库能力不可用
```

## 3. 设计原则

```text
1. 标准库只使用语言原生能力
2. 标准库可以使用系统原生库
3. 标准库不依赖执行器内部
4. 标准库可以有独立全局状态
5. 标准库 API 由标准库线定义
6. 工具链只消费标准库
7. 标准库不改变语言语义
```

## 4. 模块范围

```text
标准整型
标准浮点
标准字符
标准指针
无类型变参
可选/结果
错误
视图
范围/迭代器
算法
数值算法
位操作
随机
路径
同步
类型信息
内存/分配器
文本
Unicode
格式化
数学
大整数/十进制小数
哈希
加密
文本编码
数组/容器
类型擦除
函数工具
时间
I/O
网络
日志
线程/并发
系统接口（os）
```

```text
初版模块清单见 stdlib/SCOPE.md
范围未封闭，后续可添加
```

```text
语言核心不内置：
  print
  文件 I/O
  线程
  网络
```

```text
窗口/键盘/鼠标：
  不属于标准库
  由外部库实现
```

## 4.1 标准整型

```text
标准库提供定宽整型/标准整数类型
具体名称/API 后定
```

```text
语言原生标量仍是：
  bool/char/short/int/long/float/double
  signed/unsigned 变体
```

```text
标准整型不改变语言原生标量语义
```

## 4.1.1 C ABI 标量别名

```text
stdint：
  CShort CUShort CInt CUInt CLong CULong CLongLong CULongLong CBool

stdchar：
  CChar CSChar CUChar

stdfloat：
  CFloat CDouble
```

```text
这些别名对应目标 C ABI 的标量类型：
  CChar 是 C char（signedness 由目标决定）
  CSChar/CUChar 是 C signed/unsigned char
  CShort/CUShort 是 C short/unsigned short
  CInt/CUInt 是 C int/unsigned int
  CLong/CULong 是 C long/unsigned long（平台宽度不同）
  CLongLong/CULongLong 是 C long long/unsigned long long
  CBool 是 C _Bool
  CFloat/CDouble 是 C float/double
  不提供 C long double
```

```text
#cmd 和 stdarg 的 C 原型必须使用 C ABI 别名：
  CInt printf(const CChar*, ...)
  CInt va_arg<CInt>(VaList&)
```

```text
不要把 RC 的 8 字节 long 直接当作 C long：
  RC long 固定 8 字节
  C long 在 Windows 为 4 字节，在 Linux 为 8 字节
  需要 C int 用 CInt；需要 C long 用 CLong；需要 C long long 用 CLongLong
```

```text
默认提升按 C ABI 别名进行：
  CChar/CSChar/CUChar/CShort/CUShort/CBool → CInt 或 CUInt
  CFloat → CDouble
  数组/函数 → 指针
```

```text
C ABI 别名属于 stdint/stdchar/stdfloat；
stdarg 使用这些别名构造 va_arg<T>，不另造一套 C 类型。
```

## 4.2 标准指针

```text
标准库提供：
  P32
  P64
  TP32
  TP64
```

```text
P32/P64：
  无 pointee 的真实地址
  字节算术
  不可解引用

TP32/TP64：
  带 pointee 的地址包装
  元素单位算术
  可解引用/索引
```

```text
语言原生指针仍是：
  T*
  void*
  T&
```

```text
标准指针与原生指针转换必须显式
```

## 4.3 类型信息

```text
标准库提供 typeinfo/TypeInfo/TypeKey 库层
语言层使用 const (void*) 运行期类型描述符
TypeInfo 由 const (void*) 构造/From 转换
语言类型语义不依赖 typeinfo 库实现
```

```text
TypeInfo(const (void*))
TypeInfo* TypeInfo::From(const (void*))

TypeInfo 是描述符的视图/包装
描述符本身由编译器/运行时生成
```

## 4.3.1 类型描述符 ABI

```text
typeinfo ABI 版本：1
描述符字段、布局、偏移由 typeinfo 标准库定义
编译器/运行时/装载器必须实现
语言层只把它当作不透明 const (void*)

描述符指针：
  typeof / TypeInfo：const (void*)（只读 void 指针）
  vtable[-1]：const (void*)（只读 void 指针）
  描述符内容只读由 typeinfo ABI 约束，不由类型拼写表达
```

```text
描述符必填信息（按 kind 取用）：
  abi_major
  kind
  flags
  name
  size
  align

类型关系：
  base           class/struct 基类描述符
  underlying     enum/type 底层类型描述符
  target         指针/引用目标类型描述符
  element        数组元素类型描述符
  rank           数组维数
  group          组成员类型描述符表
  return         函数返回类型描述符
  params         函数参数类型描述符表

成员：
  fields         字段名、偏移、类型描述符、访问级别
  methods        方法名、函数类型描述符、访问级别
  enumerators    枚举名、枚举值
```

```text
不完整类型描述符：
  flags 含 INCOMPLETE 标记
  size / align 不可用
  base / underlying / target / element / group 不可知
  fields / methods / enumerators 为空
  typeof(不完整类型) 返回该描述符
  TypeInfo 对布局相关查询必须报告不可用

  完整定义加载后：
    由装载器合并为完整描述符
    同一类型描述符指针保持一致
```

```text
编译器必须保证：
  每种类型生成一份描述符
  描述符包含该 kind 所需字段
  typeof(T) 返回规范化描述符指针
  vtable[-1] 指向规范化描述符
  不要求先创建 TypeInfo 运行时对象
```

```text
运行时/装载器必须保证：
  跨模块装载时归一化描述符
  同一类型的描述符指针一致
  incomplete 与 complete 描述符合并
  合并后保持同一类型指针
  vtable[-1] 重定位到规范化描述符
```

```text
TypeInfo 库必须保证：
  不读取描述符以外的语言内部信息
  通过 const (void*) 构造/From 转换
  名称、基类、字段、方法、枚举等查询只依赖描述符
  不完整类型不得伪造成完整布局
  size/align/字段等查询必须报告不可用
```

```text
引导关系：
  编译器生成描述符字节
  TypeInfo 库消费描述符
  编译器不依赖 TypeInfo 对象

没有循环：
  语言 → 不透明描述符指针
  编译器/运行时 → 描述符 ABI
  typeinfo 库 → 描述符 ABI
```

```text
TypeInfo 自己的描述符也由同一机制生成
不要求先有 TypeInfo 实例才能生成它的描述符
```

## 4.4 无类型变参 stdarg

```text
API：
  import stdarg;

  type VaList;

  template<T> {
      void va_start(VaList& ap, T& last);
      T va_arg(VaList& ap);
  }

  void va_end(VaList& ap);
  void va_copy(VaList& dst, VaList& src);
```

```text
VaList：
  ABI 不透明类型
  布局与目标 C ABI 的 va_list 等价
  不能由用户构造/复制赋值；只能由 va_start 或 va_copy 初始化
  只在当前函数调用期间有效；不能返回/存储到调用之后
  可作为 C ABI 参数传给接受 va_list 的 C 函数（由工具链确认）
```

```text
va_start：
  只能在带裸 ... 的 RC 自由函数内调用
  last 必须是该函数最后一个固定参数
  函数必须有至少一个固定参数
  由编译器 intrinsic 降级；标准库只定义 API/契约
```

```text
va_arg<T>：
  顺序读取下一个实参，返回 T
  T 必须是实际实参经 default promotion 后的 C ABI 类型
  T 不能是 CChar/CSChar/CUChar/CShort/CUShort/CBool/CFloat；用 CInt/CDouble 等提升后类型
  C ABI 标量使用 CInt/CLong/CLongLong/CDouble 等别名
  允许：C ABI 标量、指针、函数指针、C ABI struct、enum
  不允许：class/object、组类型、类型化包、引用
  没有 count、tag、下标；不能检查实际类型或剩余数量
  类型不符或读取过量属于 FFI 合同破坏；stdarg 不提供运行时校验
```

```text
va_end / va_copy：
  va_end 与 va_start 配对；可能为空操作
  需要两次读取时先 va_copy；不能靠复制赋值
```

```text
编译器/ABI intrinsic：
  VaList 表示、va_start/va_arg/va_end/va_copy 的降级
  由编译器/工具链提供
  标准库仍负责 API、调用形态和约束
  stdarg 没有普通 .rc 函数体；编译器必须实现这些 intrinsic
```

```text
C ABI：
  x86 Windows 的 C 风格无类型变参使用 cdecl
  x64/ARM 按目标 C ABI
  不支持把 bare ... 与 STDCALL/FASTCALL 组合
  ... 不产生动态包；没有 args/countof/index
```

```text
C++ 参考：
  C++ 的 <cstdarg> 提供 va_list/va_start/va_arg/va_end/va_copy
  RC 用 VaList/va_start/va_arg<T>/va_end/va_copy
  RC 的 va_arg 用泛型写法 va_arg<T>(ap)
  RC 的裸 ... 只用于自由函数；方法/构造/析构继续用类型化包
```

## 5. 内存设计

```text
状态：后置
```

```text
未定：
  API
  分配器策略
  全局分配状态
```

```text
边界：
  不属于语言核心语法
  不属于 Runner/Context
  不属于代码缓存
```

```text
标准库内存设计由 stdlib/ 线负责
不得为了工具链方便修改语言规范
```

## 6. 目标层

```text
标准库可以有平台层
平台层按目标拆分
由库层决定拆分粒度
```

```text
工具链负责：
  编译
  选择/链接
  执行

工具链不负责：
  定义标准库平台层
```

## 7. 实现约束

```text
每个标准库 = API 文件 + 可选实现文件
API：stdlib/<name>.rc
实现：stdlib/src/<name>.rc
```

```text
API 文件：
  公开类型/布局/枚举/常量
  类型/struct/class 定义完整；class 可前向声明
  函数/方法/运算符声明
  模板/必须可见的 inline 定义

实现文件：
  非模板函数/方法定义
  私有辅助
  平台实现

模板/inline 实现：
  必须让用户编译时可见
  属于 API/头文件面
```

```text
标准库实现：
  不得依赖 Runner Runtime API
  不得依赖 Context 对象
  不得依赖代码缓存
  不得依赖 JIT/Worker 内部结构
```

```text
标准库实现：
  不是二进制库
  不是预编译库
  不是 DLL/SO
  随用户程序在编译期导入并编译
```

```text
允许：
  语言原生类型/函数
  系统原生库
  标准库自有全局状态
```

## 8. 测试

```text
标准库测试：
  API 行为
  边界/错误
  平台层
  内存/生命周期
  并发
```

```text
工具链可以运行标准库测试
但不能替代标准库线定义测试语义
```

## 9. 实现顺序

```text
1. 确认标准库 API 边界
2. 确认内存设计
3. 确认平台层
4. 实现基础库
5. 实现平台层
6. 工具链接入
```

```text
当前：
  仅设计边界
  未实现
```

## 10. 待定

```text
见 stdlib/PENDING.md
```
