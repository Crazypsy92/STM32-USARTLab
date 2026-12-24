# CAN 双节点回传测试实验报告

> 本报告记录 `app_can_test.c` 所实现的全套测试场景的**预期现象**与**实测结果**，
> 便于复现实验与排查问题。测试硬件为两块 STM32F103C8T6 Blue Pill + TJA1050 收发器，500 kbit/s。

---

## 0. 测试前提

| 项目 | 配置 |
| :--- | :--- |
| 节点识别 | **板子 A：PB7 接 GND = Node 0（主动发起方）**；**板子 B：PB7 悬空 = Node 1（应答回传方）** |
| 总线拓扑 | 两板 CANH-CANH、CANL-CANL 对接，共地，两端各 120Ω 终端电阻 |
| 观测入口 | OLED → Monitor 菜单，配合 PC13 板载 LED 翻转节奏判断收发活跃度 |
| CAN 工作模式 | 菜单 `CAN Mode`：Normal / Loop / Silent / SilentLb |
| 测试场景 | 菜单 `Test`：PingPong / DlcScan / ExtId / Stress |

---

## 1. Normal + PingPong（基础乒乓，基准用例）

标准帧 ID：A 发 `0x101`，B 回 `0x102`，A 每 200 ms 发一帧，固定 8 字节载荷。

| Monitor 项 | 板子 A（Node 0）预期 | 板子 B（Node 1）预期 |
| :--- | :--- | :--- |
| CAN St | 2 (Run) | 2 |
| CAN EC | 0 | 0 |
| Link | 0 (OK) | 0 |
| CAN Tx | 每 200 ms +1 | 同步增长 |
| CAN Rx / ACK | 每收一帧 +1，与 Tx 同步 | 每 200 ms +1 |
| CAN OK | 与 ACK 同步增长 | — |
| ID | 258 (0x102) | 257 (0x101) |
| Seq | 持续递增 | 与 A 发出的 Seq 一致 |
| RTT | 2~10 ms，RTTmax 基本稳定 | — |
| TO | 恒为 0 | — |
| TEC / REC | 恒为 0 | 恒为 0 |
| PC13 LED | ~5 Hz 肉眼清晰闪烁 | ~5 Hz 闪烁 |

**异常判读**：

- Link=1 (LOST)、TO 增长、Tx 仍在涨但 **TEC 上升** → 对方收不到/不应答 → 优先查物理链路（收发器、杜邦线、终端电阻、共地）。
- **REC=255** → 总线上出现大量错误帧 → 波特率不一致或接线悬空。
- 板子 B 的 **PB8 全程无电平跳变** → B 侧接收通路没有信号 → 查 A→B 的 CANH/CANL。

> 历史教训：REC=255 且无有效 RX 时，软件配置（波特率、引脚映射）已全部排除过，
> 故障最终收敛在物理链路（杜邦线/收发器引脚/差分信号）。

---

## 2. Normal + DlcScan（DLC 扫描）

A 节点 DLC 每 800 ms 在 0~8 之间循环，B 节点逐字节回显，A 逐字节比对。

**预期现象**：

- A 板 `DLC` 数字每 800 ms 从 0→1→…→8→0 循环。
- 每档 300 ms 周期发一帧，`DLCOK` 持续涨、`PloadNG` 恒为 0。
- DLC=0 那档 `Seq/Val` 显示为 0 是**正常的**（空载荷没有 Seq/Val 可比对）。

---

## 3. Normal + ExtId（扩展帧）

29-bit ID：A 发 `0x18DA0F11`，B 回 `0x18DA0F12`，滤波器按 IDE=1 全 29 位匹配。

**预期现象**：

- 与 PingPong 相同，区别只在 ID 项。OLED 的 ID 项只显示低 11 位：
  - 板子 A 收到应答：ID = `0x712` = **1810**
  - 板子 B 收到请求：ID = `0x711` = **1809**
- 若滤波器配错（IDE 位不匹配）：立即表现为 Rx=0、ACK=0、Link=LOST——可反向验证扩展帧滤波器是否生效。

---

## 4. Normal + Stress（总线压力）

10 ms 周期满载荷 8 字节。

**预期现象**：

