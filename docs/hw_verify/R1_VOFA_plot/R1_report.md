# R1 VOFA+ 适配验证记录（2026-12-19）

## 变更摘要
- FireWater 通道由 6 个精简为 4 个：`wave,rx_used,rx_drop,tx_drop`（10 Hz / 100 ms）
- `wave` 为 0..1024 三角演示波（4 s 周期），空闲也能确认链路与时间轴
- 默认 `Echo = OFF`、`Vofa Plot = ON`；菜单里两个开关互斥（开 Echo 自动停 Vofa，开 Vofa 自动关 Echo）
- 启动帧改为 FireWater 兼容的 `boot: 0,0,0,0\n`

## 构建与主机测试
- clean build：0 error / 0 warning（arm-none-eabi-gcc 14.2.1）
- FLASH 39,108 B / 64 KiB = 59.67%（较 2026-12-18 +48 B）
- RAM 8,216 B / 20 KiB = 40.12%（较 2026-12-18 -32 B）
- `build/Debug/Circular_Queue.bin` SHA-256：
  `9bbfaab318a00a7582011ccc28b0a7619a252df1e28399c66651035d44d15666`
- 主机端 `ring_buffer_test: ALL PASS`

## 板级结果
- ST-Link 烧录：`Verified OK`（`docs/hw_verify/R1_VOFA_plot/program_2026-12-19.log`）
- SWD 读取（`swd_state_2026-12-19.txt`）：
  - `selftest_done=1 / selftest_pass=1 / selftest_errors=0`
  - `echo_enabled=0`、`g_vofa_plot_enabled=1`、`s_echo_on=0`、`s_vofa_on=1`
  - `tx_sent` 持续增长（约 10 帧/s × 约 11 B），`rx_drop=0`、`tx_drop=0`、`rx_fe=0`
- PC 串口实测（`/dev/ttyUSB0`，115200 8N1，接收 2.5 s，见 `vofa_stream_2026-12-19.log`）：
  - 收到 29 行：28 行为 4 个无符号整数（如 `765,0,0,0`、`1021,0,0,0`、`974,0,0,0`），
    1 行为 `97boot: 0,0,0,0`（本次抓包用 SWD 软复位打断上一帧，残片 `97` 与启动帧粘在一起；
    正常上电复位不会出现残片）
  - `wave` 在 0..1024 间平滑三角升降（步进约 51/100 ms），其它通道为 0
- 说明：本次仅验证了 VOFA+ 方向（PA9→CH340 RXD）的单向输出。测试时向 PA10 发 1500 B 未使 `rx_total` 增长，说明 USB-TTL TXD→PA10 方向当前未接通/未验证；`Echo` 菜单互斥逻辑仅代码核验，未用 EC11 实测。
