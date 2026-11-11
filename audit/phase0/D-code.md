# D · Core 现状代码与门禁审计（Phase 0）

> **性质**：只读审计。未改任何源码，未执行 `build.sh` / `verify.sh`（按要求，避免 11–20 分钟全量与并发污染）。
> **对象**：`D:\NanYu\Desktop\RunCode 完整设计稿\Core`（下称 Core）。
> **方法**：`wc/find/grep/awk` 静态统计 + 最近一次全量运行的产物（`build/*.log`，2026-11-11 19:33–19:45；`build/.wp40_full_total` 写于 19:45）。
> **分工**：ABI 语义面见 `C-abi.md`，值模型见 `B-runtime.md`；本文只做「代码清单 / 头文件 API / 构建 / 门禁 / 可复用资产 / 规模风险」。

## 0. 结论先行（8 条）

1. **规模**：`src/` 共 46 个源文件（31 `.c` + 13 `.h` + 1 `.cpp` + 1 `.S`）48,326 行、2.42 MB；核心 DLL 只编其中 12 个 TU（`build.sh:23`），合 37,246 行 / 1.87 MB。`rc_compiler.c` 单文件 18,609 行 / 1,002,623 B，占核心字节 **53.6%**——重构的第一主战场。
2. **编译器与 VM 的字节码契约没有共享定义**：`rc_compiler.c` 有 **415 处** `emit(P->prog, 0xNN, …)`、直接写死 **52 种**十六进制操作码（如 `:2807` `0x01`、`:2859` `0x46`）；VM 的 opcode 枚举是 `rc_vm.c:903` 起的文件内私有定义（70 个 `OP_*`、97 个 `case OP_`）。`grep -rl 'OP_PUSHCONST' --include='*.h' src sdk` = **0**。字节码是隐式契约，改 C++ VM 必须同步改编译器或先抽 opcode 头。
3. **槽模型是语言可见语义，不只是运行时实现**：`RCSlot` 定长 80 B（`rc_vm.c:28` 起 16 个字段），指针合法性判据是 `(a - base) % sizeof(RCSlot) == 0`（`rc_vm.c:4355/4358`）；`&x`、引用、方法接收者、`p[i]`、越界与悬垂诊断都建立在这个表示上。换值表示会连带 p1/p5/g2/g5/g6/wp7c/wp12c/wp14/wp29/wp38 等阶段。
4. **布局推算有 6 条实现路径**：`record_layout`（`rc_compiler.c:6453`）、`sizeof_type_leaf`（`:7972`）、`lib_field_layout`（`:4711`）、`abi_layout_of`（`rc_abi.c:5262`）、`derive_layout`（`rc_abi.c:2360`）、`native_layout_rec`（`rc_compiler.c:17053`）。文档要求「同一口径」，实现靠 1277 / 冻结锚兜底——C++ 版必须先把它们合并成一个 LayoutEngine。
5. **门禁是「行为 + 逐字节/逐计数」混合体**：88 个阶段 + 9 个 build 目标、3,551 条断言；块内 `grep -c` **889 处**、`sizeof(` **180 处**、`sha256sum` **31 处**（12 个阶段）、「冻结」**52 处**、`RCSlot` **33 处**。C++ 重构会让大量**计数类**断言变红，必须先把「行为判据」与「实现快照」分开。
6. **测试资产一半不在 `src/`**：`build/` 下有 88 个 `.c` 探针（fuzz、ABI 探针、布局探针），`verify.sh` 现场 `gcc` 编译其中 30 个；`build/` 体积 526 MB。`src/compile_main.c` 另有 3,148 行 / 451 条断言，是最大的单一行为基线。
7. **构建/门禁口径存在小裂缝**：`bash build.sh`（缺省 `all`）只跑 foundation/cpp/loader/vm/abi 5 个目标，不产 `compiler_selftest.exe`、`rcm_selftest.exe`、fuzz、module、v3ex（`build.sh:319`），与文件头「无参 ≡ 全部」的注释不符；`verify.sh` 的 `RC_FULL_TOTAL=3551` 是手写常量（`:131`），按 `build/*.log` 求和得 3,691，总数不可由产物复算。
8. **注释已漂移**：`rc_vm.c:5` 仍写「4 字节定长指令」、`rc_rcm.c:10` 仍写「段表 6×(type,offset,length,flags)」而实际 9 段、`rc_compiler.c:2` 仍写「4 字节定长字节码」——实际是 8 字节指令。重构前不要拿文件头注释当规格。

