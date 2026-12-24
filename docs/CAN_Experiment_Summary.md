# CAN 实验总台账（4d630b8 → P1-R3）

> 汇总日期：2026-12-11  
> 范围：本仓库全部已记录实验——早期定性测试 → P0-R1/P0-R2 → P1-R1/E7 → P1-R2/E8 → P1-R3（高负载/波特率失配/IWDG）。  
> 数据口径：所有数字取自 `docs/` 与 `docs/hw_verify/` 下的原始报告、CSV、构建/烧录日志；本轮不重跑、不改源码、不烧录。  
> 判定口径：✅ 板级实测；◐ 代码/寄存器核验；早期“定性通过”单独标注，不等同于量化验收。

---

## 1. 项目能力演进总览

| 阶段 | 核心能力变化 | 关键硬件 / 协议配置 | FLASH | RAM | 相对上一阶段 |
| :--- | :--- | :--- | ---: | ---: | :--- |
| **初始基线** `4d630b8` | 寄存器级 bxCAN 驱动 + 双节点测试应用：PingPong / DLC 扫描 / 扩展帧 / Stress / Loop / Silent；轮询收发、单 Bank 过滤、20 ms 阻塞发送、无发送队列、FOVR 只读不清除；500 ms 链路超时实际不可达，INAK 退出超时可被忽略 | 2 × F103C8T6 + 2 × TJA1050，500 kbit/s；BRP=4、TS1=13、TS2=4、SJW=1，18 TQ，SP=77.78%；Filter Bank 0；无 CAN RX/TX/SCE 中断 | **35,004 B**（53.41%） | **6,256 B**（30.55%） | —（3 条 unused-function warning） |
| **P0-R1** 中断/队列底座 | RX0 / TX / SCE 中断化；TX/RX 各 32 帧软件队列；非阻塞发送 + TX 空中断续装；FOVR 粘滞计数并 W1C 清除；BOFF/EP/EW 计数与恢复耗时；Link 改为独立 `last_valid_rx_tick` + 3×周期超时；INAK 进入/退出超时置 FAULT，不再“假就绪” | 位时序改为 BRP=4、TS1=14、TS2=3、SJW=2，18 TQ，SP=83.33%，BTR=`0x012D0003`；仍为 Bank 0 单过滤 | **39,980 B**（61.00%） | **7,984 B**（38.98%） | **+4,976 B / +1,728 B**；0 warning |
| **P0-R2** TXFP 顺序修复 | 发送严格按请求顺序：初始化时置位 `CAN_MCR_TXFP`，消除同 ID 背靠背突发中“新帧抢占旧邮箱”导致的乱序；`MCR=0x4C` | 与 P0-R1 相同；TXFP=1、RFLM=1、ABOM=1、NART=0 | **39,980 B**（61.00%） | **7,984 B**（38.98%） | 0 / 0（仅 MCR 位变化） |
| **P1-R1 / E7** 帧格式 v1 + 心跳 | 固定 DLC=8 协议帧：4-bit 滚动计数 + msg_type + 16-bit seq/val + CRC-8/ATM；A/B 独立心跳 `0x110/0x111`，100 ms 周期 / 300 ms 超时；CrcInj、HbPause 故障注入；Bank0 业务 + Bank1 对端心跳，FINIT 内原子切换 | 500 kbit/s；双 Bank 32 位掩码、FIFO0；心跳与业务共用调度但互不阻塞 | **42,024 B**（64.12%） | **8,200 B**（40.04%） | **+2,044 B / +216 B**；距 +2,048 B 红线仅余 **4 B**；0 warning |
| **P1-R2 / E8** 32 B CAN-TP + 3-Bank | 轻量 FF/CF/FC 多帧拆包/重组，32 B 测试载荷，整包 CRC-8、CF 序号检查、接收 120 ms / 发送 190 ms 超时；Bank2 增加对端 TP 帧；三 Bank 原子切换；TP-1~TP-4 全通过 | 500 kbit/s；A→B `0x120`、B→A `0x121`；Bank0 业务 / Bank1 心跳 / Bank2 TP，均 32 位掩码、FIFO0；`FA1R=FS1R=0x7` | **44,528 B**（67.94%） | **8,568 B**（41.84%） | **+2,504 B / +368 B**（经批准的一次性 FLASH 红线 +2,560 B）；距 80% 护栏 **7,900 B**；0 warning |
| **P1-R3 / 封版** 高负载 + 失配恢复 + 防挂死 | STRESS 增加 30%/50% 两档发包节拍（650 / 1,100 帧/s/节点）；32 桶 µs RTT 直方图 + 32 槽流水线时间戳环；运行时 250k↔500k 重初始化入口（复用 `BSP_CAN_InitWithBitrate`，3-Bank 过滤保持一致）；IWDG ≈1.28 s + `DBGMCU_CR_DBG_IWDG_STOP` + RCC 复位原因；HSE/PLL 就绪带超时并降级 HSI；新增 RAM 注入触发入口 | 500 kbit/s；HL-1 双向 **1,300 帧/s（29.1%）**、HL-2 **2,200 帧/s（49.3%）**；250k BTR=`0x012D0007`、500k BTR=`0x012D0003`；`FA1R=FS1R=0x7` 切换前后不变 | **43,916 B**（67.01%） | **8,864 B**（43.28%） | **-612 B / +296 B**（`app_can_test.c` 改 `-Os`；相对 39,980/7,984 累计 +3,936 / +880）；0 warning |

**资源曲线读法**

```
FLASH：35,004 → 39,980 → 42,024 → 44,528 → 43,916 B
RAM  ： 6,256 →  7,984 →  8,200 →  8,568 →  8,864 B
```

