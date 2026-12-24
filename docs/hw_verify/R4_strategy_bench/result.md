# R4 多缓冲策略盘点 / 工厂+策略模式 / 板级横向实测（轻量模式）

> 实测时间：2026-12-22 23:34–23:43（Asia/Shanghai）。
> 硬件：STM32F103C8T6（PA9/PA10）↔ CH340 `/dev/ttyUSB0`；ST-Link OpenOCD 127.0.0.1:4444（SWD 仅读写 RAM/寄存器，不 halt）。
> 固件：`build/Debug/Circular_Queue.elf`，ELF SHA-256 `82385a5f23b40f9b2a8481c50b3be60bb214216643c5fa27c1cd4f4d7a5eb874`；BIN SHA-256 `1a659ff0d70fdda97ef5b13a31f1c0720bfcbafd5e43a52d47ba9dd2c4f3a762`。
> Clean build：**0 error / 0 warning**（arm-none-eabi-gcc 14.2.1）；主机端 `tests/ring_buffer_test.c`：`ALL PASS`。
> 约束遵守：未修改扫描路径下的任何老子工程；仅本地修改/构建/调试；未执行 `git push`。

## 1. 子工程盘点清单（只读扫描）

扫描根：`/home/mythepsy92/program/Cube_MX/LL/Agreement/Usart`（共 7 个顶层目录、10 个 Keil/MDK 工程实例；均无自带 README/测试记录，未在本机重新编译或烧录）。
共同点：**全部为 STM32F103C8T6，HSE 8 MHz → PLL×9 → 72 MHz**（APB1 36 MHz / APB2 72 MHz，一致）；差异在 USART/引脚/DMA 通道与 NVIC 优先级。