## 1. `src/` 文件清单与相互依赖

### 1.1 九个指定文件（行数 / 字节数为 `wc` 实测）

| 文件 | 行 | 字节 | 职责（代码锚点） | 依赖 |
|---|---:|---:|---|---|
| `rc_compiler.c` | 18,609 | 1,002,623 | 词法（`:24`）、关键字/语言包（`:153`、`:376`）、影子类型栈（`:1685`）、`#include` 展开（`:2203`）、重载决议（`:2453`）、类型检查（`:2626`）、代码生成（`:2775`）、成员解析（`:15219`）、类型签名（`:18332`）、`RCProto_TypeSigSize`（`:18576`） | proto_compiler / rcm / msg / langpack / abi / loader；**直接发 VM 操作码字节** |
| `rc_abi.c` | 5,500 | 243,307 | 树协议 v1 解析（`:849` 顺序表、`:2137` `walk_head`、`:2242` 根校验、`:2818` `spec_parse`）、布局测算（`:2360`、`:5262`）、文档元数据（`:3641`）、spec 回吐（`:4334`）、符号面（`:5333` `RCProto_AbiSymAt`） | proto_abi / coreabi / vm / compiler / msg / loader / rcm |
| `rc_vm.c` | 4,370 | 206,029 | `RCSlot` 定义（`:28`）、槽池/代际、指令主循环 `vm_exec`（`:3011`）、native 查询/分发（`:2701` `natdesc_parse`、`:2873` `native_arg_val`、`:3569` `LoaderNativeFind`；汇编在 `rc_native.S:106`）、记录 marshal 调用 | proto_msg / vm / vec / compiler / loader / native_marshal |
| `rc_rcm.c` | 3,266 | 160,380 | `.rcm` 9 段读写（`:49-59`）、`.rcs`、`.rcd` 生成（`:2857` `rcd_emit_symbol`）、HMAC 封签、指纹 | proto_vm / compiler / rcm / msg / err / builder |
| `rc_loader.c` | 3,294 | 156,184 | 四阶段装载（`:1-10`；`:1039` `load_graph_impl`）、L2 私有副本（`:1514` `make_private_copy`）、符号表与按名解析、native 绑定（`:1959`）、模块运行 | proto_builder / loader / rcm / msg / err / vm / abi / `<windows.h>` |
| `compile_main.c` | 3,148 | 160,066 | 编译器自检（源码→字节码→VM；**451 条断言**），宿主 `print` 探针 | rccore / vm / compiler / rcm / msg / langpack |
| `rclib_v3_impl.c` | 1,848 | 76,950 | v3 作者面：声明树→树协议文本 + 符号索引；**不进核心 DLL**（`build.sh:23` 的 `RCSRC` 不含它），编进示例库 | `sdk/rccore.h` + `sdk/rclib_v3_impl.h`（作者面） |
| `cli_main.c` | 689 | 33,163 | `RunCodeCore.exe`：`build`（`:397`）、`run`（`:592`）、`docs`（`:639`）；`-module/-script/-execute`、`--root`、`--key` | compiler / rcm / loader / abi / `<windows.h>` |
| `rcstamp.c` | 408 | 19,215 | 两遍构建的指纹注入工具：读声明文本→算指纹→生成 `rcstamp_gen.h` | builder / abi / `<windows.h>` |
| `rc_native_marshal.c` | 237 | 10,025 | RC 记录 ⇄ C 布局缓冲（`:150` `To`、`:233` `From`）；只经 `RCProto_Slot*` 访问器 | native_marshal / vm |
| `rc_native.S` | 370 | 13,808 | Win64 MS ABI 调用分发器 `RCNative_Call`（`:106`）；仅 x64、不支持可变参数 | proto_native 契约 |

### 1.2 其余文件（支撑 / 工具 / 夹具）

