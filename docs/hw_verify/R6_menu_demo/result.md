# R6 OLED + EC11 菜单完善与 VOFA+ 联动一键测试（含模式图案区分 + 单击切换）

> 实测时间：2026-12-23 23:29:55–23:30:36（Asia/Shanghai，`run.log` 窗口）。
> 硬件：STM32F103C8T6（PA9/PA10）↔ CH340 `/dev/ttyUSB0`；ST-Link OpenOCD 127.0.0.1:4444 在线。
> 固件：`build/Debug/Circular_Queue.elf`；BIN SHA-256 `da0ba7f50047d5bbcac54591adf8c719dbd838818580ce01c6abd917a3be8b37`，ELF SHA-256 `1c7513152d9b0b1bb0ac4460e2f4c181ba6290f719ae9246927f7a0640052fdf`（`flash.log`：program verify **Verified OK**）。
> Clean build：**0 error / 0 warning**（`arm-none-eabi-gcc 14.2.1`，`build.log`）；主机端 `tests/ring_buffer_test.c`：**ALL PASS**（`host_ring_buffer_test.log`）。
> 约束遵守：仅本地修改/构建/烧录/调试，未 mock 串口，未执行 `git push`。

> **诚实口径（必须保留）：SWD 注入事件已通过；物理拧动 EC11 与肉眼观感 OLED 需用户桌面手测确认。**

## 1. 单次命令盘点（改造前基线）

用一条复合 shell 命令同时盘点 OLED 驱动更新接口、EC11 编码器/按键事件入口、菜单树、Ring Monitor 原始条目、OLED 快照刷新周期与主循环策略任务；原始输出落盘 `docs/hw_verify/R6_menu_demo/00_inventory.txt`。

盘点结论：

- OLED：`BSP/Src/oled.c` 使用 `OLED_Update / OLED_UpdateArea`，菜单经 `menu_hal.c` 的 8×16 字体适配器刷新；菜单任务采用快照 `memcmp` + `APP_MONITOR_MIN_REFRESH_MS = 100` 节流。
- EC11 输入：`EC11_GetDiff()`（TIM3 4 倍频累计 `s_total_count`）在 `AppMenuTest_Task()` 中按步数注入 `MENU_EVENT_WHEEL_UP/DOWN`；单击/长按分别经 `s_single_click / s_long_press` 事件标志注入 `MENU_EVENT_ENTER / BACK`。自动化脚本复用这两个真实输入点。
- 菜单层级：`Main Menu → Ring Monitor / Peripherals / Display / About`。改造前 `Ring Monitor` 条目为 Echo、Vofa Plot、SelfTest、Clr Stats、Flush RX、RX Mode、RX Avail/Peak/Total/Drop、TX Used/Peak/Total/Sent/Drop、Test/TestErr、Echoed/EchoOn、ORE/FE/IDLE/Wrap/DMA Pos/LastRx、UpTime/Steps。
- 周期：VOFA+ FireWater 10 Hz（`VOFA_PLOT_PERIOD_MS = 100`）；策略切换统一经 `uart_strategy_request()` 邮箱，由主循环 `uart_strategy_task()` 执行 `uart_strategy_switch()`，未绕过安全切换。

## 2. 变更文件清单

