# AGENTS.md — STM32-USARTLab 工程约束（长期生效）

> 适用：本仓库后续所有新会话 / 子 Agent。
> 生成日期：2026-12-17；工程名 `STM32-USARTLab`（前身 `Circular_Queue`，由 `can_menu` CAN 工程强制移植）。
> 优先级：本文件 > `README.md` > 历史报告。`docs/`、`legacy/can/` 里的 CAN 资料只作历史证据，不作当前规范。
> 原 CAN 阶段约束快照已归档为 `docs/legacy/AGENTS_CAN_2026-12-11.md`。
> 验证标签：✅ 板级实测；◐ 代码/配置已核验、未上板；✗ 未实现/未验证；⚠ 条件受限。

## 1. 工程定位与硬约束

| 项目 | 事实 |
| :--- | :--- |
| MCU | STM32F103C8T6（LQFP48），64 KiB Flash / 20 KiB RAM；按 64 KiB 设计 |
| 驱动栈 | STM32 LL + 寄存器级访问，不使用 HAL UART；LL USART 驱动已补入 `Drivers/` |
| 系统时钟 | HSE 8 MHz → PLL ×9 → SYSCLK 72 MHz；APB1 36 MHz、APB2 72 MHz（USART1 挂 APB2） |
| 串口 | **USART1**：PA9 = TX（复用推挽），PA10 = RX（浮空输入）；115200 8N1、无流控 |
| RX 路径 | 默认 **Ring** 策略（R1~R3 基线）：`DMA1_Channel5` 循环模式，DMA 缓存 64 B；HT/TC + USART IDLE + `MyUart_Poll_Rx()` 增量写入 1024 B 软件 RX 环；`uart_strategy` 可运行期安全切换 **Ring / PingPong / SimDouble / RxneIdle**（RxneIdle = 无 DMA，仅 RXNE 逐字节中断 + IDLE 帧分界 + 1024 B 共享池软环，统计 `rx_isr_cnt`） |
| TX 路径 | 512 B 软件 TX 环 + TXE 中断；`MyUart_Write()` 非阻塞入队；`MyUart_Send_Async()` 整帧成功/失败 |
| 环形缓冲区 | `BSP/Inc/ring_buffer.h`：SPSC 无锁；容量必须为 2 的幂、≤ 32768；16-bit 单调递增 head/tail（差值为 used），`mask` 取模；DMB/编译器屏障发布索引；支持批量 `write/read/peek/skip` 与单字节 `put/get` |
| 并发模型 | RX 环：中断/主循环（受 PRIMASK 短临界区保护）生产、主循环消费；TX 环：主循环生产、TXE 中断消费。中断内不做业务逻辑、不阻塞、不打印 |
| 中断配置 | `USART1_IRQn` 与 `DMA1_Channel5_IRQn` 必须同为抢占优先级 3（不得互相打断共享的 `RxDmaPos`）；USART1 中断处理错误标志/TXE/IDLE +（仅 RxneIdle 使能 RXNEIE 时）RXNE 单字节（单次中断最多搬 16 B，余量由下次中断/主循环 poll 兜底），DMA 中断处理 HT/TC/TE |
| 其他外设 | OLED PB10/PB11（默认软件 I2C，地址 0x3C）；EC11 PA6/PA7（TIM3 编码器）；EC11 按键 PB0；key1/key2 PB12/PB14；LED PC13（低电平点亮） |
| 看门狗 | IWDG LSI/64、RLR=800 ≈ 1.28 s；主循环 `SysGuard_Feed()`；调试 halt 冻结 |
| 时钟安全 | HSE/PLL/SYSCLK 就绪使用有限自旋 + 超时，失败降级 HSI 8 MHz（`g_sys_clock_degraded=1`） |
| CAN | 已整体移出构建并归档到 `legacy/can/`；不得重新编入固件（除非用户明确要求恢复 CAN 工程） |

### 1.1 环形队列修改铁律