- 核心支撑：`rc_msg.c` 387（**212 条** err_id 模板，`:18` 起）、`rc_err.c` 189、`rc_langpack.c` 335、`core_builder.c` 455、`rcfoundation.c` 234（FNV-1a-128）。
- 工具/宿主：`loader_main.c` 396、`vm_main.c` 312、`rcm_main.c` 485、`module_main.c` 261、`selftest_main.c` 116、`syntax_probe.c` 107、`rc_script_host.c` 291、`rc_cli_main.c` 82、`cpp_probe.cpp` 68。
- 夹具库：`base_lib.c`、`sample_lib.c`、`msgbox_lib.c`、`state_lib.c`、`defparam_abi.c`、`cyca_lib.c`、`cycb_lib.c`、`verq_lib.c`（各 25–119 行）。
- 头文件 13 个：`proto_compiler.h` 679、`proto_msg.h` 393、`proto_abi.h` 319、`proto_coreabi.h` 183、`proto_vm.h` 177、`proto_loader.h` 113、`proto_native_marshal.h` 93、`proto_rcm.h` 74、`proto_native.h` 55、`proto_builder.h` 50、`proto_langpack.h` 45、`proto_err.h` 25、`rc_vec.h` 141。

### 1.3 依赖图（由 `#include` 与 `RCProto_*` 调用点统计）

```
cli_main ──► compiler, rcm, loader, abi
compiler ──► msg(54 MsgFormat), langpack, abi, loader, rcm   ──► 直接 emit VM opcode
abi      ──► compiler(TypeSig), vm, msg, loader(HostBindName), rcm(Fingerprint)
loader   ──► builder, rcm, msg, err, vm, abi, windows
rcm      ──► compiler, vm, msg, err, builder
vm       ──► msg, vec, compiler, loader, native_marshal
native_marshal ──► vm（只走 RCProto_Slot* 访问器）
rcstamp  ──► builder, abi, windows
rclib_v3_impl ──► sdk/author（不反向依赖核心内部头）
```

- 编译器→VM 的耦合是**字节级**，不是 include 级：`rc_compiler.c` 里 `RCSlot` 只出现 3 次、`RCProto_Slot` 3 次，却能通过 415 处 `emit` 决定槽号/栈形态。
- `rc_abi.c` 反向依赖 `rc_loader.c`（库方法实现按名登记，`RCProto_LoaderHostBindName`）与 `rc_compiler.c`（`RCProto_TypeSigSize`），三者构成环；C++ 版应按层切开。

## 2. `proto_*.h` 对外 API 面