| 文件 | 变更 |
| :--- | :--- |
| `BSP/Inc/free_menu.h` / `BSP/Src/free_menu.c` | 新增 `MENU_WIDGET_DYNTEXT` + `MENU_DYN_ITEM` 动态文本行控件（右侧文本由回调生成，可附单击动作） |
| `BSP/Inc/vofa_plot.h` / `BSP/Src/vofa_plot.c` | 新增只读 `VofaPlot_GetWave(period_ms, amp)`；**ch0 图案随当前 RX 策略变化：Ring=三角波、PingPong=方波、SimDouble=锯齿波**；频率/幅值仍由 `VofaPlot_SetWave()` / `wave=` 控制，Ring 默认三角波形与旧实现逐值一致 |
| `BSP/Inc/app_menu_test.h` | 新增 SWD 可读 `AppMenuDemo_Status_t g_menu_demo` 结构与结果码定义 |
| `BSP/Src/app_menu_test.c` | Ring Monitor 顶屏四行同屏监控；Wave 3 档预设单击循环；**`RX Mode` 改为单击一次即循环 Ring→PingPong→SimDouble**；非阻塞 `Run Demo Test` 状态机（三策略阶段 + 每阶段内部环形缓冲回绕/边界自检 + 中途单击取消 + 恢复进入前策略与默认波形）；快照字段同步扩展 |
| `tools/hw/r6_menu_demo_verify.py`（新增） | R6 板级自动化脚本：SWD 注入真实 EC11 输入事件 + 串口实抓 FireWater + 资源/基线/图案校验 |
| `AGENTS.md` / `README.md` | 同步 R6 资源基线、调试地址、菜单操作地图、波形图案与诚实口径 |
| `docs/hw_verify/R6_menu_demo/*` | 本报告及原始日志/JSON/帧数据 |

未新增需要加入 `CMakeLists.txt` 的源文件；未重新编入 `legacy/can/`；未删除历史验证证据。

## 3. Flash / RAM 占用（核对 <80% 护栏）

| 项目 | R5 基线（2026-12-23） | R6（clean build） | 增量 |
| :--- | ---: | ---: | ---: |
| FLASH (`text+data`) | 46,780 B（71.38%） | **49,200 B（75.07%）** | **+2,420 B** |
| RAM (`data+bss`) | 9,552 B（46.64%） | **9,664 B（47.19%）** | **+112 B** |
| BIN | 46,780 B | 49,200 B | +2,420 B |
| ELF / BIN SHA-256 | 见 R5 报告 | `1c751315…` / `da0ba7f5…` | — |

- 硬护栏：FLASH `49,200 B < 52,428 B`（80%）✅；RAM `9,664 B < 16,384 B`（80%）✅。
- 本轮任务单建议增量 `≤ +2,500 B`：实际 **+2,420 B** ✅；RAM 增量亦远低于 +512 B。
- 增量来源：动态文本控件、`VofaPlot_GetWave`、模式对应波形图案、`RX Mode` 单击化、3 档预设表、Demo 状态机、顶屏四行同屏 getter/字符串与 3 个新菜单项（同时将原 Mode/Test/RX Used/RX Drop/TX Drop 压缩进摘要行）。

## 4. 菜单操作地图（EC11 旋钮 + OLED + VOFA+）

进入路径：`Main Menu → Ring Monitor`。旋转选择条目，单击进入/确认，长按返回；**`RX Mode` 与 `Wave` 均为单击一次立即切换，无需进入编辑再点第二下确认**。所有策略/波形操作均走 `uart_strategy_request()` / `VofaPlot_SetWave()` 底层。

### 4.1 OLED 顶屏四行（同屏，进入 Ring Monitor 即可见）

| 行 | 显示示例 | 含义 / 操作 |
| :--- | :--- | :--- |
| 第 0 行（摘要，单击返回上级） | `RING VOFA PASS` | 策略 `RING / PP / SIMD` + 模式 `VOFA / ECHO / OFF` + 最近自检 `PASS / FAIL / IDLE` |
| 第 1 行 `Wave` | `0.25/1024`、`1.00/500`、`2.00/800` | 当前波形频率(Hz)/峰值；**单击循环** 3 档预设，VOFA+ 下一帧即变化 |
| 第 2 行 `Sts` | `U1024 D0 T0` | `U=rx_used`、`D=rx_drop`、`T=tx_drop` 实时值 |
| 第 3 行结果行 | `R:OK P:OK S:OK` | Demo 三阶段自检结果：`OK` 通过、`ER` 失败、`..` 当前阶段、`--` 未跑 |

### 4.2 向下滚动操作项