- 容量必须为 2 的幂（`ring_buffer_init()`、驱动里的 `_Static_assert` 双重校验），不得随意改成 1000 之类的非 2 幂。
- **不要**重新引入 `Count` 字段或取模 `%` 运算；`used = (uint16_t)(tail - head)`，用 `ring_buffer_used/free`。
- 生产者只允许改 `tail`，消费者只允许改 `head`；发布索引前必须保留 `RB_BARRIER()`（数据可见性）。
- 批量写/读允许部分成功，必须按返回值统计丢弃；丢弃计数在调用方（驱动 Stats / 自检）维护。
- 不得在中断里等待 TX 空、不得在 USART/DMA 中断里刷 OLED/打印/延时。
- 修改 DMA 缓存 / 环大小后必须保持 2 的幂，并同步 `My_Usart.h` 宏与 `app_menu_test.c` 的显示语义。
- 主机端单测必须继续通过：`tests/ring_buffer_test.c`（覆盖初始化校验、满/空、批量、回卷、随机 20 万次与参考模型比对）。
- 改中断/队列路径后，最低上板回归：串口 115200 连续发 10 KB 回显零掉线、OLED `Test=1/TestErr=0`、`RX Drop=TX Drop=ORE=FE=0`；再关闭 Echo 灌满 RX 环验证 `RX Drop` 递增。
- **RxneIdle 硬件铁律**：加入/切回该策略时必须先停 DMA（`DMA1_Ch5 EN=0`）、清 `USART1->CR3.DMAR=0`、清 USART/DMA 挂起标志与共享池，再开 `RXNEIE+IDLEIE`；从 RxneIdle 切回任意 DMA 策略必须先关 `RXNEIE`、读 `SR` 再读 `DR` 清残留字节，再重开 `DMAR` + DMA 通道。禁止让 `DMAR=1` 与 `RXNEIE=1` 同时出现；ISR 内不得阻塞/延时/刷 OLED。
- `rx_isr_cnt` 语义：RxneIdle 每从 DR 取 1 字节 +1（约等于到达字节数，`rx_total + rx_dropped == rx_isr_cnt`）；DMA 策略保持 0。它占用 `UartBench_Snapshot_t` 原 `reserved` 字（结构仍 23×uint32=92 B），重建后需核对快照字段顺序。
- **Echo 数据流与 OLED 刷新**：`Echo=ON` 时 `AppMenuTest_Task` 不得因监控统计变化触发自动刷新，且当 `MyUart_Available()!=0 || MyUart_TxUsed()!=0` 时延后 `menu_render()`（软件 I2C 刷新会阻塞主循环，460800 下会丢 RX 环/SimDouble 512 B 块）；菜单输入事件仍可刷新，Echo 关闭后自动补刷。修改该逻辑必须复测 `tools/hw/r7_rxne_bench.py`。
- `g_uart_cmd_enabled` 仅用于板级台架通过 SWD 暂停指令解析器以构造“无消费者”（默认 1）；不得通过串口暴露该开关，也不得在正常固件中置 0。

### 1.2 当前资源基线（Debug，链接器口径，2026-12-24 clean build，R7.1 + R7 四策略 + Run Demo Test）

