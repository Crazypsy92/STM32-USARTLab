# AGENTS.md — can_menu 工程约束（长期生效）

> 适用：本仓库后续所有新会话 / 子 Agent。生成日期：2026-12-11；当前工作区：`4d630b8` + 未提交的 P0-R1/R2、P1-R1/E7、P1-R2/E8、P1-R3 改动；实验总台账见 `docs/CAN_Experiment_Summary.md`。
> 优先级：本文件 > `README.md` > 历史报告。历史报告只作证据，不作规范。
> 验证标签：✅ 板级实测；◐ 代码/配置已核验、未上板；✗ 未实现/未验证；⚠ 条件受限（仅当该项测试本身受客观条件限制时，在该条目说明口径）。

## 1. 项目架构与硬件边界

### 1.1 不可协商的硬约束

| 项目 | 事实 |
| :--- | :--- |
| MCU | STM32F103C8T6，LQFP48，标称 64 KiB Flash / 20 KiB RAM；设计上限按 64 KiB 使用 |
| 驱动栈 | LL + 寄存器级 bxCAN 驱动，不使用 HAL CAN |
| CAN 协议 | 经典 CAN 2.0A/B，标准帧 11-bit / 扩展帧 29-bit，单帧 DLC ≤ 8；**无 CAN FD** |
| 控制器资源 | 3 个 TX 邮箱、2 × 3 帧 RX FIFO、14 个过滤器组；当前用 Filter Bank 0（业务帧）/ Bank 1（对端心跳）/ Bank 2（对端 TP 帧 `0x120/0x121`），均 32 位掩码、路由 FIFO0 |
| 系统时钟 | HSE 8 MHz → PLL ×9 → SYSCLK 72 MHz；APB1 = 36 MHz（PCLK1），APB2 = 72 MHz |
| CAN 位时序 | PCLK1 36 MHz，默认 500 kbit/s；BRP=4、TS1=14、TS2=3、SJW=2；18 TQ，TQ=111.11 ns，位时间 2.000 µs，SP=(1+14)/18=83.33%；BTR=`0x012D0003` |
| 备用速率 | 250 kbit/s：BRP=8，TS1/TS2/SJW 同上，采样点不变；仅用于后续波特率失配注入 |
| CAN 引脚 | PB8=CAN_RX（浮空输入），PB9=CAN_TX（AF 推挽）；AFIO 部分重映射 2；`SWJ_CFG=JTAGDISABLE` 保留 SWD |
| 节点识别 | PB7 内部上拉输入：接 GND → A 节点（role=0）；悬空 → B 节点（role=1）。上电延时 2 ms 后采样，无软件去抖 |
| 节点 ID | A：TX `0x101` / RX `0x102`；B：TX `0x102` / RX `0x101`；扩展帧模式为 `0x18DA0F11` / `0x18DA0F12` |
| 其他外设 | OLED PB10/PB11；EC11 PA6/PA7；按键 PB0；LED PC13（低电平点亮） |
| 收发器 | TJA1050，5 V 非隔离；两板 CANH–CANH、CANL–CANL、共地；报告记录两端各 120 Ω |
| 节点防挂死 | IWDG 独立看门狗：LSI/64、RLR=800 ≈ 1.28 s（LSI 30–60 kHz 时约 0.85–1.71 s）；主循环 `SysGuard_Feed()` 喂狗；`DBGMCU->CR` 置 `DBGMCU_CR_DBG_IWDG_STOP`，调试器 halt 时冻结 |
| 复位原因 | 上电最先读 `RCC->CSR` → `g_sys_reset_cause` / `g_sys_reset_csr_raw`，随后写 `RMVF` 清除；`g_can_test_stats.rst_iwdg` 为副本 |
| 时钟安全 | HSE/PLL/SYSCLK 就绪均为“有限自旋 + 超时”；超时降级 HSI 8 MHz（`g_sys_clock_degraded=1`），CAN 初始化直接返回 TIMEOUT，不再假装 36 MHz PCLK1 |