| 条目 | 类型 | 操作 / OLED 显示 |
| :--- | :--- | :--- |
| `Demo` | 动态文本 + 单击动作 | 显示 `IDLE / RUN / PASS / FAIL / CANCEL`；单击启动 `Run Demo Test`，运行中再单击取消并恢复 |
| `RX Mode` | **单击循环**（动态文本） | 每单击一次 `Ring → PingPong → SimDouble → Ring`；策略邮箱立刻切换，OLED 顶行与 VOFA+ 图案同步变化 |
| `Echo` / `Vofa Plot` | 互斥开关 | `[ON ]/[OFF]`；开一个自动关另一个 |
| `Flush RX` | 动作 | 清空当前策略 RX 环并刷新计数 |
| `SelfTest` | 动作 | 重跑内部环形缓冲自检，刷新顶屏 `PASS/FAIL` 与 `TestErr` |
| `Clr Stats` | 动作 | 清 RX/TX 统计 |
| 其余诊断行 | 只读 | `RX Peak/RX Total/TX Used/TX Peak/TX Total/TX Sent/TestErr/Echoed/EchoOn/ORE/FE/IDLE/Wrap/DMA Pos/LastRx/UpTime/Steps` |

### 4.3 三档波形预设与 VOFA+ 现象

频率/幅值对三策略通用；**图案由当前策略决定**（Ring=三角波、PingPong=方波、SimDouble=锯齿波）。

| 单击次数（从默认起） | 预设 | SWD 配置 `period_ms/amp` | VOFA+ ch0 现象（Ring 模式） |
| ---: | :--- | :--- | :--- |
| 0（默认） | `0.25 Hz / 1024` | 4000 / 1024 | 4 s 周期大三角波 |
| 1 | `1 Hz / 500` | 1000 / 500 | 1 s 周期、幅值减半 |
| 2 | `2 Hz / 800` | 500 / 800 | 0.5 s 周期、幅值上升 |
| 3 | 回到 `0.25 Hz / 1024` | 4000 / 1024 | 恢复默认 |

### 4.4 Run Demo Test 现象

- 单击 `Demo` 后立即置 `RUN`，并确保 `Vofa Plot = ON、Echo = OFF` 以便 VOFA+ 观察；
- 状态机每阶段 2.4 s，三阶段约 7.2 s（实测 7.72 s），不阻塞主循环/菜单/串口：
  1. **Ring**：`1 Hz / 1024`，VOFA+ 1 s 周期**三角波**，大起大落；
  2. **PingPong**：`2 Hz / 700`，VOFA+ 0.5 s 周期**方波**，高低跳变；
  3. **SimDouble**：`1 Hz / 400`，VOFA+ 1 s 周期**锯齿波**，斜坡上升后回绕；
- 每阶段经 `uart_strategy_request()` 真实切换，待 `g_uart_strategy_mode` 生效后执行 `App_USART_Test_RunSelfTest()`（内部 64 B 环空/满/批量/回卷/随机流自检），不触碰正在收发的真实 RX/TX 环；结果行依次变为 `R:OK P:.. S:--` → `R:OK P:OK S:..` → `R:OK P:OK S:OK`；
- 结束自动恢复进入前策略与默认波形 `0.25 Hz/1024`，`Demo` 显示 `PASS`；若中途再次单击 `Demo`，立即取消并经同一安全路径恢复进入前策略与默认波形，显示 `CANCEL`；
- 运行中可继续旋转菜单/串口发 `stat?`（本次实测 Demo 第 2 阶段菜单索引可从 4 移到 5 再回 4，且串口收到 `#stat` 回复）。

## 5. 自动化验证明细（`tools/hw/r6_menu_demo_verify.py`）

验证方法红线：脚本只通过 SWD 写 `s_total_count`（4 个正交计数 = 1 机械格）与 `s_single_click`（真实菜单事件标志）注入 EC11 旋转/点击，不写任何结果变量；串口侧在 `/dev/ttyUSB0` 115200 实抓 FireWater 帧（非 mock）。`run.log` 记录了全部步骤。

