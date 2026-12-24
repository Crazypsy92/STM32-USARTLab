# P0-R2-HW — 双 ST-Link 烧录与 T1~T6 板级实测记录

- 日期：2026-12-11
- 工具链：OpenOCD 0.12.0（`interface/stlink.cfg` + `target/stm32f1x.cfg`）、`gdb-multiarch` 17.1
- 本机无 `STM32_Programmer_CLI` / `st-info` / `st-flash`，故使用 OpenOCD。
- 观测方式：SWD 非停机读 RAM（OpenOCD `mdw`，AHB-AP），读取 `g_can_test_stats`（`0x20001864`）。
  菜单动作通过写 RAM 中的 EC11 累计值/单击标志注入，与真实旋钮/按键走同一条主循环路径，不停止 CPU。
- 证据目录：`docs/hw_verify/P0_R2_driver_and_txfp/`（CSV + 烧录日志）。

## 1. 双 ST-Link 烧录与复位记录

### 1.1 探针与目标识别

| 角色 | USB location | ST-Link 标识 | DBGMCU IDCODE | Flash size 寄存器 | UID (96-bit) | 目标电压 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| A（PB7 接 GND，`node_role=0`） | `1-3.2` | STLINK V2J24S4 (API v2) | `0x00006410` | `0x0080` → 128 KiB | `0671FF37 3634574E 43164621` | 3.13 V |
| B（PB7 悬空，`node_role=1`） | `1-3.3` | STLINK V2J48S7 (API v2) | `0x20036410` | `0x0080` → 128 KiB | `12171D08 303018A2 32303030` | 3.13 V |

- 两个克隆探针的 USB serial 为二进制/乱码（`1-3.2` 为 `...000002`，`1-3.3` 为
  `54C3BF6F067871515244312267` 含不可打印字节），不适合作为 `adapter serial` 参数。
  改用 **`adapter usb location <bus-port>`** 串行选择，避免双探针并发争用。
- Flash size 寄存器两板均读出 128 KiB，与 C8T6 标称 64 KiB 不符；按实测记录。
  当前 bin 约 40 KB，64/128 KiB 均可容纳。

### 1.2 烧录与校验

| 阶段 | 产物 / SHA-256 | A (`1-3.2`) | B (`1-3.3`) |
| :--- | :--- | :--- | :--- |
| 基线（P0-R2 原产物） | `can_menu.bin` `185D736D…FDE5`；`can_menu.elf` `B0D9076C…B1D` | Program OK / Verified OK / Reset | Program OK / Verified OK / Reset |
| 修复后（TXFP） | `can_menu.bin` `1FEEFC66…4426`；`can_menu.elf` `E40B853E…FDA6` | Program OK / Verified OK / Reset | Program OK / Verified OK / Reset |

- 烧录命令（按 USB 位置逐个执行，未并发）：
  ```
  openocd -f interface/stlink.cfg -c "adapter usb location 1-3.2" \
          -c "adapter speed 1000" -f target/stm32f1x.cfg \
          -c "program build/Debug/can_menu.elf verify reset" -c shutdown
  ```
- 烧录后运行状态：两板 `state=2`（RUNNING），`link_state=0`（OK），
  `node_role` 分别为 0 / 1；PC13 按 200 ms（PingPong）翻转。
- 基线产物已备份到 `docs/hw_verify/P0_R2_driver_and_txfp/baseline_artifacts/`。

### 1.3 物理链路先验检查（重要）

首次上电实测时链路**不通**：A 侧 EP/BOFF 计数快速上涨（3 s 内 EP≈4533、BOFF≈9095），
B 侧 ESR=0、RX=0（完全看不到总线）。通过 SWD 驱动 PB9/PA12 并回读 PB8/PA11 做了
TX→RX 连续性检查，确认：

- 固件引脚/重映射正确：CAN1 部分重映射 2（PB8=RX、PB9=TX），OLED 用 PB10/PB11，不冲突。
- B 板收发器自环正常（PB9 拉低时 PB8 跟随为低）；A 板收发器不响应。
- 判定为 A 板 TJA1050 供电/接线问题，不是固件问题。

按人工提示检查/重接后，双板恢复：A/B 各 21 帧 TX/RX、21 ACK、TEC=REC=0、Link=OK。
**该次人工重接是后续 T1~T6 有效的前提。**

## 2. T1~T6 板级实测结果

