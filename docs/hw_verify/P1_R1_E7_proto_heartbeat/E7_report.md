# E7 — 应用层最小帧格式（4-bit 滚动计数 + CRC-8）与双节点独立心跳

- 日期：2026-12-11
- 固件：`build/Debug/can_menu.elf` / `can_menu.bin`（42,024 B，SHA-256 `37BD7557…D51117`）
- 工具链：OpenOCD 0.12.0 + ST-Link（A `1-3.2` / B `1-3.3`），SWD 非停机 `mdw/mwb`
- 观测：`tools/hw/sample.py`、`ocd_telnet.py`、`menu_action.py`
- 验证标签：✅ 板级实测；◐ 代码/静态核验；⚠ 缺仪器待复核

## 1. 帧格式（`BSP/Inc/can_proto.h`）

所有协议帧固定 DLC=8；业务帧与心跳帧共用同一发送方的 4-bit 滚动计数流。

| 字节 | 位域 | 含义 |
| :--- | :--- | :--- |
| Byte0 | [7:4] `roll_cnt` | 4-bit 滚动计数，每发一帧 +1，0..15 回绕 |
| Byte0 | [3:0] `msg_type` | `0x1`=业务数据，`0x2`=心跳 |
| Byte1..2 | `seq` LE | 16-bit 应用序号（保留原 Seq 连续性统计） |
| Byte3..4 | `val` LE | 16-bit 应用载荷 |
| Byte5 | `info` | 8-bit 信息（当前放对端/本端 REC） |
| Byte6 | `aux` | 8-bit 辅助（业务固定 `0xA5`，心跳固定 `0x5A`） |
| Byte7 | `crc8` | CRC-8/ATM，覆盖 Byte0..Byte6 |

- CRC 参数：poly=`0x07`、init=`0x00`、refin/refout=false、xorout=`0x00`；标准校验值 `"123456789"=0xF4`（主机单测已核）。
- 接收：DLC≠8 → 丢弃；CRC 失败 → `crc_err_count++` 并直接丢弃，**不更新**滚动基线、`last_seq/last_val`、`last_valid_rx_tick`；CRC 通过 → 检查 `roll == last+1 (mod 16)`，不连续则 `roll_err_count++`。
- 兼容：DLC_SCAN 场景保留旧帧格式（DLC 0..8、无 CRC），协议层只处理该模式下的心跳帧；PingPong/Stress/EXT 全走协议帧。

## 2. 双节点独立心跳与过滤

| 项 | 节点 A | 节点 B |
| :--- | :--- | :--- |
| 心跳发送 ID（标准帧） | `0x110` | `0x111` |
| 对端心跳接收 ID | `0x111` | `0x110` |
| 业务 ID（PingPong） | TX `0x101` / RX `0x102` | TX `0x102` / RX `0x101` |
| 发送周期 / 超时 | 100 ms / 300 ms | 100 ms / 300 ms |

- 过滤器：Bank0=业务帧（标准/扩展随测试模式），Bank1=对端心跳（标准帧），均 32 位掩码、路由 FIFO0；两 Bank 在同一 FINIT 窗口内原子切换。
- 寄存器回读（双板一致）：`FA1R=0x3`、`FS1R=0x3`、`FFA1R=0x0`、`FM1R=0x0`；
  A `FR1[0]=0x20400000(0x102)` / `FR1[1]=0x22200000(0x111)`，
  B `FR1[0]=0x20200000(0x101)` / `FR1[1]=0x22000000(0x110)`；`MCR=0x0001004C`（TXFP 保持）。
  证据：`e7_reg_snapshot.txt`。
- 心跳超时：`now - peer_hb_tick >= 300 ms` 置 `hb_timeout=1` 并 `hb_timeout_count++`；收到有效心跳时清零并 `hb_recover_count++`。
- 心跳与业务帧共用 100 ms/200 ms 调度但互不阻塞；心跳先于业务任务发送。

## 3. 故障注入开关

- `CrcInj`（`App_CAN_Test_SetInjectFault`）：每 4 个业务协议帧注入 1 帧；偶数 roll 翻转 Byte6 bit0（载荷），奇数 roll 翻转 Byte7 bit0（CRC），CRC 必然失配。心跳帧不注入。
- `HbPause`（`App_CAN_Test_SetHeartbeatPause`）：只停本端心跳，业务帧照发；恢复后下一轮立即补发一帧。
- 两者均接入 Monitor 菜单（`CrcInj` / `HbPause`），也保留 RAM 直写地址用于非停机精确时序测试。

## 4. 构建与资源账本

```
cmake --build build/Debug --clean-first
0 error / 0 warning
FLASH 42,024 B / 65,536 B = 64.12%   (text 39,936 + data 2,088)
RAM    8,200 B / 20,480 B = 40.04%   (data 2,088 + bss 6,112)
相对 39,980 / 7,984 增量：FLASH +2,044 B（+5.11%），RAM +216 B（+2.71%）
```

