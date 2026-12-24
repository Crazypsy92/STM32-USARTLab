# CAN 实验导航（一页式）

> 注（2026-12-17）：本页是 CAN 阶段历史导航。当前工程已转换为 USART1 环形队列工程
> （`STM32-USARTLab`，前身 `Circular_Queue`），最新说明见 [README.md](../README.md)；
> CAN 源码归档在 [legacy/can/](../legacy/can/)，下文的 `tools/hw/` 脚本与符号地址
> 仅对应历史 CAN 固件，不能用于当前固件。

> 本页只做导航，不产生新结论：所有数字来自对应阶段报告与原始 CSV/日志。  
> 环境边界：纯双板 2 × STM32F103C8T6 + 2 × TJA1050，500 kbit/s，无示波器 / CAN 分析仪；RTT 与负载率为应用层统计/估算。  
> 最后整理：2026-12-11（补充芯片边界与 v2.0 改进清单；未改源码、未重编译、未烧录）。

---

## 1. 实验时间线总表

| 阶段编号 | 解决了什么问题 | 关键实测数字 | 详细报告链接 |
| :--- | :--- | :--- | :--- |
| **早期定性**<br>`4d630b8` 前 | 验证双板 CAN 基本通联与四种测试场景；暴露轮询收发、无队列、FOVR 只读不清、500 ms 超时不可达等底座缺陷 | PingPong 200 ms 双向稳定，RTT 2–10 ms；Stress ≈200 帧/s ≈**4.4–4.8%** 负载；Silent 下 TEC 每帧 +8，约 96 EW / 128 EP / 256 BOFF | [can_test_report.md](legacy/can_test_report.md) |
| **P0-R1**<br>中断/队列底座 | RX/TX/SCE 中断化；TX/RX 各 32 帧队列 + 非阻塞发送；FOVR 粘滞计数并 W1C 清除；Link 改独立时间戳 + 3×周期超时；INAK 超时置 FAULT，不再“假就绪” | T1 60 s：TX/ACK/RX 各 **+297**，RTT **519–557 µs**，丢帧/错误计数全 0；T2 90 s：各 **+8,911**；T4 B Mute 后 **591 ms** 检出 LOST；T6 Stall ×3 → FOVR **3/3**；FLASH/RAM **39,980 / 7,984 B** | [CAN_Experiment_Summary.md §2](CAN_Experiment_Summary.md#2-全阶段板级实测汇总表) |
| **P0-R2**<br>TXFP 顺序修复 | 置位 `CAN_MCR_TXFP`，消除同 ID 背靠背突发中新帧抢占旧邮箱导致的乱序（`MCR=0x4C`） | 修复前每轮 24 帧突发 A 侧 SeqGap/SeqDup 各 **+2**、B 侧各 **+1**；修复后 3 轮 **全 0**，QPeak 19，TxDrop 0；资源不变 | [P0-R2-HW_report.md](hw_verify/P0_R2_driver_and_txfp/P0-R2-HW_report.md) |
| **P1-R1 / E7**<br>协议帧 + 心跳 | 固定 DLC=8 应用帧（4-bit 滚动计数 + msg_type + 16-bit seq/val + CRC-8/ATM）；A/B 独立心跳 `0x110/0x111`，100 ms 周期 / 300 ms 超时；CrcInj / HbPause 注入；双 Bank 过滤 | 60 s：业务 ACK/TX/RX 各 **+297**、心跳各 **+595**，错误全 0；CRC 单 bit 注入 **7/7 = 100%** 检出；心跳暂停 **391 ms** 检出、**110 ms** 恢复；FLASH/RAM **42,024 / 8,200 B** | [E7_report.md](hw_verify/P1_R1_E7_proto_heartbeat/E7_report.md) |
| **P1-R2 / E8**<br>32 B CAN-TP + 3-Bank | 轻量 FF/CF/FC 多帧拆包/重组（32 B 载荷、整包 CRC-8、CF 序号、120/190 ms 超时）；新增 TP 过滤 Bank；三 Bank 原子切换 | 1000 × 32 B：A `tx_ok=1000`、B `rx_ok=1000`，失败/CRC/序号/超时全 0，**414.8 次/s**；丢 CF ×3 → 超时 **3/3**；翻 bit ×3 → CRC 拦截 **3/3**；FLASH/RAM **44,528 / 8,568 B** | [E8_report.md](hw_verify/P1_R2_E8_can_tp/E8_report.md) |
| **P1-R3**<br>高负载 + 失配恢复 + 防挂死 | STRESS 增加 ~30%/~50% 两档（650 / 1,100 帧/s/节点）；32 桶 µs RTT 直方图 + 32 槽 Seq 时间戳环；运行时 250k↔500k 重初始化；IWDG ≈1.28 s + 复位原因 + HSE/PLL 超时降级 | HL-1 **1,300.1 帧/s（29.1%）**、HL-2 **2,200.1 帧/s（49.3%）**，60 s+ 零丢帧/BOFF/CRC，RTT **p50 544 µs、p99 736/928 µs**；250k/500k 失配 **0 错帧交付**、切回 **≤0.5 s** 恢复；IWDG 卡死 **1.3–1.5 s** 复位；FLASH/RAM **43,916 / 8,864 B**，0 warning | [P1R3_report.md](hw_verify/P1_R3_highload_iwdg/P1R3_report.md) |

**一句话读法**：`4d630b8` 只会轮询收发 → P0-R1 补中断/队列 → P0-R2 保证发送顺序 → E7 给帧加 CRC/心跳 → E8 支持 32 B 多帧 → P1-R3 把负载拉到 50% 并验证失配/看门狗自救。

---

## 2. 常用入口

| 入口 | 直达 | 用途 |
| :--- | :--- | :--- |
| **新项目移植速查** | [CAN_Experiment_Summary.md §5](CAN_Experiment_Summary.md#5-新项目移植与调用速查) | 要拷贝哪些文件、4 步初始化顺序、换项目必须改的 9 个点、非停机调试地址 |
| **平台边界与 v2.0 路线** | [CAN_Experiment_Summary.md §4](CAN_Experiment_Summary.md#4-当前工程边界与剩余待做项) | F103C8T6 协议/Flash·RAM/隔离边界、商用设备 EDS 对象字典对接思路、v2.0 改进清单 |
| **全阶段实验台账** | [CAN_Experiment_Summary.md](CAN_Experiment_Summary.md) | 能力演进表 + 全阶段实测汇总 + 18 条排坑清单 |
| **初始差距与路线图** | [CAN_Gap_Analysis_and_Roadmap.md](CAN_Gap_Analysis_and_Roadmap.md) | `4d630b8` 的能力缺口、E1~E14 规划与验收口径 |
| **工程约束（长期生效）** | [AGENTS.md](../AGENTS.md) | 架构/资源红线、CAN 铁律、烧录与调试规范、验证诚信红线 |
| **工程主 README** | [README.md](../README.md) | 菜单框架、硬件接线、构建与烧录命令 |
| **文档整理与链接自检** | `python3 tools/docs/check_links.py` | 校验 Markdown 链接与证据路径，要求 0 断链 |

### `tools/hw/` 常用脚本

| 脚本 | 作用 |
| :--- | :--- |
| [`sample.py`](../tools/hw/sample.py) | OpenOCD telnet `mdw` 连续采样 `g_can_test_stats`，输出双板 CSV（首选观测通道，不 halt） |
| [`ocd_telnet.py`](../tools/hw/ocd_telnet.py) | OpenOCD telnet 客户端，直接 `mdw` / `mww`，用于寄存器回读与 RAM 注入 |
| [`menu_action.py`](../tools/hw/menu_action.py) | 写 RAM 中的 EC11 累计值/单击标志或模式/负载/波特率请求，走真实菜单主循环路径 |
| [`rtt_hist.py`](../tools/hw/rtt_hist.py) | 解析 `g_rtt_hist`，计算 RTT p50/p99/max |
| [`hl_analyze.py`](../tools/hw/hl_analyze.py) | 由 CSV 计算帧率、总线负载估算与丢帧/错误增量 |
| [`tp_verify.py`](../tools/hw/tp_verify.py) | 校验 `g_can_tp_stats` 的 TP 收发/失败/CRC/超时计数 |
| [`symbols.py`](../tools/hw/symbols.py) | 从 ELF 解析 `g_can_test_stats` 等符号地址，避免手写地址过期 |
| [`gdb_target.py`](../tools/hw/gdb_target.py) | GDB 兼容/离线读取；**禁止在双板高速通信中使用**（会短暂 halt） |

---

## 3. 目录地图

```text
docs/
├── README.md                        # 本页：一页式导航
├── CAN_Experiment_Summary.md        # 全阶段台账 + 新项目移植速查
├── CAN_Gap_Analysis_and_Roadmap.md  # 初始差距分析与路线图
├── legacy/
│   └── can_test_report.md           # 最早期初版定性实验报告
└── hw_verify/
    ├── P0_R2_driver_and_txfp/       # P0-R2 报告 + T1~T6 CSV/日志 + baseline_artifacts
    ├── P1_R1_E7_proto_heartbeat/    # E7 报告 + e7_* CSV/日志/寄存器快照
    ├── P1_R2_E8_can_tp/             # E8 报告 + e8_* CSV/日志/寄存器快照
    └── P1_R3_highload_iwdg/         # P1-R3 报告 + hl* / p1r3* / final_restore*
```

> 原始证据（`.csv / .log / .txt / .json / .bin / .elf`）只做移动，未改内容、未删除。各阶段报告中的裸文件名仍相对报告所在目录，可直接打开。

---

*维护规则：新增实验时在本页第 1 节追加一行，同步更新 `CAN_Experiment_Summary.md` 的能力演进表与实测汇总表，并重跑 `tools/docs/check_links.py`。*