| 项 | 测试条件 | 实测关键值 | 判定 | 备注 |
| :--- | :--- | :--- | :--- | :--- |
| **T1** | PingPong，200 ms，60 s；寄存器 SP=83.33% | A：TX/ACK/RX **+297 / 297 / 297**（59.38 s）；RTT **519–557 µs**（last 536）；B：TX/RX +297；两板 TEC=REC=0；TO/LOST/TxDrop/SeqGap/SeqDup/FOVR/RxDrop **全 0**；Link=0 | **Pass** | BTR=`0x012D0003`：BRP=4、TS1=14、TS2=3、SJW=2，18 TQ、2.000 µs、SP=83.33%。**采样点/位时间/60 Ω 物理实测缺仪器待复核** |
| **T2** | Stress，10 ms，90 s | A：TX/ACK/RX **+8911 / 8911 / 8911**（89.1 s）；B：TX/RX +8911；RTT **509–9447 µs**（last 531）；TO/LOST/SeqGap/SeqDup/FOVR/RxDrop/TxDrop **全 0**；TEC=REC=0；Link=0 | **Pass** | 90 s 内无 LOST/TO 误报；SeqGap/SeqDup=0 |
| **T3** | A 板连续 3 次 Tx Burst，每次 24 帧 | A：ACK **+85**（72 突发 + 13 周期），QPeak **19**，TxDrop **0**；B：RX +85，QPeak 18；两板 SeqGap/SeqDup **0**，FOVR/RxDrop 0；RTT max 8940 µs；TEC=0 | **Pass**（修复后） | 修复前每轮突发：A SeqGap/SeqDup **各 +2**、B **各 +1**（可复现，见第 3 节）。修复后 3 轮均 0 |
| **T4** | B Mute ON 约 2.6 s → OFF；PingPong | ON 后 A 在 **≈591 ms** 采样点转 LOST（阈值 600 ms，80 ms 采样粒度，实际落 591–671 ms）；TO +1、LOST +1、ACK 冻结；A/B **TEC=0**；B `reply_suppressed_count +13`、B Link 保持 OK；OFF 后 **≤200 ms**（一个周期）A 回 OK，RECOV +1、ACK 恢复；A SeqGap +13（预期丢失的 13 个序号） | **Pass** | Mute 期硬件 ACK 仍存在，所以 A 的 TEC 不涨，仅应用层超时 |
| **T5** | Stress 下人工短接 CANH–CANL 一次（50–100 ms，人工执行） | A：BOFF **+1**、`boff_recover_us=3173 µs`、EP +4、EW +2；B：BOFF **+1**、`boff_recover_us=7157 µs`、EP +27、EW +10；短接后两板 TEC=REC=0、Link=OK；随后 10 s 各 962 帧，零新增错误、计数持续增长 | **Pass**（有边界说明） | 短接发生在 60 s 采样窗口结束之后，由固件累计计数器捕获，**未取得短接瞬间时序**；短接时长未用仪器测量。EP/EW 即 SCE 边沿计数 |
| **T6** | A Stress；B Rx Stall 50 ms × 3（间隔约 1 s） | B：FOVR **+3**、RxDrop **+3**；rx 由 1411→1823（**+412 帧/4.2 s**，约 98 帧/s）；Link 始终 0、TEC=0、无 LOST/恢复事件；A：ACK +404、TO/LOST=0；B SeqGap +6（被丢弃帧导致的预期跳号） | **Pass** | 每次 Stall 恰好 +1 FOVR/+1 RxDrop，清除后自动恢复收帧 |

### 2.1 明细时间线（关键判定点）

- T4：B Mute ON `t=0.265 s`；A 最后 ACK `t=0.265 s`；A LOST `t=0.856 s`；
  B Mute OFF `t=2.882 s`；A 回 OK/首个新 ACK `t=2.882 s`。
- T5：60 s 监控窗口首/末均为 BOFF=0、EP=0、EW=0、TEC=0；用户短接后读回
  A/B BOFF=1；10 s 复测零新增 BOFF/EP，Link=0。
- T6：三次 Stall 分别在 `t=0.334 / 1.300 / 2.318 s`；每次 FOVR/RxDrop 立即 +1，
  `link_state` 全程 0。

## 3. 代码/配置改动清单

**有代码改动（1 处，已实测核验的 Bug 修复）**

- 文件：`BSP/Src/can_bxcan.c`，`CAN_BxCAN_Init()`
- 改动：在清除 MCR 默认位后增加
  ```c
  /* 发送邮箱按请求顺序（FIFO）仲裁，而非默认的 ID/邮箱号优先级 */
  instance->MCR |= CAN_MCR_TXFP;
  ```
