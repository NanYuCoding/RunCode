# RC Language Conformance

> 语言版本：1。
> 本文件定义“实现是否符合语言规范”的验收面，不定义执行/格式/ABI。

## 1. 一致性范围

```text
必须一致：
  词法归一化
  语法接受/拒绝
  名称解析
  类型检查
  重载决议
  常量求值
  对象/值语义
  析构时序
  编译期诊断类别
  运行期语言错误类别
```

```text
不要求一致：
  错误文本
  诊断格式
  优化后的机器码
  文件格式
  执行器结构
  性能
```

## 2. 测试类别

### 2.1 词法

```text
关键字 canonical
语言包别名：关键字、tag 名、预处理命令名
标识符不变
注释
结构化注释 tag：@operator / @constructor / @destructor
类型 tag：@type / @struct / @class / @enum；成员 tag：@member；不存在 @object
类型 tag 只挂定义；前向声明不挂 tag；模板特化按实参写 tag
@method const 签名在参数表后写 const
tag 分类：调用目标 / 类型 / 成员与数据 / 命名空间 / 子 tag
预处理分类：宏定义 / 条件编译 / 原生绑定
语言包不能引入新 tag 或新预处理命令
@function/@method 裸名 = 整个重载集；R name() = 零参重载
tag 内裸名 = 当前 namespace/当前类型；::name = 顶层（不推荐）
数字/字符/字符串字面量
字符/字符串转义按 C++ 字符字面量规则
整数常量按目标范围检查；无目标 int→long；范围内窄化合法
浮点字面量按唯一目标类型；无目标 double；auto double
语言包文件与选择：根 .rc 首行 --lang；.lang JSON；id/caseSensitive/widthInsensitive/words；default canonical
import 仅在声明位置之后可见；不提升到模块顶部
方法值/方法指针调用首参 this；退化后类型信息丢失
null / nullptr 区分
无数字后缀/无八进制
非法字符
```

### 2.2 预处理与声明

```text
#define / #if / #ifdef / #ifndef / #else / #else if / #endif
宏作用域为当前源文件/TU；import 不导入宏；无 #undef/函数宏/字符串化/token 拼接
#cmd
调用约定预定义 token：DEFAULT / CDECL / STDCALL / FASTCALL / WIN64 / SYSV64（编译器扩展）
RC 核心不定义 calling convention；不是关键字；不受语言包控制
调用约定推荐用于函数类型前缀和 #cmd 位置；RC 作者应避免把这些名称用作标识符
embed
embed "源" "目标" 注册：不带 ;、允许跨行、第二字符串结束
embed 使用表达式仍按普通语法带 ;
embed(vpath) 返回 const unsigned char[N]；embed<T>(vpath) ≡ T(embed(vpath))，T 构造运行期执行
运行期 vfile=const char*；输出参数/失败规则
#cmd 所有约定都可取函数指针；函数类型前缀 CONV 必须与声明一致
不支持 #include / #undef / #elif / defined / 函数宏
名称可见：无隐式前向提升；成员函数体可见完整类；using/import 在声明位置生效
import / export 是声明关键字
import / export import 是单行注册语句，不带 ;
import 导入目标文件 export 声明，未 export 不可见；export import 导入并重导出
export 声明仍用 ;
导出位置与前向声明
class/struct/type/enum 前向声明与不完整类型限制
仅指针/引用等可使用不完整类型；需要布局/底层/成员/基类时必须完整
不完整类型拒绝按值/字段/数组/基类/sizeof/new/delete/typecast
不完整类型拒绝 type Base、enum BaseEnum、布局型模板实例化
前向 enum 无底层；BaseEnum 必须完整
空定义不是前向声明
class/struct/enum 完整定义必须有 {}；无 {} 的完整定义非法
带 {} 的类型定义以 } 结束，不写 ;
所有类型定义都不写 ;；前向声明以 ; 结尾
类型定义与前向声明允许顶层、namespace、顶层/namespace 模板组
类内方法模板组内仍禁止嵌套类型
同一实体完整定义后不得再声明/前向声明
= delete 是删除定义，以 ; 结束；= 0 是纯虚声明，以 ; 结束
变量定义、数据成员定义以 ; 结束
默认参数与空位调用
函数/方法转发
模板包与折叠表达式
exit
```

### 2.3 语法

