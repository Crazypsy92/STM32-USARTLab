# R7 新增第 4 策略 RxneIdle（无 DMA 纯中断 + IDLE 不定长）与四策略全量对比封板

> 实测时间：2026-12-24 00:09:54–00:11:14（Asia/Shanghai，`run.log` 窗口）。
> 硬件：STM32F103C8T6（PA9/PA10）↔ CH340 `/dev/ttyUSB0`；ST-Link OpenOCD 127.0.0.1:4444 在线。
> 固件：`build/Debug/Circular_Queue.elf`；BIN SHA-256 `888ac180d41ace1ac092c74c8af939e3951b935c9e4256c88668723995a83ca6`，ELF SHA-256 `c3aaa16e91c454b508e86533076ad387b4cfd686b684da077781c3e5015ff3a1`（`flash.log`：program verify **Verified OK**）。
> Clean build：**0 error / 0 warning**（`arm-none-eabi-gcc 14.2.1`，`build.log`）；主机端 `tests/ring_buffer_test.c`：**ALL PASS**（`host_ring_buffer_test.log`）。
> 约束遵守：仅本地修改/构建/烧录/调试，未 mock 串口，未执行 `git push`。
> **诚实口径（必须保留）：SWD 注入 EC11 事件已通过；物理拧动 EC11 与肉眼观感 OLED 需用户桌面手测确认。**
> 环境说明：板级实测前为释放 `/dev/ttyUSB0` 关闭了占用串口的 VOFA+ 桌面进程；最终基线已恢复，VOFA+ GUI 未重新启动。

## 1. 单次命令盘点（改造前 R6 基线）

原始输出见 `00_inventory.txt`。一条复合命令同时盘点：

- 资源：R6 链接器口径 FLASH `49,200 B`（`text 47,440 + data 1,760`）、RAM `9,664 B`（`data 1,760 + bss 7,904`）；BIN/ELF SHA-256 如 R6 记录。
- `uart_strategy.h`：仅 3 态枚举 `RING/PINGPONG/SIMDOUBLE`，`COUNT=3`；共享 `union` 含 Ring/PingPong/SimDouble 三个视图；无 `on_rxne` 回调，`UartBench_Snapshot_t` 末尾为 `reserved`。
- 中断分发：`USART1_IRQHandler → MyUart_USART_IRQHandler` 只处理错误标志、TXE、IDLE；DMA 策略的 RX 增量由 `uart_strategy_poll/on_dma_*` 搬运，尚未有 RXNE 逐字节路径。
- `Run Demo Test`：3 阶段（Ring / PingPong / SimDouble），`APP_MENU_DEMO_STAGES=3`，结果行 `R:OK P:OK S:OK`。
- 另确认：Echo=OFF 时 `UartCmd_Task()` 会持续消费 RX 字节，因此“无消费者”溢出测试不能被指令解析器旁路掉；R7 增加了仅 SWD 可见的 `g_uart_cmd_enabled` 台架暂停位（默认 1，正常固件不暴露串口开关）。

## 2. 变更文件清单

