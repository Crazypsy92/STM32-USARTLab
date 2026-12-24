# R3 环形队列极限边界 / 异常恢复压测 / 适用场景定级（轻量模式）

> 实测时间：2026-12-22 22:02–22:07（Asia/Shanghai）。
> 硬件：`/dev/ttyUSB0`（CH340 USB-TTL）↔ USART1 PA9/PA10，ST-Link OpenOCD（127.0.0.1:4444，SWD 仅读写 RAM/寄存器，不 halt）。
> 固件：`build/Debug/Circular_Queue.elf`，SHA-256 `021723a804121ecd7b3026ef4282332afbf64e6086f852e1f29649b55c6f2f5a`。
> **本次未修改、未重编译、未烧录固件**；仅新增 PC 测试脚本与实测原始数据。

## 1. 变更/产物清单

| 文件 | 内容 |
| :--- | :--- |
| `tools/hw/r3_limit_stress.py` | R3 四项压测脚本（纯标准库；SWD 调 BRR/模式，真实菜单注入 Flush RX / Clr Stats） |
| `raw_results.json` | 全部测试汇总原始数据 |
| `01_error_recovery.json` / `02_baud_ladder.json` / `03_critical_packets.json` / `04_soak.json` | 各分项原始 JSON |
| `soak_snapshots.jsonl` | 烤机每 10 s 落盘的 9 条统计快照 |
| `run.log` | 时间戳运行日志 |

脚本要点：符号地址运行时由 `arm-none-eabi-nm` 解析当前 ELF；波特率通过 SWD 修改 `USART1->BRR`（先关 UE、写 BRR、清 SR/DR、再开 UE）；Echo/VOFA 开关写的是菜单回调相同的 RAM 字节；`Flush RX`/`Clr Stats` 通过 EC11/按键注入真实菜单项（Ring 页 item 5 / item 4）。测完已恢复默认固件基线（`BRR=0x271` 即 115200，Echo=0，Vofa=1）。

## 2. ① 异常恢复测试（全部 PASS）

| 子项 | 实测原始值 | 结论 |
| :--- | :--- | :--- |
| RX 溢出恢复 | Echo off/VOFA on 发 2048 B：`rx_total +1024`、`rx_drop +1024`、`rx_used=1024`；菜单 `Flush RX` 后 RX 环 `head=tail=0, used=0`；切 Echo 发 2048 B：收到 2048 B，**wrong=0、lost=0、good_frames=8/8**；恢复期间 `rx_drop/tx_drop/fe/ne/ore/pe=0` | **PASS**；Flush RX 能干净复位队列并重新同步 `RxDmaPos` |
| 错误波特率 FE/NE | PC 9600 发 128 B（64×0x00+64×0xAA），MCU 保持 115200：`rx_fe +320`、`rx_total +320`（错误字节进入 RX 环，属预期）、`ne/ore/pe=0`；切回 115200 发 200 B 探针：`rx_total +200`，`fe/ne/ore/pe=0`；Flush + Echo 2048 B：**wrong=0、lost=0、good_frames=8/8** | **PASS**；USART1 未锁死；错误字节需 Flush/应用丢弃 |
| ORE 硬件注入 | SWD 清 `USART1->CR3.DMAR`（0x40→0x00）灌 64 B 再恢复：`rx_ore +1`、`rx_total +0`、`idle +1`，SR=0x1C0；CR3 回读 0x40；随后 200 B 探针 `rx_total +200`、`ore/fe/ne/pe=0`；Flush + Echo 2048 B：**wrong=0、lost=0、good_frames=8/8** | **PASS**；ORE 被正确清除，不锁死；丢失的 64 B 为 ORE 期间硬件未收进的字节 |

**代码核验（未发现缺清除逻辑）**：`BSP/Src/My_Usart.c` 的 `myuart_handle_errors()`（106–120 行）计数后执行 **读 SR → 读 DR**，可清除 ORE/FE/NE/PE；`MyUart_USART_IRQHandler()`（284–315 行）在错误分支置 `need_rx_poll` 并搬运 DMA 增量，IDLE 分支（305–307 行）调用 `LL_USART_ClearFlag_IDLE`；`MyUart_FlushRx()`（251–259 行）在 PRIMASK 临界区内 `ring_buffer_reset()` 并按当前 CNDTR 重算 `RxDmaPos`。因此本次未发现需要修复的 ORE 锁死/缺清标志 Bug，**不改固件**。

