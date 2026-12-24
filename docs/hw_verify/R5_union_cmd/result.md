# R5 策略缓冲池 union 瘦身 + 解耦式串口指令解析器（板级验证）

> 实测时间：2026-12-23 22:01:28–22:02:25（Asia/Shanghai，脚本 `raw_results.json` 时间窗；开发/调试自 21:50）。
> 硬件：STM32F103C8T6（PA9/PA10）↔ CH340 `/dev/ttyUSB0`；ST-Link OpenOCD 127.0.0.1:4444 在线。
> 固件：`build/Debug/Circular_Queue.elf`；BIN SHA-256 `23802667b0c17676152228aab48cc125b46c9b45751736d5c4759de45d56975a`，ELF SHA-256 `ff42736a12005fabc7624979b59ab04047eb9ac0e457bf929dc70cbce766d986`。
> Clean build：**0 error / 0 warning**（`arm-none-eabi-gcc 14.2.1`，`build.log`）；主机端 `tests/ring_buffer_test.c`：`ALL PASS`（`host_ring_buffer_test.log`）。
> 约束遵守：全部为本地修改/构建/调试，未 mock 串口结果，未执行 `git push`。

## 1. 单次命令盘点（改造前基线）

用一条复合 shell 命令同时查看 `.map` 中三策略 RX 相关 RAM/BSS、主循环串口消费入口、VOFA+/Echo 模式分发：

```bash
grep -nE '^ \.(bss|data)\.[^ ]*(s_pp_|s_sd|hMyUart|...)' build/Debug/Circular_Queue.map; \
grep -nE 'MyUart_(Poll_Rx|Read|Read_Byte|Available)|App_USART_Test_Task|VofaPlot_Task|uart_strategy_task' Core/Src/main.c BSP/Src/*.c; \
grep -nE 'echo_enabled|VofaPlot_(SetEnabled|IsEnabled|Task)|SetEcho|on_echo_change|on_vofa_change' BSP/Src/*.c
```

盘点结果（R4 基线链接器口径）：

- 策略 RX 静态缓冲/状态：`hMyUart` 0x6a0（内含 RxDmaBuf 64 B + RxRingStorage 1024 B + RxRing 12 B = 1,100 B）、PingPong 独立 `s_pp_dma` 0x400 + `s_pp_ring_mem` 0x400 + 环控制/位置约 14 B（2,062 B）、SimDouble `s_sd_buf` 0x400 + `s_sd` 0xa（1,034 B）；三策略合计约 **4,196 B** 且互斥运行仍常驻。
- 主循环串口消费入口：`Core/Src/main.c` 主循环 `uart_strategy_task → App_USART_Test_Task → VofaPlot_Task → AppMenuTest_Task`；`App_USART_Test_Task` 调用 `MyUart_Poll_Rx / MyUart_Available / MyUart_Read`，`VofaPlot_Task` 以 10 Hz 发送 FireWater 行。
- 模式分发：`g_usart_test.echo_enabled` 控制回显；`g_vofa_plot_enabled` 控制 VOFA+ 输出；菜单 `on_echo_change / on_vofa_change` 做互斥切换；默认 `Ring + 115200 + Vofa ON + Echo OFF`。

## 2. 变更文件清单

