# STM32-USARTLab — STM32F103C8T6 USART1 多策略收发实验工程

> **English Overview**
> STM32-USARTLab is a bare-metal STM32F103C8T6 (Cortex-M3, STM32 LL drivers, CMake + Ninja) laboratory for USART1 receive/transmit design. It compares four runtime-switchable RX strategies — DMA ring, ping-pong DMA, double-buffered normal DMA, and RXNE+IDLE without DMA — on top of a lock-free SPSC ring buffer, with interrupt-driven TX, an SSD1306 OLED + EC11 menu for live monitoring, VOFA+ FireWater telemetry, a serial command parser, and reproducible host/board test tooling. Hardware-verified experiment logs are preserved under `docs/hw_verify/`.
>
> **Quick start:** `cmake --preset Debug && cmake --build build/Debug --clean-first`; flash `build/Debug/STM32-USARTLab.elf` via ST-Link/SWD; run the host-side ring-buffer test with `gcc -std=c11 -Wall -Wextra -Werror -O2 -IBSP/Inc -o /tmp/ring_buffer_test tests/ring_buffer_test.c BSP/Src/ring_buffer.c && /tmp/ring_buffer_test`.

面向 STM32F103C8T6（LL 库 + CMake + 裸机）的串口收发实战工程：
**USART1（PA9 / PA10）四策略 RX（Ring / PingPong / SimDouble / RxneIdle，含无 DMA 的 RXNE+IDLE）+ 中断发送 + SPSC 无锁环形缓冲区 + OLED 实时监控**。

> 本工程由 `can_menu`（CAN 双节点测试）强制移植而来：CAN 源码已整体归档到
> `legacy/can/`（不参与编译），原 CAN 实验报告保留在 `docs/` 作为历史证据。
> 项目名、CubeMX `.ioc`、构建产物均已改为 `STM32-USARTLab`（前身为 `Circular_Queue`）。

---

## 1. 核心特性

- **`ring_buffer.h/.c`：现代 SPSC 环形缓冲区**
  - 参考 Linux kfifo / 常见嵌入式 ring buffer 实现：容量为 2 的幂，`mask` 取模，无除法；
  - 只维护单调递增的 `head/tail` 两个 16-bit 索引，不再维护 `Count`，避免索引/计数不同步；
  - 数据写入后用 `__DMB()` 发布 `tail`，读出后再发布 `head`，单生产者/单消费者场景**无需关中断**；
  - 支持批量 `write/read/peek/skip`（跨回卷点最多两段 memcpy）与单字节 `put/get`；
  - 主循环/中断混合使用；容量上限 32768 B，非法容量在 `ring_buffer_init()` 返回 `false`。
- **USART1 驱动（`My_Usart.h/.c`）**
  - PA9 = TX（复用推挽），PA10 = RX（浮空输入），115200 bit/s、8N1；
  - RX：默认 **Ring**（DMA1_Channel5 循环 64 B + HT/TC 中断 + USART IDLE 中断，增量搬进 1024 B 软件 RX 环）；
    运行期可安全热切换 **PingPong（2×512 B 循环 DMA + 1024 B 就绪环）**、**SimDouble（2×512 B Normal 双缓存）**、
    **RxneIdle（无 DMA：RXNE 逐字节中断 + IDLE 帧分界 + 1024 B 软环，统计 `rx_isr_cnt`）**；
    四种策略共享一个 union 池，切换时先停 DMA/清 DMAR/清挂起标志/清池再初始化；主循环 `MyUart_Poll_Rx()` 兜底；
  - TX：512 B 软件 TX 环 + TXE 中断，`MyUart_Write()` 非阻塞入队；
  - USART ORE/FE/NE/PE 统计，RX/TX 环丢弃统计、水位峰值、DMA 回卷次数、RXNE 单字节事件数；
  - `MyUart_GetStats()` 提供主循环侧一致性快照。
- **回显与自检（`app_usart_test.h/.c`）**
  - 默认关闭回显（适配 VOFA+ FireWater 波形，避免回显文本污染数据帧）；
    需要回显时在菜单打开 `Echo`，会自动停掉 `Vofa Plot`；反过来打开 `Vofa Plot` 也会自动关 `Echo`；
  - 上电自动在独立 64 B 环形缓冲区上执行一次完整自检（空/满/批量/回卷/随机流）；
  - `SelfTest` 菜单项可随时重跑，结果显示在 OLED 上。