### 1.2 当前资源基线与单轮增量红线（Debug，链接器口径）

```
2026-12-11 20:35 clean build（P1-R3：高负载 30%/50% + RTT 直方图 + 250k/500k 切换 + IWDG/HSE 保护）:
FLASH 43,916 B / 64 KiB = 67.01%    (text 41,688 + data 2,228)
RAM    8,864 B / 20 KiB = 43.28%    (data 2,228 + bss 6,636)
build/Debug/can_menu.bin = 43,916 B；SHA-256 0d8718160753510aa1d71af5a571414674523c0e8a8eb3d0ce32638557b26eeb；0 error / 0 warning
相对 E8 44,528 / 8,568：FLASH -612 B、RAM +296 B（app_can_test.c 改为 -Os，新增功能净占用被抵消）
相对 39,980 / 7,984：FLASH +3,936 B、RAM +880 B
证据：docs/hw_verify/P1_R3_highload_iwdg/p1r3_build.log、P1R3_report.md、hl*_*.csv

2026-12-11 19:46 clean build（E8：轻量 CAN-TP 多帧 + 3-Bank 滤波）:
FLASH 44,528 B / 64 KiB = 67.94%    (text 42,300 + data 2,228)
RAM    8,568 B / 20 KiB = 41.84%    (data 2,228 + bss 4,804 + heap/stack 1,536)
build/Debug/can_menu.bin = 44,528 B；0 error / 0 warning
相对 E7 42,024 / 8,200：FLASH +2,504 B、RAM +368 B
证据：docs/hw_verify/P1_R2_E8_can_tp/e8_build.log、E8_report.md

2026-12-11 18:29 clean build（E7：4-bit 滚动计数 + CRC-8 + 双节点独立心跳）:
FLASH 42,024 B / 64 KiB = 64.12%    (text 39,936 + data 2,088)
RAM    8,200 B / 20 KiB = 40.04%    (data 2,088 + bss 6,112)
build/Debug/can_menu.bin = 42,024 B；0 error / 0 warning
证据：docs/hw_verify/P1_R1_E7_proto_heartbeat/e7_build.log、E7_report.md

2026-12-11 17:14 clean build（旧基线，保留对照）:
FLASH 39,980 B / 64 KiB = 61.00%    (text 38,032 + data 1,948)
RAM    7,984 B / 20 KiB = 38.98%    (data 1,948 + bss 4,500 + heap/stack 1,536)
build/Debug/can_menu.bin = 39,980 B；0 error / 0 warning
```

- **单轮增量红线**：FLASH `≤ +2,048 B`，RAM `≤ +512 B`。超过红线必须拆分改动，或在回复中给出量化和理由并重新基线化；不得静默越过。
- **E8 例外（一次性）**：经用户批准，E8 轮 FLASH 单轮红线临时放宽到 `≤ +2,560 B`（`can_tp.c` 单独 `-Os`），实际 +2,504 B；该例外不改变长期 `+2,048 B` 红线。
- **绝对护栏**：FLASH `≤ 52,428 B`（80%），RAM `≤ 16,384 B`（80%）。这是工程门禁，不是芯片极限；P1-R3 基线距 FLASH 护栏余 **8,512 B**、距 RAM 护栏余 **7,520 B**。
- 每次改动后报告新的 FLASH/RAM 总量、百分比、相对 **上一轮基线** 与相对 **E8 `44,528 / 8,568`** 的单轮增量（并给出相对 `39,980 / 7,984` 的累计增量）与 warning 数。
- 调试器读出的 Flash size 寄存器为 128 KiB，与 C8T6 标称 64 KiB 不符；按 64 KiB 设计，禁止使用 64 KiB 以上空间，禁止据此做“容量边界”结论。
- `build/Debug/can_menu.bin` 必须由 `POST_BUILD` 的 objcopy 生成；禁止手工编辑 `.elf` / `.bin` / `.map`。