| 文件 | 变更 |
| :--- | :--- |
| `BSP/Inc/uart_strategy.h` | 新增 `UART_BUF_MODE_RXNEIDLE=3`（`COUNT=4`）、`on_rxne` 回调、`uart_strategy_rxne_pool_t` 共享池视图、`uart_strategy_on_rxne()`；`UartBench_Snapshot_t.reserved` 改为 `rx_isr_cnt`（保持 23×uint32=92 B） |
| `BSP/Src/uart_strategy.c` | 共享 `s_rx_pool` union 增加第 4 视图（不加 RAM，仍 0x810 B）；工厂新增 RxneIdle；分发器对 NULL 回调做保护；切换时清零 `rx_isr_cnt`；快照写 `rx_isr_cnt` |
| `BSP/Src/uart_strategy_rxne.c`（新增） | 第 4 策略：完全无 DMA，RXNE 逐字节读 DR 入 1024 B 软环，IDLE 计数 `rx_idle_events`，满则 `rx_dropped`；统计 `rx_isr_cnt`；init 调 `MyUart_RxHwConfigureRxne()`；主循环 `poll` 兜底最多 16 B |
| `BSP/Inc/My_Usart.h` / `BSP/Src/My_Usart.c` | Stats 增加 `rx_isr_cnt`；USART ISR 增加 RXNE 单字节路径（每中断最多 16 B，避免饿死 SysTick/主循环）、错误标志统计与 DR 字节交付；新增 `MyUart_RxHwConfigureRxne()`；shutdown/DMA configure 先关 RXNEIE、清 DMAR、读 SR/DR 清残留，再恢复目标策略 |
| `BSP/Src/uart_cmd.c` / `BSP/Inc/uart_cmd.h` | 串口指令新增 `mode=rxne` → `RxneIdle`；新增仅 SWD 使用的 `g_uart_cmd_enabled`（默认 1，供“无消费者”台架测试暂停解析器） |
| `BSP/Src/vofa_plot.c` / `BSP/Inc/vofa_plot.h` | ch0 波形新增 `RxneIdle = 25% 占空比脉冲波`（Ring 三角 / PingPong 方波 / SimDouble 锯齿 / RxneIdle 脉冲），默认 Ring 行为不变 |
| `BSP/Src/app_menu_test.c` / `BSP/Inc/app_menu_test.h` | `RX Mode` 单击 4 态循环 `Ring→PingPong→SimDouble→RxneIdle`，OLED 简写 `RXNE`；Demo 扩为 4 阶段（约 9.9 s），结果行压缩为 `R:O P:O S:O I:O`（`O=OK/E=FAIL/.=当前/-=未跑`）；阶段 4 为 1 Hz/600 RxneIdle；**Echo 数据流期间暂停监控自动刷新/阻塞刷新，空闲后补刷** |
| `CMakeLists.txt` | `target_sources` 加入 `BSP/Src/uart_strategy_rxne.c` |
| `tools/hw/r7_rxne_bench.py`（新增） | R7 板级自动化脚本（纯标准库，真实串口 + SWD 邮箱/注入事件） |
| `README.md` / `AGENTS.md` / `.gitignore` | 同步四策略对比表、实测数据、指令集、菜单操作说明、R7 基线/调试地址；新增构建产物忽略规则 |
| `docs/hw_verify/R7_rxne_bench/*` | 本报告与原始日志/JSON/帧数据 |

未重新编入 `legacy/can/`；未删除历史验证证据；新增源文件已加入构建。

## 3. Flash / RAM 占用

| 项目 | R6 基线（2026-12-23） | R7（clean build，2026-12-24） | 增量 |
| :--- | ---: | ---: | ---: |
| FLASH (`text+data`) | 49,200 B（75.07%） | **50,664 B（77.31% of 64 KiB）** | **+1,464 B** |
| RAM (`data+bss`) | 9,664 B（47.19%） | **9,672 B（47.23% of 20 KiB）** | **+8 B** |
| BIN | 49,200 B | 50,664 B | +1,464 B |
| BIN SHA-256 | `da0ba7f5…` | `888ac180d41ace1ac092c74c8af939e3951b935c9e4256c88668723995a83ca6` | — |
| ELF SHA-256 | `1c751315…` | `c3aaa16e91c454b508e86533076ad387b4cfd686b684da077781c3e5015ff3a1` | — |

- 硬约束：**50,664 B < 65,536 B（64 KiB）✅**，同时仍低于 80% 护栏 52,428 B（77.31%）✅；RAM 9,672 B < 16,384 B（80%）✅。
- `s_rx_pool` union 仍为 **0x810 = 2,064 B**（RxneIdle 视图仅 `ring_buffer_t` + 1024 B 存储 ≈ 1,030 B，装入最大视图不增加 RAM）。
- +8 B RAM 来自新增 `rx_isr_cnt` 统计字段及对齐；+1,464 B Flash 来自 RxneIdle 策略、ISR RXNE 分发、硬件配置/错误路径、菜单 4 阶段与波形、指令 `mode=rxne`、OLED 刷新让路逻辑。

## 4. 四策略全量横向对比（实测）

测试条件：4096 B 安全载荷（0xC0..0xFF，非 ASCII 指令/FireWater）Echo 逐字节校验；菜单聚焦 Ring Monitor 页（Echo 数据流中 OLED 自动刷新让路）；`rx_drop/tx_drop=0`、`rx_ore=0`、`sr_error_bits=0`；吞吐 = 接收完成字节数 / 首字节发送到最后回显字节时间。

