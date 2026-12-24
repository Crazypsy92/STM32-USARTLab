# E8 — 轻量多帧拆包/重组传输层（CAN-TP）与双板板级验证

- 日期：2026-12-11
- 固件：`build/Debug/can_menu.elf` / `can_menu.bin`（44,528 B，SHA-256 `edb846f8…db5f62`）
- 工具链：OpenOCD 0.12.0 + 双 ST-Link（A `1-3.2` / B `1-3.3`），SWD 非停机 `mdw/mwb`
- 观测：`tools/hw/sample.py`、`tp_verify.py`、`menu_action.py`、`symbols.py`（按 ELF 自动解析地址）
- 验证标签：✅ 板级实测；◐ 代码/静态核验；⚠ 缺仪器待复核

## 1. 结论摘要

| 项 | 门槛 | 实测 | 判定 |
| :--- | :--- | :--- | :--- |
| TP-1 1000×32 B | `tp_ok=1000`，0 重组/CRC/序号/超时错误，≥20 次/s，HbTO=0，TEC/REC=0 | A `tx_ok=1000`、B `rx_ok=1000`；`tx_fail=0`、`crc=0`、`seq=0`、`timeout=0`；**414.8 次/s**；HbTO=0；TEC/REC=0 | ✅ Pass |
| TP-2 丢中间 CF ×3 | 每次接收端超时中止、0 静默截断、随后恢复正常 | 3 次注入 → B `timeout_count=3`（1:1），A `tx_fail=3`；B `rx_ok=1000`、`crc=0`、`seq=0`；注入后 `tx_ok` 继续增长并最终 1000 | ✅ Pass |
| TP-3 CF 载荷翻 1 bit ×3 | 每次整包 CRC 拦截、不交付坏包、随后恢复 | 3 次注入 → B `crc_err_count=3`、`abort_count=3`（1:1），A `tx_fail=3`；B `timeout=0`、`seq=0`；`rx_ok=1000` | ✅ Pass |
| TP-4 3-Bank 回归 | 既有业务/心跳不被破坏 | PingPong：A +49 ACK / B +49 RX（9.83 s），心跳 +98/板，全部错误计数 0；Stress：A +684、B +683（6.83 s），SeqGap/Dup=0；Tx Burst：ACK +29、QPeak=19、TxDrop/SeqGap/Dup=0 | ✅ Pass |
| 资源红线 | FLASH ≤ +2,560 B、RAM ≤ +512 B | FLASH **+2,504 B**（44,528）、RAM **+368 B**（8,568） | ✅ Pass |
| 构建门禁 | 0 error / 0 warning | 0 / 0 | ✅ Pass |

> 口径说明：吞吐由固件 `g_can_tp_stats.elapsed_ms`（首包发起→第 1000 个 ACK）计算，含主循环/OLED 抖动，不是仪器级总线吞吐。TP-1 的 CSV 首采样点已进行 134 次传输（菜单切模式耗时），最终计数器与固件计时为准。

## 2. 核心代码变更

### 2.1 新增文件

| 文件 | 作用 |
| :--- | :--- |
| `BSP/Inc/can_tp.h` | 轻量自定义 CAN-TP 接口、帧格式、超时/状态定义、`can_tp_stats_t` |
| `BSP/Src/can_tp.c` | FF/CF/FC 状态机、整包 CRC-8、序号检查、超时恢复、一次性故障注入；单独 `-Os` |

**明确边界**：本模块只借鉴 ISO-TP 的“首帧/连续帧/流控帧”分层思想，**不是 ISO 15765-2 实现**，不声明与任何 ISO-TP 栈互通。

### 2.2 TP 帧格式（标准帧，DLC 固定 8）

| 帧 | Byte0 | Byte1 | Byte2 | Byte3 | Byte4..7 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **FF** | `[7:4]=0x1`；`[3:0]=len[11:8]` | `len[7:0]` | `session`（每包 +1） | 整包 CRC-8 | 载荷 0..3（4 B） |
| **CF** | `[7:4]=0x2`；`[3:0]=sn` | 载荷后续 7 B | … | … | … |
| **FC** | `[7:4]=0x3`；`[3:0]=0 CTS/1 ACK/2 ABORT` | `session` 回显 | 状态 `0 OK/1 CRC/2 SEQ/3 LEN/4 STATE` | 最近接受的 `sn`（CTS 为期望 `sn`） | 保留 0 |