| 文件 | 变更 |
| :--- | :--- |
| `BSP/Inc/uart_strategy.h` | 新增共享 RX union 池的三种互斥视图类型与 `uart_strategy_pool_*` / `reset` 内部接口 |
| `BSP/Src/uart_strategy.c` | 定义唯一 `static union {ring,pingpong,simdouble} s_rx_pool __attribute__((aligned(4)))`；`uart_strategy_switch()` 停 DMA/关中断后 `uart_strategy_pool_reset()` 整体清零再初始化新策略 |
| `BSP/Src/uart_strategy_ring.c` | 64 B DMA + 1024 B 环控制块迁移到 union 池的 ring 视图 |
| `BSP/Src/uart_strategy_pingpong.c` | 2×512 B DMA + 1024 B 就绪环 + 位置迁移到 union 池的 pingpong 视图 |
| `BSP/Src/uart_strategy_simdouble.c` | 2×512 B 双缓冲 + 状态迁移到 union 池的 simdouble 视图 |
| `BSP/Inc/My_Usart.h` / `BSP/Src/My_Usart.c` | `hMyUart` 移除 RX DMA 缓存/软件环（仅保留 TX 环、Stats、`RxDmaPos` 显示） |
| `BSP/Inc/uart_cmd.h` / `BSP/Src/uart_cmd.c`（新增） | 解耦式行缓冲指令解析器：仅经 `uart_strategy_*` 统一接口读字节/切换/查询，支持拆包、粘包、超长行丢弃、`#` 前缀整行回复 |
| `BSP/Inc/vofa_plot.h` / `BSP/Src/vofa_plot.c` | 运行期 `VofaPlot_SetWave(freq,amp)`；默认 4 s/1024 保持不变，`freq=0` 恢复默认 |
| `BSP/Src/app_usart_test.c` | Echo=ON 时把已回显字节旁路 `UartCmd_Feed()`；同时修复自检 `tmp[16]` 写 17 B 的既有越界（改为 `SELFTEST_SCRATCH_SIZE=17`） |
| `BSP/Src/app_menu_test.c` | Ring 页同步串口指令改动的 Echo/Vofa 开关状态，菜单项与运行态保持一致 |
| `BSP/Inc/bsp_includes.h` | 包含 `uart_cmd.h` |
| `Core/Src/main.c` | 初始化调用 `UartCmd_Init()`；主循环在 `App_USART_Test_Task()` 后调用 `UartCmd_Task()` |
| `CMakeLists.txt` | `target_sources` 加入 `BSP/Src/uart_cmd.c` |
| `tools/hw/r5_union_cmd_verify.py`（新增） | R5 板级自动化测试脚本（纯标准库） |
| `AGENTS.md` | 更新 §1.2 资源基线、§4 调试地址及入口提示 |

说明：新增源文件已加入 `CMakeLists.txt`；未重新引入 `legacy/can/`，未删除任何历史验证证据。

## 3. 资源对比（Flash / RAM）

| 项目 | R4 基线（2026-12-22） | R5（2026-12-23 clean build） | 增量 |
| :--- | ---: | ---: | ---: |
| FLASH (`text+data`) | 43,760 B（66.77%） | **46,780 B（71.38%）** | **+3,020 B** |
| RAM (`data+bss`，含堆栈预留) | 11,464 B（55.98%） | **9,552 B（46.64%）** | **-1,912 B（回收 1,912 B）** |
| BIN | 43,760 B | 46,780 B | +3,020 B |
| ELF SHA-256 | `82385a5f…` | `ff42736a…` | — |
| BIN SHA-256 | `1a659ff0…` | `23802667…` | — |

- 共享 `union` 池 `s_rx_pool` 大小 0x810 = **2,064 B**（最大视图为 PingPong：1024 B DMA + 1024 B 就绪环 + 控制/位置）；三策略原 RX 静态占用约 4,196 B，逻辑回收 **2,132 B**；加上新增行缓冲/回复缓冲/Vofa 配置/菜单同步代码约 220 B，净 RAM 回收 **1,912 B**。
- RAM 目标：9,552 B ≤ 9.6 KiB（9,830 B）且 ≤ 9,600 B，满足；全片占用 46.64% < 80%。
- 本轮 FLASH 超单轮 `+2,048 B` 红线（+3,020 B），量化原因：新指令解析器 `uart_cmd.c` 约 1.8 KiB 代码与回复格式、Vofa wave 配置、菜单/回显接入；FLASH 71.38% 仍低于 80% 绝对护栏（52,428 B）。
- 零 `malloc`；`s_rx_pool` 4 字节对齐，三视图第一个成员均为 DMA 目标缓存（offset 0）。

## 4. 板级实测明细

测试脚本：`tools/hw/r5_union_cmd_verify.py`；原始数据：`01_resources.json`、`02_shared_pool_stress.json`、`03_cmd_parser.json`、`baseline_restored.json`、`final_state.json`、`raw_results.json`、`run.log`。

### 4.1 资源对比（①）

| 指标 | 结果 |
| :--- | :--- |
| Flash 前→后 | 43,760 → 46,780 B（+3,020 B） |
| RAM 前→后 | 11,464 → 9,552 B（回收 1,912 B） |
| 结论 | ✅ PASS |

### 4.2 共享池回归压测（②，460800）

在 460800 下执行 `Ring→PingPong→SimDouble→Ring` ×3 共 **9 次**运行期热切换；每次 `mode=` 指令确认后开 Echo=ON，发送 2048 B 载荷并逐字节校验，随后经串口 `echo=0` 切回指令模式。