- **OLED 环形队列监控与 EC11 一键测试（`app_menu_test.c`）**
  - `Ring Monitor` 顶屏四行同屏显示（128×64、8×16 字体）：
    第 0 行摘要 `RING VOFA PASS`（策略 `RING/PP/SIMD/RXNE` + 模式 `VOFA/ECHO/OFF` + 自检 `PASS/FAIL/IDLE`）、
    `Wave 0.25/1024`（当前波形频率/幅值，单击循环 3 档预设）、
    `Sts U1024 D0 T0`（`U=rx_used`、`D=rx_drop`、`T=tx_drop`）、
    `R:O P:O S:O I:O`（Demo 四阶段结果：`O=OK`、`E=FAIL`、`.`=当前阶段、`-`=未跑；一屏 16 字符内）；
  - 向下滚动为操作项：`Demo`（单击启动约 9.9 s 的 `Run Demo Test`，运行中再单击取消）、
    `RX Mode`（**单击一次**即循环 Ring → PingPong → SimDouble → RxneIdle，OLED 简写 `RXNE`，立即生效）、
    `Echo` / `Vofa Plot` 互斥切换、`Flush RX`、`SelfTest`、`Clr Stats`；
  - `Run Demo Test` 为非阻塞状态机：自动按 Ring(1 Hz/1024) → PingPong(2 Hz/700)
    → SimDouble(1 Hz/400) → RxneIdle(1 Hz/600) 切换并逐项做内部环形缓冲回绕/边界自检，
    实时刷新 `R:.. P:.. S:.. I:..` 与阶段结果；结束后恢复进入前策略与默认波形，结果 `PASS/FAIL`；
  - 详细诊断项保留 `RX Used / RX Drop / TX Drop / RX Peak / RX Total /
    TX Used / TX Peak / TX Total / TX Sent / TestErr / Echoed / EchoOn /
    ORE / FE / IDLE / Wrap / DMA Pos / LastRx / UpTime / Steps`；
  - 快照 `memcmp` + 100 ms 节流刷新；**Echo 数据流期间监控自动刷新让路**（软件 I2C OLED 刷新会阻塞主循环，
    暂停自动刷新可避免 460800 下 RX 环/SimDouble 512 B 块被丢弃；输入事件仍可刷新，关闭 Echo 后补刷）。

---

## 2. 硬件接线（STM32F103C8T6）

| 模块 | 信号 | 引脚 | 说明 |
| :--- | :--- | :--- | :--- |
| **USART1** | TX / RX | `PA9` / `PA10` | 115200 8N1，3.3 V TTL；接 USB-TTL 时 TX↔RX 交叉、共地 |
| **OLED (SSD1306 128×64)** | SCL / SDA | `PB10` / `PB11` | I2C 地址 `0x3C`（默认软件 I2C，可切硬件 I2C2） |
| **EC11 旋转编码器** | A / B 相 | `PA6` / `PA7` | TIM3 硬件 4 倍频正交解码 |
| **EC11 按键** | KEY | `PB0` | 内部上拉，低电平按下 |
| **其他按键** | key1 / key2 | `PB12` / `PB14` | 内部上拉，低电平按下 |
| **板载 LED** | LED | `PC13` | 低电平点亮 |

USART1 位于 APB2（72 MHz），DMA 使用 `DMA1_Channel5`；USART1 与 DMA 通道中断
同为抢占优先级 3，保证两个中断处理函数不会互相打断共享的 `RxDmaPos`。

---

## 3. 目录结构