| 策略 | RX 缓冲结构 | DMA / 中断方式 | 115200 吞吐 | 460800 吞吐 | 4096 B 实测 ISR/事件 | 特点与适用场景 |
| :--- | :--- | :--- | ---: | ---: | :--- | :--- |
| **Ring** | 64 B DMA 循环缓存 + 1024 B 软件 RX 环 | `DMA1_Ch5` 循环，HT/TC + USART IDLE；`CR3.DMAR=1`，RXNEIE=0 | **11,508.8 B/s（99.9%）** | **45,639.3 B/s（99.0%）** | IDLE +1/+2；DMA 回卷 +64；RXNE 事件 0 | 默认基线；中断次数低、兼容旧 R1~R3；通用串口接收 |
| **PingPong** | 物理 2×512 B DMA 循环缓存 + 1024 B 就绪环 | `DMA1_Ch5` 循环，HT/TC 半区 + IDLE；`DMAR=1`，RXNEIE=0 | **11,509.7 B/s（99.9%）** | **45,810.8 B/s（99.4%）** | IDLE +1；DMA 回卷 +4；RXNE 事件 0 | 半区批量搬运、中断频率低；适合固定块/半块处理 |
| **SimDouble** | 2×512 B Normal 双缓存（active/ready）+ 状态机 | `DMA1_Ch5` Normal，TC/IDLE 提交并换缓冲；`DMAR=1`，RXNEIE=0 | **10,233.9 B/s（88.8%）** | **40,706.5 B/s（88.3%）** | IDLE +1；DMA 回卷 0；RXNE 事件 0 | 双缓冲教学/对照；只有单个 512 B ready 槽，吞吐最低（约 88%），ready 未取走按块丢新数据 |
| **RxneIdle** | 无 DMA；1024 B 软件 RX 环 | 关闭 DMA；仅 USART RXNE + IDLE；`CR3.DMAR=0`、DMA `EN=0`、RXNEIE=1、IDLEIE=1 | **11,509.6 B/s（99.9%）** | **45,556.9 B/s（98.9%）** | IDLE +1；RXNE 单字节事件 **+4096**（每字节 1 次） | 无 DMA 资源/中断路径，短帧 IDLE 定界直观；ISR 频次高（约 1 次/字节），适合无 DMA 或教学/对照场景 |

补充实测事实（如实记录）：

- 所有 8 组 4096 B Echo 与 12 组临界包 `rx_ore=0`；`rx_dropped=tx_dropped=0`；逐字节一致。
- RxneIdle 115200→460800 吞吐比 **3.96×**，无吞吐拐点；`rx_isr_cnt` 精确等于接收字节数（4096 / 各临界长度）。
- 偶发 `rx_ne`（噪声错误计数）仍出现（如 Ring@115200=16、PingPong@115200=11、SimDouble@460800=22、RxneIdle@115200=18；460800 部分轮次为 0），但数据逐字节一致、USART1 `SR` 错误位为 0，沿用 R4/R5 的 CH340/USB-TTL 物理层噪声归类，未隐藏。
- 开发过程中发现并修复：Ring Monitor 页打开时，软件 I2C OLED 刷新会阻塞主循环，460800 下可能导致 1024 B RX 环或 SimDouble 512 B ready 块被丢弃（曾出现 `rx_dropped=173/512`）。已让 Echo 数据流期间的监控自动刷新让路/延后（输入事件仍可刷新，关闭 Echo 后补刷）；随后在 Ring Monitor 页聚焦条件下重跑全量测试，全部 0 丢弃。

## 5. 板级实测明细（`tools/hw/r7_rxne_bench.py`）

脚本仅通过 SWD 写 `g_uart_strategy_req/cmd` 策略邮箱、写 `g_uart_cmd_enabled` 构造无消费者、写 `s_total_count`/`s_single_click` 注入真实 EC11 菜单输入事件，不写任何结果变量；串口数据全部来自真实 `/dev/ttyUSB0`。原始 JSON/日志均在 `docs/hw_verify/R7_rxne_bench/`。

### 5.1 ① RxneIdle 基础与不定长边界（`01_rxne_basic.json`）