```text
声明
类型后缀
数组声明顺序
函数/方法
函数值：R(S) f = FunctionName；调用 f(S)
函数指针：R(S)* fp = &FunctionName；调用 (*fp)(S)
核心函数类型：R(S) / R(S)*；调用 f(S) / (*fp)(S)
编译器扩展推荐：STDCALL R(S) / STDCALL R(S)*；类型身份/兼容由编译器定义
#cmd 函数值：编译器扩展；约定取自 #cmd 声明
回调声明（编译器扩展）：STDCALL R f(Args...); STDCALL R f(Args...){...}; export STDCALL ...
STDCALL []R(S){...} 只允许空捕获列表；带约定函数值/指针
变参函数值/指针：R(T...) / R(T...)*；按声明调用
C 风格无类型变参：R(S, ...) / R(S, ...)*；S 至少一个固定参数；无 args/countof/下标；仅自由函数
C 变参额外实参：CChar/CSChar/CUChar/CShort/CUShort/CBool→CInt/CUInt、CFloat→CDouble、数组/函数→指针；class/object/group/pack/reference 禁止；struct/enum 可用
C ABI 标量别名：CInt/CLong/CLongLong/CDouble 等；不把 RC 的 long 当 C long
stdarg：VaList / va_start(ap,last) / va_arg<T>(ap) / va_end / va_copy；va_arg 不检查实际类型/数量
C varargs + 模板/重载/默认参数/alias：#cmd 函数值/指针 R(S,...)*；VaList 可传 C v* 函数
函数模板约定：约定固定在定义，实例化不能改
alias/重载约定：不按约定区分；alias 继承目标约定；同参数不同约定=重定义
上下文回调：native 接收 (entry, void* context)；捕获 lambda/方法需手写 thunk + context；不自动转裸指针
native 导出名：必须由工具链显式配置；export 不改写 native 符号名
方法值：C::R(S) m = C::method；调用 m(&obj, S)
方法指针：C::R(S)* mp = &C::method；调用 (*mp)(&obj, S)
变参方法值/指针：C::R(T...) / C::R(T...)*；与函数同形，首参 this
const 方法值：(const C)::R(S)；const 方法指针：(const C)::R(S)*
虚方法可取值/取址并虚分派；纯虚可取值；继承方法可用派生 C::m；构造/析构/运算符/转换函数不可取；访问控制先过滤
方法值/指针退化到函数值/指针；退化后类型信息丢失
重载取函数值/指针：目标类型选择；auto 仅单候选；无目标多候选歧义
显式 cast 选择：auto f = (R(S))FunctionName；auto fp = (R(S)*)&FunctionName
方法显式 cast：auto m = (C::R(S))C::Method；auto mp = (C::R(S)*)&C::Method
重载选择顺序：显式 cast 目标 > 上下文唯一目标 > 无目标
直接调用按实参/默认参数/模板推断；不按返回类型选
目标函数类型包含返回类型；默认参数不缩短函数类型
目标不穿过条件/算术表达式；实参需唯一形参类型
函数模板目标选择可推断类型参数（含目标返回类型）；不做函数模板偏序
模板值：id<int>；方法模板 C::map<int>；类模板方法 Box<int>::map<double>
类模板实参必须显式；方法模板实参可显式或由目标推断
模板函数/方法模板取址加 &；类模板参数不能由目标推断
无目标 auto 不能推断未特化模板；Name<T...> 具体实例可用
运行期参数包：T... args / (T1,T2)... args / args[i][j] / countof(args) / 组值调用
运行期包：函数/方法/构造函数直接调用、变参方法值/指针、虚方法直接变参均允许
虚方法变参：直接调用走普通解析+虚分派；override 同包形状/const/返回；纯虚允许；默认参数静态绑定
lambda 无捕获转函数值；&lambda 转函数指针；捕获 lambda 不转
alias 裸名整个重载集；带签名恰好一个；无匹配/多匹配错误；alias 不可重载
函数值/指针调用按已选类型，不再按名字重载解析
方法值调用首参 this（C* / const C*）
struct/class
enum
namespace
using/import/export
alias
模板
模板特化：主模板前向以 ; 结束；定义/偏特化/全特化不写 ;
主模板/偏特化/显式全特化语法覆盖
类模板偏序：双向推导/单向更特化/不可比歧义/组包平坦包不互比/长度不 tie-break
函数模板不做偏序；多模板并列歧义
lambda
lambda 调用约定（编译器扩展）：空捕获可带 STDCALL；捕获不可带
控制流
初始化器
```