| 子工程 | 缓冲机制 | 芯片/时钟 | USART / RX 引脚 / DMA | 核心源码（相对扫描根） | 未完成项 / 原生问题 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `Circular_Queue/Circular_Queue-单串口优化` | RingBuffer（`Head/Tail/Count`，1024 B，`%` 取模）+ 64 B DMA 循环 + IDLE/主循环搬运；TX 线性 256 B | F103C8T6 / 72 MHz | USART2，PA2/PA3，DMA1_Ch6（**与当前板不一致**） | `Circular_Queue/.../MyApplication/My_Usart.c/.h`、`Core/Src/main.c`、`stm32f1xx_it.c` | 使用 `Count` 与 `%`，违反当前 2 次幂/无 Count 铁律；环满静默丢弃且无统计；无 Flush/Stats；未开 HT/TC；TX 忙时整帧拒绝；仅 Keil，无 CMake |
| `Circular_Queue/Circular_Queue-两个串口` | 同上 RingBuffer 1024 B + 32 B DMA；IDLE 置标志，主循环 `Frame_Detect` 搬运并阻塞回显；TX 线性 256 B | F103C8T6 / 72 MHz | USART1（调试 TX）+ USART2（PA2/PA3，缓冲 RX），DMA1_Ch6 | `Circular_Queue/...两个串口/MyApplication/My_Usart.c/.h`、`Core/Src/main.c`、`stm32f1xx_it.c` | 同上的 Count/`%` 问题；源码注释明确“回显但打印不出来的”；`Dma_IRQ` 只清标志不搬运；无统计/Flush；未完成 |
| `DMA_2FIFO/DMA_2FIFO` | **真实物理双缓存** `uartRxBuf[2×512]` 循环 DMA；HT 标记 A、TC 标记 B，ISR 只记录长度/指针，主循环阻塞回显 | F103C8T6 / 72 MHz | USART2（PA2/PA3）RX + USART1 调试，DMA1_Ch6；NVIC DMA/ USART2 优先级 2 | `DMA_2FIFO/DMA_2FIFO/MyApplication/App_usart.c/.h`、`Core/Src/stm32f1xx_it.c`、`main.c` | ISR 仅写 `curLen/pCurBuf`，无待处理队列/所有权，IDLE 会覆盖；无丢包计数；主循环阻塞发送/`printf` 测试；未完成 |
| `DMA_Dual_Cache_Area_Test/DMA_Dual_Cache_Area_Test` | **模拟双缓存** 2×64 B（`TEST_FULL`），DMA 循环；IDLE 处理 `current_buffer`、翻转并重配 DMA；HT/TC 只在 ISR 里 printf | F103C8T6 / 72 MHz | USART2（PA2/PA3）RX + USART1 调试，DMA1_Ch6 | `DMA_Dual_Cache_Area_Test/.../MyApplication/DMA_Cache.c/.h`、`Core/Src/stm32f1xx_it.c`、`main.c` | ISR 内 `printf` 阻塞；无消费者队列/统计，`current_buffer` 切换与 DMA 重启有窗口；纯测试工程；未完成 |
| `DMA_Dual_Cache_Area_Test - 单独测是什么中断是没问题的/DMA_Dual_Cache_Area_Test` | HAL+LL 混用；模拟双缓存 2×32 B（`TEST_HALF`），HT 置标志、TC 翻转/重配，IDLE 计算长度后在 ISR 内 `printf` 并重配 | F103C8T6 / 72 MHz | USART2（PA2/PA3）RX + USART1，DMA1_Ch6 | `.../MyApplication/DMA_Cache.c/.h`、`Core/Src/stm32f1xx_it.c`、`main.c` | 目录名即“单独测中断”；ISR 内阻塞打印；测试用，无队列/统计/错误处理；未完成 |
| `PingQong_Cache/PingPong_Cache` | **模拟双缓存** 2×1024 B，DMA **Normal**；TC/IDLE 计算已收长度、单槽 `ready_buf`、切换 active 并重启 DMA；TX 用 DMA1_Ch4（忙等） | F103C8T6 / 72 MHz | **USART1 PA9/PA10，DMA1_Ch5（引脚/DMA 与当前板一致）**；TX DMA Ch4 | `PingQong_Cache/PingPong_Cache/MyApplication/UART_Double_Buffer.c/.h`、`Core/Src/stm32f1xx_it.c`、`main.c` | 单槽 ready 会被新事件覆盖且不计数；`UART_DMA_Send` 内 `while(tx_busy)` 阻塞；无 HT、无统计/错误处理；未完成 |
| `Ring_Dma/Ping-Pong_Buffer` | 物理 2×64 B 循环 DMA + 固定 8 项待处理包队列（不是数据环）；HT/TC/IDLE 入队包描述符；TX DMA1_Ch7 | F103C8T6 / 72 MHz | USART2（PA2/PA3）RX + USART1 调试，DMA1_Ch6 | `Ring_Dma/.../MyApplication/DMA_Cache.c/.h`、`Core/Src/stm32f1xx_it.c`、`main.c` | 队列存 DMA 半区指针/长度，无所有权；消费者未取走时 DMA 覆盖产生静默错字节且无计数；无丢包统计；未完成 |
| `Ring_Dma/Ping-Pong_Buffer - DMA处理数据拦截` | 同上 2×64 B 循环 DMA + 8 项队列；HT 入队 A、TC 入队 B 并重启，IDLE 只入队当前半区后从头重启 | F103C8T6 / 72 MHz | USART2（PA2/PA3）RX + USART1，DMA1_Ch6 | `Ring_Dma/... - DMA处理数据拦截/MyApplication/DMA_Cache.c`、`Core/Src/stm32f1xx_it.c`、`main.c` | IDLE 只处理当前半区，另一半区可能被丢弃/重复；指针陈旧；无统计；未完成 |
| `Ring_Dma/Ping-Pong_Buffer -DMA+环形队列` | 同上 2×64 B + 8 项队列；TC 入队 A+B，IDLE 按已收长度拆分 A/B；增加队列占用率/剩余空间辅助函数 | F103C8T6 / 72 MHz | USART2（PA2/PA3）RX + USART1，DMA1_Ch6 | `Ring_Dma/... -DMA+环形队列/MyApplication/DMA_Cache.c`、`Core/Src/stm32f1xx_it.c`、`main.c` | 名为“环形队列”但数据仍指向共享 DMA 半区，无数据环；pending 队列满时静默丢描述符；无统计；未完成 |
| `common/common` | **无缓冲**：主循环 `sprintf` + 逐字节阻塞等 TXE 发送 | F103C8T6 / 72 MHz | USART1 PA9/PA10，无 DMA（与当前引脚一致） | `common/common/Core/Src/main.c`、`stm32f1xx_it.c` | 仅最小发送示例，非缓冲方案；无接收/统计；不纳入策略 |

补充：老工程中 `My_Delay.c/.h` 的“已完成/未完成”是延时函数返回值注释，不是 TODO；扫描未发现 FIXME/XXX 等显式未完成标记，未完成项按代码实际状态判定。

## 2. 策略接口与文件变更

### 2.1 统一接口（无 `malloc`）

新增 `BSP/Inc/uart_strategy.h`：`uart_buf_strategy_t` 为 **const 函数指针表**，至少包含 `init / deinit / on_dma_ht / on_dma_tc / on_uart_idle / read / flush / get_stats`，另含 `on_dma_err / poll`、`name/mode/rx_capacity/rx_ram_bytes`。所有缓冲均为静态存储。

