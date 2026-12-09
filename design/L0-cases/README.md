# L0 正反例 .rc 文件索引

> 由 `design/L0-语法语义示例.md` 自动拆分（2026-11-23）。
> 共 98 组；positive 预期合法，negative 预期非法。
> 每个文件头含：检查点、规则、期望、逐行标注说明。
> positive checked 90 / negative checked 92；清单见 `FROZEN.md` / `NEGATIVE.md`。
> positive deferred 8 / negative deferred 6；清单见 `DEFERRED.md`。
> 未检查的在各自 `unchecked/`；不要手工改，改源文档后重跑 `gen_cases.py`。

| L0 项 | positive | negative |
|---|---|---|
| L0-LEX-01 UTF-8 | `positive/checked/L0-LEX-01.rc` | `negative/checked/L0-LEX-01.rc` |
| L0-LEX-02 BOM | `positive/checked/L0-LEX-02.rc` | `negative/checked/L0-LEX-02.rc` |
| L0-LEX-03/04/05 注释 | `positive/checked/L0-LEX-03-04-05.rc` | `negative/checked/L0-LEX-03-04-05.rc` |
| L0-LEX-06/07/08 标识符 | `positive/checked/L0-LEX-06-07-08.rc` | `negative/checked/L0-LEX-06-07-08.rc` |
| L0-LEX-09 标识符身份 | `positive/checked/L0-LEX-09.rc` | `negative/checked/L0-LEX-09.rc` |
| L0-LEX-10 关键字 canonical | `positive/checked/L0-LEX-10.rc` | `negative/checked/L0-LEX-10.rc` |
| L0-LEX-11/11a/12/13 语言包入口 | `positive/checked/L0-LEX-11-11a-12-13.rc` | `negative/checked/L0-LEX-11-11a-12-13.rc` |
| L0-LEX-14/15 大小写与全角 | `positive/checked/L0-LEX-14-15.rc` | `negative/checked/L0-LEX-14-15.rc` |
| L0-LEX-16 全角运算符 | `positive/checked/L0-LEX-16.rc` | `negative/checked/L0-LEX-16.rc` |
| L0-LEX-17/18 语言包作用域 | `positive/checked/L0-LEX-17-18.rc` | `negative/checked/L0-LEX-17-18.rc` |
| L0-LEX-19 关键字分隔 | `positive/checked/L0-LEX-19.rc` | `negative/checked/L0-LEX-19.rc` |
| L0-LEX-21 `this` | `positive/checked/L0-LEX-21.rc` | `negative/checked/L0-LEX-21.rc` |
| L0-LEX-22 上下文说明符 | `positive/checked/L0-LEX-22.rc` | `negative/checked/L0-LEX-22.rc` |
| L0-LIT-01/02/03/04 整数进制 | `positive/checked/L0-LIT-01-02-03-04.rc` | `negative/checked/L0-LIT-01-02-03-04.rc` |
| L0-LIT-05 数字分隔 | `positive/checked/L0-LIT-05.rc` | `negative/checked/L0-LIT-05.rc` |
| L0-LIT-06/07/17 范围与后缀 | `positive/checked/L0-LIT-06-07-17.rc` | `negative/checked/L0-LIT-06-07-17.rc` |
| L0-LIT-08 负数最小值 | `positive/checked/L0-LIT-08.rc` | `negative/checked/L0-LIT-08.rc` |
| L0-LIT-09/10/11/12/13 浮点 | `positive/checked/L0-LIT-09-10-11-12-13.rc` | `negative/checked/L0-LIT-09-10-11-12-13.rc` |
| L0-LIT-14 字符 | `positive/checked/L0-LIT-14.rc` | `negative/checked/L0-LIT-14.rc` |
| L0-LIT-15 字符串 | `positive/checked/L0-LIT-15.rc` | `negative/checked/L0-LIT-15.rc` |
| L0-LIT-16/18 bool/null/nullptr | `positive/checked/L0-LIT-16-18.rc` | `negative/checked/L0-LIT-16-18.rc` |
| L0-TOP-01 顶层语句 | `positive/checked/L0-TOP-01.rc` | `negative/checked/L0-TOP-01.rc` |
| L0-TOP-02/05 `main` | `positive/checked/L0-TOP-02-05.rc` | `negative/checked/L0-TOP-02-05.rc` |
| L0-TOP-03/08 `-shared` | `positive/checked/L0-TOP-03-08.rc` | `negative/checked/L0-TOP-03-08.rc` |
| L0-TOP-06/07 main 返回 | `positive/checked/L0-TOP-06-07.rc` | `negative/checked/L0-TOP-06-07.rc` |
| L0-TOP-10/11 全局初始化与 static | `positive/checked/L0-TOP-10-11.rc` | `negative/checked/L0-TOP-10-11.rc` |
| L0-DECL-01/02 命名空间与 using 导入 | `positive/checked/L0-DECL-01-02.rc` | `negative/checked/L0-DECL-01-02.rc` |
| L0-DECL-03 alias / using 别名 | `positive/checked/L0-DECL-03.rc` | `negative/checked/L0-DECL-03.rc` |
| L0-DECL-04 `#define` | `positive/checked/L0-DECL-04.rc` | `negative/checked/L0-DECL-04.rc` |
| L0-DECL-05 `type` | `positive/checked/L0-DECL-05.rc` | `negative/checked/L0-DECL-05.rc` |
| L0-DECL-06 struct | `positive/checked/L0-DECL-06.rc` | `negative/checked/L0-DECL-06.rc` |
| L0-DECL-07 class | `positive/checked/L0-DECL-07.rc` | `negative/checked/L0-DECL-07.rc` |
| L0-DECL-08 enum | `positive/checked/L0-DECL-08.rc` | `negative/checked/L0-DECL-08.rc` |
| L0-DECL-09 export | `positive/checked/L0-DECL-09.rc` | `negative/checked/L0-DECL-09.rc` |
| L0-DECL-10 static | `positive/checked/L0-DECL-10.rc` | `negative/checked/L0-DECL-10.rc` |
| L0-DECL-11/12 #meta 移除 / import | `positive/checked/L0-DECL-11-12.rc` | `negative/checked/L0-DECL-11-12.rc` |
| L0-DECL-12a import 环 / 初始化环 | `positive/checked/L0-DECL-12a.rc` | `negative/checked/L0-DECL-12a.rc` |
| L0-DECL-13 模板声明组 | `positive/checked/L0-DECL-13.rc` | `negative/checked/L0-DECL-13.rc` |
| L0-DECL-13a 变参 | `positive/checked/L0-DECL-13a.rc` | `negative/checked/L0-DECL-13a.rc` |
| L0-DECL-14/15 前向与重定义 | `positive/checked/L0-DECL-14-15.rc` | `negative/checked/L0-DECL-14-15.rc` |
| L0-DECL-15a 重载签名 | `positive/checked/L0-DECL-15a.rc` | `negative/checked/L0-DECL-15a.rc` |
| L0-DECL-16 无嵌套类型声明 | `positive/checked/L0-DECL-16.rc` | `negative/checked/L0-DECL-16.rc` |
| L0-DECL-17 模板特化 | `positive/checked/L0-DECL-17.rc` | `negative/checked/L0-DECL-17.rc` |
| L0-DECL-18 实例边界 | `positive/checked/L0-DECL-18.rc` | `negative/checked/L0-DECL-18.rc` |
| L0-DECL-19 方法模板 | `positive/checked/L0-DECL-19.rc` | `negative/checked/L0-DECL-19.rc` |
| L0-DECL-20 方法转发 | `positive/checked/L0-DECL-20.rc` | `negative/checked/L0-DECL-20.rc` |
| L0-DECL-21 自由函数转发 | `positive/checked/L0-DECL-21.rc` | `negative/checked/L0-DECL-21.rc` |
| L0-DECL-22 模板别名 | `positive/checked/L0-DECL-22.rc` | `negative/checked/L0-DECL-22.rc` |
| L0-DECL-23 偏序/组包 | `positive/checked/L0-DECL-23.rc` | `negative/checked/L0-DECL-23.rc` |
| L0-DECL-24 embed 资源 | `positive/checked/L0-DECL-24.rc` | `negative/checked/L0-DECL-24.rc` |
| L0-TYPE-01/02 标量与宽度 | `positive/checked/L0-TYPE-01-02.rc` | `negative/checked/L0-TYPE-01-02.rc` |
| L0-TYPE-03/04/05 无 long long/long double；void | `positive/checked/L0-TYPE-03-04-05.rc` | `negative/checked/L0-TYPE-03-04-05.rc` |
| L0-TYPE-06 定长数组与推断 | `positive/checked/L0-TYPE-06.rc` | `negative/checked/L0-TYPE-06.rc` |
| L0-TYPE-07/08 指针/引用 | `positive/checked/L0-TYPE-07-08.rc` | `negative/checked/L0-TYPE-07-08.rc` |
| L0-TYPE-09/10 函数类型/方法值 | `positive/checked/L0-TYPE-09-10.rc` | `negative/checked/L0-TYPE-09-10.rc` |
| L0-TYPE-11 nominal | `positive/checked/L0-TYPE-11.rc` | `negative/checked/L0-TYPE-11.rc` |
| L0-TYPE-12/25 class 继承 | `positive/checked/L0-TYPE-12-25.rc` | `negative/checked/L0-TYPE-12-25.rc` |
| L0-TYPE-13 虚函数 | `positive/checked/L0-TYPE-13.rc` | `negative/checked/L0-TYPE-13.rc` |
| L0-TYPE-14 const | `positive/checked/L0-TYPE-14.rc` | `negative/checked/L0-TYPE-14.rc` |
| L0-TYPE-15 布局/对齐 | `positive/checked/L0-TYPE-15.rc` | `negative/checked/L0-TYPE-15.rc` |
| L0-TYPE-16/17/18/19/20 typeid/库类型 | `positive/checked/L0-TYPE-16-17-18-19-20.rc` | `negative/checked/L0-TYPE-16-17-18-19-20.rc` |
| L0-TYPE-22 组类型 | `positive/checked/L0-TYPE-22.rc` | `negative/checked/L0-TYPE-22.rc` |
| L0-TYPE-23 struct 继承 | `positive/checked/L0-TYPE-23.rc` | `negative/checked/L0-TYPE-23.rc` |
| L0-TYPE-24 指针转换 | `positive/checked/L0-TYPE-24.rc` | `negative/checked/L0-TYPE-24.rc` |
| L0-VAL-01/02 值语义与拷贝 | `positive/checked/L0-VAL-01-02.rc` | `negative/checked/L0-VAL-01-02.rc` |
| L0-VAL-03/04/05 移动/delete/默认生成 | `positive/checked/L0-VAL-03-04-05.rc` | `negative/checked/L0-VAL-03-04-05.rc` |
| L0-VAL-06/07/08 new/delete | `positive/checked/L0-VAL-06-07-08.rc` | `negative/checked/L0-VAL-06-07-08.rc` |
| L0-VAL-10/11 生命周期 | `positive/checked/L0-VAL-10-11.rc` | `negative/checked/L0-VAL-10-11.rc` |
| L0-VAL-14 文本所有权 | `positive/deferred/L0-VAL-14.rc` | `negative/checked/L0-VAL-14.rc` |
| L0-VAL-15/16 所有权路线 | `positive/deferred/L0-VAL-15-16.rc` | `negative/checked/L0-VAL-15-16.rc` |
| L0-EXPR-01/02/03 优先级/短路/赋值 | `positive/checked/L0-EXPR-01-02-03.rc` | `negative/checked/L0-EXPR-01-02-03.rc` |
| L0-EXPR-04 显式转换 | `positive/checked/L0-EXPR-04.rc` | `negative/checked/L0-EXPR-04.rc` |
| L0-EXPR-05 sizeof/countof | `positive/checked/L0-EXPR-05.rc` | `negative/checked/L0-EXPR-05.rc` |
| L0-EXPR-06/07 typeof/typeid/typecast/cast | `positive/checked/L0-EXPR-06-07.rc` | `negative/checked/L0-EXPR-06-07.rc` |
| L0-EXPR-08 控制流 | `positive/checked/L0-EXPR-08.rc` | `negative/checked/L0-EXPR-08.rc` |
| L0-EXPR-09/10/11/12 异常/清理/exit/运行时错误 | `positive/checked/L0-EXPR-09-10-11-12.rc` | `negative/checked/L0-EXPR-09-10-11-12.rc` |
| L0-EXPR-13 组转换 | `positive/checked/L0-EXPR-13.rc` | `negative/checked/L0-EXPR-13.rc` |
| L0-EXPR-14 折叠 | `positive/checked/L0-EXPR-14.rc` | `negative/checked/L0-EXPR-14.rc` |
| L0-EXPR-15 包展开 | `positive/checked/L0-EXPR-15.rc` | `negative/checked/L0-EXPR-15.rc` |
| L0-EXPR-16 lambda | `positive/checked/L0-EXPR-16.rc` | `negative/checked/L0-EXPR-16.rc` |
| L0-EXPR-17 alignof | `positive/checked/L0-EXPR-17.rc` | `negative/checked/L0-EXPR-17.rc` |
| L0-RTTI-01/02/03 typeid/typeof | `positive/checked/L0-RTTI-01-02-03.rc` | `negative/checked/L0-RTTI-01-02-03.rc` |
| L0-RTTI-05/06/07 virtual/override/final | `positive/checked/L0-RTTI-05-06-07.rc` | `negative/checked/L0-RTTI-05-06-07.rc` |
| L0-RTTI-08/09 typecast/cast | `positive/checked/L0-RTTI-08-09.rc` | `negative/checked/L0-RTTI-08-09.rc` |
| L0-RTTI-14 纯虚/抽象类 | `positive/checked/L0-RTTI-14.rc` | `negative/checked/L0-RTTI-14.rc` |
| L0-STL-01/02/03/04/05/06 基础包 | `positive/deferred/L0-STL-01-02-03-04-05-06.rc` | `negative/deferred/L0-STL-01-02-03-04-05-06.rc` |
| L0-STL-07/08/09/13/14/15 后置接口 | `positive/deferred/L0-STL-07-08-09-13-14-15.rc` | `negative/deferred/L0-STL-07-08-09-13-14-15.rc` |
| L0-STL-23/24 Function/Method | `positive/deferred/L0-STL-23-24.rc` | `negative/deferred/L0-STL-23-24.rc` |
| L0-STL-20 String/StringView | `positive/deferred/L0-STL-20.rc` | `negative/deferred/L0-STL-20.rc` |
| L0-STL-21/22 容器与 bitcast | `positive/deferred/L0-STL-21-22.rc` | `negative/deferred/L0-STL-21-22.rc` |
| L0-STL-10/11/12 值类型/容器/move | `positive/deferred/L0-STL-10-11-12.rc` | `negative/deferred/L0-STL-10-11-12.rc` |
| L0-DIAG-01/02/06 错误模型 | `positive/checked/L0-DIAG-01-02-06.rc` | `negative/checked/L0-DIAG-01-02-06.rc` |
| L0-DIAG-07/08 多语言 | `positive/checked/L0-DIAG-07-08.rc` | `negative/checked/L0-DIAG-07-08.rc` |
| L0-DIAG-09 文档 tag | `positive/checked/L0-DIAG-09.rc` | `negative/checked/L0-DIAG-09.rc` |
| L0-DIAG-12 类型/类内/类外结构化注释 | `positive/checked/L0-DIAG-12.rc` | `negative/checked/L0-DIAG-12.rc` |
| L0-DIAG-11 文档签名 | `positive/checked/L0-DIAG-11.rc` | `negative/checked/L0-DIAG-11.rc` |
| L0-DIAG-13 选择性注释 | `positive/checked/L0-DIAG-13.rc` | `negative/checked/L0-DIAG-13.rc` |
| L0-DIAG-14 文档文本形式 | `positive/checked/L0-DIAG-14.rc` | `negative/checked/L0-DIAG-14.rc` |

共 98 组，96 个 positive，96 个 negative。