- 原因：bxCAN 默认按“ID → 邮箱号”仲裁；同 ID 的 24 帧突发中，邮箱 0 先空出并被
  新帧占用后，新帧会抢在仍在排队的邮箱 1/2 旧帧之前发送，导致总线乱序。
- 实测证据（修复前，可复现）：每轮 24 帧突发 → A 侧 `SeqGap/SeqDup` 各 **+2**，
  B 侧各 **+1**；TxDrop=0、无丢帧。修复后（TXFP=1，MCR=`0x4C`）：
  3 轮突发 SeqGap/SeqDup **全 0**，QPeak=19，TxDrop=0。
- 其余业务源码未改。新增的 `tools/hw/*.py` 仅为本次 SWD 观测/菜单注入测试脚本，
  不参与固件编译；`docs/hw_verify/` 为测试证据，均未提交远端。
- 重新构建后产物：bin `1FEEFC66…4426`，Flash 39980 B（61.0%），RAM 7984 B（38.98%）。

## 4. 已知限制与下一步待办

1. **缺仪器待复核**：无示波器/万用表/CAN 分析仪，以下未实测：
   - 位时间 2.000 µs ±0.5%、采样点 83.33% ±2%、SJW 波形；
   - 断电 CANH–CANL 60 Ω ±5%、显性/隐性差分电平；
   - T5 短接实际时长（人工“约 50–100 ms”，未用仪器测）。
2. **RTT 口径**：DWT 从“应用入队”到“收到 ACK”，含队列/主循环/OLED 等待；
   Stress 下 max 9.4 ms，属实测值，不等同于仪器级总线延迟。
3. **观测通道**：无 UART/RTT，使用 SWD 非停机读 RAM；菜单动作通过 RAM 注入
   （EC11 累加值 + 单击标志），不是物理旋钮/按键。GDB 直接调函数会短暂停机，
   早期一次 GDB 触发 T3 曾引入 FOVR/SeqGap 污染，最终 T3 改用非停机菜单注入。
4. **探针标识**：克隆 ST-Link serial 不可用，依赖 USB 端口位置（`1-3.2`/`1-3.3`）；
   重新插拔/换口后映射可能变化，需重新读取 `node_role` 确认 A/B。
5. **Flash 容量**：IDCODE 与 flash size 寄存器读出 128 KiB，与 C8T6 标称 64 KiB
   不一致；按实测记录，未做容量边界写入测试。
6. **T5 时序**：短接晚于采样窗口，未捕获短接瞬间 CSV；仅有固件 BOFF/recover 计数器。
   建议在限流电源/示波器下重做并抓取 H-L 波形。
7. **长稳**：T2 仅 90 s；E6 要求的 10 min/1 h、温度/电源边界、CAN 分析仪独立抓包
   仍未做。
8. **后续**：E1 物理层仪器化测量；T5 受控短接复测；T2 长稳；T4 600/1000 ms 边界
   多点测试；T6 更多次 Stall/不同间隔；为 T1~T6 增加 UART/RTT 日志通道。

## 5. 证据文件

| 文件 | 内容 |
| :--- | :--- |
| `docs/hw_verify/P0_R2_driver_and_txfp/flash_1-3.2.log` / `flash_1-3.3.log` | 基线烧录/校验日志 |
| `docs/hw_verify/P0_R2_driver_and_txfp/flash_fix_1-3.2.log` / `flash_fix_1-3.3.log` | 修复后烧录/校验日志 |
| `docs/hw_verify/P0_R2_driver_and_txfp/t1_pingpong_fixed_60s.csv` | T1 60 s 双板逐秒计数 |
| `docs/hw_verify/P0_R2_driver_and_txfp/t2_stress_fixed_90s.csv` | T2 90 s Stress 逐秒计数 |
| `docs/hw_verify/P0_R2_driver_and_txfp/t3_burst_fixed.csv` | T3 三轮突发 20 Hz 采样 |
| `docs/hw_verify/P0_R2_driver_and_txfp/t4_bmute.csv` | T4 Mute ON/OFF 12.5 Hz 采样 |
| `docs/hw_verify/P0_R2_driver_and_txfp/t5_short.csv` | T5 短接前 60 s 监控（无事件） |
| `docs/hw_verify/P0_R2_driver_and_txfp/t5_post_short_10s.csv` | T5 短接后 10 s 健康检查 |
| `docs/hw_verify/P0_R2_driver_and_txfp/t6_rxstall.csv` | T6 三次 Rx Stall 25 Hz 采样 |
| `docs/hw_verify/P0_R2_driver_and_txfp/baseline_artifacts/` | P0-R2 基线 bin/elf 备份 |