### 2.4 类型与重载

```text
标量
整数提升与通常算术转换；有符号补码回绕；unsigned 模运算；除零/INT_MIN 错误
浮点 IEEE（inf/NaN）；浮点→整数显式且 NaN/越界错误
指针转换：T*→const T*、非 const T*→void*、nullptr→指针、数组退化隐式
显式：void*→T*、去 const、不相关指针、class 基/派生、整数↔指针、函数↔void*
指针/数组：T* 元素步长；p±n/p−q/a[i]/&array；void* 与函数指针不可算术
指针/引用
数组
函数类型
组
struct/class/type
enum
切片的允许/禁止
const
转换等级
重载歧义
模板推断
转换函数 R operator() const / R operator(S)
转换目标 R 属于转换函数身份
一次转换最多一个用户定义转换
explicit 与隐式转换分离
不采用 operator(R) 转换写法
结构化注释签名包含返回类型 R
模板 tag 模板外写 <...>，模板内可省略 <...>
模板 <...> 是模板参数列表，不是实例化实参
类模板 + 方法模板：@method R C<T>::name<U>([Param])
结构化注释转换形式：@operator R C::operator() / @operator R operator(S)
裸名仍选定整个重载集
@operator C::operator() 裸名只选调用运算符重载
@operator C::operator 裸名只选转换重载
无 > 只选中不覆盖已有说明；> 空清空
子 tag @parameter / @returns 挂在主 tag 之后
裸名重载集不能作为子 tag 的父目标
sizeof / countof / alignof
countof 单值结果类型为 unsigned long
countof(pack...) 逐成员结果类型为 unsigned long[N]
typeof / typecast
typeof(T) 返回 const (void*) 类型描述符指针
typeof<TypeInfo>(T) = TypeInfo(typeof(T))
TypeInfo 构造签名：TypeInfo(const (void*))
vtable[-1] 存 const (void*) 描述符指针
const (void*) 是只读 void 指针；const void 非法，因此 const void* 非法
typeof / TypeInfo / vtable[-1] 统一使用 const (void*)
描述符内容只读由 typeinfo ABI 约束
跨模块装载必须归一化类型描述符
不完整类型 typeof 返回 INCOMPLETE 描述符
TypeInfo 对不完整类型布局查询报告不可用
描述符字段/布局由 typeinfo ABI 定义
编译器/运行时/装载器必须生成并归一化符合 ABI 的描述符
```

### 2.5 语义

```text
值语义
引用语义
拷贝/移动
构造/析构
new/delete
数组初始化
指定初始化
异常
exit 不跑析构
虚函数/覆盖
const 方法：this=const C*/const 对象调用限制/无 mutable/const 重载/const 方法值
程序入口：每 .rc 为 TU；顶层只允许声明/定义；唯一 main→程序；无 main→库；无源码 script/module 标记
main 签名只允许 int main() / int main((const char*) args...)；必须默认约定，不能 export/static；不能用 C 风格无类型 ...；args[0]=程序名
全局初始化：零初始化/模块顺序/import DAG/初始化环错误/析构逆序/初始化失败/exit 不跑析构
new/delete：new T(args...)/new T[n]/无 placement/无 new T{}/分配失败运行期错误
static：仅局部 static；无顶层 static/静态方法/静态数据成员
捕获
null / nullptr 的零值与空指针语义
```

### 2.6 诊断

```text
每个拒绝用例必须对应确定的错误类别
错误类别不得退化成通用错误
语言包不得改变错误类别
```

## 3. 正反例

```text
每个规范特性必须至少：
  一个正例
  一个反例
```

```text
拒绝用例必须验证：
  发生编译错误
  不生成可执行结果
  不静默继续
```

## 4. 跨实现一致性

```text
不同实现之间：
  同一合法程序必须得到相同语言级结果
  同一非法程序必须被拒绝
```

```text
不允许：
  A 实现接受
  B 实现拒绝
  同一非法程序在运行期才失败
```

```text
不比较：
  ABI 布局
  字节码
  优化代码
  诊断文本
```

## 5. 一致性测试不得依赖

```text
产品路径
文件格式
执行器类型
目标平台
语言包文件
调试器
```

```text
语言测试只使用：
  源码
  语言级输入
  语言级输出/错误类别
```

## 6. 结论

```text
语言一致性 = 词法/语法/类型/语义/诊断一致
```

```text
实现可以有自己的执行模型
不能有自己的语言语义
```