### 1.3 硬件验证边界（写结论前先读）

- **环境事实（全局只声明一次）**：本项目默认在**纯双板**环境下开展验证：2 × STM32F103C8T6 Blue Pill、2 × TJA1050、2 × 克隆 ST-Link、OLED、杜邦线、120 Ω 电阻；500 kbit/s、TJA1050 5 V 非隔离、两板共地。**不配备示波器 / 万用表 / CAN 分析仪。**
- **报告口径**：后续报告不再逐轮复读“缺示波器 / 万用表 / CAN 分析仪”的免责声明；只有某项测试本身因客观条件受限时，才在该项结论处写清验证口径（例如“RTT 为应用层入队到 ACK，不是仪器级总线延迟”）。
- **已由双板实测覆盖**：500 kbit/s 双板收发、ACK、标准/扩展帧过滤、TEC/REC、TXFP 发送顺序、FIFO 溢出恢复、Bus-Off/ABOM 恢复计数、CRC-8 单 bit 注入、心跳暂停/恢复、32 B CAN-TP 拆包/重组/超时/坏包；P1-R3 追加：~30%/50% 总线负载 60 s+（双向 1,300/2,200 帧/s）、250k↔500k 波特率失配注入与免复位恢复、IWDG 卡死复位自救、HSE/PLL 超时降级路径（代码级）。
- **仅由寄存器配置 + 双板通联间接验证**：位时间 2.000 µs、采样点 83.33%、SJW=2；线束为短线/杜邦线，未做长线、共模、EMC、温循、电源边界。
- **明确不在本实验台范围**：物理层波形级测量（位时间容差、SJW 波形、差分电平、振铃、短接瞬间时序）、独立抓包/真实总线负载、12 V/24 V 车载瞬态、EMC、功能安全、CAN FD。需要这些结论时另立仪器化任务，不以双板通联外推。
- TJA1050 仅 5 V 板级实验；禁止 12 V/24 V 车载瞬态、EMC、功能安全或 CAN FD 结论。

## 2. CAN 固件与中断调用铁律（防再犯错清单）

### 2.1 发送必须严格按请求顺序：TXFP 常开

- `CAN_BxCAN_Init()` 清除 MCR 默认位后，必须保留：
  ```c
  instance->MCR |= CAN_MCR_TXFP;
  ```
- 预期 `MCR = 0x4C`（TXFP + ABOM + RFLM，NART=0）。任何初始化重构都必须用调试器/SWD 回读确认 `MCR & CAN_MCR_TXFP != 0`。
- **严禁**回退为默认的“ID → 邮箱号”仲裁；同 ID 的 24 帧背靠背突发会因此乱序。历史实测：修复前每轮突发 A 侧 `SeqGap/SeqDup` 各 +2、B 侧各 +1；TXFP=1 后 3 轮全 0。
- 改发送路径后，最低验证 T3：24 帧 × 3 轮，`SeqGap=SeqDup=TxDrop=0`。

### 2.2 严禁开启 LECIE

- `CAN_BxCAN_ConfigInterrupts()` 必须保留 `mask &= ~CAN_IER_LECIE;`，任何调用都无法打开 LECIE。
- `CAN1_SCE_IRQn` 只允许 `ERRIE + EWGIE + EPVIE + BOFIE`。禁止直接写 `CAN1->IER` 绕过该函数；禁止“为了看 LEC”临时开 LECIE。
- 原因：总线短接/断线时 LEC 持续更新，LECIE 会形成中断风暴并锁死 MCU。错误状态变化已由 ERRIE/EWGIE/EPVIE/BOFIE 覆盖。

### 2.3 非阻塞队列与临界区