```text
├── CMakeLists.txt                 # 顶层构建脚本（目标名 STM32-USARTLab）
├── CMakePresets.json              # Debug / Release Ninja 预设
├── STM32-USARTLab.ioc             # STM32CubeMX 配置（USART1 + DMA1_CH5 + GPIO）
├── Core/
│   ├── Inc/ & Src/
│   │   ├── main.c                 # 初始化顺序与主循环
│   │   ├── usart.c / usart.h      # USART1 PA9/PA10 115200 8N1
│   │   ├── dma.c / dma.h          # DMA1 时钟 + CH5 中断
│   │   ├── stm32f1xx_it.c         # USART1_IRQHandler / DMA1_Channel5_IRQHandler
│   │   └── gpio.c / ...
│   └── ...
├── BSP/
│   ├── Inc/ & Src/
│   │   ├── ring_buffer.h/.c       # 通用环形缓冲区（可独立移植）
│   │   ├── My_Usart.h/.c          # USART1 驱动（四策略 RX + 中断 TX）
│   │   ├── uart_strategy*.h/.c    # RX 策略表/共享 union 池（Ring/PingPong/SimDouble/RxneIdle）
│   │   ├── uart_cmd.h/.c          # 串口指令解析（mode=ring|pingpong|simdouble|rxne 等）
│   │   ├── Usart_async.h/.c       # printf_async / __io_putchar（走 TX 环）
│   │   ├── app_usart_test.h/.c    # 回显 + 环形队列自检
│   │   ├── vofa_plot.h/.c         # VOFA+ FireWater 周期数据输出
│   │   ├── app_menu_test.c        # 菜单与 OLED Ring Monitor 页
│   │   ├── free_menu.h/.c         # 声明式菜单引擎
│   │   ├── menu_hal.h/.c          # 显示抽象 + OLED 差分刷新
│   │   ├── oled*.h/.c             # SSD1306 驱动与移植层
│   │   ├── ec11_port.*            # TIM3 编码器
│   │   ├── i2c_interface.*        # 软件/硬件 I2C
│   │   ├── delay.*                # SysTick 1 ms + DWT 微秒
│   │   └── sys_guard.*            # IWDG / 复位原因 / 时钟降级
├── Drivers/                       # CMSIS + STM32F1xx LL（含新补的 ll_usart）
├── tests/ring_buffer_test.c       # 主机端单元测试（gcc 直接编译）
├── legacy/can/                    # 归档的 CAN 驱动/应用，不参与编译
└── docs/                          # 历史 CAN 实验报告与证据（只读保留）
```

---

## 4. 环形缓冲区 API 速查

```c
#include "ring_buffer.h"

static uint8_t storage[256];
static ring_buffer_t rb;

ring_buffer_init(&rb, storage, sizeof(storage));   /* 容量必须为 2 的幂 */

ring_buffer_put(&rb, 0x55);                        /* 单字节，满返回 false */
ring_buffer_write(&rb, buf, len);                  /* 批量，返回实际写入量 */
ring_buffer_peek(&rb, buf, len);                   /* 窥视，不消费 */
ring_buffer_read(&rb, buf, len);                   /* 批量读取，返回实际读取量 */
ring_buffer_skip(&rb, n);                          /* 丢弃最旧 n 字节 */

ring_buffer_used(&rb); ring_buffer_free(&rb);
ring_buffer_is_empty(&rb); ring_buffer_is_full(&rb);
ring_buffer_reset(&rb);                            /* 仅无并发访问时调用 */
```

**并发约定**：单生产者只写 `tail`，单消费者只写 `head`；如果存在多个生产者或
多个消费者，调用方需用临界区串行化。`write/read` 返回实际长度，丢弃策略由调用方统计。

---

## 5. 上板验证步骤（OLED + 串口助手）

1. 编译并烧录 `build/Debug/STM32-USARTLab.elf`；
2. USB-TTL 接 `PA9`（模块 RX）、`PA10`（模块 TX）并共地，打开串口助手 115200 8N1；
3. 上电默认 `Vofa Plot = ON、Echo = OFF`，串口先输出 FireWater 启动帧 `boot: 0,0,0,0\n`，
   随后按 10 Hz 输出波形；需要回显验证时到菜单打开 `Echo`（会自动关闭 `Vofa Plot`）；
4. OLED：`Main Menu → Ring Monitor`（旋钮选择、单击进入/确认、长按返回；
   `RX Mode` 为**单击循环**项，无需进入编辑再确认）：
   - 顶屏四行同屏摘要：`RING VOFA PASS`（策略 + 模式 + 自检）、
     `Wave 0.25/1024`、`Sts U1024 D0 T0`、`R:O P:O S:O I:O`；
   - `Wave` 单击依次切换 `0.25 Hz/1024 → 1 Hz/500 → 2 Hz/800`，
     VOFA+ 下一帧（100 ms）即变化；
   - 向下滚动到 `Demo`，单击启动 `Run Demo Test`（约 9.9 s 四阶段自动切换 + 自检，
     阶段 `R:.. / P:.. / S:.. / I:..` 实时更新，结束恢复策略/默认波形并显示 `PASS`）；
     运行中再次单击 `Demo` 中途取消，显示 `CANCEL` 并恢复；
   - `TestErr = 0` 表示自检无错误；正常应看到 `D0 T0`、`ORE = 0`、`FE = 0`；
   - 打开 `Echo` 后每发一帧，`RX Total / RX Used / RX Peak / Echoed / TX Total / TX Sent` 递增；
     此时 Ring Monitor 的动态自动刷新暂停（避免 OLED 软件 I2C 阻塞 460800 收发），关闭 Echo 后自动补刷；
   - `SelfTest` 可重跑自检；`Flush RX` 丢弃未读数据；`Clr Stats` 清统计；
   - `RX Mode` 单击循环切换四策略：`Ring → PingPong → SimDouble → RxneIdle`（OLED 显示 `RXNE`），
     上电默认 Ring（R1~R3 基线）；VOFA+ ch0 图案随策略变化：
     Ring=三角波、PingPong=方波、SimDouble=锯齿波、RxneIdle=25% 脉冲波；
     四策略横向对比与 R7 实测见 §5.3 与 `docs/hw_verify/R7_rxne_bench/result.md`；
