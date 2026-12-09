# D32 Debugger 线程调试

> **状态**：设计基线 v1.0（2026-12-09）——all-stop + 可配置 suspend policy；**未实现**
> **范围**：RC Debugger 对多线程 `.rcs` 的停止、单步、继续、线程切换、冻结。
> **上游**：D01 产品族、D04 执行模型、D08 调试 API、D12 库线程、D31 DEBUG 段。
> **性质**：线程调试语义；不定义 UI 细节。

---

## 1. 参考

| 来源 | 模型 |
|---|---|
| GDB | 默认 all-stop；可选 non-stop；`scheduler-locking off/on/step` |
| Visual Studio | 断点默认 Break All；Threads/Parallel Stacks；Freeze/Thaw |
| WinDbg | 断点默认全停；`~f` 冻结、`~u` 解冻 |
| Java JDI | 每个 EventRequest 可设 `SUSPEND_ALL` / `SUSPEND_EVENT_THREAD` / `SUSPEND_NONE` |
| 易语言 | 解释器 checkpoint；任一线程断点 → 全进程暂停；单步只推进当前线程 |

```text
主流默认 = all-stop
可配置 = 单线程停
辅助 = freeze/thaw
```

参考链接：

- [GDB All-Stop](https://sourceware.org/gdb/current/onlinedocs/gdb.html/All_002dStop-Mode.html)
- [GDB Non-Stop](https://sourceware.org/gdb/current/onlinedocs/gdb.html/Non_002dStop-Mode.html)
- [Visual Studio Parallel Stacks](https://learn.microsoft.com/en-us/visualstudio/debugger/using-the-parallel-stacks-window?view=vs-2022)
- [WinDbg ~f](https://learn.microsoft.com/en-us/windows-hardware/drivers/debuggercmds/-f--freeze-thread-)
- [JDI EventRequest](https://docs.oracle.com/javase/8/docs/jdk/api/jpda/jdi/com/sun/jdi/request/EventRequest.html)

---

## 2. RC 约束

```text
Runner 不创建线程
任意 OS 线程可 RCContextInvoke
没有 OS 线程句柄
不能 SuspendThread
```

```text
Debugger 只能看到“活动 Invoke”
停止只能在 RC 语句边界 safepoint
```

```text
线程可能在 native 库中
不能立即停
```

```text
Program 属于 Context
Debugger 以 Program 为 attach 句柄
线程表属于 Context
```

---

## 3. 默认模型

```text
默认 all-stop
```

```text
断点/异常/暂停
→ 命中线程在 safepoint 停
→ 其他活动 Invoke 在各自 safepoint 停
→ Debugger 收到 ALL_STOP
```

```text
continue
→ 恢复所有非 FROZEN 线程
```

```text
理由：
  状态一致
  与 GDB/VS/WinDbg 默认一致
  实现简单
```

---

## 4. Suspend policy

```text
ALL
EVENT_THREAD
```

```text
默认 ALL
```

```text
EVENT_THREAD：
  只有事件线程停
  其他线程继续
```

```text
NONE 不提供
Debugger 无法消费无暂停事件
```

```text
policy 可按事件请求设置：
  breakpoint
  step
  exception
  pause
```

```text
EVENT_THREAD 为 Phase 3
首版只实现 ALL
```

---

## 5. 线程状态

```text
RUNNING
STOPPED
STEPPING
FROZEN
NATIVE
WAITING
EXITED
```

```text
NATIVE：
  正在 native 库中
  不能立即停
  回到 RC safepoint 后才响应 stop
```

```text
WAITING：
  在库同步原语/系统调用中等待
  同 NATIVE 处理
```

---

## 6. 线程表

```text
debug_thread_id
state
current_frame
last_safepoint
native_depth
frozen
stop_reason
```

```text
debug_thread_id 是 Debugger 句柄
不是 OS 线程 ID
```

```text
同一 OS 线程多次 Invoke
同一次 Invoke 内 id 稳定
```

---

## 7. Safepoint

```text
每个语句边界
```

```text
检查：
  stop_epoch
  breakpoint
  step
  pause
  frozen
  interrupt
```

```text
native 返回后
先过 safepoint
再执行下一条 RC 语句
```

```text
release 构建无 debug_check
零开销
```

---

## 8. all-stop 流程

```text
1. Thread A 命中断点
2. Runner 设置全局 stop_epoch
3. Thread A 进入 STOPPED
4. 其他活动 Invoke 在下一个 safepoint 进入 STOPPED
5. NATIVE/WAITING 线程标记，不阻塞等待
6. Debugger 收到 ALL_STOP
7. UI 显示线程表/当前线程/栈
```

```text
不无限等待 native 线程
```

```text
超时后返回：
  stopped[]
  native[]
```

---

## 9. continue

```text
清除 stop_epoch
恢复所有 RUNNING 且非 FROZEN 线程
FROZEN 保持 STOPPED
```

```text
当前线程选择不影响恢复集合
```

---

## 10. step

```text
scheduler-locking：
  off
  on
  step
```

```text
默认 step
```

```text
step into：
  当前线程到下一个语句边界
  其他线程保持 STOPPED
```

```text
step over：
  当前帧内下一个语句边界
```

```text
step out：
  返回地址/调用者下一语句临时停点
```

```text
step 期间其他线程不运行
避免断点焦点漂移
```

---

## 11. pause

```text
pause = Context 级 stop 请求
```

```text
所有活动 Invoke 在 safepoint 停
native 线程标记
超时返回状态
```

```text
不调用 SuspendThread
不强制杀线程
```

---

## 12. freeze/thaw

```text
RCDebugThreadFreeze(thread)
RCDebugThreadThaw(thread)
```

```text
FROZEN：
  不参与 continue
  保持 STOPPED
```

```text
Phase 2
首版可不做
```

---

## 13. Detach

```text
Detach 前：
  清除断点/step/pause/freeze
  恢复所有线程
```

```text
有活动 Invoke：
  先 stop，再 detach
```

```text
Detach 后：
  Program 继续运行
  Debugger 不再收事件
```

---

## 14. API

```text
RCDebugSetSuspendPolicy(ctx, policy)
RCDebugSetSchedulerLocking(ctx, mode)
RCDebugGetThreads(ctx, out)
RCDebugSetCurrentThread(ctx, thread_id)
RCDebugThreadFreeze(ctx, thread_id)
RCDebugThreadThaw(ctx, thread_id)
RCDebugPause(ctx)
RCDebugContinue(ctx)
```

```text
现有 API 保留：
  RCDebugAttach
  RCDebugDetach
  RCDebugSetBreakpoint
  RCDebugClearBreakpoint
  RCDebugSetStep
  RCDebugWaitEvent
  RCDebugGetFrames
  RCDebugGetLocal
```

事件增加：

```text
thread_id
thread_state
suspend_policy
native_depth
stop_reason
```

---

## 15. 默认值

```text
breakpoint：ALL
exception：ALL
pause：ALL
step：ALL + scheduler-locking=step
continue：恢复所有非 FROZEN
```

---

## 16. UI

```text
Threads 面板：
  ID / 状态 / 当前函数 / 源位置 / native 深度
```

```text
Parallel Stacks：
  所有线程调用栈
```

```text
当前线程切换
只改变查看上下文
不改变其他线程状态
```

---

## 17. 错误

```text
RC_E_DEBUG_BUSY
RC_E_DEBUG_NATIVE_UNRESPONSIVE
RC_E_DEBUG_THREAD_GONE
RC_E_DEBUG_POLICY
RC_E_NO_DEBUG_INFO
```

---

## 18. 分阶段

```text
Phase 1：all-stop + 线程表 + 当前线程
Phase 2：freeze/thaw
Phase 3：EVENT_THREAD
Phase 4：non-stop
```

```text
首版不做 non-stop
```

---

## 19. 非目标

```text
不直接 SuspendThread
不提供 OS 线程句柄
不做 stop-the-world 强制抢占
不保证 native 线程立即停
```

---

## 20. 结论

```text
默认 all-stop
每事件可配 ALL/EVENT_THREAD
线程表 + safepoint
native 线程标记不可立即停
step 用 scheduler-locking
freeze/thaw 分阶段
```