- `35,004 / 6,256` 是 `4d630b8` 的构建核验值（见 `docs/CAN_Gap_Analysis_and_Roadmap.md` 开头），当时有 3 条 warning。
- `39,980 / 7,984` 是 P0-R1/R2 后、E7 前的基线；P0-R2 只改 TXFP 位，不改变体积，因此与 P0-R1 共用同一行资源值。
- E7 相对 `39,980 / 7,984` 为 `+2,044 / +216`；E8 相对 E7 为 `+2,504 / +368`。
- E8 绝对护栏：FLASH `44,528 ≤ 52,428`（80%），余 **7,900 B**；RAM `8,568 ≤ 16,384`（80%），余 7,816 B。
- P1-R3 绝对护栏：FLASH `43,916 ≤ 52,428`，余 **8,512 B**；RAM `8,864 ≤ 16,384`，余 **7,520 B**。
- 下一轮长期红线仍为 **FLASH ≤ +2,048 B、RAM ≤ +512 B**；E8 的 +2,560 B 是一次性例外，已结束。

---

## 2. 全阶段板级实测汇总表

> 表中“增量”均取对应 CSV 窗口首末行差值；部分 CSV 首行计数非 0，是因为采样开始时测试已运行，不能把首行绝对值当基线。

| 阶段 | 实验 / 编号 | 实验目标 | 关键实测值 | 判定 | 原始证据 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| 早期定性 | Normal + PingPong | 200 ms 基础乒乓、标准帧双向收发 | A `0x101` / B `0x102`，8 B 载荷；双向稳定，PC13 约 5 Hz；RTT 2–10 ms（1 ms 分辨率） | ✅ 定性 | `docs/legacy/can_test_report.md` §1/§7 |
| 早期定性 | DLC 扫描 | DLC 0~8 循环、逐字节回显比对 | 300 ms/帧、800 ms/档；`DLCOK` 持续增长，`PloadNG=0`；DLC=0 档 Seq/Val 显示 0 属正常 | ✅ 定性 | `docs/legacy/can_test_report.md` §2/§7 |
| 早期定性 | 扩展帧 ExtId | 29-bit ID 与 IDE 过滤 | A 发 `0x18DA0F11`、B 回 `0x18DA0F12`；OLED 低 11 位显示 1809/1810，双向通 | ✅ 定性 | `docs/legacy/can_test_report.md` §3/§7 |
| 早期定性 | Stress（10 ms） | 提高帧率观察 Tx/Rx/Seq | 10 ms × 8 B，约 200 帧/s；Tx/Rx/Seq 快涨，LED 看似常亮；按 111–120 bit/帧估算总线负载仅 **约 4.4–4.8%** | ✅ 定性（非真实高负载） | `docs/legacy/can_test_report.md` §4/§7 |
| 早期定性 | Loop 单板回环 | 隔离外部链路，验证控制器/发送通路 | 单板不接线：Tx 增长、TEC=0；Rx=0、ACK=0（自身 ID 被过滤）；早期报告称 TO 增长/Link=LOST，但代码审查表明 500 ms 超时不可达，该现象到 P0-R1 后才可信 | ✅ 定性（TO 语义存疑） | `docs/legacy/can_test_report.md` §5/§7；`CAN_Gap_Analysis_and_Roadmap.md` §1.5 |
| 早期定性 | Silent 静默监听 | 验证只收不发、ACK 切断与错误状态机 | Normal 板 TEC 每帧 +8；约 96 EW、128 EP、256 BOFF；ABOM 自动恢复并清零，形成循环 | ✅ 定性（协议层失败行为） | `docs/legacy/can_test_report.md` §6/§7 |
| P0-R1/R2 | **T1** PingPong 60 s | 零丢帧、零误报、低 RTT | A TX/ACK/RX **+297 / +297 / +297**（59.38 s）；B TX/RX +297；RTT **519–557 µs**（last 536）；TEC=REC=0；TO/LOST/TxDrop/SeqGap/SeqDup/FOVR/RxDrop 全 0；Link=OK | ✅ Pass | `docs/hw_verify/P0_R2_driver_and_txfp/t1_pingpong_fixed_60s.csv`；`docs/hw_verify/P0_R2_driver_and_txfp/P0-R2-HW_report.md` §2 |
| P0-R1/R2 | **T2** Stress 90 s | 10 ms 高帧率连续跑，检查 LOST/丢帧 | A/B 各 **+8,911** 帧（89.1 s）；RTT **509–9,447 µs**（last 531）；TO/LOST/SeqGap/SeqDup/FOVR/RxDrop/TxDrop 全 0；TEC=REC=0；Link=OK | ✅ Pass | `docs/hw_verify/P0_R2_driver_and_txfp/t2_stress_fixed_90s.csv` |
| P0-R1/R2 | **T3** 3 × 24 帧突发 | 验证 TXFP 后发送顺序与队列 | 修复后 A ACK **+85**（72 突发 + 13 周期），QPeak **19**，TxDrop 0；B RX +85，QPeak 18；两板 SeqGap/SeqDup 0；RTT max 8,940 µs | ✅ Pass（修复后） | `docs/hw_verify/P0_R2_driver_and_txfp/t3_burst_fixed.csv`；`docs/hw_verify/P0_R2_driver_and_txfp/P0-R2-HW_report.md` §3 |
| P0-R1/R2 | **T4** B Mute ~2.6 s | 验证“只 ACK 不回复”的应用层掉线检出 | B Mute ON 后 A 在 **≈591 ms** 转 LOST（阈值 600 ms）；TO/LOST **+1**；B `reply_suppressed_count +13`；OFF 后 ≤1 个周期回 OK，Recover +1，ACK 恢复；A SeqGap +13（预期丢失）；TEC=0 | ✅ Pass | `docs/hw_verify/P0_R2_driver_and_txfp/t4_bmute.csv` |
| P0-R1/R2 | **T5** CANH–CANL 短接 | 验证 Bus-Off/ABOM 与恢复计数 | A/B 各 BOFF **+1**；`boff_recover_us` **3,173 µs / 7,157 µs**；A EP+4/EW+2，B EP+27/EW+10；短接后 TEC=REC=0、Link=OK；随后 10 s 各 962 帧零新增错误 | ✅ Pass（人工短接，时长未仪器化） | `docs/hw_verify/P0_R2_driver_and_txfp/t5_short.csv`、`docs/hw_verify/P0_R2_driver_and_txfp/t5_post_short_10s.csv` |
| P0-R1/R2 | **T6** Rx Stall 50 ms × 3 | 验证 FOVR 粘滞计数、清除与自动恢复 | B FOVR **+3**、RxDrop **+3**；rx 1,411→1,823（**+412 帧 / 4.2 s**，约 98 帧/s）；SeqGap +6（丢帧预期）；Link 始终 OK、TEC=0；每次 Stall 恰好 +1 FOVR/+1 RxDrop | ✅ Pass | `docs/hw_verify/P0_R2_driver_and_txfp/t6_rxstall.csv` |
| P1-R1/E7 | **E7-T1** 心跳 + 业务 60 s | 100 ms 心跳与 200 ms 业务共跑 | A/B ACK/TX/RX 各 **+297**；HbRx/HbTx 各 **+595**；CrcErr/RollErr/HbTO/TO/LOST/Recover/TxDrop/SeqGap/SeqDup 全 0；TEC=REC=0；Link=OK | ✅ Pass | `docs/hw_verify/P1_R1_E7_proto_heartbeat/e7_t1c_normal_60s.csv` |
| P1-R1/E7 | **E7-T2** CRC 注入 | 单 bit 错误 100% 检出，坏帧不污染有效通信 | A 注入 **+7**；B `crc_err_count +7`、`roll_err_count +7`、`rx_dropped +7`（7/7 = 100%）；完整 5.5 s 窗口内 ACK/RX **+21**、A Tx **+28**；HbTO=0、Link=OK | ✅ Pass | `docs/hw_verify/P1_R1_E7_proto_heartbeat/e7_t2b_inject_precise.csv` |
| P1-R1/E7 | **E7-T3** B 暂停心跳 | 验证 300 ms 心跳超时与恢复 | B 暂停后 A 在 **391 ms** 检出（300 ms 阈值 + 心跳相位 + 主循环/OLED 延迟）；恢复 **110 ms**；暂停期间 A 业务 Link 保持 OK、ACK 继续 +7，HbRx 冻结 | ✅ Pass | `docs/hw_verify/P1_R1_E7_proto_heartbeat/e7_t3b_hbpause_precise.csv` |
| P1-R1/E7 | **E7-T3b** T3 等价 Burst | 确认队列/TXFP 语义未被协议层破坏 | ACK **+95**、QPeak 18、TxDrop/SeqGap/SeqDup 0；B RX +95、gap/dup 0；CrcErr/RollErr/HbTO 0 | ✅ Pass | `docs/hw_verify/P1_R1_E7_proto_heartbeat/e7_t3_burst_regression.csv` |
| P1-R1/E7 | **E7-T4** EXT_FRAME | 29-bit 业务 + 标准心跳双 Bank | ACK **+29**、双 Bank 心跳 +59/板、CrcErr 0、HbTO 0、Link=OK；RollErr 仅模式切换瞬时 +1 | ✅ Pass | `docs/hw_verify/P1_R1_E7_proto_heartbeat/e7_t4_ext_mode.csv` |
| P1-R1/E7 | **E7-T4b** Stress | 10 ms 业务 + 心跳共跑 | 5.9 s 内 590 帧，CrcErr 0、HbTO 0、Link=OK | ✅ Pass | `docs/hw_verify/P1_R1_E7_proto_heartbeat/e7_t4b_stress_mode.csv` |
| P1-R1/E7 | **E7-T5** DLC_SCAN | 旧 DLC 0..8 路径与协议心跳共存 | ACK/DLCOK **+13**、CrcErr 0、HbRx +59/板、Link=OK；切档边界 `payload_mismatch +7`（旧语义） | ✅ Pass（含旧语义说明） | `docs/hw_verify/P1_R1_E7_proto_heartbeat/e7_t5b_dlc_mode.csv` |
| P1-R2/E8 | **TP-1** 1000 × 32 B | 吞吐、零重组错误、零静默截断 | A `tx_ok=1000`、B `rx_ok=1000`；`tx_fail=0`、CRC=0、Seq=0、Timeout=0；`elapsed_ms=2,411`；**414.8 次/s**；HbTO=0；TEC/REC=0 | ✅ Pass | `docs/hw_verify/P1_R2_E8_can_tp/e8_tp1_1000x32.csv`、`docs/hw_verify/P1_R2_E8_can_tp/e8_tp1_console.log` |
| P1-R2/E8 | **TP-2** 丢中间 CF ×3 | 接收端超时中止、无半包交付、随后恢复 | 3 次注入 → B `timeout_count=3`（1:1）、A `tx_fail/tx_timeout=3`；B `rx_ok=1000`、CRC=0、Seq=0；每次注入后 `tx_ok` 继续增长并最终 1,000 | ✅ Pass | `docs/hw_verify/P1_R2_E8_can_tp/e8_tp2_dropcf.csv`、`docs/hw_verify/P1_R2_E8_can_tp/e8_tp2_console.log` |
| P1-R2/E8 | **TP-3** CF 载荷翻 1 bit ×3 | 整包 CRC 拦截坏包、快速失败、随后恢复 | 3 次注入 → B `crc_err=3`、`abort=3`（1:1）、A `corrupt/tx_fail=3`；B `timeout=0`、Seq=0；`rx_ok=1000` | ✅ Pass | `docs/hw_verify/P1_R2_E8_can_tp/e8_tp3_corrupt.csv`、`docs/hw_verify/P1_R2_E8_can_tp/e8_tp3_console.log` |
| P1-R2/E8 | **TP-4** PingPong 回归 | 3-Bank 后既有业务/心跳不受影响 | 9.83 s：A ACK/TX/RX **+49**；B TX/RX +49；心跳 **+98/板**；CrcErr/RollErr/SeqGap/SeqDup/FOVR/TxDrop/TO/BOFF 全 0；TEC/REC=0 | ✅ Pass | `docs/hw_verify/P1_R2_E8_can_tp/e8_tp4_pingpong.csv` |
| P1-R2/E8 | **TP-4** Stress 回归 | 10 ms 业务与 3-Bank/TP 共存 | 约 100 帧/s；CSV 采样 5.77 s 内 A/B **+578**，计数器末值各 **641 帧**；SeqGap/SeqDup/FOVR/TxDrop=0；TEC/REC=0 | ✅ Pass（按 CSV 口径） | `docs/hw_verify/P1_R2_E8_can_tp/e8_tp4_stress.csv` |
| P1-R2/E8 | **TP-4** Tx Burst + 收尾 | 24 帧突发与最终健康检查 | Burst：A ACK **+29**、B RX +29、QPeak 19、TxDrop/SeqGap/Dup 0；收尾 PingPong 6.62 s：A/B **+33**、心跳 +66/板，全 0，Link=OK | ✅ Pass | `docs/hw_verify/P1_R2_E8_can_tp/e8_tp4_burst.log`、`docs/hw_verify/P1_R2_E8_can_tp/e8_final_state.csv` |
| P1-R3 | **HL-1** ~30% 总线负载 60 s+ | 双向总帧率 ~1,300 帧/s，检查丢帧/RTT/错误 | 64.8 s：A TX **+42,140**、B TX **+41,511**，**1,300.1 帧/s**；估算 **29.1%**（112 bit/帧）/ **31.2%**（120 bit/帧）；RTT **p50≈544 µs、p99≈736 µs、max 779 µs**；BOFF/CrcErr/HbTO/SeqGap/SeqDup/TxDrop/FOVR/RxDrop **全 0**；QPeak max 1；TEC=REC=0 | ✅ Pass | `docs/hw_verify/P1_R3_highload_iwdg/hl1_30pct_60s.csv`、`docs/hw_verify/P1_R3_highload_iwdg/hl1_30pct_60s_analysis.log`、`docs/hw_verify/P1_R3_highload_iwdg/hl1_30pct_hist.log` |
| P1-R3 | **HL-2** ~50% 总线负载 60 s+ | 双向总帧率 ~2,200 帧/s，暴露队列/丢帧边界 | 64.8 s：A TX **+71,310**、B TX **+71,308**，**2,200.1 帧/s**；估算 **49.3%** / **52.8%**；RTT **p50≈544 µs、p99≈928 µs、max 945 µs**；BOFF/CrcErr/HbTO/SeqGap/SeqDup/TxDrop/FOVR/RxDrop **全 0**；QPeak max 1；TEC=REC=0；直方图线性桶在 65,535 饱和（p50/p99 结论不变） | ✅ Pass | `docs/hw_verify/P1_R3_highload_iwdg/hl2_50pct_60s.csv`、`docs/hw_verify/P1_R3_highload_iwdg/hl2_50pct_60s_analysis.log`、`docs/hw_verify/P1_R3_highload_iwdg/hl2_50pct_hist.log` |
| P1-R3 | **HL-3** 250k vs 500k 失配与自恢复 | A 500k、B 切 250k 保持 3.0 s 再切回；验证错帧不交付、Link/HbTO 检出、免复位恢复 | 失配期间 A `rx_ok/ack` 冻结（3438/3437），**0 CrcErr、0 错帧被收为有效帧**；A Link LOST、HbTO=1、TEC 峰值 136 / REC 255，B TEC 峰值 216 / REC 86（BOFF 计数 0）；BTR 回读 `0x012D0007`；切回后 **≤0.5 s** Link=OK、HbTO=0，**≤0.6 s** TEC/REC→0；恢复 650 帧/s；A TxDrop +1,981、SeqGap +6（如实记录） | ✅ Pass | `docs/hw_verify/P1_R3_highload_iwdg/hl3_bitrate_mismatch.csv`、`docs/hw_verify/P1_R3_highload_iwdg/hl3_timeseries.log`、`docs/hw_verify/P1_R3_highload_iwdg/hl3_bitrate_regs.log` |
| P1-R3 | **HL-4** IWDG 卡死复位自救 | 主循环人为卡死 >1.5 s，验证 IWDG 复位、复位原因、双板自恢复 | 触发后 B `crash_active=1`，约 1.3–1.5 s 后复位；`RCC->CSR=0x24000000`（bit29 IWDGRSTF=1、bit26 PINRSTF=1）、`stats.rst_iwdg=1`；A 在 **≈300 ms** 检出 HbTO、≈700 ms 转 LOST；复位后 **≈0.3 s** Link/HbTO 恢复；B 自动回到 PingPong；A SeqGap +7、RollErr +2（停机窗口如实记录） | ✅ Pass | `docs/hw_verify/P1_R3_highload_iwdg/hl4_iwdg_reset.csv`、`docs/hw_verify/P1_R3_highload_iwdg/hl4_reset_cause.log`、`docs/hw_verify/P1_R3_highload_iwdg/hl4_iwdg_regs.log` |
| P1-R3 | **E8 TP 回归** 1000 × 32 B | 确认 IWDG/波特率改动未破坏多帧传输 | A `tx_ok=1000`、B `rx_ok=1000`；`tx_fail=0`、CRC=0、Seq=0、Timeout=0、Abort=0；`elapsed_ms=1,947`（**513.6 次/s**）；TEC/REC=0、TxDrop/FOVR=0 | ✅ Pass | `docs/hw_verify/P1_R3_highload_iwdg/hl4_tp_regression_clean2.csv`、`docs/hw_verify/P1_R3_highload_iwdg/hl4_tp_regression_clean2_console.log` |