5. 验证丢弃路径（台架）：Echo=OFF 时串口指令解析器本身是 RX 消费者，不能直接构造“无消费者”；
   R7 脚本通过 SWD 将 `g_uart_cmd_enabled` 写 0（并保持 Echo/Vofa OFF）灌入 4096 B，
   验证 `rx_total+=1024`、`rx_dropped+=3072`、`rx_isr_cnt+=4096`，`Flush RX` 后 2048 B 回显逐字节一致；
6. 菜单操作：EC11 旋转选项、单击进入/确认、长按返回/退出；`Peripherals` 可验证 LED、
   `Display` 可调亮度/翻转等。

### 5.1 VOFA+ 上位机配置（FireWater 引擎）

固件通过 USART1（PA9 = TX）以 115200 8N1 周期发送 FireWater 文本行，默认 10 Hz（100 ms）：

```text
wave,rx_used,rx_drop,tx_drop\n
```

即 4 个通道：

| 通道 | 含义 | 量程/正常值 |
| :--- | :--- | :--- |
| `ch0` | 演示波（默认 4 s 周期；图案随策略：Ring=三角波、PingPong=方波、SimDouble=锯齿波、RxneIdle=25% 脉冲波） | 0 ~ 1024 往复 |
| `ch1` | RX 环当前可读字节数 | 0 ~ 1024 |
| `ch2` | RX 环满丢弃累计字节 | 正常 0 |
| `ch3` | TX 环满丢弃累计字节 | 正常 0 |

上电启动帧为 `boot: 0,0,0,0\n`（FireWater 标签前缀格式），只会在接收区多出一帧 0 值。

1. 烧录 `build/Debug/STM32-USARTLab.elf`，USB-TTL 接线：`PA9 → 模块 RXD`、`PA10 ← 模块 TXD`、共地；
2. 确认 Linux 串口设备：`ls /dev/ttyUSB*`（当前环境为 `/dev/ttyUSB0`）；
3. 打开 VOFA+，左侧串口选择对应设备（如 `ttyUSB1`），波特率 `115200`、
   `8` 数据位、无校验、`1` 停止位、无流控；
4. 数据引擎选择 `FireWater`，点击连接即可看到 4 条曲线；
   在通道设置里可把 `ch0~ch3` 依次重命名为 `wave / rx_used / rx_drop / tx_drop`；
   `ch0` 的图案随 `RX Mode` 变化（Ring=三角、PingPong=方波、SimDouble=锯齿、RxneIdle=脉冲）；
5. 固件默认就是 VOFA+ 模式：**`Vofa Plot = ON`、`Echo = OFF`**，不用再改菜单；
   两个开关互斥：在 `Main Menu → Ring Monitor` 打开 `Echo` 会自动关闭 `Vofa Plot`
   （两者同时开会让回显文本混入 FireWater 帧），重新打开 `Vofa Plot` 会自动关闭 `Echo`；
6. 验证现象：空闲时 `ch0` 按当前 RX 策略显示三角/方波/锯齿/脉冲波（默认 Ring 为三角波），
   `ch1~ch3` 为 0；从 VOFA+ 发送区灌数据时
   `ch1` 随之上升，超过 1024 B 后 `ch2` 开始增长；菜单 `Flush RX` 后 `ch1` 归零；
7. FireWater 必须遇到换行才解析，若自己在其他工程里输出，请确保每行以 `\n` 结尾。

> 小字号原因与修复：VOFA+ 配置项 `g_settings.globalScale` 原为 `0.5`（在 3840×2160 桌面上
> 被缩成一半），已改为 `1.0`；如仍偏小，可在 VOFA+ 设置里继续调大全局缩放，或使用标题栏的
> 字体比例调整。