- ID：A→B `0x120`，B→A `0x121`；`CAN_TP_TX_ID(role)=0x120+role`，`CAN_TP_PEER_ID(role)=0x120+(1-role)`。
- 缓冲区：`CAN_TP_MAX_PAYLOAD=64 B`，测试载荷 `32 B`；32 B 时 FF 带 4 B + 4×CF×7 B。
- 整包校验：复用 `CAN_Proto_Crc8()`（poly=0x07、init=0x00），覆盖完整重组载荷；单 bit 错误 100% 检出（TP-3 实测 3/3）。

### 2.3 状态机与可靠性

| 方向 | 状态迁移 | 关键动作 |
| :--- | :--- | :--- |
| 发送 | `IDLE → SEND_FF → WAIT_CTS → SEND_CF* → WAIT_ACK → IDLE` | BSP 队列忙只重试当前帧，不推进 offset/sn；收到 CTS 立即续发，缩短往返 |
| 接收 | `IDLE → WAIT_CF* → 校验 → ACK/ABORT → IDLE` | 合法 FF 后回 CTS；完整重组后重算 CRC；失败绝不置 `rx_delivered` |

- 超时：接收端 `CAN_TP_RX_TIMEOUT_MS=120 ms`，发送端 `CAN_TP_TX_TIMEOUT_MS=190 ms`。接收端先超时，保证“丢中间 CF”时接收端先计数并复位，不会被发送端紧随的新 FF 掩盖；新 FF 到达时若旧会话已过期还会补记一次超时。
- 序号：CF `sn` 从 1 递增回绕；错序/空闲态收到 CF → `tp_seq_err_count++`，活动会话回 `ABORT(SEQ)` 并中止。
- 整包失败：CRC 错 → `tp_crc_err_count++`、回 `ABORT(CRC)`、丢弃；接收端超时 → `tp_timeout_count++`、清状态机；发送端等待超时 → `tp_tx_timeout_count++`/`tp_tx_fail++`，回 IDLE 后由上层重试。
- 计数器集中在 `g_can_tp_stats`（52 B，`0x20001994`），`inject` 字节偏移 `+50`，可 SWD 直写一次性触发。

### 2.4 应用与菜单接入

- `app_can_test.c`：新增 `APP_TEST_MODE_CAN_TP=4`；A 节点 `tp_sender_drive()` 连续发起 1000×32 B，B 节点 `tp_node_task()` 重组/校验；`TpDropCF` 丢 `sn=2` 中间 CF 并停止续发；`TpCorrupt` 翻转 `sn=2` 的 CF 载荷 bit0（帧本身仍是合法 CAN 帧）。
- `app_menu_test.c`：Test 枚举增加 `CanTp`；Monitor 追加 5 个精简项（索引 41..45）：`TpDrop`、`TpCor`、`TpOK`、`TpTO`、`TpCRC`；`can_monitor_snapshot_t` 同步增加 `tp_ok/tp_to/tp_crc` 并纳入 `memcmp`。
- 菜单动作路径已实测：`TpDrop` → B `timeout_count=1`；`TpCor` → B `crc_err_count=1`、`abort_count=1`（`e8_menu_trigger.log`）。
- RAM 直写路径：`mwb 0x200019C6 0x01|0x02`，与菜单共用 `g_can_tp_stats.inject`。

## 3. 3-Bank 滤波器升级与寄存器回读

- `can_bxcan.c/h`：新增 `CAN_BxCAN_SetFilterTriple()`；`SetFilterDual()` 变为 `Triple(..., NULL)` 兼容包装；`write_filter_bank()` 支持 bank 0..2；初始化时显式关闭 Bank1/Bank2。
- `bsp_can.c/h`：新增 `BSP_CAN_SetFilterTriple()`，整段切换在关中断 + `FINIT` 内完成；`SetFilterDual()` 兼容包装。
- `app_can_test.c::configure_filter()`：Bank0=业务（标准/扩展随模式）、Bank1=对端心跳、Bank2=对端 TP（A 收 `0x121` / B 收 `0x120`），均 32 位掩码、路由 FIFO0。