- `build/Debug/can_menu.bin` 由 POST_BUILD objcopy 生成，42,024 B，mtime 18:58，SHA-256 `37BD7557530AC622A157E9B454173F90B048A5D9F385CC8C2392930E04D51117`。
- 新增 `can_proto.c` 按 `-Os` 单独编译（source-specific option），其余工程仍为默认 `-O0`；这是为守住 +2,048 B 单轮红线的显式取舍，已在 `CMakeLists.txt` 注释。
- 绝对护栏：42,024 ≤ 52,428 B、8,200 ≤ 16,384 B。
- 证据：`docs/hw_verify/P1_R1_E7_proto_heartbeat/e7_build.log`。

## 5. 双板烧录

| 板 | 探针 | device id | 结果 | 日志 |
| :--- | :--- | :--- | :--- | :--- |
| A（`node_role=0`） | `1-3.2` | `0x00006410` | Programming Finished / Verified OK / Resetting Target | `e7_flash_1-3.2.log` |
| B（`node_role=1`） | `1-3.3` | `0x20036410` | Programming Finished / Verified OK / Resetting Target | `e7_flash_1-3.3.log` |

- 烧录后 SWD 读回：A `node_role=0`，B `node_role=1`，两板 `state=2 (RUNNING)`。
- 说明：首次 B 板 SWD 报 `init mode failed`，经检查/重接后同一 `1-3.3` 探针烧录成功；后续 60 s 测试稳定。

## 6. 板级实测

### 6.1 正常心跳 + 业务共跑（60 s）

条件：PingPong 200 ms 业务帧 + 100 ms 心跳；两板 Monitor/主循环正常刷新。

| 指标 | A | B |
| :--- | :--- | :--- |
| ACK / TX / RX 增量（59.5 s） | +297 / +297 / +297 | — / +297 / +297 |
| HbRx / HbTx 增量 | +595 / +595 | +595 / +595 |
| CrcErr / RollErr / HbTO | 0 / 0 / 0 | 0 / 0 / 0 |
| TO / LOST / Recover / TxDrop / SeqGap / SeqDup | 0 / 0 / 0 / 0 / 0 / 0 | 0 / 0 / 0 / 0 / 0 / 0 |
| TEC / REC / Link | 0 / 0 / 0 | 0 / 0 / 0 |

判定：✅ 100 ms 心跳与 200 ms 业务帧共跑 60 s，零 CRC 错、零心跳超时、零丢帧/乱序。
证据：`e7_t1c_normal_60s.csv`（另有 20 s 轮次 `e7_t1b_normal_20s.csv`、`e7_t1_normal.csv`）。

### 6.2 单 bit 错误注入（5.5 s 窗口）

条件：A 开 `CrcInj`，每 4 个业务帧注入 1 帧；B 被动接收。

| 指标 | 实测 | 结论 |
| :--- | :--- | :--- |
| A `inject_count` 增量 | +7 | 本端注入 7 帧 |
| B `crc_err_count` 增量 | +7 | **7/7 = 100% 检出** |
| B `roll_err_count` 增量 | +7 | 坏帧造成的预期跳号 |
| B `rx_dropped` 增量 | +7 | 坏帧被应用层丢弃 |
| A ACK / B rx_ok / B rx_valid 增量 | +21 / +21 / +21 | 损坏帧未计入有效通信 |
| A Tx 增量 | +28 | 28 发 = 21 有效 + 7 注入 |
| HbTO / Link | 0 / OK | 心跳未受注入影响 |

判定：✅ 对端 CRC 计数与注入计数严格 1:1；有效 ACK/RX/Seq 未被坏帧污染。
证据：`e7_t2b_inject_precise.csv`；另有菜单开关触发的 12 帧轮次 `e7_t2_inject.csv`（A +12 / B CrcErr +12）。

### 6.3 暂停本端心跳（B HbPause）

条件：B 暂停 100 ms 心跳，A 保持业务通信；RAM 直写精确打点（`s_hb_pause=1`）。

| 时刻 | 事件 | A `hb_timeout` | A `hb_timeout_count` | A `hb_recover_count` | Link | ACK |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| t=0.754 s | B 暂停心跳 | 0 | 1 | 1 | 0 | 691 |
| t=1.145 s | A 检出超时 | 1 | 2 | 1 | 0 | 696 |
| t=2.352 s | B 恢复心跳 | 1 | 2 | 1 | 0 | 703 |
| t=2.462 s | A 清除超时 | 0 | 2 | 2 | 0 | 703+ |