**口径说明**

1. T1~T6 均为 P0-R2 TXFP 修复后的数据；修复前 T3 可复现 A 侧 `SeqGap/SeqDup` 各 **+2**、B 侧各 **+1**。
2. E7-T2 的 `+7 / +21 / +28` 取 7 个完整注入周期窗口；CSV 尾部还有 3 个未注入业务帧，若把整段首末相减会得到 +24 ACK，不属于报告口径。
3. E8 报告 §6.4 写 Stress “+684/+683（6.83 s）”；原始 CSV 实际采样窗口为 5.77 s、末值 641 帧。两者窗口口径不同，本台账采用 CSV 口径，判定不变。
4. “Pass”只代表该窗口内的双板实测；早期定性项没有逐帧 CSV，不能与 T1~T6/E7/E8/P1-R3 的量化证据等同。
5. HL-1/HL-2 的 RTT 是“应用提交入队 → 收到应用层 ACK”的 µs 差（含队列等待），不是仪器级总线延迟；负载率按 8 字节标准帧 112/120 bit 两档估算，未做独立抓包。
6. HL-1 采样尾部出现 1 次 OpenOCD/JTAG 瞬断（B 窗口 63.86 s），未影响 CAN 计数器；丢帧率 0 的判断基于 TX/RX/ACK 速率比与所有丢帧计数为 0。
7. HL-2 的 64 µs 线性桶在 65,535 饱和（`rtt_samples` 86,281 > 直方图合计 82,653），p50/p99 落在未饱和桶，结论不受影响；若后续要长期统计，应把桶计数改成 uint32 或定期清零。
8. HL-3 的 `TxDrop/SeqGap/RollErr` 是失配窗口的真实代价，不作为 Fail；HL-4 的 SeqGap/RollErr 是 B 停机窗口的预期丢帧，同样如实记录。