| 头文件 | 行 | 主要函数组 | 数据结构 |
|---|---:|---|---|
| `proto_compiler.h` | 679 | 类型：`TypeSigSize/Text/Parse/Special`、`ScalarWordTag`、`FieldSigFromKindPay/Text`；编译：`Compile`、`CompileWithHosts`、`CompileFile*`、`ScanDecls`、`ProgAddExport/Depend`、`ProgramFree/Live`；程序：`ArenaSetLimits`、`DocArenaSetLimits`；文档：`DocCount/DocAt/DocNsAt`；元数据：`MetaValue`；种类：`CheckBuildKind`；库导出：`LibExports*`；native：`NativeDescRegister` | `RCTypeSig`（base/base_const/nsuf/suf[8]/pay/suf_ext，`:51`）、`RCTypeRec`、`RCMethodRec`、`RCFuncRec`、`RCAliasRec`、`RCExternalRec`、`RCExportRec`、`RCSym`、`RCGlobalRec`、`RCProgramObj` |
| `proto_abi.h` | 319 | 解析/持有：`AbiParse/Free/Hold/HoldRelease/HoldReset`；信息：`AbiInfo`、`AbiDepCount/At`、`AbiCap*`；文本：`AbiMetaText`、`AbiBodySig`、`AbiSpecText`、`AbiDocMetaText*`；建表：`AbiBuildInto(Spec)`；导入面：`AbiSymCount/At`、`AbiVarAccess`、`AbiAlias*`、`AbiIsEnum`；库 API：`LibApi`、`LibParams`；搜索：`FindLibFile`；指纹：`SpecFingerprint`、`LibIdentityFingerprint/OfText`；宿主表：`HostTable` | `RCAbiSym`（kind/full/owner/type/value/offset/size/align/access/is_const/params/index/base/base_access，`:183`）、`RCProtoLibApi`、`RCProtoLibFn` |
| `proto_vm.h` | 177 | 槽池：`SlotPoolInit(Ex)/SetLimit/Capacity/Limit/Shutdown`；槽：`SlotAlloc/Free/IsValid`；值：`SlotSet/Get Int/Int64/F32/F64/Bool/Null/Text/Ptr/CopyValue/KindOf/TypeId`；数组：`SlotArrayNew/Push/Len/At/SetAt/ElemAt`；VM：`VMNew/Free/Load/ExtSetCount/ExtBind(BindLib)/Register*/RunAt/Run/Invoke/ExitCode`；内省：`StackCapacity/Peak`、`GlobalCapacity`、`FrameCapacity/Peak/Limit`；错误：`VMErrorText/Id/Argc/Arg`；便捷：`RunSource`、`PtrIsValid/PtrToSlot/SlotAddress` | `RCIns`（8 B：op/ty/rsv/operand，`:75`）、`RCProtoConst`（kind/i32/i64/f32/f64/s/slen/s_off）、`RCProtoHostFn`（= `RCInvoke`） |
| `proto_loader.h` | 113 | 图：`LoadGraph/UnloadGraph`、`LoadGraphErr*`、`InitOrder`；声明文本：`LibDeclText`；能力/可见性：`LoaderCap*`、`LoaderDeclAccess/Base`；符号：`SymbolCount/At`、`SymbolTable*`、`LoaderHostBindName`；运行：`LoadModule/RunModule/RunModuleFrom/RunModuleMem`、`Session*`；native：`LoaderNativeCount/Sig/Find/Reset`；诊断：`LastLoaderErrorId` | `RCLibNodeInfo`（name/level/items/depends） |
| `proto_rcm.h` | 74 | 写：`RcmWrite/WriteWithEmbed/WriteKind`；读：`RcmRead/ReadMem/Peek/ReadMetaText*`；`.rcd`：`RcdGenerate`、`RcdMemberAccess`；封签：`RcmSeal/VerifySeal`、`RcdSealFile`；内嵌：`RcmExtractEmbed` | `RCProtoRcmInfo` |
| `proto_coreabi.h` | 183 | 建表原语：`RCB_Namespace/Type/Object/Function/Constant/VariableBuild` | `RCSpecHeader`、`RCTypeSpec`、`RCObjectSpec`、`RCFunctionSpec`、`RCConstantSpec`、`RCVariableSpec`、`RCNamespaceSpec` 等（A2 起为**内部**实现） |
| `proto_msg.h` | 393 | `MsgCanon`、`MsgArgCount`、`MsgArgCopy`、`MsgFormat`、`MsgRender`、`MsgTableCount/At`；`RC_E_*` / `RC_RT_*` 编号（1000 起，共 212 条） | — |
| `proto_langpack.h` | 45 | `LangPackLoad/Free/Id/Word/IsAlias/WordCount/CaseSensitive/WidthInsensitive/Normalize/Validate/Find` | `RCLangPack`（不透明） |
| `proto_err.h` | 25 | `ErrSet/Set3/Reset/Id/Argc/Arg/Text`（线程级错误三元组） | — |
| `proto_builder.h` | 50 | `BuilderNew/Free/Count/Failed/ItemAt`；`HashInit/Bytes/U32/U64/Str/Final`；`ComputeFingerprints`；`RegistryReset/Add/Find/Count` | `RCItem`、`RCHashState` |
| `proto_native.h` | 55 | `RCNative_Call`（汇编实现） | `RCNativeKind`、`RCNativeVal`、`RCNativeRec/Field`、`RCNativeSig` |
| `proto_native_marshal.h` | 93 | `RCNativeMarshal_To/From` + 5 个错误分类码 | 复用 `RCNativeRec/Field` |