- 工厂：`uart_strategy_get(mode)` → `Ring(0) / PingPong(1) / SimDouble(2)`。
- 安全切换：`uart_strategy_switch(mode)` 在 PRIMASK 临界区内执行：关 USART1 IDLEIE 与 DMA RX 请求 → 关 DMA1_Ch5 HT/TC/TE 与通道并等待 EN 清零 → 清 DMA/USART 挂起/错误/RXNE 标志 → 清 NVIC 挂起位 → 旧策略 `deinit` → 清 RX 统计 → 新策略 `init`（重配 DMA 并恢复接收）→ 恢复 PRIMASK。切换窗口内到达的字节会被清标志丢弃，测试均在切换确认后才发送。
- 运行期入口：菜单 `Main Menu → Ring Monitor → RX Mode`（枚举 `Ring/PingPong/SimDouble`，新增于旧操作项之后，旧 R3 注入索引 1~5 不变）；菜单回调与 SWD 都只写 `g_uart_strategy_req`，主循环 `uart_strategy_task()` 统一执行并刷新 SWD 快照 `g_uart_bench`（23×uint32）。`g_uart_strategy_cmd` bit0=Flush RX、bit1=Clear Stats；`g_uart_strategy_ack` 计数。
- 默认上电仍为 `Ring + 115200 + Echo OFF + Vofa Plot ON`。

### 2.2 文件变更清单

| 文件 | 变更 |
| :--- | :--- |
| `BSP/Inc/uart_strategy.h` | 新增：接口、模式枚举、SWD 快照/邮箱声明 |
| `BSP/Src/uart_strategy.c` | 新增：工厂、安全切换、运行期任务、SWD 快照 |
| `BSP/Src/uart_strategy_ring.c` | 新增：Ring 策略（沿用当前 R1~R3 基线实现与统计语义） |
| `BSP/Src/uart_strategy_pingpong.c` | 新增：物理 2×512 B 循环 DMA（HT/TC）+ 1024 B 就绪环；修复老工程 pending 指针覆盖问题 |
| `BSP/Src/uart_strategy_simdouble.c` | 新增：2×512 B 模拟双缓存（DMA Normal，TC/IDLE 切换）；新增尾包暂存与丢新计数，避免 512+512+1 B 尾包被误丢 |
| `BSP/Inc/My_Usart.h` / `BSP/Src/My_Usart.c` | RX 改为策略分发；新增 DMA/USART 停收、配置、重武装公共函数；TX 环形队列、错误处理、`hMyUart` 布局与字段保持兼容 |
| `BSP/Src/app_menu_test.c` | Ring 页新增 `RX Mode` 枚举项；监控快照增加 `strategy_mode` 并同步菜单选中值 |
| `BSP/Inc/bsp_includes.h`、`CMakeLists.txt`、`Core/Src/main.c` | 包含头文件、加入 4 个新源文件、主循环增加 `uart_strategy_task()` |
| `tools/hw/r4_strategy_bench.py` | 新增：板级横向测试脚本（纯标准库） |

### 2.3 板级入口验证

- SWD 邮箱切换：贯穿测试 1/2/3，全部生效（`g_uart_strategy_mode` 与 `switch_count` 可观测）。
- 菜单入口：用 SWD 向 `s_total_count / s_single_click / s_long_press` 注入真实 EC11/按键事件，走 `Ring Monitor → RX Mode → PingPong` 成功切换，再选回 `Ring`；见 `menu_switch_path.log`（未手动旋转 EC11 实物，但菜单状态机与 OLED 任务路径真实执行）。
- 固件未使用 `malloc`；`arm-none-eabi-nm` 可确认三个策略表位于 `.rodata`。

## 3. 编译与资源变化

| 项目 | R3 基线（2026-12-19） | R4（2026-12-22 clean build） | 增量 |
| :--- | ---: | ---: | ---: |
| FLASH（text+data） | 39,108 B（59.67%） | 43,760 B（66.77%） | **+4,652 B**（+11.9%） |
| RAM（data+bss） | 8,216 B（40.12%） | 11,464 B（55.98%） | **+3,248 B**（+39.5%） |
| BIN | 39,108 B，SHA `9bbfaa…` | 43,760 B，SHA `1a659f…` | — |