```
FLASH 50,816 B / 64 KiB = 77.54%（较 R7 50,664 B 基线 +152 B）
RAM   9,680 B / 20 KiB = 47.27%（较 R7 9,672 B 基线 +8 B）
build/Debug/STM32-USARTLab.bin = 50,816 B
BIN SHA-256 83a33d5a13fab56ef74569786f1f724a61d491b51173f337817cfd0680e0fb55
ELF SHA-256 1efc0ae87d804b6de70259832a792c11e7500f88a6dbd6bc9f97ad4ba2420858
0 error / 0 warning（arm-none-eabi-gcc 14.2.1）
R7.1 极简板级验证（2026-12-24，tools/hw/r7_1_rx_mode_fix.py）：
  RX Mode 每次单击立即三对照：解码 OLED 显存文本 == stat? 返回 == 实抓 VOFA+ ch0 图案；
  Ring→PingPong→SimDouble→RxneIdle→Ring 四次均通过；相位原点 s_vofa_wave_phase_origin_ms
  随切换归零；Echo=ON 2048 B 串口流期间单击仍强制刷新 OLED（流活跃 rx/tx 计数增长）；
  最终恢复 Ring/115200/Vofa ON/Echo OFF/默认波 4000ms/1024，0 error/0 warning；
  SWD 注入真实 EC11 菜单事件；物理拧动 EC11 与肉眼观感 OLED 需用户桌面手测确认；
  见 docs/hw_verify/R7.1_rx_mode_fix/
R7 四策略 + RxneIdle 板级实测（2026-12-24，tools/hw/r7_rxne_bench.py）：
  mode=rxne 串口入口 + stat?；四策略 115200/460800 各 4096 B Echo 逐字节通过（吞吐
  Ring 11,508.8/45,639.3、PingPong 11,509.7/45,810.8、SimDouble 10,233.9/40,706.5、
  RxneIdle 11,509.6/45,556.9 B/s）；RxneIdle 临界包 1/17/511/1023/1024/1025 B
  两波特率全部一致、rx_isr_cnt=长度、rx_ore=0、无吞吐拐点；无消费者灌 4096 B
  rx_total+1024 / rx_dropped+3072 精确、Flush 后 2048 B 恢复 0 错字节；
  Ring→PingPong→SimDouble→RxneIdle→Ring ×3 共 12 次 DMA↔非 DMA 热切换零锁死/零残留/零丢包；
  Run Demo Test 9.93 s 四阶段实抓 99 帧 FireWater（三角/方波/锯齿/脉冲）顺序正确并恢复默认基线；
  偶发 rx_ne 为 CH340/USB-TTL 物理层噪声，数据一致且 SR 错误位为 0；
  SWD 注入事件已通过；物理拧动 EC11 与肉眼观感 OLED 需用户桌面手测确认；
  见 docs/hw_verify/R7_rxne_bench/
旧基线（R7 2026-12-24）：FLASH 50,664 B / RAM 9,672 B，见 docs/hw_verify/R7_rxne_bench/
旧基线（R6 2026-12-23）：FLASH 49,200 B / RAM 9,664 B，见 docs/hw_verify/R6_menu_demo/
旧基线（R5 2026-12-23）：FLASH 46,780 B / RAM 9,552 B，见 docs/hw_verify/R5_union_cmd/
旧基线（R4 2026-12-22）：FLASH 43,760 B / RAM 11,464 B，见 docs/hw_verify/R4_strategy_bench/
旧基线（2026-12-19）：FLASH 39,108 B / RAM 8,216 B
```

- R7.1 增量 +152 B FLASH / +8 B RAM：`RX Mode` 文本改读 `uart_strategy_get_current()` 实际活动策略；
  点击异步切换完成后由 `s_rx_mode_refresh_pending` 强制刷新一次 OLED（绕过节流与 Echo 让路）；
  `uart_strategy_switch()` 成功/回退时调用 `VofaPlot_ResetWavePhase()`，ch0 采用相位原点
  `s_vofa_wave_phase_origin_ms` 并按实际活动策略选图案。FLASH 77.54% 仍 < 64 KiB 与 80% 护栏。
- R7 增量 +1,464 B 满足单轮红线（FLASH ≤ +2,048 B、RAM ≤ +512 B）；FLASH 77.31% 严格 < 64 KiB
  （65,536 B）且仍 < 80% 护栏（52,428 B）；RAM +8 B。`s_rx_pool` union 仍 0x810 = 2,064 B
  （RxneIdle 视图约 1,030 B 装入最大视图，不增加 RAM）。新增内容：第 4 策略
  `uart_strategy_rxne.c`、共享池第 4 视图、RXNE 中断分发与硬件配置/切换、`rx_isr_cnt`、
  `mode=rxne`、Demo 4 阶段、RxneIdle 25% 脉冲波、OLED 刷新在 Echo 数据流期间让路、
  SWD 台架暂停位 `g_uart_cmd_enabled`。