- 公开面只有 `sdk/rccore.h`（2,463 行）、`sdk/rcbinary.h`（113 行：`RCSlot` 不透明、`RCInvoke`、`RCCoreHost` **17 条**、`RC_VALUE_*`）、`sdk/rclib_v3_impl.h`（126 行）。错误编号在 `src/proto_msg.h`，**不导出**给宿主。
- `proto_*.h` 不是稳定 ABI：`verify.sh:10494` 等冻结的是 `sdk/` 头的 sha256，`src/proto_*.h` 的布局类断言只出现在 `compile_main`/探针里。

## 3. `build.sh`（327 行）

- **目标**：`foundation cpp loader vm abi compile probe rcm fuzz module v3ex all`（`:307-319`），缺省 `all`（`:36`）。`all` 实际只跑 5 个（`:319`），见 §0.7。
- **产物**（34 个不同产物、46 处 `-o build/…`）：`rccore.dll` + `librccore.dll.a`（`:47-51`，12 个 TU、`-DRC_BUILD_CORE`、`-s -shared`）；`rcselftest.exe`；`cpp_probe.exe`；`rcstamp.exe`；`rcloader.exe`；`RunCodeCore.exe`；`RunCodeScript.exe`；`RunCodeCLI.exe`；`rcbase.dll`/`rcsample.dll`（两遍构建 + `rcstamp_gen.h` 依赖锁）；`state_lib.dll`/`ui.dll`/`cyca/cycb/verq`；`compiler_selftest.exe`；`rcm_selftest.exe`；`fuzz_rcm/rcs/front/abi.exe`；`a1_probe/a2_probe/msgprobe/vm_selftest`；`v3ex.dll` + `wp52_probe.exe`。
- **编译选项**：`CFLAGS="-std=c11 -O2 -Wall -Wextra -I sdk -I src"`（`:20`）；C++ 探针 `g++ -std=c++17`（`:60`）；v3 作者面 `-std=c11 -I sdk/author`（`:292`）；核心 `-DRC_BUILD_CORE`（`:24`）；库 `-DRC_BUILD_LIB`。
- **缓存**：`build/verify_cache.sh`（260 行）按目标回放上次日志与产物（`build.sh:304-326`）；`--no-cache` / `RC_NOCACHE=1` 关。
- **平台假设**：Windows x64 单平台。`<windows.h>`（`rc_loader.c:20`、`rcstamp.c:42`、`cli_main.c:29`）、`LoadLibraryA/GetTempPathA/CopyFileA/DeleteFileA`；`rc_native.S` 只实现 Win64 MS ABI（文件头明写「不支持 32 位 / 可变参数」）；产物 `.dll`/`.exe`；工具链固定 w64devkit GCC 16.2.0（`:9-11`）；脚本是 MSYS bash（`verify.sh` 用 `pwd -W`、`tasklist/taskkill`）。仓库**无 Makefile / CMakeLists**。
- **测试源实际位置**：fuzz 与探针源码在 `build/*.c`（88 个），由 `verify.sh` 现场生成/编译；`build/` 已被 526 MB 产物与日志占满，不能当作可重放源码目录。

## 4. `verify.sh`（14,310 行 / 988,190 B）

### 4.1 形状与断言分布

- 阶段注册表唯一来源 `PHASES`（`:124`）：**88 个阶段**；块数 90（wp38/wp39 各被拆成两块）。9 个 build 目标 `ALL`（`:121`）。全量计数 `RC_FULL_TOTAL=3551`（`:131`），实跑末值写 `build/.wp40_full_total`（当前 3551）。
- 9 个 build 目标按日志 `grep -c '^  ok'`：foundation 20、cpp 11、loader 114、vm 24、abi 103、**compile 451**、rcm 70、module 24、fuzz 0 = **817**。
- 88 个阶段按最近日志计数（只列 ≥45 的）：`wp16 160`、`g5 89`、`g6 74`、`wp9a 67`、`p7run 65`、`g9b 65`、`rcsamples 62`、`wp6 61`、`g9a 57`、`wp5 56`、`g8/wp8 52`、`wp57 50`、`wp7a 48`、`p6/p6b 46`、`y8 45`；其余 71 个≤42（`wp23b 4`、`wp25 0`、`wp27 9`、`d3path 9`、`example 9`）。
- 分组合计（按日志）：非 wp 阶段（P/G/A/B/C/D/E/Y + rcsamples）**1,285**；wp 施工包 **1,589**；9 目标 **817**；合计 **3,691**。
- **口径裂缝**：`3,691 ≠ 3,551`（差 140）。阶段日志与各 `*_ok` 累加器并非一一对应（部分日志被多阶段共用/含复用行），所以总数只能以手写常量与 `.wp40_full_total` 为准——**无法由 `build/` 产物复算**。重构验收若要求「总数相等」，得先修这条自述链。