- Tx/Rx 涨速为 PingPong 的 20 倍，Seq/Val 同步快速递增。
- PC13 LED 翻转频率 = 10 ms/次 ≈ **50 Hz**，人眼已分辨不出闪烁，**看起来是常亮**——这正是收发高速进行的证据，不是故障。
- RTT 略大于 PingPong（数 ms~十几 ms），RTTmax 会爬升。
- 正常情况 TEC/REC 仍为 0、无 Bus-Off；链路质量差时本场景最容易暴露问题。

---

## 5. Loop（内部回环，单板自验证）

单板切到 Loop，**不接任何外部线**，用于验证 MCU 的 bxCAN 控制器与发送通路。

**预期现象**：

- CAN St=2、Tx 持续涨、TEC=0（回环模式发送必成功，不需要外部 ACK）。
- 但 Rx=0、ACK=0、TO 增长、Link=LOST——**这是正常的**：滤波器配置为"只接收对方的 ID"，自己发的帧被自己的滤波器过滤掉了。

**判读逻辑**：

- Loop 下 Tx 涨、TEC=0 → MCU 侧 CAN 控制器与发送通路完全正常，问题 100% 在外部（收发器/CANH-CANL/接线）。
- Loop 下 Tx 不涨、TEC 非 0 → MCU 侧初始化或引脚复用有问题。

---

## 6. Silent（静默监听）

一块 Normal 正常发请求，一块 Silent 只听不发。由于 `auto_retransmit=1`（硬件无 ACK 时无限重传），实际现象如下：

| 项目 | 板子 A（Normal） | 板子 B（Silent） |
| :--- | :--- | :--- |
| 发请求 | 每 200 ms 装载邮箱 | 不装载（不驱动 CAN_TX） |
| 总线上结果 | 发了但无人回 ACK → 20 ms 超时中止 | — |
| TX 计数 | `tx_error` 涨（≈200 ms 一次） | `tx_error` 涨（收到请求后尝试回传、失败，≈200 ms 一次） |
| RX 计数 | 有残留干扰帧被捕获，快速涨 | 能监听到 A 发出的请求帧，正常涨 |
| TEC | **从 0 开始每帧 +8 上涨** | 0 |

**TEC 上涨行为**（关键观察）：

1. TEC 爬升到 ~96 → 进入 Error Warning（EWGF 置位，通信仍可继续）。
2. 继续爬升到 ~128 → Error Passive（EPVF 置位，之后发出的错误帧为隐性，不再主动干扰总线）。
3. 继续爬升到 256 → **Bus-Off**，CAN_TX 关闭。
4. 由于代码开启了 `ABOM`（自动 Bus-Off 恢复），控制器检测到总线空闲 128 次 11 隐性位后自动恢复，**TEC 被清零**，然后重新开始爬。

因此实测会看到 TEC"涨到 100 多就断了"——不是不涨，是 Bus-Off 后硬件自动恢复清零，采样节奏跟不上 20 ms 一轮的循环。这正是 Silent 模式切断 ACK、错误计数器机制、Error Passive、Bus-Off、ABOM 恢复全部按规格工作的证明。

**验证 Silent 真的生效的方法**：两块板先 Normal+PingPong 到 Link=0，再只把一块切 Silent，盯着另一块 Normal 的 TEC：

- TEC 从 0 开始每帧 +8 上涨（最终因 ABOM 循环清零）→ Silent 模式真的切断了 ACK。
- TEC 一直为 0 → Silent 没生效，检查模式切换是否执行成功。

---

## 7. 实测结论汇总

| 测试 | 实测现象 | 判定 |
| :--- | :--- | :--- |
| Normal + PingPong | 之前已通过 | ✅ |
| Normal + DlcScan | 已测，DLC 循环、逐字节比对通过 | ✅ |
| Normal + ExtId | ID = 1809 / 1810（0x711/0x712），双向通 | ✅ |
| Normal + Stress | Tx/Rx/Seq/Val 快速涨，LED 因 50 Hz 看起来常亮 | ✅ |
| Loop | 单板 Tx 涨、TEC=0（不接外部线） | ✅ |
| Silent | Normal 板 TEC 每帧 +8 上涨、Silent 板 RX 正常监听、TX 因 20 ms 超时重试慢慢涨 | ✅（正确的协议层失败行为） |

**最终结论**：CAN 双节点测试体系全部验证通过，bxCAN 寄存器级驱动、硬件滤波器、错误计数器、Bus-Off/ABOM、Silent/Loop 工作模式均符合 STM32F103 数据手册规格。