- 115200 / 460800：4096 B Echo 逐字节一致；`rx_isr_cnt=4096`、`rx_dropped=0`、`rx_ore=0`、`rx_idle_events` 增量 1；硬件状态 `DMAR=0 / DMA EN=0 / RXNEIE=1 / IDLEIE=1`。
- 不定长临界包（每长度在两种波特率各 1 次，真实 3 ms 线空闲 gap）：

| 长度 | 115200 结果（exact / idle+ / isr / ore / drop） | 460800 结果（exact / idle+ / isr / ore / drop） |
| ---: | :--- | :--- |
| 1 B | ✅ / +1 / 1 / 0 / 0 | ✅ / +1 / 1 / 0 / 0 |
| 17 B | ✅ / +1 / 17 / 0 / 0 | ✅ / +1 / 17 / 0 / 0 |
| 511 B | ✅ / +1 / 511 / 0 / 0 | ✅ / +1 / 511 / 0 / 0 |
| 1023 B | ✅ / +1 / 1023 / 0 / 0 | ✅ / +1 / 1023 / 0 / 0 |
| 1024 B | ✅ / +1 / 1024 / 0 / 0 | ✅ / +1 / 1024 / 0 / 0 |
| 1025 B | ✅ / +1 / 1025 / 0 / 0 | ✅ / +2 / 1025 / 0 / 0 |

- `rx_ore_any=false`；未出现吞吐拐点；1025 B 在 460800 多一次 IDLE 属帧尾合法事件，数据仍完整。

### 5.2 ② 溢出与恢复（`02_overflow_recovery.json`）

无消费者构造：Echo=OFF、Vofa=OFF、`g_uart_cmd_enabled=0`（SWD），灌入 4096 B 后等待 0.35 s，再 Flush + Clear Stats + 2048 B Echo 恢复。

| 波特率 | 发送 | rx_total 增量 | rx_dropped 增量 | 记账合计 | rx_isr_cnt | rx_ore | Flush 后 available | 恢复 2048 B 结果 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| 115200 | 4096 | 1024 | **3072** | 4096 ✅ | 4096 | 0 | 0 | ✅ exact、wrong=0、drop=0、ore=0 |
| 460800 | 4096 | 1024 | **3072** | 4096 ✅ | 4096 | 0 | 0 | ✅ exact、wrong=0、drop=0、ore=0 |

### 5.3 ③ 跨 DMA/非 DMA 四策略热切换（`03_hot_switch.json`，460800）

3 轮 `Ring → PingPong → SimDouble → RxneIdle → Ring` 共 **12 次切换**（每轮 4 次），每次切换后立即 2048 B Echo：

| 轮 | PingPong | SimDouble | RxneIdle | Ring |
| ---: | :--- | :--- | :--- | :--- |
| 1 | ✅ exact；residual 0；drop 0 | ✅ exact；residual 0；drop 0 | ✅ exact；residual 0；isr=2048 | ✅ exact；residual 0；drop 0 |
| 2 | ✅ exact；residual 0；drop 0 | ✅ exact；residual 0；drop 0 | ✅ exact；residual 0；isr=2048 | ✅ exact；residual 0；drop 0（偶发 ne=47） |
| 3 | ✅ exact；residual 0；drop 0 | ✅ exact；residual 0；drop 0 | ✅ exact；residual 0；isr=2048 | ✅ exact；residual 0；drop 0 |

- 12/12 通过；每次 `2048/2048` 字节、wrong=0、rx/tx_drop=0、ore/fe/pe/dma_err=0；切换后待负载前 `rx_total=rx_available=rx_isr_cnt=0`（零残留）；`reset_cause` 全程 0x0C、`clock_degraded=0`。
- 硬件位验证：DMA 策略 `DMAR=1 / DMA EN=1 / RXNEIE=0 / IDLEIE=1`；RxneIdle `DMAR=0 / DMA EN=0 / RXNEIE=1 / IDLEIE=1`。每行全量字段见 JSON。
- 切换耗时（含 SWD 邮箱轮询等待）约 211.4–212.2 ms，不代表纯硬件切换代码时间。

### 5.4 ④ Run Demo Test 四阶段（`04_demo_run.json`、`04_demo_frames.log`）