- Ring Monitor 顶屏四行同屏：第 0 行 `RING VOFA PASS`（策略 `RING/PP/SIMD/RXNE` +
  模式 `VOFA/ECHO/OFF` + 自检 `PASS/FAIL/IDLE`）、`Wave 0.25/1024`（单击循环
  `0.25/1024`、`1.00/500`、`2.00/800`）、`Sts U1024 D0 T0`
  （`U=rx_used`、`D=rx_drop`、`T=tx_drop`）、`R:O P:O S:O I:O`（Demo 四阶段结果：
  `O=OK`、`E=FAIL`、`.`=当前、`-`=未跑）。向下滚动：`Demo`（`IDLE/RUN/PASS/FAIL/CANCEL`，
  单击启动/再击取消）、`RX Mode`（**单击一次**循环 Ring→PingPong→SimDouble→RxneIdle，
  OLED 简写 `RXNE`）、`Echo/Vofa Plot` 互斥开关、`Flush RX/SelfTest/Clr Stats`
  及原诊断项；刷新仍为快照 `memcmp` + 100 ms 节流（Echo ON 期间自动刷新让路）。
- `Run Demo Test` 配置：阶段时长 2.4 s，四阶段约 9.6 s（实测 9.93 s）；
  每阶段经 `uart_strategy_request()` 安全切换并跑 `App_USART_Test_RunSelfTest()`；
  阶段波形 Ring 1Hz/1024、PingPong 2Hz/700、SimDouble 1Hz/400、RxneIdle 1Hz/600；
  启动时强制 Vofa Plot ON / Echo OFF，结束恢复进入前策略与默认波形 0.25 Hz/1024；
  测试期间不锁菜单、不影响串口收发。
- VOFA+ 默认模式：`Vofa Plot = ON`、`Echo = OFF`（菜单两者互斥，开一个自动关另一个）；
  通道为 `wave,rx_used,rx_drop,tx_drop`，10 Hz（100 ms），启动帧 `boot: 0,0,0,0\n`，见 README §5.1。
  VOFA+ ch0 图案随当前 RX 策略变化：Ring=三角波（默认基线）、PingPong=方波、SimDouble=锯齿波、
  RxneIdle=25% 占空比脉冲波；频率/幅值仍由 3 档 `Wave` 预设或 `wave=freq,amp` 控制。
  Echo=OFF 时串口指令解析器生效（`mode=ring|pingpong|simdouble|rxne`、`wave=freq,amp`
  （0 恢复默认）、`plot=0|1`、`echo=0|1`、`flush`、`stat?`），回复行以 `#` 开头，不干扰 FireWater 数值帧。

- 单轮增量红线：FLASH `≤ +2,048 B`，RAM `≤ +512 B`；超过须拆分或量化说明。
  （R6 任务单曾放宽建议上限至 `≤ +2,500 B`，实际 +2,420 B；R7 任务单放宽 80% 软警报但硬约束
  `< 64 KiB`，实际 +1,464 B，仍低于 77.31% / 绝对护栏。）
- 绝对护栏：FLASH `≤ 52,428 B`（80%），RAM `≤ 16,384 B`（80%）。
- `build/Debug/STM32-USARTLab.bin` 必须由 `POST_BUILD` 的 objcopy 生成；禁止手工编辑 `.elf/.bin/.map`。
- 每次改动后必须执行 `cmake --build build/Debug --clean-first`，要求 0 error / 0 warning。
- 历史 CAN 基线（仅对照）：FLASH 43,916 B / RAM 8,864 B，见 `docs/legacy/AGENTS_CAN_2026-12-11.md`。

## 2. 验证与诚实红线

- “编译通过 / 主机单测通过” ≠ “板级实测通过”；未上板必须写 `◐ 未上板`。
- 2026-12-17 23:42：已通过 ST-Link 烧录 `STM32-USARTLab.elf`（Verified OK）；SWD 回读 `selftest_pass=1 / selftest_errors=0`，DMA RX→环→TX 链路计数在增长。
- 2026-12-17 历史问题（CH340 `/dev/ttyUSB0` 115200 无回显、PA10 噪声）已由后续 R1~R7 板级验证解决；当前 R7 口令见 `docs/hw_verify/R7_rxne_bench/`。
- R7.1 板级验证（2026-12-24）：SWD 注入真实 EC11 单击菜单事件 + CH340 实抓 FireWater；
  每次切模式立即三方核对 OLED 解码文本 / `stat?` / ch0 图案（Ring/PingPong/SimDouble/RxneIdle→Ring
  四次全通过）；切换相位原点归零；Echo 流期间强制刷新通过；默认基线恢复；见
  `docs/hw_verify/R7.1_rx_mode_fix/`。
  **诚实口径：SWD 注入事件已通过；物理拧动 EC11 与肉眼观感 OLED 需用户桌面手测确认。**
