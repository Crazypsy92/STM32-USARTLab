# R7.1 RX Mode 显示 / 异步切换 / VOFA+ ch0 相位极简修复与板级最小验证

> 实测时间：2026-12-24 22:03:30–22:03:47（Asia/Shanghai，`run.log`）。
> 硬件：STM32F103C8T6（PA9/PA10）↔ CH340 `/dev/ttyUSB0`；ST-Link OpenOCD 127.0.0.1:4444 在线。
> 固件：`build/Debug/Circular_Queue.elf`；BIN SHA-256 `83a33d5a13fab56ef74569786f1f724a61d491b51173f337817cfd0680e0fb55`，ELF SHA-256 `1efc0ae87d804b6de70259832a792c11e7500f88a6dbd6bc9f97ad4ba2420858`（`flash.log`：program verify **Verified OK**）。
> Clean build：**0 error / 0 warning**（`build.log`）；FLASH `50,816 B`（77.54% of 64 KiB）、RAM `9,680 B`（47.27% of 20 KiB）。
> 诚实口径：本轮通过 SWD 注入真实 EC11 菜单事件并读取/解码 OLED 显存与实抓 FireWater；**物理拧动 EC11 与肉眼观感 OLED 仍需用户桌面手测确认**。单次 PASS 不写成长期稳定。

## 1. 单条命令盘点结论（修复前）

一条复合命令同时检查 `app_menu_test.c`、`uart_strategy_task()` 链路与 `vofa_plot.c`，确认三个问题均存在：

| 项目 | 修复前代码事实 | 结论 |
| :--- | :--- | :--- |
| `RX Mode` OLED 文本 / 点击回调 | `get_rx_mode_text()` 与 `strategy_short_name()` 读取全局缓存 `g_uart_strategy_mode`，未直接从 `uart_strategy_get_current()` 读取当前活动策略；`on_rx_mode_cycle()` 也用同一缓存计算 `next`。代码并未直接读 `g_uart_strategy_req` 显示“下一个目标”，但异步窗口内显示的是缓存值而非活动策略指针，不满足“严格显示当前实际生效策略”。 | **存在问题** |
| 点击后 OLED 刷新 | `on_rx_mode_cycle()` 只调用 `uart_strategy_request()` + `menu_mark_dirty()`；真正切换在下一轮主循环 `uart_strategy_task()`。切换完成后没有强制刷新通知：监控页刷新受 `APP_MONITOR_MIN_REFRESH_MS=100 ms` 节流，且 `Echo=ON` 且 `RX/TX` 非空时直接让路，OLED 可能显示旧模式直至节流/流空闲。 | **存在问题** |
| VOFA+ ch0 相位 | `vofa_wave_value()` 用绝对时间 `now_ms % period` 计算相位，且用 `g_uart_strategy_mode` 选择图案；策略切换时没有相位计数器/原点重置，新图案从任意相位开始，首帧可能呈“旧波/半截新波”，造成滞后观感。 | **存在问题** |

## 2. 最小修复

| 文件 | 最小修改 |
| :--- | :--- |
| `BSP/Src/app_menu_test.c` | 新增 `rx_mode_current()`，统一从 `uart_strategy_current()->mode` 读取实际生效策略（NULL/越界回退 Ring）；`get_rx_mode_text()`、`strategy_short_name()`、`on_rx_mode_cycle()`、监控快照 `strategy_mode` 全部改用该入口。新增 `s_rx_mode_refresh_pending`：点击 `RX Mode` 置位，`AppMenuTest_Task()` 在 `g_uart_strategy_req == NONE`（切换已由 `uart_strategy_task()` 处理完）后清位、清零快照有效标志、标脏并置 `force_render=true`，该次渲染绕过 Echo 数据流让路；同时保留原有 100 ms 节流与 Echo 让路逻辑不变。`AppMenuTest_Init()` 清零 pending。 |
| `BSP/Src/vofa_plot.c` / `BSP/Inc/vofa_plot.h` | 新增 `s_vofa_wave_phase_origin_ms` 与 `VofaPlot_ResetWavePhase()`；`vofa_wave_value()` 改为 `(now_ms - phase_origin_ms) % period`，并用 `uart_strategy_current()->mode` 选择图案；`VofaPlot_Init()` 初始化相位原点。 |
| `BSP/Src/uart_strategy.c` | `uart_strategy_switch()` 在成功切到新策略及初始化失败回退 Ring 时调用 `VofaPlot_ResetWavePhase()`，保证策略切换瞬间 ch0 相位归零。 |

未改中断/队列/指令协议，未引入新源文件，未扩大资源红线。

## 3. Clean build 与资源

| 项目 | R7 基线（2026-12-24） | R7.1（本次 clean build） | 增量 |
| :--- | ---: | ---: | ---: |
| FLASH (`text+data`) | 50,664 B（77.31%） | **50,816 B（77.54% of 64 KiB）** | **+152 B** |
| RAM (`data+bss`) | 9,672 B（47.23%） | **9,680 B（47.27% of 20 KiB）** | **+8 B** |
| BIN | 50,664 B | **50,816 B** | +152 B |
| BIN SHA-256 | `888ac180…` | **`83a33d5a13fab56ef74569786f1f724a61d491b51173f337817cfd0680e0fb55`** | — |
| ELF SHA-256 | `c3aaa16e…` | **`1efc0ae87d804b6de70259832a792c11e7500f88a6dbd6bc9f97ad4ba2420858`** | — |