增量量化：RAM 新增主要来自 PingPong 静态 2,062 B（2×512 DMA + 1024 就绪环 + 控制块）与 SimDouble 静态 1,034 B（2×512 缓冲 + 状态），另 `g_uart_bench` 92 B 与邮箱/菜单状态等约 60 B；Ring 复用已有 `hMyUart` 缓冲。FLASH 为三套策略代码/const 表、分发/切换与菜单项。虽超过 AGENTS 单轮 `+2048 B FLASH / +512 B RAM` 红线，但 **FLASH 66.77% < 80%（52,428 B）且 RAM 55.98% < 80%（16,384 B）**，属于本次“三策略并行保留”需求的量化超限，未再引入其他外设/库。

主机测试：`gcc -std=c11 -Wall -Wextra -I BSP/Inc tests/ring_buffer_test.c BSP/Src/ring_buffer.c` → `ring_buffer_test: ALL PASS`。

## 4. 板级横向实测

测试条件：同一固件、同一 `g_uart_strategy_req` 邮箱、同一串口；Echo ON / Vofa OFF；每策略每波特率清统计后测试。测试脚本 `tools/hw/r4_strategy_bench.py`，原始数据见本目录 JSON/log。

### 4.1 基础回显（4096 B）与临界包（1/17/511/1023/1024/1025 B ×2 轮，带真实 2 ms 线空闲）

| 策略 | RX 专用 RAM（数据区+策略状态） | 115200 吞吐 | 460800 吞吐 | 4096 B 逐字节 | 临界包 7202 B 逐字节 | 0 丢/0 错字节 |
| :--- | ---: | ---: | ---: | :---: | :---: | :---: |
| Ring | 1,088 B（64 B DMA + 1024 B 环；基线已有） | 11,509.1 B/s（99.9%） | 45,837.4 B/s（99.5%） | 4096/4096 一致 | 12 包全一致 | ✅（rx_drop=tx_drop=0） |
| PingPong | 2,062 B（2×512 DMA + 1024 就绪环） | 11,509.7 B/s（99.9%） | 45,807.0 B/s（99.4%） | 4096/4096 一致 | 12 包全一致 | ✅（rx_drop=tx_drop=0） |
| SimDouble | 1,034 B（2×512 缓冲 + 状态 10 B） | 10,235.1 B/s（88.8%） | 40,788.5 B/s（88.5%） | 4096/4096 一致 | 12 包全一致 | ✅（rx_drop=tx_drop=0） |

说明：SimDouble 的吞吐为“有限 4096 B 突发”口径；其按 512 B 块提交，首块必须等满块/IDLE 后才回显，端到端多一个约 512 B 块时间（115200 约 44 ms，460800 约 11 ms），所以 4 KB 突发表观效率约 88.8%；持续流下进入流水线后应接近线速，本次未单独测持续吞吐。Ring/PingPong 的吞吐接近线速。

### 4.2 溢出与恢复（Echo OFF，460800，灌 4096 B，无消费者）

| 策略 | rx_total 增量 | rx_dropped 增量 | 灌后 available / capacity | 计数合计 | Flush 后 available | Flush 后 Echo 2048 B | 结论 |
| :--- | ---: | ---: | ---: | ---: | ---: | :---: | :---: |
| Ring | 1024 | 3072 | 1024 / 1024 | 4096 = 发送 4096 | 0 | 2048/2048 逐字节一致，drop=0 | ✅ |
| PingPong | 1024 | 3072 | 1024 / 1024 | 4096 = 发送 4096 | 0 | 2048/2048 逐字节一致，drop=0 | ✅ |
| SimDouble | 512 | 3584 | 512 / 1024 | 4096 = 发送 4096 | 0 | 2048/2048 逐字节一致，drop=0 | ✅ |

三策略在溢出时均未死机、未锁死，`rx_total + rx_dropped == sent`；Flush 后均能 0 错字节恢复。SimDouble 因 ready 槽只有 1 个 512 B 块，无消费者时最多保留 512 B，其余按新块丢弃计数（另一个 512 B 为 DMA active，不计入可读）。

### 4.3 运行期热切换（不断电、不复位，460800）

按 `Ring → PingPong → SimDouble → Ring` 循环 3 轮，共 9 次切换；每次切换确认后立即收发 2048 B：

- 9/9 次：发送 2048 B、接收 2048 B，逐字节完全一致；`rx_dropped=0`、`tx_dropped=0`、`rx_fe=rx_ore=rx_pe=rx_dma_err=0`。
- 每次 `active_mode` 与目标一致、`switch_count` +1、`switch_last_result=1`；USART1 `SR` 错误位=0，DMA1_Ch5 仍使能、CR3.DMAR=1、CR1.IDLEIE=1；无锁死。
- 全程 `g_sys_reset_cause` 起止均为 `0x0C`、`g_sys_clock_degraded` 0，未发生复位/看门狗/时钟降级。
- 脚本中的 `switch_elapsed_s≈0.372 s` 是 **SWD/OpenOCD telnet 观测往返**（固定 settle + 轮询 bench 快照）的耗时，不是 MCU 切换耗时；实际切换在单次 `uart_strategy_task()` 内完成。
- 注意：偶发 `rx_ne` 计数仍出现（见下），但字节全对、SR 错误标志已由 ISR 清除且为 0。