---

## 3. 关键排坑与工程收获清单

1. **500 ms 链路超时实际不可达**：旧逻辑每次发送都刷新时间戳，而 PingPong/DLC/Stress 周期都小于 500 ms，超时条件永不成立，对端“只 ACK 不回复”时 Link 仍可能长期显示 OK。改为独立 `last_valid_rx_tick`（A=有效 ACK，B=有效请求）+ `3×当前周期` 超时，并补 `link_lost_count` / `link_recover_count`；T4 用 B Mute 实测 591 ms 检出。
2. **INAK 退出超时被忽略导致“假就绪”**：初始化退出等 `INAK=0` 超时后仍置 READY，收发器未接/总线不空闲时会表现成“能初始化、永远发不出去”。现在进入/退出分别 10 ms / 100 ms 超时，超时置 FAULT + `CAN_STATUS_ERROR_TIMEOUT`，上层 OLED/测试状态可见。
3. **`CAN_MCR_TXFP` 邮箱乱序 Bug**：bxCAN 默认按“ID → 邮箱号”仲裁，同 ID 的 24 帧背靠背突发中，新帧会抢在旧邮箱前发送，造成 SeqGap/SeqDup。`MCR |= TXFP` 后 `MCR=0x4C`，3 轮突发 gap/dup/drop 全 0；这是 P0-R2 唯一代码改动。
4. **禁 `LECIE` 防中断风暴**：总线短接/断线时 LEC 持续更新，开 LECIE 会形成中断风暴并锁死 MCU；错误状态变化已由 ERRIE/EWGIE/EPVIE/BOFIE 覆盖，因此 `ConfigInterrupts()` 强制 `mask &= ~CAN_IER_LECIE`。
5. **20 ms 阻塞发送必须换成队列**：旧路径等空闲邮箱、等 RQCP，突发时丢帧或拖死主循环。改为 32 帧 TX/RX 队列 + TX 空中断续装，主循环只入队；T3 QPeak 19、TxDrop 0，24 帧突发不再乱序。
6. **FOVR 只读不清会“溢出后永久静默”**：旧代码只读 FOVR0，清除 API 从未调用，溢出后无法区分后续溢出。现在 RX0 中断先排空 FIFO，再读 FOVR0；置位则 `fifo_overrun_count++`、`rx_dropped++`、写 `RF0R=FOVR0`（W1C）清除，软件队列满也继续排空硬件 FIFO；T6 三次 Stall 精确 3/3。
7. **Bus-Off 不能映射成 Link**：ABOM=1 会自动恢复并把 TEC 清零，若把 BOFF 当 Link，会把“控制器自愈”误报成“节点掉线”。现在 Link 只看应用层有效接收，BOFF 单独用 `boff_count` / `boff_recover_us` / `ew_count` / `ep_count` / `last_lec` 观测，并用 500 ms 重新武装窗口防计数暴涨；T5 两侧恢复 3,173 µs / 7,157 µs。
8. **单 Bank 过滤器无法承载多类帧**：业务、心跳、TP 若共用一个 Bank，只能收一个 ID；运行中逐 Bank 改配置还可能搬入半配置帧。E7 扩到 2 Bank、E8 扩到 3 Bank，全部在同一关中断 + FINIT 窗口内原子切换；回读 `FA1R=FS1R=0x7`，三路 ID 独立正确。
9. **坏帧不能更新滚动基线**：CRC 失败帧若更新 `last_roll/last_seq`，下一帧会被误判为连续；E7 明确“坏帧直接丢弃、不更新基线”，因此注入/丢帧时 `RollErr` 必然增长。这是“不信任坏帧”的有意取舍，不是缺陷；注入 7/7 检出。
10. **TP 超时必须接收端先于发送端**：接收 120 ms < 发送 190 ms，丢中间 CF 时接收端先计数并复位，不会被发送端紧随的新 FF 掩盖，也不会交付半包。TP-2 三次丢 CF → `timeout_count=3`、`tx_fail=3`、`rx_ok=1000`，无静默截断。
11. **应用层 Mute 时硬件 ACK 仍在**：T4 中 B 只抑制应用回复，TJA1050/控制器仍会 ACK，所以 A 的 TEC 不涨，只有应用层 `timeout_count`/Link 变化。判断“节点是否还活着”要看有效应用帧，不能只看 TEC。
12. **“Stress” 不是高负载**：10 ms × 8 B、请求+应答约 200 帧/s，按 111–120 bit/帧估算仅 4.4–4.8% 总线负载；它能暴露队列/顺序问题，但不能替代 30%/50% 负载曲线。P1-R3 要专门提高总线平均帧率，而不是只改应用周期。
13. **高负载必须用“帧率积分”，不能用固定周期**：500 kbit/s、8 字节标准帧单帧约 112–120 bit，理论极限约 4,200 帧/s；30% ≈1,300 帧/s（650/节点）、50% ≈2,200 帧/s（1,100/节点）。A 侧用 `pps × dt` 累加器补发、单轮最多 8 帧，B 侧维持“收一帧回一帧”；实测 1,300/2,200 帧/s 时 QPeak 仅 1，说明节拍与队列深度匹配。
14. **高帧率 RTT 必须按 Seq 查时间戳**：旧的“单槽 `s_last_sent_seq + s_tx_ts_valid`”只适用于一问一答；HL 下多个请求在途，必须用 32 槽时间戳环按 Seq 匹配，匹配不到的回包计入 `rtt_pending_miss`，不能把陈旧帧当当前 RTT。
15. **切换场景时序号不能归零（实测踩坑）**：把 `s_sequence` 清零后，切换瞬间仍在途的旧应答会把接收端期望序号基线推到旧值，新帧会被持续判成“重复”，实测出现过 `SeqDup` 每帧 +1 的长尾。保留单调序号后归零问题消失；代价只是跨切换有少量 `SeqGap`。
16. **波特率失配的恢复必须“整段重初始化”**：只改 BTR 不清 TEC/队列/软件基线，恢复后会带错误状态和旧帧。复用 `BSP_CAN_InitWithBitrate()` 做 DeInit→新 BTR→重建 3-Bank→清统计，实测切回 500k 后 ≤0.5 s Link OK、≤0.6 s TEC/REC 归零；切换前后回读 `FA1R=FS1R=0x7` 确认过滤器未丢。
17. **IWDG 的三个坑**：① 不置 `DBGMCU_CR_DBG_IWDG_STOP`，SWD 连接/烧录 halt 时会误复位；② 必须在写 `RMVF` 前读 `RCC->CSR`，否则 `IWDGRSTF` 丢失；③ `stats.rst_iwdg` 若在 `SysGuard_Init()` 之前采样会永远是 0（本轮已把 `SysGuard_Init()` 前移到 `App_CAN_Test_Init()` 之前）。实测复位原因 `0x09`（IWDG+PIN），属于“看门狗 + 调试器 NRST 同时置位”的可解释组合。
18. **直方图桶会饱和**：50% 负载 60 s 产生 8.6 万样本，64 µs 主桶 uint16 在 65,535 饱和；p50/p99 仍落在未饱和桶，但长期统计应改 uint32 或定期清零。`rtt_us_min/max` 不受影响。