SWD 非停机回读（`e8_reg_snapshot.txt`，两板一致的部分）：

| 寄存器 | 值 | 含义 |
| :--- | :--- | :--- |
| `MCR` | `0x0001004C` | TXFP=1、RFLM=1、ABOM=1；TXFP 保持 |
| `BTR` | `0x012D0003` | BRP=4、TS1=14、TS2=3、SJW=2，18 TQ |
| `FM1R` | `0x00000000` | 三路均 32 位掩码模式 |
| `FS1R` | `0x00000007` | Bank0/1/2 均 32 位 |
| `FFA1R` | `0x00000000` | 三路均路由 FIFO0 |
| `FA1R` | `0x00000007` | Bank0/1/2 均激活 |
| `ESR` | `0x00000000` | TEC=REC=0 |

各 Bank ID（FR2 均为 `0xFFE00004`，即 11 位全比较 + IDE=0）：

| 板 | Bank0（业务） | Bank1（心跳） | Bank2（TP） |
| :--- | :--- | :--- | :--- |
| A | `FR1[0]=0x20400000`（`0x102`） | `FR1[1]=0x22200000`（`0x111`） | `FR1[2]=0x24200000`（`0x121`） |
| B | `FR1[0]=0x20200000`（`0x101`） | `FR1[1]=0x22000000`（`0x110`） | `FR1[2]=0x24000000`（`0x120`） |

判定：✅ `FA1R=0x7`、`FS1R=0x7` 且三组 ID 独立正确，三路同时生效；TP-1~TP-4 期间未出现过滤器漏收/串收。

## 4. 构建与资源账本

```
cmake --build build/Debug --clean-first   # docs/hw_verify/P1_R2_E8_can_tp/e8_build.log
0 error / 0 warning
FLASH 44,528 B / 65,536 B = 67.94%   (text 42,300 + data 2,228)
RAM    8,568 B / 20,480 B = 41.84%   (data 2,228 + bss 4,804 + heap/stack 1,536)
```

| 口径 | FLASH | RAM |
| :--- | :--- | :--- |
| 相对 E7 `42,024 / 8,200` | **+2,504 B（+5.96%）** | **+368 B（+4.49%）** |
| 相对旧基线 `39,980 / 7,984` | +4,548 B（+11.38%） | +584 B（+7.31%） |
| 本轮红线 | ≤ +2,560 B（56 B 余量） | ≤ +512 B（144 B 余量） |
| 绝对护栏 | 44,528 ≤ 52,428（80%） | 8,568 ≤ 16,384（80%） |

- `build/Debug/can_menu.bin`：44,528 B，mtime `2026-12-11 19:46:59`，SHA-256 `edb846f8913269722a108cca651dae611e24f9f43c430c7838a171ea42db5f62`，由 `POST_BUILD` objcopy 生成，与 ELF 同批。
- `can_tp.c` 单独 `-Os`（与 `can_proto.c` 一致），其余源文件仍 `-O0`；这是守住 +2,560 B 的显式取舍。
- **AGENTS.md 同步**：第 1.2 节已加入 E8 实测基线（保留 E7 与旧基线对照）；长期 `+2,048 B` 红线未改，仅注明 E8 一次性放宽到 `+2,560 B`；第 1.1/2.7 节更新为 3-Bank 事实；第 3.2 节按 `arm-none-eabi-nm` 更新 RAM 地址。

## 5. 双板烧录

| 板 | 探针 | device id | 结果 | 日志 |
| :--- | :--- | :--- | :--- | :--- |
| A（`node_role=0`） | `1-3.2` | `0x00006410` | Programming Finished / Verified OK / Resetting Target | `e8_flash_1-3.2.log` |
| B（`node_role=1`） | `1-3.3` | `0x20036410` | Programming Finished / Verified OK / Resetting Target | `e8_flash_1-3.3.log` |

