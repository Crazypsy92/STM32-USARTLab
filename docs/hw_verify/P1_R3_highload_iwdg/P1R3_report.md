# P1-R3 封版验证报告（高负载 / 波特率失配 / IWDG）

> 日期：2026-12-11 20:35–20:50（Asia/Shanghai）  
> 固件：`build/Debug/can_menu.bin`，43,916 B，SHA-256 `0d8718160753510aa1d71af5a571414674523c0e8a8eb3d0ce32638557b26eeb`  
> 环境：2 × STM32F103C8T6 Blue Pill + 2 × TJA1050 + 2 × 克隆 ST-Link；500 kbit/s；A=`1-3.2`/role 0，B=`1-3.3`/role 1。  
> 口径：RTT 为“应用入队 → 应用层 ACK”的 DWT µs 差，含队列等待；负载率为 8 字节标准帧按 112/120 bit 估算，非独立抓包。

## 1. 代码变更与驱动复用结论

| 项 | 变更 |
| :--- | :--- |
| 高负载 E10 | `APP_TEST_MODE_STRESS` 增加档位 0/1/2（Legacy 10 ms / 650 / 1,100 帧/s/节点）；A 侧 `pps×dt` 积分补发（单轮 ≤8 帧、dt ≤50 ms），B 侧继续“收一帧回一帧”；心跳 100 ms 独立 |
| RTT 直方图 | `g_rtt_hist[32]`（64 µs 线性桶 + 15 级分段桶，uint16 饱和）+ 32 槽 Seq 时间戳环；`rtt_us_min/max` 保留精确值 |
| 波特率切换 E9 | `App_CAN_Test_SetBitrate()` / `g_can_bitrate_req`，复用 `BSP_CAN_InitWithBitrate()`（DeInit→新 BTR→重建 3-Bank）；默认上电 500 kbit/s |
| IWDG / HSE | 新增 `BSP/Src/sys_guard.c`：IWDG LSI/64、RLR=800≈1.28 s，主循环喂狗，`DBGMCU_CR_DBG_IWDG_STOP=1`，`RCC->CSR` 复位原因；`main.c` 的 HSE/PLL/SYSCLK 等待全部有限自旋，超时降级 HSI 8 MHz 并使 CAN 初始化返回 TIMEOUT |
| RAM 注入 | `g_can_mode_req` / `g_can_stress_level_req` / `g_can_bitrate_req` / `g_sys_crash_trigger`，菜单文案未改 |

**驱动复用核查**：`can_bxcan`、`bsp_can`、`can_frame`、`can_proto`、`can_tp` 的代码无任何 OLED/EC11/menu/`app_can_test` 引用；仅 4 处注释提到 OLED。`bsp_can` 新增的 `sys_guard.h` 是板级时钟降级保护的单向依赖。证据：`docs/hw_verify/P1_R3_highload_iwdg/p1r3_driver_deps.log`。

## 2. 编译与资源

- `cmake --build build/Debug --clean-first`：**0 error / 0 warning**（`docs/hw_verify/P1_R3_highload_iwdg/p1r3_build.log`）。
- FLASH **43,916 B / 67.01%**（text 41,688 + data 2,228）；RAM **8,864 B / 43.28%**（data 2,228 + bss 6,636）。
- 相对 E8 `44,528 / 8,568`：**FLASH −612 B、RAM +296 B**；相对 `39,980 / 7,984` 累计 **+3,936 / +880**。
- 说明：`app_can_test.c` 改为 `-Os`（与 `can_proto.c`/`can_tp.c` 同策略），新增功能净占用被抵消；`POST_BUILD` 已重新生成 BIN。

## 3. HL-1 ~ HL-4 实测结果