### 4.2 断言分类（静态计数，块内统计）

| 类别 | 规模证据 | 代表例子 |
|---|---|---|
| **A. 行为基线**（跑 `.rc`/`.rcm`、比 stdout/rc） | `RunCodeCore.exe run` 176 处、`build` 69 处；`gcc` 98 处（探针） | `verify.sh:593` `sizeof(int*) == 8`；`:1506` `print((((1+2)*3+4)*5+6)) = 71`；`:1361` `exit(1.5)` 必须报 `expected int, got double` |
| **B. 文本计数锚**（`grep -c` 等于常数） | 块内 **889** 处 `grep -c` | `:5643` `add_const` 检查点 = **71**；`:8447` 错误码表 = **212**（8 处重复）；`:7797` `parse_error_text` 20 条；`:7801` 跨行调用 32 处；`:5597` `rcm_write` 90/91 行；`:4819` demo「条目 16，声明 89 行」 |
| **C. 冻结哈希** | `sha256sum` 31 处 / **12 个阶段**（wp15/21/23b–f/24/27/28/31/45） | `:9598` `examples/lib-author/spec_reference.txt`；`:13803` 五个 `sdk/` 头一次性冻结；`:10494` 同一文件的第二处锚；`:4807-4811` demo 三指纹（布局/库/声明） |
| **D. 布局/ABI 锚** | 块内 `sizeof(` **180** 处 | `:13743` `sizeof(RCCoreHost)=8+17*8=144`；`:13758` 17 个函数指针**名字与顺序**逐项固定；`:3425` `0x09` 段定长 `8+2×144+4=300` 字节；`:10804` C 侧 `size=12 offset=0,4,8` |
| **E. 槽模型耦合** | `RCSlot` 33 处、`RCSlot* self` 宿主桩 17 个、7 个生成探针 include `proto_vm.h` | `:9484` 禁止 `RCSlot* globals[固定]`（反向锚）；`:2559` 悬垂引用按**代际**判；`p1` 段 `sizeof(T*)==8`；`rc_vm.c:4355` 指针必须落在槽步长上 |
| **F. 旧 ABI 已删除的断言** | `:13712` 旧名 `RCHostV1/RC_HOST_V1` 在 src/sdk/examples/build 命中 **0 文件**；`:14107` 错误码表 212（零新增） | 保护「不退回旧实现」，重构时不能顺手恢复旧名 |

### 4.3 门禁结构本身的风险

- **阶段间共享日志**：`VERIFY_PHASE_LOGS`（`:203`）一次列 90 个名字，开跑先 `rm -f build/<名>.log`（`:212`）；并发跑两个实例会互删日志（项目记忆已记录假红）。审计期间读到 29 个历史 `FAIL` 日志（`build/_p1_*`、`build/wp43.log` 等，均为旧包遗留，非当前阶段）。
- **探针不是仓库源**：30 个 `build/*.c` 由 `verify.sh` heredoc 现场落盘，`src/` 里看不到；C++ 重写若换仓库布局，这些探针要先迁进 `tests/`。
- **首尾自洽性**：`RC_FULL_TOTAL`（`:131`）与 `build/.wp40_full_total` 两个来源，子集跑优先读文件（`:14310` 附近）；README 历史记录从 3,497→3,610 又回落到 3,551，账面数字不是单调可信。

## 5. 可复用资产：能移植 vs 必须重写