- 发送只允许非阻塞路径：`BSP_CAN_Transmit()` 入队（或立即装填空闲邮箱），TX 空中断 `USB_HP_CAN1_TX_IRQHandler → BSP_CAN_TX_IRQHandler → tx_kick_locked()` 续装；**禁止在主循环里毫秒级忙等 RQCP/TXOK**。
- 队列深度：TX 32 帧、RX 32 帧，必须是 2 的幂；TX 满返回 `CAN_STATUS_ERROR_BUSY` 并累加 `tx_dropped`，不得静默丢帧。
- 共享索引/状态（TX head/tail、RX head/tail、统计）跨 ISR 与主循环时，使用**短 PRIMASK 临界区**（保存/恢复 `__get_PRIMASK()`），或严格单生产/单消费 + `volatile`。RX0 是唯一生产者、主循环是唯一消费者；TX 主循环生产、TX ISR 消费。
- 临界区内只做索引/拷贝，不调用 `Delay_ms`、不刷 OLED、不等待硬件。
- 过滤器运行中切换必须关中断并在 FINIT 内完成，避免搬入半配置帧。
- `BSP_CAN_Task()` 只做非阻塞服务（Rx Stall 到期恢复、错误状态轮询），不得引入阻塞。

### 2.4 FIFO 溢出必须闭环

- RX0 中断每轮先排空 FIFO0 到软件队列，然后调用 `CAN_BxCAN_TakeFifo0Overrun()`。
- 读到 FOVR0=1 必须：`fifo_overrun_count++`、`rx_dropped++`、`fifo0_overrun=1`（粘滞），并由函数写 `RF0R = CAN_RF0R_FOVR0`（W1C）立即清除。
- 软件接收队列满时继续排空硬件 FIFO，只丢帧并累加 `rx_dropped`；不得停在那里等主循环。
- 禁止只读 FOVR 不清除，禁止把 FOVR 打包隐藏；OLED Monitor 必须有独立 `FOVR` 项。

### 2.5 初始化退出超时不得“假就绪”

- 进入初始化：等 `INAK=1`，10 ms 超时 → `FAULT` + `CAN_STATUS_ERROR_TIMEOUT`。
- 退出初始化：等 `INAK=0`，100 ms 超时 → `FAULT` + `CAN_STATUS_ERROR_TIMEOUT`；**绝不能置 `READY`**。
- 上层必须把该错误显示到 OLED/测试状态，不能继续当可收发使用。`CAN_BxCAN_Stop()` 的超时分支可交给调用方 ForceReset，但也不得声称 READY。

### 2.6 Link 活性与 Bus-Off 必须解耦

- `link_state` 只表达应用层活性：
  - A：仅“收到匹配的有效 ACK”刷新 `s_last_valid_rx_tick`；
  - B：仅“收到有效请求”刷新 `s_last_valid_rx_tick`。
- 超时 = `3 × 当前发送周期`，下限 100 ms：PingPong 600 ms、DLC 900 ms、Stress 100 ms。超时只置 `LOST`，并累加 `link_lost_count`；A 额外累加 `timeout_count`，恢复累加 `link_recover_count`。
- Bus-Off 独立观测：ABOM=1 只负责控制器自动恢复；**禁止把 BOFF 映射成 Link**。使用 `boff_count`、`boff_recover_us`、`ew_count`、`ep_count`、`last_lec`。
- BOFF 重新武装窗口 500 ms：持续无 BOFF 满 500 ms 才允许统计下一次，防止 ABOM 快速进出导致计数暴涨。
- SCE 中断中捕获边沿并用 DWT 记录恢复耗时；不要在主循环轮询里重复计数。

### 2.7 帧格式与过滤器边界

- 只支持经典 CAN：DLC ≤ 8；标准帧 11-bit、扩展帧 29-bit；RTR 驱动层支持但应用未使用。
- 当前使用 Filter Bank 0（业务帧，标准/扩展随测试模式）+ Bank 1（对端心跳，标准帧）+
  Bank 2（对端 TP 帧 `0x120/0x121`，标准帧），三路均 32 位掩码、路由 FIFO0，且不单独过滤 RTR；
  三路在同一 `FINIT` 窗口内原子切换。