| 项 | 窗口 | 实测帧率 / 负载 | RTT（p50 / p99 / max） | 错误/丢帧 | 判定 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **HL-1** ~30% | 64.8 s | 1,300.1 帧/s；29.1%（112 bit）/ 31.2%（120 bit） | 544 / 736 / 779 µs | BOFF/CrcErr/HbTO/SeqGap/SeqDup/TxDrop/FOVR/RxDrop = 0；QPeak max 1；TEC=REC=0 | ✅ Pass |
| **HL-2** ~50% | 64.8 s | 2,200.1 帧/s；49.3% / 52.8% | 544 / 928 / 945 µs | 同上全 0；QPeak max 1；TEC=REC=0 | ✅ Pass |
| **HL-3** 250k↔500k | 15 s（失配 3.0 s） | 失配期间 RX/ACK 冻结 | 恢复后 p50 544 / p99 736 µs | 失配期 0 CrcErr、**0 错帧被收为有效帧**；A BTR 回读 500k=`0x012D0003`、250k=`0x012D0007`；`FA1R=FS1R=0x7` 不变；切回 ≤0.5 s Link/HbTO 恢复、≤0.6 s TEC/REC→0；TxDrop +1,981、SeqGap +6 如实记录 | ✅ Pass |
| **HL-4** IWDG | 15 s（卡死触发） | — | — | 触发后约 1.3–1.5 s 复位；`RCC->CSR` 原始值 `0x24000000`（bit29 IWDGRSTF=1、bit26 PINRSTF=1）；`g_sys_reset_cause=0x09`；`stats.rst_iwdg=1`；复位后 ≈0.3 s Link/HbTO 恢复；B 自动回 PingPong；A SeqGap +7、RollErr +2 | ✅ Pass |
| **E8 TP 回归** | 1,947 ms | 1,000 × 32 B = 513.6 次/s | — | A tx_ok=1000、B rx_ok=1000；fail/CRC/Seq/Timeout/Abort = 0；TEC=REC=0 | ✅ Pass |

**寄存器旁证**（`hl4_iwdg_regs.log`、`hl3_bitrate_regs.log`、`filter_regs.log`）：
`DBGMCU_CR=0x00000307`（bit8 IWDG_STOP=1）、`IWDG_PR=4`、`IWDG_RLR=800`、`IWDG_SR=0`；B 切换前后 `BTR=0x012D0003 ↔ 0x012D0007`，`FMR.FINIT=0`、`FS1R=0x7`、`FFA1R=0`、`FA1R=0x7`，三 Bank 过滤字完全一致。

## 4. 封版状态与已知边界

- 封版：43,916 B / 8,864 B，0 warning；HL-1~HL-4 + E8 TP 回归全绿；双板现运行默认 PingPong/500k，Link=OK、TEC=REC=0。
- 边界 1：RTT/负载率为应用层统计与估算，非仪器级波形/抓包；总线负载按 112 bit 与 120 bit 两档给出。
- 边界 2：HL-2 的 64 µs 主桶在 65,535 饱和（8.6 万样本），p50/p99 落在未饱和桶；长期统计应改 uint32。
- 边界 3：IWDG 复位与调试器 PIN 复位同时置位（0x09）；HSE/PLL 超时降级仅代码级核验，未做晶振失效注入（不在双板实验台范围）。
- 边界 4：HL-3 的 TxDrop/SeqGap、HL-4 的 SeqGap/RollErr 是故障窗口的真实代价，不作为 Fail 掩盖。
- HL-1 采样尾部 1 次 SWD 瞬断（B 窗口 63.86 s ≥60 s），未影响 CAN 计数。

## 5. 证据索引

`hl1_30pct_60s.csv`、`hl1_30pct_60s_analysis.log`、`hl1_30pct_hist.log`、`hl2_50pct_60s.csv`、`hl2_50pct_60s_analysis.log`、`hl2_50pct_hist.log`、`hl3_bitrate_mismatch.csv`、`hl3_timeseries.log`、`hl3_bitrate_regs.log`、`hl4_iwdg_reset.csv`、`hl4_reset_cause.log`、`hl4_iwdg_regs.log`、`hl4_tp_regression_clean2.csv`、`hl_flash3_1-3.2.log`、`hl_flash3_1-3.3.log`、`p1r3_build.log`、`p1r3_driver_deps.log`、`filter_regs.log`、`final_restore.csv`（均位于 `docs/hw_verify/P1_R3_highload_iwdg/`）。