| 资产 | 位置/规模 | 判定 | 理由 |
|---|---|---|---|
| 词法 + 语言包归一化 | `rc_compiler.c:24-1684`（约 1,660 行）、`:153` 关键字表、`:376` `lex_next`、`:219` `kw_lookup` | **可移植**（表驱动 + 回调） | 纯字节扫描，只依赖 `RCLangPack`；`kw_lookup` 已把 canonical/别名/大小写/全角折叠收敛到一处 |
| 递归下降语法 + 影子类型栈 | `:1685-2452`、`:8099-15218`（约 7,000 行） | **半可移植** | 语法骨架可留；但 `parse_*` 与 `emit_*` 交织（39 个 `parse_*`、67 个 `emit_*`），直接搬会把槽号写死。建议改为 AST→IR 两段 |
| 类型签名 | `RCTypeSig`（`proto_compiler.h:51`）、`TypeSigText/Parse`（`rc_compiler.c:18332`）、`TypeSigSize`（`:18576`） | **可移植** | 纯数据 + 纯函数；`suf[]` 后缀模型（PTR/ARR/REF）与槽无关。注意 `XT_*` 里混了槽宽语义 |
| 重载决议 | `conv_rank`（`:2477`）、`ranks_better`（`:2572`） | **可移植** | 四类调用共用一份档位（Identity>Widening>Slicing），是干净的算法 |
| 布局推算 | 6 条路径（§0.4） | **必须先合并再移植** | 现在是「同口径多实现」，C++ 版继续复制必漂移；建议一个 `LayoutEngine` + 冻结用例表 |
| 错误表 | `rc_msg.c:18` 起 212 条、`proto_msg.h` 编号 | **可移植**（数据） | canonical 模板 + argc 是纯数据；但 212 是 8 处计数锚，改条目数要同步门禁 |
| 树协议解析/回吐 | `rc_abi.c:849-2300`（`ORD_*` + `walk_*`）、`:2818` `spec_parse`、`:4334` `SpecText` | **最值得直接复用**（约 2,600 行） | 纯文本→结构，无槽依赖；且是库 ABI 的唯一入口，C++ 版可原样保留为 `AbiParser` |
| native marshal | `rc_native_marshal.c` 237 行 | **可移植**（薄层） | 只经 `RCProto_Slot*` 访问器，不碰 `RCSlot` 布局；换值模型时只需重接访问器 |
| Win64 分发器 | `rc_native.S` 370 行 | **保留或重写二选一** | 汇编依赖 MS ABI 与寄存器布局；若 C++ 版保留 C ABI 边界可原样链接，否则重写 |
| `.rcm` 编解码 | `rc_rcm.c` 3,266 行、9 段（`:49-59`） | **格式可移植，实现重写** | 段表/头/定长记录被 `:3425` 等锚死；C++ 版要么逐字节兼容，要么整体升 `format_ver` 并重冻门禁 |
| 装载器 | `rc_loader.c` 3,294 行 | **逻辑可移植** | 四阶段/拓扑/符号表/L2 副本与值模型无关；`LoadLibrary` 平台层可保留 |
| VM + 槽池 | `rc_vm.c` 4,370 行、`vm_exec` 1,204 行 | **必须重写** | `RCSlot` 80 B、代际、地址=槽地址、`OP_*` 97 个 case；这是「C++ 值语义」要替换的核心 |
| 测试基线 | `compile_main.c` 451 条 + `verify.sh` 行为段 | **可迁移**（断言） | stdout/rc 型断言与实现无关；`RCSlot` 探针与布局 `sizeof` 锚需重写或降级为「语义等价」判据 |

## 6. 代码规模与风险

### 6.1 最大的 5 个文件

| 排名 | 文件 | 字节 | 行 | 占核心字节 |
|---|---|---:|---:|---:|
| 1 | `rc_compiler.c` | 1,002,623 | 18,609 | 53.6% |
| 2 | `rc_abi.c` | 243,307 | 5,500 | 13.0% |
| 3 | `rc_vm.c` | 206,029 | 4,370 | 11.0% |
| 4 | `rc_rcm.c` | 160,380 | 3,266 | 8.6% |
| 5 | `compile_main.c` | 160,066 | 3,148 | 8.6% |

（第 6 名 `rc_loader.c` 156,184 B / 3,294 行。）

