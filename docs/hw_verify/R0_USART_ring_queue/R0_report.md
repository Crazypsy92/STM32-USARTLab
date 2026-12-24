# R0 — CAN 工程 → USART1 环形队列工程转换报告

日期：2026-12-17
范围：工程重命名 / 路径清理、USART1(PA9/PA10) 驱动重写、通用环形队列库、OLED 监控页。
验证口径：**本地 clean build + 主机端单元测试；未连接 ST-Link / USB-TTL，未上板**（◐ 未上板）。

## 1. 改动清单

| 项 | 内容 |
| :--- | :--- |
| 工程命名 | `can_menu` → `Circular_Queue`（CMake 目标、`.ioc`、构建产物 `Circular_Queue.{elf,bin,map}`）；旧构建缓存（指向旧 CAN 路径）已清除重建 |
| 模块归档 | CAN 源码（`can_bxcan/bsp_can/can_proto/can_tp/can_frame/app_can_test`）移到 `legacy/can/`，不再参与编译；原 AGENTS/README 快照存 `docs/legacy/` |
| 串口硬件 | USART1，PA9=TX 复用推挽，PA10=RX 浮空输入，115200 8N1；RX 为 DMA1_Channel5 循环模式，USART1/DMA1_CH5 中断同为抢占优先级 3 |
| 环形队列库 | 新增 `BSP/Inc/ring_buffer.h` + `BSP/Src/ring_buffer.c`：2 的幂容量、16-bit 单调 head/tail、mask 取模、DMB 屏障、批量 `write/read/peek/skip` + `put/get`，SPSC 无锁 |
| USART 驱动 | 重写 `My_Usart.h/.c`：64 B DMA 缓存 + 1024 B RX 环 + 512 B TX 环；HT/TC/IDLE 中断增量搬运；TXE 中断从 TX 环续发；ORE/FE/NE/PE、丢弃、峰值、回卷统计 |
| 应用层 | 新增 `app_usart_test.h/.c`：默认回显（TX 满则不读 RX，形成反压）、上电自检、`Echo/SelfTest/Clr Stats/Flush RX`；`printf_async` 改走同一 TX 环 |
| OLED | `app_menu_test.c` 监控页改为 `Ring Monitor`，显示 RX/TX 水位/峰值/累计/丢弃、SelfTest 结果、ORE/FE/IDLE/Wrap 等；保留 `Peripherals/Display/About` |
| 驱动补全 | 从本机 STM32Cube FW_F1 V1.8.7 补入 `stm32f1xx_ll_usart.h/.c`；新增 `Core/Src/usart.c`、`dma.c` |

## 2. 构建与资源（clean build）

命令：`cmake --preset Debug && cmake --build build/Debug --clean-first`
结果：0 error / 0 warning

```
FLASH 38,424 B / 64 KiB = 58.63%
RAM    8,112 B / 20 KiB = 39.61%
build/Debug/Circular_Queue.bin = 38,424 B
SHA-256 3414f712326ec069f2106793e1e280673853f496c119e259e4ab7313e78186a1
```

完整日志：[build.log](build.log)

## 3. 主机端单元测试

`tests/ring_buffer_test.c` 覆盖：初始化参数校验、put/get 空满边界、批量读写/回卷/peek/skip、
200,000 次随机读写与参考队列逐字节比对。

结果：`ring_buffer_test: ALL PASS`（含 ASan/UBSan 构建运行）
日志：[ring_buffer_test.log](ring_buffer_test.log)

## 4. 未完成项（需上板）

- 未连接 ST-Link / USB-TTL，**未烧录、未实测**；
- 上板后按 `README.md §5` 验证：串口回显、OLED `Test=1/TestErr=0`、各项计数变化、
  关 Echo 灌满 RX 环验证 `RX Drop`；将实测日志补入本目录后再更新结论。

## 5. 板级记录（2026-12-17 23:42 补充）

### 5.1 烧录

- 探针：ST-LINK/V2（`0483:3748`），目标电压 3.16 V，`device id = 0x00006410`。
- `program build/Debug/Circular_Queue.elf verify reset exit` → **Programming Finished / Verified OK / Resetting Target**，exit=0。
- 日志：[program.log](program.log)。固件 SHA-256 与构建一致：`3414f712...e78186a1`。

### 5.2 SWD 运行态回读（未 halt）

- `g_usart_test`：`echo_enabled=1`、`selftest_done=1`、`selftest_pass=1`、`selftest_errors=0`。
- `hMyUart.Stats`：`rx_dropped=0`、`tx_dropped=0`、`rx_ore=0`；RX/TX 环峰值 131/129 B；
  `rx_total/tx_total/tx_sent` 持续增长 → DMA RX→环→TX 环→TXE 发送整条链路在运转。
- **但** `rx_fe` / `rx_ne` 很大（读回时 FE≈42 万、NE≈9 千），同时 `GPIOA->IDR` 的 PA10 位
  在连续采样中 0/1 跳变、`USART1->SR` 出现 FE：说明 PA10 处于悬空/被噪声驱动状态，
  不是有效的 UART 帧。证据：[swd_runtime.log](swd_runtime.log)。

### 5.3 主机串口回显测试

- CH340（`1a86:7523`）对应 `/dev/ttyUSB0`，115200 8N1 发送 `PING_12345_abcdef\r\n`：
  **未收到任何回显**。证据：[uart_echo.log](uart_echo.log)。
- 结论：**固件已烧录并运行、环形队列自检通过；串口连线需检查**。
  CH340 必须交叉连接：`CH340 TXD → PA10`、`CH340 RXD → PA9`、`GND ↔ GND`
  （当前表现最符合 TX/RX 直连/反接：PA10 悬空进噪声，PA9 与 CH340 TXD 冲突）。
  修正接线后重跑回显测试，并把通过日志补入本目录；在此之前串口回显标记为 ◐ 待复核。
