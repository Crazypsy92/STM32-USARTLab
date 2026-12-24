# R2 环形队列验证 — 实测结果（轻量工程验证模式）

> 最终实测：2026-12-21 23:35，`/dev/ttyUSB0` 115200 8N1，ST-Link + OpenOCD（仅 SWD 切模式/读计数，不 halt）。
> 固件未改动、未重编译、未重新烧录；仍是 R1 基线 `build/Debug/Circular_Queue.elf`。

## 1. 变更清单

| 类别 | 内容 |
| :--- | :--- |
| 新增脚本 | `tools/hw/r2_ring_verify.py`（纯标准库；4 项测试 + 链路探针 + SWD 模式切换 + `reset run`） |
| 新增数据 | `raw_results.json`（首次，链路不通）、`raw_results_after_replug.json`（二次，仍不通）、`raw_results_final.json`（**最终通过**）、`link_diagnosis.txt` |
| 固件改动 | **无**（未改 `.c/.h`，未 rebuild，未烧录） |
| 内存/参数变动 | **无**（模式切换仅写 RAM 中 `echo_enabled` / `g_vofa_plot_enabled` 字节，掉电即失；Flash/RAM 基线不变） |

## 2. 最终实测结果（原始数据在 `raw_results_final.json`）

| 项目 | 结果 | 关键实测值 |
| :--- | :--- | :--- |
| 链路探针 | **PASS** | 发 200 B，`rx_total` 0→200（严格 +200），`rx_fe` +0，`rx_idle` +1 |
| ① 水位与计数精度 | **PASS** | 64 B：`rx_used` 200→264（+64）；256 B：264→520（+256）；`rx_drop` 始终 0 |
| ② 溢出边界 | **PASS** | 发 1500 B，`rx_used` 520→1024 饱和，`rx_drop` +996 = 期望值 1500−(1024−520)；VOFA 三角波继续 → 固件未死机 |
| ③ 回绕与字节完整性 | **PASS** | Echo 模式发 5120 B（1024 B 环 ≥4 圈）：`got=5120`、`wrong=0`、`lost=0`、`good_frames=40/40`；回显期间 `rx_drop/tx_drop` 增量均 0；实测 5106.7 B/s |
| ④ 突发压力 | **PASS** | 6 档（64~2048 B/次 ×8，间隔 0.5~10 ms）全部字节级无误、零丢字节、`rx_drop/tx_drop` 增量均 0；在 115200 物理上限内未触发丢弃，故未测得临界吞吐点 |

`tx_drop=0`、`rx_fe=0` 全程成立；`ring_buffer_test` 主机单测仍 ALL PASS。未发现回绕/临界区/竞态 Bug，无需改固件。

## 3. 过程记录：两次链路失败与根因

- 首次（22:5x）：发 200 B 后 `rx_total` 恒 0、FE/IDLE 全 0；PA10 恒高 → TXD 未接 PA10。
- 二次（23:20 用户重插）：`rx_total` 仅零星 +6/+7 且 `rx_fe` 增长；`tcsendbreak()` 强制 TXD 低 1 s ×4 与 40000 个 `0x00` 期间 PA10 仍恒高 → 仍不通（悬空噪声，非真实数据）。
- 三次（23:35 用户再插）：链路探针 `rx_total +200` 精确匹配，`rx_fe` 不变，break 期间 PA10 出现低电平 → 物理连接恢复。
- 过程数据保留在 `raw_results.json` / `raw_results_after_replug.json` / `link_diagnosis.txt`，未删除历史失败证据。

## 4. 遗留问题

1. 突发测试在 115200 物理上限内未触发 `rx_drop/tx_drop`，因此**临界吞吐点未测得**（不是失败，是量程未覆盖）。若要测临界点需提高波特率或用更极端背压。
2. 脚本模式切换依赖 OpenOCD telnet（127.0.0.1:4444）；地址取自当前 ELF（`arm-none-eabi-nm`），AGENTS.md 中地址为旧值；固件重建后需复核。
3. 重插拔曾导致 ST-Link/SWD 通信失败，已通过重启 OpenOCD 恢复；后续如再掉线需重启 `openocd -f interface/stlink.cfg -f target/stm32f1x.cfg`。