通过 SWD 注入真实 EC11 菜单单击启动 `Demo`，串口实抓 VOFA+ FireWater 流（99 帧，10.0 Hz），实测总时长 **9.925 s**：

| 阶段 | 策略 | 配置 | 实抓 ch0 形状 | 实测周期 | 实测峰值 | 结果 |
| ---: | :--- | :--- | :--- | ---: | ---: | :---: |
| 1 | Ring | 1 Hz / 1024 | triangle（三角） | 1.0011 s | 999 | ✅ |
| 2 | PingPong | 2 Hz / 700 | square（方波） | 0.5000 s | 700 | ✅ |
| 3 | SimDouble | 1 Hz / 400 | sawtooth（锯齿） | 1.0000 s | 395 | ✅ |
| 4 | RxneIdle | 1 Hz / 600 | **pulse（25% 脉冲）** | 0.9999 s | 600 | ✅ |

- 阶段顺序 = `[1, 2, 3, 4, 0]`；每阶段 `done_mask` 对应位成功，最终 `done_mask=0x0F`、`fail_mask=0`、`cancelled=0`、`result=2 (PASS)`；全程帧 `rx_drop=tx_drop=0`。
- 结束后恢复进入前策略与默认波形：`Ring`、`4000 ms/1024`、`Vofa Plot=ON`、`Echo=OFF`；`reset_cause/clock_degraded` 未变化。

### 5.5 最终基线恢复

- `mode=Ring`（`req_mode=0xFF`）、`BRR=0x0271`（115200）、`Echo=OFF`、`Vofa Plot=ON`、默认波形 `4000/1024`、`g_uart_cmd_enabled=1`。
- 1.3 s 内实收 13 帧 FireWater，`drop=0`；`stat?` 返回 `#stat mode=Ring rx_total=48 rx_drop=0 tx_drop=0 rx_ne=0 rx_fe=0 rx_ore=0`。
- USART1 `SR` 错误位 0；`DMAR=1 / DMA EN=1 / RXNEIE=0 / IDLEIE=1`；`reset_cause=0x0C`（未复位），`clock_degraded=0`；**OpenOCD 保持在线**（`final_state.json: openocd_online=true`）。
- 环境重连复验（2026-12-24 21:40，经历外部断电/重连后重新拉起 OpenOCD）：默认上电仍为 `Ring + 115200 + Vofa Plot ON + Echo OFF`，默认波形 4000/1024，1.3 s 实收 13 帧且 ch2/ch3=0；`SR` 错误位 0、`DMAR=1 / DMA EN=1 / RXNEIE=0 / IDLEIE=1`，`final_state_recheck.json: pass=true / openocd_online=true`（该次 `reset_cause=0x0A` 为外部上电复位，非测试复位）。

## 6. 结论与证据

| 检查项 | 结果 |
| :--- | :--- |
| Clean build（64 KiB 硬约束 / 0 error / 0 warning） | ✅ 50,664 B（77.31%），0/0 |
| 主机 `ring_buffer_test` | ✅ ALL PASS |
| ① RxneIdle 基础 + 临界包（115200/460800） | ✅ 通过，`rx_ore=0`、无吞吐拐点、`rx_isr_cnt=长度` |
| ② 溢出 / Flush / 恢复 | ✅ `rx_dropped=3072` 精确、恢复 0 错字节 |
| ③ 12 次 DMA↔非 DMA 热切换 | ✅ 零锁死、零残留、零丢包 |
| ④ `Run Demo Test` 四阶段 + 恢复默认基线 | ✅ 4 波形顺序正确、`PASS`、恢复 Ring/默认波形 |
| 最终基线 & OpenOCD 在线 | ✅ Ring + 115200 + Vofa ON + Echo OFF |

原始证据：`00_inventory.txt`、`00_serial_entry.json`、`01_resources.json`、`01a_four_strategy_echo.json`、`01_rxne_basic.json`、`02_overflow_recovery.json`、`03_hot_switch.json`、`04_demo_run.json`、`04_demo_frames.log`、`04_demo_stage_log.json`、`baseline_restored.json`、`final_state.json`、`final_state_recheck.json`、`openocd.log`、`raw_results.json`、`run.log`、`console.log`、`build.log`、`flash.log`、`host_ring_buffer_test.log`。