### 5.1 资源与主机检查

- 资源：FLASH `46,780 → 49,200 B`（`+2,420 B`，75.07%，<80% 护栏）；RAM `9,552 → 9,664 B`（`+112 B`）→ **PASS**（`01_resources.json`）。
- 主机单测：`ring_buffer_test: ALL PASS`（`host_ring_buffer_test.log`）。

### 5.2 ① 菜单单击切 RX Mode 三策略 + Wave 三档预设

RX Mode（**每次只注入一次单击**；临时设 `wave=2,800` 便于短窗口内验图案；SWD/串口 `stat?` 一致，`rx_drop/tx_drop=0`）：

| 步骤 | SWD / `stat?` 结果 | 实测图案 | 实测周期 / 峰值 | 结论 |
| :--- | :--- | :--- | :--- | :---: |
| Ring → PingPong | `active_mode=PingPong`，`#stat mode=PingPong` | `square` | 0.5000 s / 800 | ✅ |
| PingPong → SimDouble | `active_mode=SimDouble`，`#stat mode=SimDouble` | `sawtooth` | 0.5001 s / 697 | ✅ |
| SimDouble → Ring | `active_mode=Ring`，`#stat mode=Ring` | `triangle` | 0.5000 s / 755 | ✅ |

Wave Preset（单击后 SWD 配置与串口实测周期/幅值比对；Ring 模式下图案为三角波；`02_menu_ops.json`）：

| 预设 | SWD 生效延迟 | SWD 配置 | 实测周期 | 实测 ch0 峰值 | 帧数 | 结论 |
| :--- | ---: | :--- | ---: | ---: | ---: | :---: |
| `1.00/500` | 271.5 ms | 1000 ms / 500 | 0.9999 s | 464 | 24 | ✅ |
| `2.00/800` | 271.1 ms | 500 ms / 800 | 0.5000 s | 755 | 16 | ✅ |
| `0.25/1024` | 271.3 ms | 4000 ms / 1024 | 3.9998 s | 1005 | 86 | ✅ |

说明：SWD 配置精确匹配；串口 10 Hz 采样栅格下三角波峰值会略低于理论幅值（2 Hz 时采样最稀），按 ≥65% 幅值且周期误差 ≤ 物理门限判定，全部通过；实测帧 `rx_drop=tx_drop=0`。

### 5.3 ② Run Demo Test 完整 6–8 s 序列

数据：`03_demo_run.json`、`03_demo_stage_log.json`、`03_demo_frames.log`。

| 检查项 | 结果 |
| :--- | :--- |
| 总时长 / 帧数 | **7.72 s / 76 帧**（约 6–8 s ✅） |
| 阶段顺序 | `[1, 2, 3, 0]`（Ring → PingPong → SimDouble → 恢复完成） |
| 阶段 1 Ring | SWD mode=Ring、wave 1000/1024；实测周期 0.9999 s、峰值 974、`triangle`、19 帧 |
| 阶段 2 PingPong | SWD mode=PingPong、wave 500/700；实测周期 0.4696 s、峰值 700、`square`、17 帧 |
| 阶段 3 SimDouble | SWD mode=SimDouble、wave 1000/400；实测周期 1.0001 s、峰值 367、`sawtooth`、19 帧 |
| 图案/波形台阶真实变化 | 三角(974) → 方波(700) → 锯齿(367)；周期 1.0 → 0.5 → 1.0 s，图案各不相同 ✅ |
| 最终状态 | `result=PASS(2)`、`active=0`、`done_mask=0x7`、`fail_mask=0`、`cancelled=0`，恢复 `Ring` + `4000ms/1024` |
| 全程丢弃 | 76 帧中 `rx_drop=0`、`tx_drop=0`（`all_frames_rx_tx_drop_zero=true`） |
| 运行中串口收发 | 第 3.546 s 发出 `stat?`，收到 `#stat mode=PingPong rx_total=6 rx_drop=0 tx_drop=0 ...` ✅ |
| 运行中菜单不锁死 | 第 3.526 s 菜单索引 4→5→4，期间 Demo 仍 active ✅ |
| 无复位 | `reset_cause` 前/后均 `0x0C`；`clock_degraded=0`、`SR` 错误位 0；OpenOCD 在线 ✅ |