---

## 4. 当前工程边界与剩余待做项

**边界一句话**：本实验台是**纯双板 STM32F103C8T6 环境**（2 × Blue Pill + 2 × TJA1050 + 2 × ST-Link + OLED + 杜邦线/120 Ω），结论只覆盖经典 CAN 2.0A/B、500 kbit/s、短线、常温、板级 5 V 供电；不外推到车载瞬态、EMC、功能安全、CAN FD 或多节点。

### 4.1 芯片与硬件平台边界（STM32F103C8T6）

| 边界 | 硬事实 | 对后续迭代的含义 |
| :--- | :--- | :--- |
| **协议硬上限** | 片上 bxCAN 仅支持经典 CAN 2.0A/B：最高 1 Mbit/s、单帧 DLC ≤ 8 B，**没有 CAN FD 外设**，也不支持位速率切换（BRS）与 64 B 载荷 | 若未来需求出现 CAN FD、64 B 载荷或数据段变速，**直接迁移到 STM32G4 / STM32H7 的 FDCAN**，不在 F103 上用软件模拟；本仓库的 `can_frame` 抽象可保留，`can_bxcan` 后端需替换 |
| **Flash / RAM 余量** | 当前含 OLED 菜单的封版构建占用 **Flash 43,916 B / 64 KiB（67.01%）**、**RAM 8,864 B / 20 KiB（43.28%）**；距 80% 工程护栏仅余 **8,512 B / 7,520 B** | 余量只够做小步裁剪与定点增强，**不适合再塞入完整重型协议栈**（完整 CANopen 栈、UAVCAN/Cyphal、J1939 或 RTOS）；任何新增仍需按长期红线 FLASH ≤ +2,048 B、RAM ≤ +512 B 评估，超限先拆分或重新基线化 |
| **电气隔离边界** | 当前为 **TJA1050 5 V 非隔离板级收发器**，无 TVS、无共模电感；双板短线、共地、常温实验 | 长距离布线、强电磁干扰（如大功率电机驱动、变频器）场景必须升级为**隔离 CAN 收发器**（如 ADM3053/ISO1050 类）并补齐总线 TVS、共模电感与地分割；现有实测结论不能外推到这些场景 |