## 3. ② 波特率阶梯与全双工拐点（全部 PASS）

测试方法：`brr = 72 MHz / baud`（OVER8=0）：115200→0x271、230400→0x138、460800→0x9C、921600→0x4E（后三档实际波特率 +0.16%，在容差内）。每档纯 Echo 连续 `11520/23040/46080/92160 B`（约 1 s 线速），并测试 VOFA 10 Hz 输出 + PC 盲发突发、Echo+VOFA 并行 + PC 突发。

### 3.1 纯 Echo 满速

| 波特率 | 发送/接收 | 逐字节 | 实测吞吐 | 占理论线速 | rx_drop | tx_drop | rx_fe/ne/ore/pe | 环峰值 rx/tx |
| ---: | :--- | :---: | ---: | ---: | ---: | ---: | :---: | :---: |
| 115200 | 11520 / 11520 | 完全一致 | 11516.7 B/s | 99.97% | 0 | 0 | 0/0/0/0 | 1 / 18 B |
| 230400 | 23040 / 23040 | 完全一致 | 23070.6 B/s | 100.13% | 0 | 0 | 0/0/0/0 | 1 / 1 B |
| 460800 | 46080 / 46080 | 完全一致 | 45978.8 B/s | 99.78% | 0 | 0 | 0/0/0/0 | 4 / 3 B |
| 921600 | 92160 / 92160 | 完全一致 | 81664.3 B/s | 88.61% | 0 | 0 | 0/0/0/0 | 8 / 8 B |

### 3.2 VOFA / PC 突发背压

| 波特率 | VOFA-only + PC 盲发突发：sent / rx_total+ / rx_drop+ / VOFA Hz / NE | Echo+VOFA+PC 突发：sent / 去 VOFA 后 Echo 一致 / Echo B/s / rx_drop / tx_drop / VOFA Hz / NE |
| ---: | :--- | :--- |
| 115200 | 19456 / 1024 / 18432 / 10.38 Hz / 0 | 18432 / 完全一致 / 11013.1 / 0 / 0 / 10.76 Hz / 9 |
| 230400 | 36864 / 1024 / 35840 / 10.89 Hz / 0 | 35840 / 完全一致 / 22094.0 / 0 / 0 / 10.48 Hz / 0 |
| 460800 | 70656 / 1024 / 69632 / 10.68 Hz / 0 | 70144 / 完全一致 / 44192.6 / 0 / 0 / 10.71 Hz / 0 |
| 921600 | 126976 / 1024 / 125952 / 10.79 Hz / 13 | 122880 / 完全一致 / 78038.2 / 0 / 0 / 10.80 Hz / 46 |

**拐点与根因**：
1. **数据完整性/锁死没有出现波特率拐点**：115200→921600 纯 Echo 全部逐字节一致，FE/ORE/PE/DMA error 全 0，队列峰值仅 ≤8 B；最高无错档 **921600**。
2. **首个性能拐点在 921600**：纯 Echo 吞吐从 ≤460800 的约 100% 线速降到 **88.61%**（81.66 KB/s，理论 92.16 KB/s）。同时 MCU 环峰值仅 8 B/8 B、零丢弃、零错误，说明不是 MCU 主循环/1024 B RX 环/512 B TX 环处理不过来，而是 **CH340/USB-TTL + PC 发送节流（USB 调度/驱动）侧的有效吞吐上限**；同一 921600 在 90 s 烤机中平均 81.56 KB/s，结论一致。
3. **软件/缓冲区瓶颈点**：只要 Echo off（无 RX 消费者，如 VOFA 模式）且 PC 一次灌入 >1024 B，任何波特率都会 `rx_drop = sent - 1024`，`rx_total` 上限 1024；此时 FE/ORE/PE=0、VOFA 仍稳定 10 Hz，故是 **RX 环容量/无反压** 而非物理层。Echo 开启或 Echo+VOFA 并行时，四档均零丢弃、逐字节一致、VOFA 维持约 10.5–10.8 Hz。
4. **偶发 `rx_ne` 计数**：在数据完全逐字节一致的情况下，部分运行出现 RX 噪声错误标志（如 921600 VOFA 突发 +13、Echo+VOFA +46，115200 Echo+VOFA +9；纯 Echo 各档为 0，90 s 烤机为 0）。同配置不同次运行差异大、且 `fe/ore/pe=0`、无错字节，归类为 **CH340/USB-TTL/线缆侧偶发物理层噪声标志**，不是队列/驱动逻辑导致的数据错误；但需在工程应用中用协议 CRC/重试兜底，后续建议换 USB-UART 或示波器确认。