### 5.2 串口指令集（Echo=OFF 时生效）

解析器以 `\n` 为帧尾（兼容 `\r\n`），回复行以 `#` 开头（FireWater 会忽略）；未知行静默丢弃。Echo=ON 时指令解析暂停（回显字节仍旁路观察，可用 `echo=0` 切回）。

| 指令 | 说明 / 回复 |
| :--- | :--- |
| `mode=ring` / `mode=pingpong` / `mode=simdouble` / `mode=rxne` | 请求切换 RX 策略（经主循环 `uart_strategy_task()` 安全执行）；回复 `#ok mode=<arg>` |
| `stat?` | 返回 `#stat mode=<策略名> rx_total=.. rx_drop=.. tx_drop=.. rx_ne=.. rx_fe=.. rx_ore=..` |
| `wave=<freq_hz>,<amp>` | 设置演示波频率 1..20 Hz、幅值 1..1024；`freq=0` 恢复默认 0.25 Hz/1024；回复 `#ok wave=..` |
| `plot=0` / `plot=1` | 开关 Vofa Plot（开时自动关 Echo） |
| `echo=0` / `echo=1` | 开关 Echo（开时自动关 Vofa Plot） |
| `flush` | 清空当前策略 RX 缓冲；回复 `#ok flush` |

`mode=rxne` 的串口入口实测（`00_serial_entry.json`）：回复 `#ok mode=rxne`，`stat?` 显示 `mode=RxneIdle`，硬件 `DMAR=0 / DMA EN=0 / RXNEIE=1 / IDLEIE=1`；切回 `mode=ring` 后 `DMAR=1 / DMA EN=1 / RXNEIE=0 / IDLEIE=1`。

### 5.3 四策略横向对比与 R7 实测（2026-12-24）

测试：真实 CH340 `/dev/ttyUSB0`，4096 B 随机安全载荷 Echo 逐字节校验，菜单聚焦 Ring Monitor 页，`rx_drop/tx_drop/rx_ore=0`。完整数据见 `docs/hw_verify/R7_rxne_bench/result.md`。

| 策略 | RX 缓冲结构 | DMA / 中断方式 | 115200 吞吐 | 460800 吞吐 | 4096 B 实测 ISR/事件 | 适用场景 |
| :--- | :--- | :--- | ---: | ---: | :--- | :--- |
| **Ring** | 64 B DMA 循环 + 1024 B 软环 | DMA 循环，HT/TC + IDLE，RXNEIE=0 | 11,508.8 B/s（99.9%） | 45,639.3 B/s（99.0%） | IDLE +1/+2；DMA 回卷 +64；RXNE 事件 0 | 默认基线、通用串口接收 |
| **PingPong** | 2×512 B DMA 循环 + 1024 B 就绪环 | DMA 循环，HT/TC 半区 + IDLE | 11,509.7 B/s（99.9%） | 45,810.8 B/s（99.4%） | IDLE +1；DMA 回卷 +4；RXNE 事件 0 | 半区批量处理、低 ISR 频次 |
| **SimDouble** | 2×512 B Normal 双缓存（active/ready） | DMA Normal，TC/IDLE 换缓冲 | 10,233.9 B/s（88.8%） | 40,706.5 B/s（88.3%） | IDLE +1；DMA 回卷 0；RXNE 事件 0 | 双缓冲教学/对照，单 ready 槽吞吐最低 |
| **RxneIdle** | 无 DMA + 1024 B 软环 | 关 DMA，仅 RXNE 逐字节 + IDLE；DMAR=0 | 11,509.6 B/s（99.9%） | 45,556.9 B/s（98.9%） | IDLE +1；RXNE 单字节事件 4096（约 1 次/字节） | 无 DMA 资源/教学对照，ISR 频次高 |

R7 实测摘要（全部 PASS）：① RxneIdle 临界包 1/17/511/1023/1024/1025 B 在 115200/460800 全部逐字节一致，`rx_isr_cnt=长度`，`rx_ore=0`、无吞吐拐点，115200→460800 吞吐比 3.96×；② 无消费者灌 4096 B：`rx_total+=1024`、`rx_dropped+=3072` 精确，Flush 后 2048 B 恢复 0 错字节；③ `Ring→PingPong→SimDouble→RxneIdle→Ring` ×3 共 12 次 DMA↔非 DMA 热切换零锁死/零残留/零丢包；④ `Run Demo Test` 9.93 s 实抓 99 帧 FireWater：四阶段三角/方波/锯齿/脉冲形状与周期正确，结束恢复 Ring + 默认波 + Vofa ON + Echo OFF。资源：FLASH 50,664 B（77.31%）、RAM 9,672 B（47.23%），0 error/0 warning。开发中发现的 Ring Monitor 软件 I2C 刷新阻塞问题已由“Echo 数据流期间让路”修复并复测通过。