> 口径提醒：以上百分比是链接器口径的 Debug 构建值，不是芯片绝对容量结论；调试器读出的 Flash size 为 128 KiB，但工程按标称 64 KiB 设计并使用，禁止使用 64 KiB 以上空间。

### 4.2 上层协议与商用设备对象字典对接思路

- 现阶段**刻意保持驱动层零耦合、轻量化**：`can_bxcan / bsp_can / can_proto / can_tp` 只提供经典 CAN 帧收发、32 帧队列、3-Bank 过滤、CRC-8 应用帧与自定义 32 B 多帧传输，不预埋通用重型协议栈，也不宣称 ISO-TP / CANopen 兼容。
- 后续接入具体商用设备（伺服驱动器、电调、工业传感器等）时，**直接复用本仓库底座**，按目标设备随附的 **EDS / 对象字典** 做最小子集对接：
  - 先实现 **NMT + 心跳（Heartbeat/Node Guarding）** 完成节点启停与在线检测；
  - 再按实际数据流选择 **PDO**（周期/事件映射，优先）与 **SDO**（参数读写，按需），只编入目标设备真正用到的对象索引，避免整份 EDS 全量落地；
  - 保留现有 `can_proto` 的 CRC/滚动计数思路作为调试期私有帧，量产对接层与私有测试层分开，互不污染。