## 4. ③ 临界包长与碎片回绕（PASS）

在最高无错档 921600、Echo 模式：`1 B / 17 B / 511 B / 1023 B / 1024 B / 1025 B` 循环 6 轮，共 **36 包 / 21606 B**。每包发送后 `tcdrain()` + 2 ms 真实线空闲间隔，制造 DMA+IDLE 边界。

- 逐字节比对：`exact=True`，wrong=0，lost=0，extra=0；
- `rx_idle_events +36`（与 36 个包一一对应）、`rx_dma_wrap +337`（64 B DMA 多圈回卷）；
- `rx_drop=0`、`tx_drop=0`、`fe/ne/ore/pe=0`，RX/TX 环末态均为空。

结论：未发现 1024/1025 对齐、DMA 回卷或 DMA+IDLE 衔接 Bug。

## 5. ④ 90 s 连续烤机（PASS）

在 921600 下连续全双工回环 90 s（实际连续发送 90.486 s），发送 7,391,232 B、接收 7,391,232 B：

- 逐字节完全一致：`good_frames=28872`、`bad_frames=0`、wrong=0、lost=0、extra=0；
- `rx_drop=0`、`tx_drop=0`、`rx_fe/ne/ore/pe=0`、`rx_dma_err=0`；
- `rx_total = tx_total = tx_sent = 7,391,232`，环峰值 8 B/8 B；
- 16 位 head/tail 指针校验：RX `head/tail=51200=51200`、TX `head/tail=7424=7424`，与期望值完全相等，末态环 used=0，**无指针漂移/卡环**；
- `g_sys_reset_cause` 起止均为 `0x0C`（OpenOCD SW+PIN 复位位，未新增 IWDG/POR），`g_sys_clock_degraded` 起止 0，**烤机期间未发生看门狗复位或时钟降级**；
- 每 10 s 快照（共 9 条，见 `soak_snapshots.jsonl`）全部 `rx_drop/tx_drop/fe/ne/ore/pe=0`，在途字节数始终很小；
- 平均回环吞吐 **81,558.4 B/s**（约 88.5% 理论线速），与 3.1 的 921600 瓶颈一致。

## 6. 适用场景边界表