### 6.2 最长函数（`awk` 以「列 0 函数头→下一个列 0 函数头」粗估）

| 函数 | 起行 | 估计行数 | 备注 |
|---|---:|---:|---|
| `parse_unary` | `rc_compiler.c:8099` | 2,526 | 一元/后缀/调用/成员/指针全在一个函数，重构第一优先 |
| `parse_stmt` | `rc_compiler.c:12838` | 1,910 | 语句分派 + 声明 + 控制流 |
| `vm_exec` | `rc_vm.c:3011` | 1,204 | 97 个 `case OP_` 的主循环 |
| `compile_impl` | `rc_compiler.c:17404` | 781 | 编译入口/收尾 |
| `lex_next` | `rc_compiler.c:376` | 532 | 词法主循环 |
| `rcm_write_impl_k` | `rc_rcm.c:1134` | 514 | 9 段落盘唯一出口 |

### 6.3 重复模式（粗估）

- **布局** 6 条路径（§0.4）；**记录字段解析** `parse_field_path`/`parse_gen_path`/`parse_addr_path` 三套相近递归（`:6134/:6264/:7661`）。
- **左值**：`parse_lvalue`（`:11313`）与 `parse_lvalue_prefix`（`:7076`）并存，`wp37` 才把 16 处 `assign_opcode` 收到 `lv_take_assign`（`verify.sh:12922` 断言残留 0）。
- **错误发射**：`parse_error_text` 45 个调用点（`verify.sh:7797` 只锁 20 条「进表」+32 条跨行）；`RCProto_MsgFormat` 在编译器 54 处。
- **`emit` 直写**：415 处、52 种 opcode；同一 VM 语义在 `rc_vm.c` 与 `compile_main.c`/`vm_main.c`（各自定义 `OP_*_` 宏，`vm_main.c:26` 起）三处各写一遍。

### 6.4 Top3 风险（给重构排期）

1. **值模型/指针语义（最高）**：`RCSlot` 80 B + 地址即槽地址 + `gen` 代际（`rc_vm.c:28`、`:4355`）+ 方法接收者按引用（`OP_CALLMETHOD`/`OP_CALLEXT_SELF`）共同定义 `&x`、引用、`p[i]`、悬垂/越界诊断。改表示会连带 p1/p5/g2/g5/g6/wp7c/wp12c/wp14/wp29/wp38 等阶段与 17 个 C 探针；必须先定「C++ 值类型 ⇄ 槽地址」适配层，或明确接受语言语义变更。
2. **字节码双重定义**：编译器 415 处裸 hex、52 种 opcode，VM 私有枚举 70 项、97 个 `case`，无共享头（`grep` = 0）。任何 C++ VM 重写都会同时改两侧；建议第一步抽 `opcodes.h`（生成式）+ 一条「编译器产出的 opcode 集合 ⊆ VM 分派集合」的静态校验。
3. **门禁的文本/哈希锚会淹没真回归**：889 处 `grep -c`、31 处 `sha256sum`、180 处 `sizeof(`、212 条错误码、90/91 行、16/89 行、3,551 总数。C++ 重构几乎必然让几十条计数类断言变红；若不分「行为判据 / 实现快照」，团队会把真实语义回归当成锚点噪声跳过（或反过来为保锚点而保留旧实现）。建议在动工前给 88 个阶段标注 A–F 类（本文 §4.2 可直接作为初始表），并把 C/D/E 类改写成「语义等价」判据。

---

**证据复现命令**（均为只读）：

```bash
cd "D:/NanYu/Desktop/RunCode 完整设计稿/Core"
wc -l src/*.c src/*.h src/*.cpp src/*.S | tail -1
find src -maxdepth 1 -type f -printf '%s %p\n' | sort -rn | head
grep -c '^_want [a-z0-9]* && {' verify.sh          # 90 块
grep -oE 'emit\(P->prog, 0x[0-9A-Fa-f]{2}' src/rc_compiler.c | wc -l   # 415
grep -c '^    { RC_' src/rc_msg.c                       # 212
grep -c 'grep -c' verify.sh                             # 889
grep -c 'sha256sum' verify.sh                           # 31
```