- 增加更多 ID / 节点 / 诊断分流必须继续扩展 Filter Bank，不要在单 Bank 上假装支持。
- 禁止引入 CAN FD、64 B 载荷、位速率切换（F103 硬件不支持）。

### 2.8 高负载压测 / 波特率切换 / 看门狗（P1-R3）

- **STRESS 档位**：`APP_TEST_MODE_STRESS=3` 的档位由 `g_can_test_stats.stress_level` 表达：
  `0=Legacy 10 ms`（历史语义，约 100 帧/s/节点）、`1=~30%`（650 帧/s/节点）、`2=~50%`（1,100 帧/s/节点）。
  档位切换只清 RTT 直方图/流水线时间戳，不清 CAN 控制器；档位只在 STRESS 模式生效。
- **发包节拍**：A 侧按 `pps × 经过毫秒` 积分补发，单轮最多 8 帧、`dt` 最多补 50 ms；B 侧仍“收一帧回一帧”。
  心跳 100 ms 独立发送，不占业务配额。500 kbit/s、8 字节标准帧按 112~120 bit/帧估算负载。
- **RTT 采样**：32 槽流水线时间戳环（按 Seq 低 5 位入环，消费后置无效），`rtt_hist[32]`
  为 64 µs 线性桶 + 15 级分段桶；`rtt_us_min/max` 保留精确值。**不要**把 Burst 帧写入时间戳环。
- **序号必须单调**：运行中切模式/档位/波特率时 **禁止** 把 `s_sequence` 归零，否则切换瞬间的在途应答会把
  对端期望序号基线推高，导致长期 `SeqDup` 误判（P1-R3 实测踩坑）。
- **波特率切换**：必须走 `BSP_CAN_InitWithBitrate()`（DeInit → 新 BTR → 重建 3-Bank 过滤），
  切换后 `reset_app_state()` + `configure_filter()`，并确认 `FA1R=0x7`、`FS1R=0x7`、`FFA1R=0`。
  运行入口：`g_can_bitrate_req`（1=250k，2=500k）或 `App_CAN_Test_SetBitrate()`；默认上电 500 kbit/s。
- **看门狗**：IWDG 一旦启动不可关闭；主循环每轮 `SysGuard_Feed()`。任何新增阻塞路径（>1 s）都必须
  评估是否喂狗。`DBGMCU_CR_DBG_IWDG_STOP` 只保证调试 halt 时不复位，不保证运行时。
  故障注入 `g_sys_crash_trigger=1` 仅用于板级验证，正式业务禁用。

### 2.9 测试状态机改动约束

- 保留 24 帧 Tx Burst、16-bit Seq 连续性检查、Link 3×周期超时、FOVR 粘滞计数、BOFF 500 ms 重新武装的语义。
- 改模式/切场景时，统计清零必须同步清 BSP 软件队列、FOVR 和硬件 FIFO；不得在运行中无说明地清零。
- 任何会改变统计口径的改动，必须在 `docs/hw_verify/<阶段目录>/` 追加说明并重跑对应 T 项。

## 3. 双 ST-Link 自动化烧录与非停机调试

### 3.1 工具链与探针路由

- 已验证：OpenOCD 0.12.0（`interface/stlink.cfg` + `target/stm32f1x.cfg`）、`gdb-multiarch` 17.1；本机无 `STM32_Programmer_CLI` / `st-info` / `st-flash`。
- 两个克隆 ST-Link 的 USB serial 含不可打印字节，**严禁用 `adapter serial` 筛选，严禁两个 OpenOCD 并发烧录/抢占**。
- 使用 `adapter usb location` 串行逐个操作：
  - A（PB7=GND，`node_role=0`）：`1-3.2`
  - B（PB7=悬空，`node_role=1`）：`1-3.3`