- 对接工作的验收口径是“目标设备的 EDS 子集在双板/真机上可读写、可周期刷新”，**不是** CiA 一致性测试通过；涉及多节点时先完成 §4.4 的 ID 规划与滤波器分配。

### 4.3 剩余待做项

| 优先级 | 待做项 | 双板条件下的做法 | 通过门槛 |
| :--- | :--- | :--- | :--- |
| ~~P1-R3~~ | ~~30% / 50% 高负载压测~~ | ✅ 已完成：STRESS 档位 1/2（650/1,100 帧/s/节点），HL-1/HL-2 各 60 s+ | 30% 与 50% 均 0 丢帧、0 BOFF、0 CrcErr、QPeak=1；RTT p50 544 µs、p99 736/928 µs |
| ~~P1-R4~~ | ~~250k / 500k 波特率失配注入~~ | ✅ 已完成：运行时 `g_can_bitrate_req` 切换，无需另编固件；HL-3 | 失配期间 0 错帧交付、Link/HbTO 检出；切回 ≤0.5 s 恢复、TEC/REC→0 |
| **P1-R5** | 长稳与重复性 | 200 ms PingPong、10 ms Stress、TP 1000×32 B 各做 10 min / 1 h 轮次；固定采样脚本与 CSV 字段 | 全程 FOVR/BOFF/TxDrop/SeqGap/Dup=0；Link 无误报；内存/计数器无漂移 |
| **P1-R6** | T4/T6 边界补点 | T4 增加 600/1000 ms Mute 多点；T6 增加不同 Stall 间隔/次数 | LOST 落点与 3×周期阈值一致；每次 Stall 仍精确 +1 FOVR/+1 RxDrop 并可恢复 |
| **可选** | IWDG / HSE 失效保护（E14） | ◐ IWDG 已上板：1.28 s 超时、DBGMCU halt 冻结、复位原因可读（HL-4）；HSE/PLL 超时降级已实现但未做硬件失效注入（需破坏晶振/供电，不在本实验台范围） | 看门狗在 2× 超时内复位（✅）；HSE 失效不挂死（◐ 代码级）；故障码可读（✅） |
| **可选** | TP 健壮性增强 | 仅在产品需要时评估 CRC-16/CCITT、CF 选择性重传、session 去重、block size/STmin | 不突破长期 +2,048 B / +512 B 红线；不宣称 ISO-TP 兼容 |

**P1-R3 封版状态**：固件基线 `43,916 B / 67.01%`、`8,864 B / 43.28%`、0 error / 0 warning；HL-1~HL-4 与 E8 TP 回归全绿（30%/50% 60 s+ 零丢帧、250k/500k 免复位恢复、IWDG 复位自救、TP 1000×32 B 零错误）。已知边界：RTT/负载率为应用层估算而非仪器级；IWDG 复位原因与调试器 PIN 复位同时置位；HSE 失效路径仅代码级验证；50% 负载的直方图主桶会饱和。

### 4.4 v2.0 后续可改进项清单（留档备忘）

- **多节点与总线仲裁**：扩到 **3+ 节点**时，先验证多节点 ID 优先级规划（数值越小优先级越高）、最坏情况仲裁延迟与低优先级节点饿死风险；同时合理分配 **14 组硬件滤波器**，按业务/心跳/TP/诊断把流量分流到 **FIFO0 / FIFO1**，不要继续在 3 个 Bank 上叠加。
- **物理层与外部抓包补齐**：具备示波器或 USB-CAN 分析仪后，补测 **500 kbit/s 精确位宽（2.000 µs）**、**83.33% 采样点波形**、**60 Ω 终端**与差分电平裕量，并做独立抓包解码；把这些仪器级证据与现有应用层计数分开归档，不用双板通联外推物理层结论。
- **固件细节打磨**：
  - 将高负载压测 RTT 直方图的**主桶计数由 `uint16` 改为 `uint32`**，解决 50% 负载长跑时 64 µs 桶在 **65,535 饱和**的问题（p50/p99 口径不变，但长稳统计需要）；
  - CAN-TP 传输层按需把整包校验从 **CRC-8 升级为 CRC-16**，并增加多会话或块流控（**Block Size / STmin**）；仍不宣称 ISO-TP 兼容；
  - 补充 **UART / SWO 轻量日志通道**，减少对 SWD 读内存的依赖，便于长稳与现场问题留存；
  - 在非关键环境可对 **HSE 失效降级路径**（切 HSI 8 MHz、CAN 初始化返回 TIMEOUT）补做实测验证，当前仅为代码级 ◐。