### 5.4 中途取消（EC11 再击）与最终基线

取消测试在前、完整 Demo 重跑在后，最终 Demo 状态为 `PASS`（`04_demo_cancel.json`）：

- 启动后在第 2 阶段 `PingPong` active 时（2.363 s）再次单击 `Demo`；2.584 s 恢复完成；
- 状态：`result=CANCEL(4)`、`cancelled=1`、`active=0`、`done_mask=0x3`（前两阶段已自检通过）、`fail_mask=0`；
- 恢复：`Ring` + `4000 ms/1024`，`Vofa Plot=ON`、`Echo=OFF`，`rx_drop/tx_drop=0`；
- 最终基线（`baseline_restored.json`）：`mode=Ring`、`BRR=0x271`（115200）、`Echo=OFF`、`Vofa Plot=ON`、默认波形 4000/1024、1.3 s 内 13 行 FireWater 帧、`stat?` 返回 `#stat mode=Ring rx_drop=0 tx_drop=0 ...`；OpenOCD 仍在线（`final_state.json: openocd_online=true`）。

### 5.5 原始日志/数据落盘清单（`docs/hw_verify/R6_menu_demo/`）

- `00_inventory.txt`、`build.log`、`flash.log`、`run.log`、`host_ring_buffer_test.log`
- `01_resources.json`、`02_menu_ops.json`、`02_wave_*.log`
- `03_demo_run.json`、`03_demo_stage_log.json`、`03_demo_frames.log`
- `04_demo_cancel.json`、`baseline_restored.json`、`final_state.json`、`raw_results.json`

## 6. 遗留项与说明

1. **需用户桌面手测确认**：物理拧动 EC11（机械方向/一步一格手感/按钮去抖）与 OLED 肉眼观感（对比度、四行文字居中/是否截断）未由自动化脚本替代；本轮自动化确认的是 SWD 注入真实输入事件驱动的逻辑与串口实测波形。按诚实口径：**SWD 注入事件已通过；物理拧动 EC11 与肉眼观感 OLED 需用户桌面手测确认。**
2. **图案随策略的取舍**：VOFA+ 仍只有 4 个 FireWater 数值通道（`wave,rx_used,rx_drop,tx_drop`），因此用 ch0 图案区分策略（三角/方波/锯齿）；`Wave` 预设只改频率/幅值，不改图案；`wave=` 串口指令也只改频率/幅值。切换 `RX Mode` 的同一帧起 VOFA+ 图案变化，但旧 R5 脚本中“三策略都测三角波”的断言需按新语义调整。
3. **Demo 对 VOFA+/Echo 模式的处理**：为保证 VOFA+ 可见，启动时强制 `Vofa Plot=ON、Echo=OFF`，结束恢复进入前策略与默认波形，模式保持默认测试基线（`VOFA ON / ECHO OFF`），未恢复进入前的 Echo/Vofa 组合。
4. **Wave 预设为 3 档**（`0.25/1024`、`1/500`、`2/800`），未加入示例中的 `0.5Hz/200` 以控制 Flash 增量；`RX Mode` 单击循环已满足“单击切换”.
5. **Demo 每阶段自检**复用现有独立 64 B `ring_buffer` 回绕/边界自检，不向正在使用的 RX/TX 环注入测试数据；策略本身通过真实 `uart_strategy_switch()` 安全切换。
6. 本轮验证工作在串口 **115200**（默认基线）下完成；Demo 阶段 2 实测周期 0.4696 s 受 10 Hz 采样/曲线窗口影响，在容差内通过。