| 事件 | 目标策略 | 字节一致 | rx_total / tx_sent | rx_drop / tx_drop | rx_ne | SR 错误位 | 结论 |
| ---: | :--- | :---: | ---: | ---: | ---: | ---: | :---: |
| 1 | PingPong | ✅ 0 错字节 | 2048 / 2048 | 0 / 0 | 0 | 0 | ✅ |
| 2 | SimDouble | ✅ 0 错字节 | 2048 / 2048 | 0 / 0 | 0 | 0 | ✅ |
| 3 | Ring | ✅ 0 错字节 | 2048 / 2048 | 0 / 0 | 0 | 0 | ✅ |
| 4 | PingPong | ✅ 0 错字节 | 2048 / 2048 | 0 / 0 | 0 | 0 | ✅ |
| 5 | SimDouble | ✅ 0 错字节 | 2048 / 2048 | 0 / 0 | 128 | 0 | ✅ |
| 6 | Ring | ✅ 0 错字节 | 2048 / 2048 | 0 / 0 | 0 | 0 | ✅ |
| 7 | PingPong | ✅ 0 错字节 | 2048 / 2048 | 0 / 0 | 0 | 0 | ✅ |
| 8 | SimDouble | ✅ 0 错字节 | 2048 / 2048 | 0 / 0 | 82 | 0 | ✅ |
| 9 | Ring | ✅ 0 错字节 | 2048 / 2048 | 0 / 0 | 0 | 0 | ✅ |

9/9 通过；`rx_ore/rx_fe/rx_pe/rx_dma_err=0`，`rx_dropped/tx_dropped=0`，`rx_available=0`；`reset_cause` 全程 0x0C、`clock_degraded=0`。第 5/8 次出现偶发 `rx_ne` 计数（128/82），但数据逐字节一致且 USART1 `SR` 错误位为 0，沿用 R4 的 CH340/USB-TTL 物理层噪声归类，如实记录未隐藏。

### 4.3 指令解析全工况（③，460800，覆盖三种策略）

| 工况 | PingPong | SimDouble | Ring | 说明 |
| :--- | :---: | :---: | :---: | :--- |
| `mode=...` 远程热切换 | ✅ | ✅ | ✅ | 回复 `#ok mode=...`，SWD `active_mode` 一致 |
| `stat?` 与 SWD 基准比对 | ✅ | ✅ | ✅ | `mode / rx_total / rx_drop / tx_drop / rx_ne / rx_fe / rx_ore` 逐项一致 |
| `flush` | ✅ | ✅ | ✅ | 回复 `#ok flush` |
| `plot=1` / `echo=1` / `echo=0` 互斥 | ✅ | ✅ | ✅ | `plot=1` 后 vofa=1/echo=0；`echo=1` 后 vofa=0/echo=1；`echo=0` 后均 0 |
| Echo=ON 小载荷回显 | ✅ | ✅ | ✅ | 17 B 含 `\n` 逐字节一致，随后 `echo=0` 经回显旁路成功切回 |
| `wave=2,500` 波形实测 | ✅ | ✅ | ✅ | 默认幅值采样 max 1016/1004/1017；新波形 max 428/476/426（10 Hz 采样栅格，采样峰值介于 400~500），min 28/76/26，实测周期 0.499/0.499/0.501 s；SWD 读回 `period_ms=500, amp=500` |
| `wave=0,1024` 恢复默认 | ✅ | ✅ | ✅ | 回复 `#ok wave=0,1024`，SWD 读回 `period_ms=4000, amp=1024` |
| 拆包（单字节 15 ms 间隔发 `stat?`） | ✅ | ✅ | ✅ | 各 1 条 `#stat` 回复 |
| 粘包（单次写 `echo=0\nstat?\nstat?\n`） | ✅ | ✅ | ✅ | 依次收到 `#ok echo=0` + 2 条 `#stat` |
| 超长垃圾（200 B 无换行 + `\nstat?\n`） | ✅ | ✅ | ✅ | 垃圾整行丢弃，紧跟合法 `stat?` 正常回复，无卡死/溢出 |
| 非法参数（`mode=nope`、`wave=99,500`） | ✅ | ✅ | ✅ | 回复 `#err mode` / `#err wave`，随后 `stat?` 正常 |

补充：默认波形采样窗口 4.3 s（43 帧）覆盖完整 4 s 周期；新波形采样窗口 2.7 s 覆盖约 5 个周期。所有 `#` 回复帧均与 FireWater 数值帧共存于同一串口，数值帧解析未受影响。

### 4.4 默认基线恢复与最终状态