- 烧录前用旧固件 SWD 读 `node_role` 确认 A=`1-3.2`、B=`1-3.3`；两板串行烧录，未并发占用探针。
- 烧录后读回：A `state=2/role=0`、B `state=2/role=1`，均 RUNNING。

## 6. TP-1 ~ TP-4 实测

### TP-1 32 B 连续 1000 次（`e8_tp1_1000x32.csv` / `e8_tp1_console.log`）

| 指标 | A | B |
| :--- | :--- | :--- |
| `tp_tx_ok` / `tp_rx_ok` | **1000** | **1000** |
| `tp_tx_fail` | 0 | — |
| `tp_crc_err_count` / `tp_seq_err_count` / `tp_timeout_count` | 0 / 0 / 0 | 0 / 0 / 0 |
| `tp_elapsed_ms` | **2,411** | — |
| 吞吐 | **1000 / 2.411 s = 414.8 次/s** | — |
| `hb_timeout` | 0 | 0 |
| `tec` / `rec` | 0 / 0 | 0 / 0 |
| `link_state` | OK | OK |

判定：✅ 1000/1000 完成，零重组错误、零静默截断、零 CRC/序号/超时；吞吐远超 20 次/s。

### TP-2 丢中间 CF ×3（`e8_tp2_dropcf.csv` / `e8_tp2_console.log`）

| 注入 | A `drop_cf_count` | B `timeout_count` | A `tx_fail` | B `rx_ok` | 下一包恢复 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| 1 | 1 | 1 | 1（滞后约 70 ms，符合 190>120 ms 设计） | 继续增长 | ✅ |
| 2 | 2 | 2 | 2 | 继续增长 | ✅ |
| 3 | 3 | 3 | 3 | 继续增长 | ✅ |

- 最终：A `tx_ok=1000`、B `rx_ok=1000`；B `crc_err=0`、`seq_err=0`；A `tx_timeout=3`；HbTO=0；TEC/REC=0。
- 时间线（0.1 s 采样）：每次注入后 `B_timeout` 精准 +1，`A_tx_ok` 从 255→604→972 持续增长，最终 1000，证明“超时中止 + 自动恢复”。
- 无静默截断：接收端只有完整重组且 CRC 通过的包才 `rx_ok++`；丢 CF 的半包从未交付。

### TP-3 CF 载荷翻 1 bit ×3（`e8_tp3_corrupt.csv` / `e8_tp3_console.log`）

| 注入 | A `corrupt_count` | B `crc_err_count` | B `abort_count` | A `tx_fail` | B `timeout_count` |
| :--- | :--- | :--- | :--- | :--- | :--- |
| 1 | 1 | 1 | 1 | 1 | 0 |
| 2 | 2 | 2 | 2 | 2 | 0 |
| 3 | 3 | 3 | 3 | 3 | 0 |

- 最终：A `tx_ok=1000`、B `rx_ok=1000`；B `seq_err=0`；HbTO=0；TEC/REC=0；A `tx_timeout=0`（走 ABORT 快速失败路径）。
- 时间线：`B_crc` 1→2→3 与 `A_corrupt` 1→2→3 严格 1:1；`rx_ok` 继续增长至 1000，证明坏包被拦截且后续正常包恢复。

### TP-4 回归（`e8_tp4_pingpong.csv`、`e8_tp4_stress.csv`、`e8_tp4_burst.log`、`e8_final_state.csv`）

| 场景 | 窗口 | 业务增量 | 心跳增量 | 错误计数 | 判定 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| PingPong 200 ms | 9.83 s | A ACK/TX/RX +49；B TX/RX +49 | +98/板 | CrcErr/RollErr/SeqGap/SeqDup/FOVR/TxDrop/TO/BOFF=0；TEC/REC=0 | ✅ |
| Stress 10 ms | 6.83 s | A ACK/TX/RX +684；B +683 | +68/板 | 同上全 0 | ✅ |
| Tx Burst 24 帧 | 0.8 s | ACK +29、B RX +29、QPeak=19 | — | TxDrop/SeqGap/SeqDup/CrcErr=0 | ✅ |
| 收尾 PingPong | 6.62 s | A/B +33 | +66/板 | 全 0；Link=OK | ✅ |