- 检出：t=1.145 s − t=0.754 s = **391 ms**（300 ms 阈值 + 最后一帧心跳相位 ≤100 ms + 主循环/OLED 刷新延迟）；恢复：**110 ms**。
- 暂停期间 A 的 Link 保持 OK、ACK 继续 +7（业务链路不依赖心跳），HbRx 冻结。
- 判定：✅ ~300 ms 级检出与自动恢复；阈值语义为 3×100 ms。
- 证据：`e7_t3b_hbpause_precise.csv`；菜单 `HbPause` 路径 `e7_t3_hbpause.csv`。

### 6.4 回归项（E7 改动未破坏既有语义）

| 项 | 结果 | 证据 |
| :--- | :--- | :--- |
| T3 等价：A 3×Tx Burst（24 帧/次） | ACK +95，SeqGap/SeqDup/TxDrop=0，QPeak=18；B RX +95，SeqGap/Dup=0；CrcErr/RollErr/HbTO=0 | `e7_t3_burst_regression.csv` |
| EXT_FRAME（29-bit 业务 ID + 标准心跳双 Bank） | ACK +29，CrcErr=0，HbTO=0，HbRx +59/板，Link=0；RollErr 仅模式切换瞬时 +1 | `e7_t4_ext_mode.csv` |
| Stress 10 ms（误切换轮次，保留为证据） | 5.9 s 内 590 帧，CrcErr=0，HbTO=0，Link=0 | `e7_t4b_stress_mode.csv` |
| DLC_SCAN（旧 DLC 0..8 路径 + 协议心跳） | ACK +13、DLCOK +13、CrcErr=0、HbRx +59/板、Link 恢复 0；`payload_mismatch` 在 DLC 切档边界 +7（旧语义，非新增错误） | `e7_t5b_dlc_mode.csv` |

## 7. 已知限制与下一步

1. **⚠ 缺仪器待复核**：无示波器/万用表/CAN 分析仪。注入帧的物理位翻转、CRC 错误的线上时序、总线负载/错误帧均未独立抓包；本报告只能证明“对端应用层 100% 检出”，不能证明物理层波形。
2. **Flash 余量仅 4 B**：42,024 相对 +2,048 红线仅余 4 B；`can_proto.c` 已单独 `-Os`。后续任何新增代码需重新基线化或拆分；绝对护栏 52,428 B 尚有 10,404 B。
3. **心跳检出 391 ms**：含 300 ms 阈值 + 心跳相位 + 主循环/OLED 延迟，非仪器级精度；若需更紧的 300 ms 边界，需把超时检查移到更靠前的主循环位置或降低 OLED 刷新阻塞。
4. **`RollErr` 在注入/丢帧时必然增长**：坏帧不使用其 roll nibble 重建基线，下一帧会判跳号。这是“不信任坏帧”的有意取舍，不是缺陷。
5. **DLC_SCAN 与协议层并存**：该模式业务帧仍为旧格式（无 CRC），仅心跳走协议；切档边界的 `payload_mismatch` 为旧行为，未在本轮修改。
6. **菜单可视布局未拍照**：`CrcInj`/`HbPause`/`CrcErr`/`RollErr`/`HbTO` 已通过菜单导航 + RAM 效果验证存在且生效；OLED 字形/排版目视确认标记 ◐。
7. **长稳未做**：仅 60 s 正常 + 5.5 s 注入 + 3.6 s 心跳暂停；10 min/1 h、温度、电源边界未做。
8. **RTT 口径**：60 s 内 max 5.6 ms，含队列/主循环/OLED 等待，不是仪器级总线延迟。

## 8. 证据文件

| 文件 | 内容 |
| :--- | :--- |
| `e7_build.log` | clean build 全文（0 warning / 0 error，FLASH/RAM） |
| `e7_flash_1-3.2.log` / `e7_flash_1-3.3.log` | A/B 烧录、校验、复位 |
| `e7_t1c_normal_60s.csv` | 60 s 正常心跳+业务 |
| `e7_t1b_normal_20s.csv` | 20 s 正常（二次确认） |
| `e7_t2_inject.csv` | 菜单 CrcInj 12 帧 |
| `e7_t2b_inject_precise.csv` | 100 ms 采样注入窗口 |
| `e7_t3_hbpause.csv` | 菜单 HbPause 过程 |
| `e7_t3b_hbpause_precise.csv` | 50 ms 级心跳暂停/恢复时间线 |
| `e7_t3_burst_regression.csv` | 3×24 帧 Burst 回归 |
| `e7_t4_ext_mode.csv` | EXT_FRAME 双 Bank 验证 |
| `e7_t4b_stress_mode.csv` | Stress 10 ms 轮次 |
| `e7_t5b_dlc_mode.csv` | DLC_SCAN + 心跳共存 |
| `e7_final_state.csv` | 收尾复位后 5 s 健康检查 |
| `e7_reg_snapshot.txt` | MCR/BTR/双 Bank 过滤器寄存器回读 |