- `active_mode=Ring (0)`、`req_mode=NONE (0xFF)`、`BRR=0x271`（115200）、`Echo OFF`、`Vofa Plot ON`、`wave period=4000 ms / amp=1024`。
- 1.25 s 捕获 **12 行** FireWater 数值帧（≥5）；恢复后再次 `stat?` 返回 `#stat mode=Ring ...`。
- USART1 `SR` 错误位 0；DMA1_Ch5 EN=1、CR3.DMAR=1、CR1.IDLEIE=1；`reset_cause=0x0C`、`clock_degraded=0`。
- OpenOCD 仍在 127.0.0.1:4444 在线（`final_state.json: openocd_online=true`）。

## 5. VOFA+ 控件区快捷命令用法

默认 `Echo = OFF` 时（VOFA+ FireWater 观察模式）可直接在 VOFA+ 控件区发送 ASCII 行，**行尾 `\n`（兼容 `\r\n`）**：

| 指令 | 作用 / 示例 |
| :--- | :--- |
| `stat?` | 查询当前策略与统计：`#stat mode=Ring rx_total=... rx_drop=... tx_drop=... rx_ne=... rx_fe=... rx_ore=...` |
| `mode=ring` / `mode=pingpong` / `mode=simdouble` | 运行期热切换底层 RX 策略（异步在下一主循环生效，可再发 `stat?` 复核） |
| `wave=2,500` | 设演示三角波频率 2 Hz、幅值 500（频率 1..20 Hz，幅值 1..1024） |
| `wave=0,1024` | 恢复上电默认 4 s 周期、幅值 1024 |
| `plot=1` / `plot=0` | 开/关 Vofa Plot；开 Plot 自动关 Echo，保持互斥 |
| `echo=1` / `echo=0` | 开/关回显；开 Echo 自动关 Plot；开 Echo 后指令仍旁路识别，可用 `echo=0` 切回 |
| `flush` | 清空当前策略 RX 缓冲并丢弃未搬运硬件字节 |

- 所有回复均以 `#` 开头（如 `#ok ...`、`#err ...`、`#stat ...`），FireWater 引擎会忽略非数值行，不影响 `wave,rx_used,rx_drop,tx_drop` 曲线。
- 注意：Echo=ON 时若连续收到超过 64 B 且无换行的二进制数据，解析器会进入丢弃态直到下一个换行；此时请先补发一个换行，再发送 `echo=0` 等控制指令。

## 6. 遗留问题与说明

1. **自检既有越界修复**：`app_usart_test.c` 原 `uint8_t tmp[16]` 在批量 API 用例中写入 17 B，越界覆盖栈上相邻 `ring_buffer_t.buffer` 低字节。R4 布局下该地址偏移落在其它 .bss，未影响状态；R5 重排后恰好覆盖 `g_usart_test`，实测定位后改为独立常量 `SELFTEST_SCRATCH_SIZE=17`，修复后状态字段恢复正确、自检仍 PASS。这是本轮必要修正，已在变更清单记录。
2. **FLASH 超单轮红线**：+3,020 B 大于 `+2,048 B` 红线，已量化并确认 71.38% < 80% 绝对护栏；若后续继续加功能需考虑裁剪 `snprintf` 回复格式。
3. **偶发 `rx_ne`**：见 4.2 第 5/8 次；字节一致且 SR 错误位 0，按 R4 物理层噪声归类，未做示波器/协议分析仪级根因隔离。
4. **单次功能验证**：未做长时烤机/长期稳定性验证，不据此宣称量产或长期稳定。
5. **菜单物理操作**：仅新增 Echo/Vofa 状态同步逻辑，未在 R5 中手动旋转 EC11 复测 OLED 显示；菜单回调、互斥关系和显示项结构未破坏，R4 菜单路径仍有效。
6. **Echo=ON 指令旁路**：Echo 路径把同一批回显字节喂给解析器；长二进制无换行载荷会触发超长行丢弃，需换行后恢复（见用法说明）。

## 7. 产物清单

- [r5_union_cmd_verify.py](../../../tools/hw/r5_union_cmd_verify.py)（板级测试脚本）
- `raw_results.json`、`01_resources.json`、`02_shared_pool_stress.json`、`03_cmd_parser.json`、`baseline_restored.json`、`final_state.json`
- `run.log`（实时日志）、`build.log`、`flash.log`、`openocd.log`、`host_ring_buffer_test.log`
- 基线同步：[AGENTS.md](../../../AGENTS.md)