- `arm-none-eabi-gcc 14.2.1`，`cmake --build build/Debug --clean-first`：**0 error / 0 warning**（`build.log`）。
- 护栏：FLASH `50,816 B < 64 KiB (65,536 B)` 且 `< 80% (52,428 B)`；RAM `9,680 B < 16,384 B`；`s_rx_pool` union 仍 `0x810 = 2,064 B`。

## 4. 板级最小验证（每次单击立即三对照）

脚本：`tools/hw/r7_1_rx_mode_fix.py`。流程：`Ring Monitor → RX Mode`，临时设 `wave=2,800` 仅用于短窗口图案分类；每次**只注入一次单击**，切换生效后立刻读取并解码 OLED 实际显存 `g_oled.DisplayBuf`（按目标 `OLED_F8x16` 字库逐字模解码），随后 `stat?` 与实抓 VOFA+ FireWater ch0 图案三方核对。原始数据见 `01_switch_evidence.json` / `raw_results.json`。

| 单击切换 | OLED 实际解码行（目标项） | `stat?` mode | 实抓 ch0 图案（周期/峰值） | 相位原点重置 | 硬件状态（DMAR/RXNEIE/DMA EN） | 结果 |
| :--- | :--- | :--- | :--- | :---: | :---: | :---: |
| Ring → PingPong | `RX Mod PingPong`（值 `PingPong`） | `PingPong` | `square`，500 ms / 800 | ✅ | 1 / 0 / 1 | ✅ |
| PingPong → SimDouble | `RX Mo SimDouble`（值 `SimDouble`） | `SimDouble` | `sawtooth`，500 ms / 800（max 641） | ✅ | 1 / 0 / 1 | ✅ |
| SimDouble → RxneIdle | `RX Mode    RXNE`（值 `RXNE`） | `RxneIdle` | `pulse`，500 ms / 800 | ✅ | 0 / 1 / 0 | ✅ |
| RxneIdle → Ring | `RX Mode    Ring`（值 `Ring`） | `Ring` | `triangle`，500 ms / 800（max 768） | ✅ | 1 / 0 / 1 | ✅ |

- 4/4 切换均满足 `OLED 文本值 == stat? 返回（RXNE↔RxneIdle） == 实抓图案`；`last_result=1`、`switch_count` 每次 +1、`req_mode=0xFF`；全程 `USART1 SR` 错误位 0；各次 `rx_drop=0 / tx_drop=0`。
- 相位原点 `s_vofa_wave_phase_origin_ms` 每次落在点击前/后的 `g_sys_tick` 区间内（`phase_reset_ok=true`），说明切换瞬间归零。注：`OLED` 更新延迟（约 138 ms 观测值）与 mode 延迟（约 69 ms）包含多轮 OpenOCD/SWD 单步寄存器读取开销，非固件实际渲染耗时；关键证据是策略生效后无需等待 100 ms 节流或串口流空闲即已看到新策略文本。
- 额外 Echo 流验证：`Echo=ON`、持续发送 2048 B 真实串口流时单击 `Ring → PingPong`，切换后 OLED 立刻显示 `RX Mod PingPong`，窗口内 `rx_total +1787`、`tx_total +1941`（流仍在进行），证明强制刷新未被 Echo 让路逻辑阻塞；随后关闭 Echo 并恢复。
- OLED 行中 `RX Mod` / `RX Mo` 是既有 15 列宽对标签的截断，右侧策略值完整，本次未改动菜单宽度。

## 5. 最终基线恢复

- `mode=Ring`、`BRR=0x0271`（115200）、`Echo=OFF`、`Vofa Plot=ON`、默认波形 `4000 ms / 1024`、`g_uart_cmd_enabled=1`。
- `stat?`：`#stat mode=Ring rx_total=48 rx_drop=0 tx_drop=0 rx_ne=0 rx_fe=0 rx_ore=0`。
- `s_rx_mode_refresh_pending=0`；USART1 `DMAR=1 / DMA EN=1 / RXNEIE=0 / IDLEIE=1`，`SR` 错误位 0；`reset_cause` 全程未变化（`0x0C`，无复位），`clock_degraded=0`；OpenOCD 保持在线。
- 1.3 s 内实收 13 帧 FireWater，`rx_drop/tx_drop=0`（`baseline_restored.json`）。

## 6. 证据文件

`build.log`、`flash.log`、`run.log`、`console.log`、`01_resources.json`、`01_switch_evidence.json`、`baseline_restored.json`、`raw_results.json`。

## 7. 结论

| 检查项 | 结果 |
| :--- | :--- |
| 三处代码问题确认 + 最小修复 | ✅ `RX Mode` 读实际活动策略、切换完成强制刷新、切换重置 ch0 相位 |
| Clean build（0 error / 0 warning） | ✅ FLASH 50,816 B / RAM 9,680 B |
| 四次单击三对照（OLED / stat? / 实抓波形） | ✅ 4/4 |
| Echo 流期间强制刷新 | ✅ 通过（流仍活跃） |
| 默认基线恢复 / OpenOCD 在线 | ✅ |