> 以上条目均不改变“F103C8T6 + 经典 CAN + 非隔离收发器”的现存边界；每项落地前先按 §4.1 复核 Flash/RAM 余量与单轮红线，涉及物理层的结论必须另立仪器化任务。

---

## 5. 新项目移植与调用速查

### 5.1 需拷贝的文件

| 类别 | 文件 | 说明 |
| :--- | :--- | :--- |
| 通用帧 | `BSP/Inc/can_frame.h` | 无平台依赖的帧/错误码/过滤器类型 |
| bxCAN 后端 | `BSP/Inc/can_bxcan.h`、`BSP/Src/can_bxcan.c` | 寄存器级 bxCAN，LL + CMSIS，不依赖 HAL CAN |
| 板级封装 | `BSP/Inc/bsp_can.h`、`BSP/Src/bsp_can.c` | 时钟/引脚/位时序/3-Bank 过滤/32 帧 TX+RX 队列/中断 |
| 应用协议 | `BSP/Inc/can_proto.h`、`BSP/Src/can_proto.c` | 8 字节帧 + 4-bit 滚动计数 + CRC-8 |
| 多帧传输 | `BSP/Inc/can_tp.h`、`BSP/Src/can_tp.c` | 32/64 B 自定义 TP（非 ISO-TP） |
| 防挂死 | `BSP/Inc/sys_guard.h`、`BSP/Src/sys_guard.c` | IWDG + 复位原因 + HSE 降级标志 |
| 时基 | `BSP/Inc/delay.h`、`BSP/Src/delay.c` | SysTick 1 ms + DWT µs；CAN 驱动依赖 `GetTick_ms/GetCycles` |
| 示例应用（可选） | `BSP/Inc/app_can_test.h`、`BSP/Src/app_can_test.c` | 双节点收发、心跳、高负载、RTT 直方图、RAM 注入 |

> 不移植 OLED/EC11/菜单时，不要拷贝 `oled*`、`ec11*`、`free_menu*`、`menu_hal*`、`app_menu_test*`；CAN 栈本身对它们 **零反向依赖**（`can_bxcan`/`bsp_can`/`can_frame`/`can_proto`/`can_tp` 只含注释级提及）。

### 5.2 4 步标准调用顺序

1. **时钟 + 时基**：`SystemClock_Config()`（HSE/PLL 带超时）→ `Timebase_Init()`（开 SysTick、启动 DWT）。
2. **防挂死**：`SysGuard_Init()`（记录 `RCC->CSR`、置 `DBGMCU_CR_DBG_IWDG_STOP`、启动 IWDG ≈1.28 s）。
3. **CAN 初始化 + 过滤器**：`BSP_CAN_InitWithMode(BSP_CAN_MODE_NORMAL)` 或 `BSP_CAN_InitWithBitrate(mode, 500000)`；随后 `BSP_CAN_SetFilterTriple(&business, &heartbeat, &tp)`（同一 FINIT 窗口原子生效）。
4. **主循环**：`BSP_CAN_Task()` → 应用任务（如 `App_CAN_Test_Task()`）→ 其它任务 → `SysGuard_Feed()`；发送只用 `BSP_CAN_Transmit()`（非阻塞），接收只用 `BSP_CAN_Receive()`。

### 5.3 换项目时必须改的点

| 位置 | 内容 |
| :--- | :--- |
| `BSP/Src/bsp_can.c` `configure_can_pins()` | CAN_RX/TX 引脚、AFIO 重映射编号、`SWJ_CFG`（必须保留 SWD） |
| `BSP/Src/bsp_can.c` `s_timing_table[]` / `BSP_CAN_PCLK1_HZ` | 目标波特率、PCLK1；采样点默认 83.33%，250k/500k 已给 |
| `BSP/Inc/bsp_can.h` | `BSP_CAN_TX_QUEUE_LEN`/`BSP_CAN_RX_QUEUE_LEN`（2 的幂） |
| `BSP/Inc/app_can_test.h` | 业务 ID（默认 `0x101/0x102`）、扩展 ID、心跳 ID（`0x110/0x111`）、周期/超时 |
| `BSP/Src/app_can_test.c` `configure_filter()` | 业务/心跳/TP 三路 ID 与掩码；扩展帧模式改 IDE 掩码 |
| `BSP/Inc/can_tp.h` | TP ID（默认 `0x120/0x121`）、载荷上限、接收/发送超时 |
| `BSP/Src/app_can_test.c` `detect_node_role()` | 节点识别脚（默认 PB7 上拉，接 GND=A） |
| `Core/Src/main.c` `SystemClock_Config()` | HSE/PLL 倍频；变更后同步 `BSP_CAN_PCLK1_HZ` 与 `Timebase` 的 SystemCoreClock |
| `BSP/Src/sys_guard.c` | IWDG 预分频/重装值（默认 LSI/64、800）；LSI 随芯片批次 ±50% |

### 5.4 调试入口（非停机）

- 统计：`g_can_test_stats`（200 B）、`g_can_tp_stats`（52 B）、`g_rtt_hist`（64 B）；地址每次重建后用 `arm-none-eabi-nm` 复核。
- RAM 注入：`g_can_mode_req`（模式）、`g_can_stress_level_req`（0/1/2）、`g_can_bitrate_req`（250k/500k）、`g_sys_crash_trigger`（卡死注入）。
- 脚本：`tools/hw/sample.py`（CSV）、`rtt_hist.py`（p50/p99）、`hl_analyze.py`（帧率/负载/丢帧）、`menu_action.py`（RAM 注入封装）。

---

*本台账只汇总既有证据，不替代 `docs/hw_verify/` 下的原始 CSV、烧录日志与寄存器快照；新增实验后应在第 2 节追加一行并更新第 1 节资源曲线。*