- 烧录命令模板（一次只跑一个，A/B 改 location）：
  ```bash
  openocd -f interface/stlink.cfg \
    -c "adapter usb location 1-3.2" \
    -c "adapter speed 1000" -f target/stm32f1x.cfg \
    -c "program build/Debug/can_menu.elf verify reset" -c shutdown
  ```
- 重新插拔 USB / 换口后，**先通过 SWD 读取 `g_can_test_stats.node_role` 确认 A/B 映射**，再烧录或注入；不得假设 `1-3.2`/`1-3.3` 永远对应同一块板。
- 每次烧录保留 `Program OK / Verified OK / Reset` 日志到 `docs/hw_verify/<阶段目录>/`；不要只凭“下载器返回 0”就宣称板级通过。

### 3.2 非停机观测铁律

- 优先使用 `tools/hw/` 的非停机通道：
  - `sample.py`：OpenOCD telnet `mdw` 连续读 `g_can_test_stats`，双板 CSV（首选）；
  - `ocd_telnet.py`：OpenOCD telnet 客户端（`mdw`/`mww`，不 halt）；
  - `menu_action.py`：写 RAM 中的 EC11 累计值/单击标志，走与真实旋钮/按键相同的主循环路径；
  - `gdb_target.py`：仅作兼容/离线读取；GDB 连接可能短暂 halt，**禁止在双板高速通信中使用**。
- 当前构建地址（P1-R3 构建，重建后必须用 `arm-none-eabi-nm` 复核，禁止盲用）：
  - `g_can_test_stats = 0x20001BD8`（200 B，`node_role` 偏移 `0x2E`；P1-R3 追加字段：`can_bitrate=+180`、`rtt_samples=+184`、`hl_tx_frames=+188`、`rtt_pending_miss=+192`、`stress_level=+196`、`hl_active=+197`、`rst_iwdg=+198`、`clk_degraded=+199`）
  - `g_can_tp_stats = 0x20001994`（52 B；`inject` 偏移 `+50`，`elapsed_ms` 偏移 `+44`）
  - `s_tp = 0x200019D8`（160 B，TP 上下文；仅调试查看）
  - EC11 累计值 `0x20000054`；单击标志 `0x20001448`
  - 菜单句柄 `0x20000F58`；Monitor 页 `0x200013F4`；主菜单 `0x200013B8`；Test 枚举 `0x200013B0`
  - E7 测试开关 RAM 直写：`s_hb_pause=0x20001A7A`、`s_inject_fault=0x20001A79`
    （仅限测试；正式操作走 Monitor 的 `HbPause` / `CrcInj` 菜单项）
  - E8 TP 故障触发 RAM 直写：`g_can_tp_stats.inject=0x200019C6`，写 `0x01`=TpDropCF、`0x02`=TpCorrupt（一次性）
    （正式操作走 Monitor 的 `TpDrop` / `TpCor` 菜单项，索引 41/42）
  - P1-R3 RAM 注入入口（`menu_action.py` 已封装）：
    `g_can_mode_req=0x20001BD4`（写 N=切 test_mode N-1，1..5）、
    `g_can_stress_level_req=0x20001BD3`（1=30%，2=50%，3=Legacy）、
    `g_can_bitrate_req=0x20001BD2`（1=250k，2=500k）；
    `g_rtt_hist=0x20001B92`（32×uint16=64 B）、
    `g_sys_reset_csr_raw=0x200019C8`、`g_sys_reset_cause=0x200019CC`、
    `g_sys_clock_degraded=0x200019CD`、`g_sys_crash_trigger=0x200019CE`、
    `g_sys_crash_active=0x200019CF`、`g_sys_iwdg_enabled=0x200019D0`
- **严禁在双板高速通信时用 GDB 直接 halt / 调用业务函数**：会人为制造暂停，污染 `FOVR`、`SeqGap`、RTT。必须停机时先停业务流量，并把该轮数据作废。
- 菜单动作注入后等待至少 120–150 ms 再采样；不要用 halt 方式“点菜单”。