> **诚实口径（R7，2026-12-24）**：`tools/hw/r7_rxne_bench.py` 已通过：
> OpenOCD/SWD 注入 EC11 菜单事件并驱动真实菜单/一键 Demo，CH340 `/dev/ttyUSB0`
> 实抓 FireWater 帧并完成四策略收发/热切换/溢出恢复测试。
> **SWD 注入事件已通过；物理拧动 EC11 与肉眼观感 OLED 需用户桌面手测确认。**
> 证据与原始日志见 `docs/hw_verify/R7_rxne_bench/result.md`。

---

## 6. 编译、烧录与主机测试

```bash
# 1. 配置与 clean build
cmake --preset Debug
cmake --build build/Debug --clean-first

# 2. 烧录（ST-Link/SWD）
openocd -f interface/stlink.cfg -f target/stm32f1x.cfg \
  -c "program build/Debug/STM32-USARTLab.elf verify reset exit"

# 3. 主机端环形队列单元测试（不依赖 STM32 头文件）
gcc -std=c11 -Wall -Wextra -Werror -O2 -IBSP/Inc \
    -o /tmp/ring_buffer_test tests/ring_buffer_test.c BSP/Src/ring_buffer.c
/tmp/ring_buffer_test
```

当前 Debug 基线（2026-12-24 clean build，`arm-none-eabi-gcc 14.2.1`，R7.1 + R7 四策略 + RxneIdle）：

- FLASH `50,816 B / 64 KiB = 77.54%`（较 R7 50,664 B +152 B；< 64 KiB 硬约束，< 80% 护栏 52,428 B）
- RAM `9,680 B / 20 KiB = 47.27%`（较 R7 9,672 B +8 B；`s_rx_pool` union 仍 2,064 B）
- `build/Debug/STM32-USARTLab.bin` 由 `POST_BUILD` 的 objcopy 生成，50,816 B
- BIN SHA-256 `83a33d5a13fab56ef74569786f1f724a61d491b51173f337817cfd0680e0fb55`
- ELF SHA-256 `1efc0ae87d804b6de70259832a792c11e7500f88a6dbd6bc9f97ad4ba2420858`
- 0 error / 0 warning；主机端 `ring_buffer_test: ALL PASS`
- R7.1 极简板级验证（2026-12-24）：`RX Mode` 每次单击后 OLED 实际显存解码文本 == `stat?` 返回 == 实抓 VOFA+ ch0 图案（四策略循环 4/4），切换瞬间 ch0 相位原点归零，Echo=ON 串口流期间仍强制刷新 OLED，最终恢复默认基线；**SWD 注入真实 EC11 菜单事件；物理拧动 EC11 与肉眼观感 OLED 需用户桌面手测确认**。见 `docs/hw_verify/R7.1_rx_mode_fix/result.md`。
- R7 板级验证（2026-12-24）：`mode=rxne` 串口入口、四策略 115200/460800 4096 B 吞吐、RxneIdle 不定长边界、
  溢出/Flush/恢复、12 次跨 DMA 热切换、`Run Demo Test` 9.93 s 四阶段波形与默认基线恢复全部通过；
  **SWD 注入事件已通过；物理拧动 EC11 与肉眼观感 OLED 需用户桌面手测确认**。
  见 `docs/hw_verify/R7_rxne_bench/result.md`。历史 R6 菜单验证见 `docs/hw_verify/R6_menu_demo/result.md`。

---

## 7. 历史 CAN 资料

- CAN 阶段的源码归档：`legacy/can/`
- 原工程约束快照：`docs/legacy/AGENTS_CAN_2026-12-11.md`
- 原 README 快照：`docs/legacy/README_CAN_menu_2026-12-17.md`
- CAN 实验导航与台账：`docs/README.md`、`docs/CAN_Experiment_Summary.md`
  （仅作历史证据，不再代表当前固件行为）

---

## 致谢与协议

- 菜单核心基于 [AdamLoong/free_menu](https://gitee.com/AdamLoong)（MIT License）扩展重构。
- 本项目采用 [MIT License](LICENSE) 开源。