- R7 板级验证（2026-12-24）：SWD 注入真实 EC11 菜单事件 + CH340 实抓 FireWater/真实收发；
  四策略吞吐、RxneIdle 不定长边界、溢出/Flush/恢复、12 次 DMA↔非 DMA 热切换、
  Demo 四阶段与最终基线恢复全部通过；见 `docs/hw_verify/R7_rxne_bench/`。
  **诚实口径：SWD 注入事件已通过；物理拧动 EC11 与肉眼观感 OLED 需用户桌面手测确认。**
- R6 板级验证（2026-12-23）：SWD 注入真实 EC11 事件驱动菜单 + CH340 实抓 FireWater；
  资源护栏、菜单三策略/三档波形、Demo 全流程与取消、基线恢复均通过；见 `docs/hw_verify/R6_menu_demo/`。
- 上板验证步骤见 `README.md §5`（USB-TTL 接 PA9/PA10、115200 8N1、OLED Ring Monitor 各项计数）；结果放 `docs/hw_verify/` 对应新阶段目录或在回复中给出命令/日志路径。
- 不得把单次 Pass 写成“长期稳定/量产可用”；不得编造板级数据。
- 当前工程不再有 CAN 收发器、CAN 位时序、TXFP、FOVR 等约束；不要把这些历史规则套到 USART 工程上。

## 3. 修改与构建门禁

- 顶层 `CMakeLists.txt` 的 `CMAKE_PROJECT_NAME` 为 `STM32-USARTLab`，构建产物为 `build/<Preset>/STM32-USARTLab.{elf,bin,map}`；CubeMX 工程文件为 `STM32-USARTLab.ioc`。
- 新增用户源文件必须同时加入 `CMakeLists.txt` 的 `target_sources`；`Core/Src` 的 CubeMX 文件加入 `cmake/stm32cubemx/CMakeLists.txt`。
- 不得把 `legacy/can/` 重新加入构建；不得删除 `docs/hw_verify/` 历史证据、`legacy/can/` 归档与 `docs/legacy/` 快照。
- 修改 `app_menu_test.c` 的 Ring 页显示项时，必须同步更新 `uart_monitor_snapshot_t` 与快照采样函数（与显示项一一对应，`memcmp` 才能检测变化），保持 `APP_MONITOR_MIN_REFRESH_MS = 100` 节流，不得在刷新路径阻塞/整屏无差别重绘。
- OLED / 菜单 / EC11 / I2C / 看门狗模块来自原工程，改动后需确认不破坏现有菜单操作；不要求 CAN 相关回归。
- 修改 `app_menu_test.c` 的 Ring 页刷新/Echo 联动时，必须保留 Echo=ON 自动刷新让路（见 §1.1），否则 460800 下会因软件 I2C 阻塞主循环出现 RX 丢弃。
- 修改 `app_menu_test.c` 的 Ring 页刷新/Echo 联动时，`RX Mode` 点击切换完成后的**单次**强制刷新必须保留（绕过节流/Echo 让路）；菜单项文本与顶行摘要必须从 `uart_strategy_get_current()` 读取实际活动策略，禁止使用待切目标或缓存旧索引。
- 策略切换路径必须保持 `VofaPlot_ResetWavePhase()` 调用，使 VOFA+ ch0 新图案相位从 0 开始。
- 修改 `uart_cmd.c` 时不得移除 `mode=rxne`；`g_uart_cmd_enabled` 默认必须为 1（`UartCmd_Init` 显式置 1），仅允许 SWD 台架置 0。