## 4. 修改与构建门禁

- 每次改动后必须执行：
  ```bash
  cmake --build build/Debug --clean-first
  ```
  要求 **0 error / 0 warning**。基线 `4d630b8` 曾有 3 条 unused-function warning；当前为 0，不得重新引入。
- 确认 `build/Debug/can_menu.bin` 由 `POST_BUILD` 重新生成：检查 mtime、size、SHA-256，且与 ELF 同批构建。
- 回复/提交说明必须报告：FLASH 字节数与百分比、RAM 字节数与百分比、相对 **上一轮基线** 的单轮增量（当前 P1-R3 `43,916 / 8,864`；相对 E8 `44,528 / 8,568` 为 `-612 / +296`；相对 `39,980 / 7,984` 累计 `+3,936 / +880`）、warning 数。
- 修改 OLED Monitor 显示项或测试状态机时：
  - 同步更新 `can_monitor_snapshot_t` 与 `memcmp` 比对字段，不能只改显示函数；
  - 必须覆盖 `Tx / Rx / ACK / TO / TEC / REC / RTT / FOVR / BOFF / Lost / Recover / TxDrop / QPeak / SeqGap / BoffUs / Link / Step` 等动态项；
  - 保持 `APP_MONITOR_MIN_REFRESH_MS = 100` 的最短刷新节流；重新进入 Monitor 时 `snap_valid=0` 立即刷新一次；
  - 不得在刷新路径加入阻塞延时或整屏无差别重绘，避免拖慢主循环、漏刷关键故障计数。
- 改 ISR / 队列 / 错误状态机后，最低回归：T1（60 s 零丢帧）、T3（24 帧 × 3 轮零 gap/dup/drop）、T4（Mute 检出与恢复）、T6（FOVR 3/3 清除恢复）；有条件再跑 T2 90 s、T5 限流短接。
- 改高负载/波特率/看门狗路径后，最低回归：HL-1（30% 60 s）、HL-2（50% 60 s）、HL-3（250k/500k 失配 + 免复位恢复）、HL-4（IWDG 复位 + E8 TP 回归）；证据命名见 `docs/hw_verify/P1_R3_highload_iwdg/hl1_*` ~ `hl4_*`。
- 不在本文件里写“已通过”而不给 CSV/日志路径；证据放 `docs/hw_verify/<阶段目录>/`。

## 5. 工作流与安全约束

- 仅限本地文件修改、构建与本地板级调试。**未经用户明确指令，严禁 `git push`、打 tag、发布 release、上传到任何远端或第三方服务。**
- 不主动联网；不拉取/覆盖远端分支；不删除历史证据、`docs/hw_verify/` CSV、烧录日志或 `docs/hw_verify/P0_R2_driver_and_txfp/baseline_artifacts/`。
- 诚实验证红线：
  - “编译通过” ≠ “板级实测通过”；
  - 未上板写 `◐ 未上板`；
  - 某项测试受客观条件限制时，在该条目写明验证口径，不在每轮报告中重复仪器清单；
  - 不得把间接通联写成“物理层已验证”；
  - 不得把单次 Pass 写成“长期稳定”或“量产可用”。
- 硬件安全：先共地再上电；短接/异常注入使用限流电源，时间尽量短；TJA1050 仅 5 V；不做 12 V/24 V、EMC、功能安全或 CAN FD 实验；改接线后先测 60 Ω 再上电。
- 若用户指令与本文件冲突，先指出冲突并请求确认；本会话审批提示可能被关闭，不得把“没有弹审批”理解为已获授权。

---

**维护规则**：只有完成一次可复现的 clean build 与对应板级/静态验证后，才允许更新第 1.2 节资源基线；更新时保留旧值并在括号中注明日期与证据文件。新增实验后同步更新 `docs/CAN_Experiment_Summary.md` 的能力演进表与实测汇总表，不把台账数字当作新证据。