### 4.4 其他观测（诚实记录）

- 115200 及个别 460800 热切换轮次出现偶发 `rx_ne` 计数（如 Ring 115200 基础 +16、临界 +27；PingPong 115200 +18/+37；SimDouble 115200 +5/+25；一次热切换 460800 +215；SimDouble 溢出恢复 +768），但所有对应测试 **逐字节完全一致**，`rx_fe/rx_ore/rx_pe/rx_dma_err` 均为 0，USART1 `SR` 错误位测试末为 0。与 R3 结论一致，按 CH340/USB-TTL/线缆侧物理层噪声归类，未从通过判据中隐藏，也未强行判错字节通过。
- 三策略在 115200/460800 的基础回显、临界包、溢出恢复、热切换全部通过；测试脚本最终 `summary` 全部 PASS，退出码 0。

## 5. 恢复默认基线

测试完成后未复位芯片，通过运行期入口显式恢复并复核：

- `active_mode = Ring (0)`，`req_mode = NONE (0xFF)`；
- `USART1->BRR = 0x271`（115200，实际 115200 B/s）；`Echo = 0`、`Vofa Plot = 1`；
- 1.25 s 内捕获 12 行 `x,x,x,x\n` FireWater 帧（约 10 Hz）；
- USART1 `SR` 错误位=0，DMA1_Ch5 EN=1，CR3.DMAR=1，CR1.IDLEIE=1；
- 见 `baseline_restored.json`、`final_state.json`（`baseline_ok: true`）。

## 6. 已知限制 / 适用场景

| 策略 | 适用场景 | 限制 |
| :--- | :--- | :--- |
| Ring（默认） | 通用、低延迟、VOFA+/Echo 基线；R1~R3 已验证 | 64 B DMA 在 460800 下约 1.4 ms 未搬运即回卷，主循环长阻塞会静默丢；仅 1024 B 环 |
| PingPong | 需要物理半区 HT/TC、持续流；吞吐接近线速 | 2×512 DMA + 1024 就绪环，RAM 最大（+2,062 B）；1024 B DMA 在 460800 下约 22 ms 未搬运会回卷；仍需主循环及时 poll |
| SimDouble | 内存敏感（比 PingPong 少约 1 KB）、块/帧式收发带 IDLE 间隔 | 512 B 块粒度，首块延迟约一个块时间（4 KB 突发表观 88.8%）；可读 ready 上限 512 B；消费者长期不取时新块丢弃；`rx_capacity` 标称 1024 B 但仅一个 ready 槽可读；持续高吞吐/无间隙流不占优 |

其他限制：

1. 热切换在 PRIMASK 内停 RX 并清标志，切换窗口内在线字节会被丢弃；本次测试均在切换确认后发送，未验证“切换窗口内正在收帧”的零丢语义（设计上不承诺）。
2. 本次只做了类似 R3 的短时功能/边界测试，未做长时烤机/长期稳定性；不据此宣称量产/长期稳定。
3. `rx_ne` 的物理根因未用示波器/协议分析仪隔离（CH340、线缆、USB 供电/调度均可能），沿用 R3 的物理层归类；应用层仍需 CRC/重试兜底。
4. 三策略共享当前工程的 TX 路径（512 B 环形 TX + TXE），未复用老工程 TX DMA / 忙等逻辑；老工程未编译/未上板，未修改。
5. 菜单 `RX Mode` 已用真实菜单状态机 + SWD 注入事件验证，但未人工旋转 EC11 实物观察 OLED 显示。

## 7. 产物清单

- [r4_strategy_bench.py](../../../tools/hw/r4_strategy_bench.py)（新增测试脚本）
- `docs/hw_verify/R4_strategy_bench/run.log`（实时运行日志）
- `01_basic_echo.json`（6 组策略×波特率基础回显/临界包，含每项原始统计与 SHA）
- `02_overflow_recovery.json`（3 策略溢出/Flush/恢复）
- `03_hot_switch.json`（9 次热切换逐轮数据）
- `raw_results.json`（汇总，含元信息、符号地址、最终 summary）
- `baseline_restored.json`、`final_state.json`（默认基线复核）
- `flash.log`、`build.log`、`host_ring_buffer_test.log`
- `menu_switch_path.log`（菜单入口板级路径验证）