## 4. 调试地址（按本次构建，重建后必须用 `arm-none-eabi-nm` 复核）

- `hMyUart = 0x20001350`（0x258 B；含 TX 环、Stats 与 `RxDmaPos`，RX 缓冲已移出到共享池）
- `s_rx_pool = 0x200015ac`（0x810 B，四策略互斥共享 union RX 池；最大视图 PingPong）
- `g_usart_test = 0x20001efc`（0x18 B，echo_enabled 首字节）
- `g_uart_bench = 0x20001dc8`（0x5c B = 23×uint32，末字为 `rx_isr_cnt`）
- `g_menu_demo = 0x200011d8`（0x18 B，R7 Demo 四阶段状态机 SWD 结构）
- `s_items_ring = 0x2000023c`（0x32c B，Ring Monitor 项表）
- `s_total_count = 0x20000054`、`s_single_click = 0x20001294`、`s_long_press = 0x20001295`
  （R6/R7/R7.1 脚本经此注入 EC11 旋转/点击输入事件，不直接写结果变量）
- `g_uart_strategy_mode = 0x20001dbc`、`g_uart_strategy_cmd = 0x20001dbd`、
  `g_uart_strategy_ack = 0x20001dbe`、`g_uart_strategy_switch_count = 0x20001dc0`、
  `g_uart_strategy_last_result = 0x20001dc4`
- `g_uart_cmd_enabled = 0x200006d5`（0x01 B，默认 1；仅 SWD 台架可置 0 暂停指令解析）
- `hmenu = 0x20000d84`、`s_menu_main = 0x20001204`（0x14 B）、`s_menu_ring = 0x20001240`（0x14 B）
- `s_rx_mode_refresh_pending = 0x20001200`（0x01 B，R7.1 点击后强制 OLED 刷新标志）
- `g_vofa_plot_enabled = 0x200006d6`、`s_vofa_wave_period_ms = 0x200006d8`、`s_vofa_wave_amp = 0x200006dc`
- `s_vofa_wave_phase_origin_ms = 0x20001fbc`（0x04 B，R7.1 ch0 相位原点）
- `g_sys_reset_cause = 0x20001fc4`、`g_sys_clock_degraded = 0x20001fc5`
- 无 ST-Link 时禁止假设地址不变；`arm-none-eabi-nm build/Debug/STM32-USARTLab.elf | grep ...` 为准。

## 5. 工作流与安全约束

- 仅限本地文件修改、构建与本地板级调试；**未经用户明确指令，严禁 `git push`、打 tag、发布 release、上传远端/第三方服务**。
- 不主动联网；不拉取/覆盖远端分支；不删除历史证据、`docs/hw_verify/` 下的 CSV/日志、`legacy/can/` 归档。
- 硬件安全：USART1 为 3.3 V TTL，接 USB-TTL 时 TX↔RX 交叉并共地，禁止把 5 V 直接接到 PA9/PA10；上电前确认接线。
- 若用户指令与本文件冲突，先指出冲突并请求确认；不要擅自扩大修改范围。
- 维护规则：只有完成一次可复现的 clean build（以及对应的板级/静态验证）后才允许更新 §1.2 资源基线，并保留旧值说明日期与证据。

---

**代码入口提示**：`Core/Src/main.c` 初始化顺序为
`MX_GPIO_Init → MX_DMA_Init → MX_USART1_UART_Init → MyUart_Init（尽早接管 RX，避免 OLED 初始化期间漏收）→ Timebase_Init → KEY_Init → OLED → SysGuard_Init → App_USART_Test_Init → UartCmd_Init → VofaPlot_Init → AppMenuTest_Init`；
主循环为 `SysGuard_Task → uart_strategy_task → App_USART_Test_Task → UartCmd_Task → VofaPlot_Task → AppMenuTest_Task → SysGuard_Feed`（`uart_strategy_task` 处理菜单/SWD 策略切换与 Flush/Clear 邮箱；Echo=ON 时回显路径通过 `UartCmd_Feed()` 旁路观察指令，不放行串口指令消费）。