- 说明：Stress 首轮的 `SeqDup +167` 是“同值重选 ENUM 不触发回调”导致的测试基线瞬态（B 的 `s_req_expected_seq` 未重置），不是 3-Bank/TP 缺陷；测试脚本先让 A 停在 CAN_TP 阻断业务帧、再切 B/A，复测后 `SeqGap/SeqDup=0`。

## 7. 已知限制与下一步

1. **⚠ 缺仪器待复核**：无示波器 / 万用表 / CAN 分析仪。TP 帧的线上位时序、CTS/ACK 往返的真实总线延迟、总线负载、错误帧时序均未独立抓包；本报告证明的是“双板应用层 1000 次完整/失败/恢复语义”，不是物理层波形结论。
2. **CRC-8 的残余风险**：整包用 8-bit CRC，单 bit 错误 100% 检出（TP-3 实测 3/3），但随机多 bit 错误残余约 1/256。若产品需要更强完整性，建议升级 CRC-16/CCITT（预计 Flash +60~100 B，需重新基线化）。
3. **无单帧重传/窗口**：CTS 后一次性发完剩余 CF；FC 丢失或 CF 缺失时发送端**整包重试**，不做“只补缺失 CF”；无 block size/STmin，不是 ISO-TP。
4. **单会话/单实例**：`g_can_tp_stats` 为全局单实例；同一时刻只支持一对节点、一个 TP 会话；无多节点 TP 仲裁/多 session 复用。
5. **重复包不去重**：发送端超时重试后，接收端可能再次交付同一包；测试载荷幂等，生产层需加 session+去重。
6. **超时固定**：120/190 ms 未做自适应；高总线负载/OLED 长阻塞下的边界未压测。
7. **OLED 布局未拍照**：`TpDrop`/`TpCor`/`TpOK`/`TpTO`/`TpCRC` 已通过菜单动作 + 计数器验证存在且生效（◐ 目视排版未拍照）；Monitor 共 46 项，TP 项在尾部需滚动。
8. **Flash 余量**：44,528 B 相对长期 +2,048 B 红线已超（本轮按批准的一次性 +2,560 B 执行）；距绝对护栏 52,428 B 余 7,900 B。下一轮新增功能需重新基线化或拆分。
9. **长稳未做**：仅秒级/十秒级短跑；10 min/1 h、温度、电源边界、TP 运行中 Bus-Off/短接未做。
10. **下一步**：① CAN 分析仪独立解码 FF/CF/FC 与时间戳；② TP 长稳 + 总线负载/错误注入；③ 可选 CRC-16、CF 选择性重传、block size；④ 把 TP 菜单移入子菜单或增加“清统计”动作，避免模式切换基线瞬态。

## 8. 证据文件

| 文件 | 内容 |
| :--- | :--- |
| `e8_build.log` | clean build 全文（0 error / 0 warning，FLASH/RAM） |
| `e8_flash_1-3.2.log` / `e8_flash_1-3.3.log` | A/B 串行烧录、校验、复位 |
| `e8_reg_snapshot.txt` | MCR/BTR/FMR/FM1R/FS1R/FFA1R/FA1R/三路 FR1/FR2 回读 |
| `e8_tp1_1000x32.csv` / `e8_tp1_console.log` | TP-1 1000×32 B |
| `e8_tp2_dropcf.csv` / `e8_tp2_console.log` | TP-2 丢中间 CF ×3 |
| `e8_tp3_corrupt.csv` / `e8_tp3_console.log` | TP-3 翻 1 bit ×3 |
| `e8_menu_trigger.log` | OLED `TpDrop`/`TpCor` 菜单动作验证 |
| `e8_tp4_pingpong.csv` | TP-4 PingPong 回归 |
| `e8_tp4_stress.csv` | TP-4 Stress 回归 |
| `e8_tp4_burst.log` | TP-4 24 帧 Tx Burst 回归 |
| `e8_final_state.csv` / `e8_final_state_console.log` | 收尾 PingPong 健康检查 |
| `e8_ocd_a.log` / `e8_ocd_b.log` | 双板 OpenOCD 非停机会话日志 |