| 场景 | 判定 | 实测依据 | 风险 / 最小建议 |
| :--- | :--- | :--- | :--- |
| 调试波形 / VOFA+ FireWater（10 Hz 文本帧） | **完全够用** | 115200–921600 下 VOFA 10.4–10.9 Hz，并存 PC 突发时仍保持约 10.8 Hz；无 FE/ORE/PE | 菜单正常模式 Echo 与 VOFA 互斥；VOFA 模式下 Echo off，不要同时向 MCU 盲发 >1 KB 数据 |
| AT 指令、菜单交互、低速请求-响应（短帧） | **完全够用** | 115200–460800 纯 Echo 逐字节一致、零丢零错；921600 亦一致 | 921600 有效吞吐约 88.6%，长批量传输别按理论 92.16 KB/s 估时 |
| GPS / Modbus / 常规传感器轮询透传（115200/230400，周期帧） | **完全够用** | 四档纯 Echo 100% 字节正确；1024 B 环可吸收短时突发，Echo/消费者存在时零丢 | 单次突发 >1 KB 且应用未及时消费时可能丢；应用层需按协议重试/校验 |
| 921600 持续全双工高吞吐、接近线速 | **存在风险（边界受限）** | 纯 Echo 实测 81.66 KB/s = 88.61% 线速；90 s 平均 81.56 KB/s；MCU 环峰值仅 8 B、无丢弃 | 瓶颈在 CH340/USB-TTL/PC 侧的有效吞吐；若必须接近 92 KB/s，优先换 CP2102/FT232/FT2232 或降低波特率，纯改 MCU 队列无收益 |
| Echo off（如纯 VOFA 模式）下 PC 盲发 >1024 B 突发 | **风险 / 不适用** | 四档均 `rx_drop = sent - 1024`；`rx_total` 止于 1024；VOFA 仍输出、系统 alive | 这是无消费者 + 1024 B RX 环的容量上限；需要要么开 Echo/应用消费，要么加协议流控/ACK，或按需扩大 RX 环 |
| 90 s 连续全双工回环（调试/短时老化） | **通过本次验证** | 7.39 MB 逐字节一致，0 丢 0 错，head/tail 指针精确，0 复位 | 单次 90 s 通过 ≠ 长期/量产；量产仍需重复老化、温漂/干扰测试 |
| 工业现场 / 长线 / 强干扰 / 量产 | **存在风险** | 数据逐字节正确，但部分运行出现偶发 `rx_ne`（单次最高 +46，其他次为 0），FE/ORE/PE=0 | 3.3 V TTL 短距接线、共地/屏蔽与 USB-UART 质量；应用层加 CRC/重试；必要时加隔离收发器或换工业级 USB 转串口 |
| Echo + VOFA 同时输出（绕过菜单互斥） | **本次测试可用** | 四档均 Echo 逐字节一致、rx/tx drop=0、VOFA 约 10.5–10.8 Hz | 正常菜单不允许同时开；若应用需并存，确认 TX 环 512 B 余量及行级时序，勿把“通过”当量产承诺 |

**若要突破当前瓶颈的最小改动**：
1. **物理层优先**：先用另一款 USB-UART（CP2102/FT232/FT2232）或降波特率复测；若 921600 线速起来，则无需改固件。
2. **若要在无消费者时吸收 >1 KB PC 突发**：改 `BSP/Inc/My_Usart.h` 的 `UART_RX_RING_SIZE` 1024→2048/4096（可选 TX 512→1024/2048），必须保持 2 的幂，并同步 `BSP/Src/app_menu_test.c` 的 About/Ring 显示文本（如 `"Ring 1024/512"`）；当前 RAM 8,216 B，增至 4096 RX + 1024 TX 仍在 16 KiB 护栏内；改后按 AGENTS.md 重新 clean build 并复跑 R2/R3。
3. **需要确定性背压**：加 RTS/CTS 硬件流控（当前未接线/未配置）或协议级 ACK/分块；否则只能靠扩大环 + 主机限速。
4. **NE 噪声**：优先改接线/共地/屏蔽或换 USB-UART；固件已有清除逻辑无需补；应用层应保留 CRC/重试。

## 7. 遗留问题

1. 偶发 `rx_ne` 的物理根因尚未用示波器/USB 协议分析仪量化隔离（CH340、线缆、USB 供电/主机调度均可能）；目前基于“同配置不同次计数随机、字节完全正确、FE/ORE/PE=0”归为物理层侧。
2. 仅验证到 921600，未测更高波特率，也未测长时间（>90 s）/多次重复烤机；不能据此宣称长期稳定或量产可用。
3. Echo+VOFA 并行是 SWD 绕过菜单互斥的压测态，不是正常 UI 路径。
4. 测试依赖运行中的 OpenOCD（127.0.0.1:4444）与 CH340 `/dev/ttyUSB0`；重插/重新枚举后需重启 OpenOCD 并重新确认链路。
5. 固件未改动；若后续按建议调整环大小或 DMA，请同步更新 `My_Usart.h`、`app_menu_test.c` 显示语义并重新执行 R2/R3。
