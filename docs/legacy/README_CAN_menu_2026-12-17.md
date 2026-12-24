# STM32 OLED + EC11 Declarative Multi-Display Menu

一个面向嵌入式小屏（OLED / TFT / LCD）的**轻量级声明式多级菜单框架与 STM32F103C8T6 完整实战工程**（裸机 + LL 库 + CMake）。

核心菜单与显示抽象层仅需 **4 个文件**（`free_menu.h/.c` + `menu_hal.h/.c`），零 MCU/屏幕强依赖，可直接移植到任意单片机和屏幕分辨率。

---

## 核心特性

- **声明式标准控件（零胶水代码）**
  - 内置 `SUBMENU`（子菜单）、`TOGGLE`（布尔开关）、`INT`（数值调参 + 内置编辑态）、`ENUM`（枚举选择）、`VALUE`（实时监控）、`ACTION`（动作回调）、`TEXT`（静态键值）。
  - 自动按屏幕宽度进行 **左对齐标签 + 右对齐数值** 排版，超长文本自动截断，防止覆盖右侧滚动条。
  - 内置脏标记（`menu_is_dirty()`）与一站式渲染（`menu_render()`），无变化时零刷屏。
- **多屏幕结构体抽象（`MenuDisplay`）**
  - 通过 `MenuDisplayConfig`（分辨率、菜单区位置/高度、字体尺寸、循环滚动、动画系数）与 `MenuDisplayOps`（清屏/画字/画光标/画矩形/刷新）彻底解耦底层驱动。
  - `menu_hal.h` 仅依赖标准 C99 头文件，内置可选 SSD1306 OLED 适配器并集成 **1 KB 影子显存脏页逐列差分刷新**，显著降低 I2C 刷新开销。
- **硬件级 EC11 正交编码器（TIM3 Encoder Mode）**
  - 使用 STM32 `TIM3` 硬件 4 倍频正交解码 + 硬件数字滤波，**0 次中断、0% CPU 占用**，不占用额外定时器。
- **非阻塞 MultiButton 按键状态机**
  - 裸机 5 ms 节拍驱动，支持单击确认/编辑、长按返回/退出编辑。
- **寄存器级 bxCAN 双节点回传测试应用**
  - 同一份固件通过 `PB7` 电平自动区分主动方（接 GND = Node A）/ 应答方（悬空 = Node B），无需改代码即可两块板对测。
  - 4 种 CAN 工作模式（Normal / Loopback / Silent / Silent-Loopback）× 4 种测试场景（PingPong / DLC 扫描 / 扩展帧 / 总线压力），全部通过 OLED Monitor 菜单实时观测 Tx/Rx/ACK/RTT/TEC/REC。
  - 硬件滤波器按角色 + 帧格式（标准/扩展）全位匹配，自动 Bus-Off 恢复、自动重传、FIFO 锁定全部开启。

---

## 硬件接线（STM32F103C8T6）

| 模块 | 信号 | 引脚 | 说明 |
| :--- | :--- | :--- | :--- |
| **OLED (SSD1306 128×64)** | SCL / SDA | `PB10` / `PB11` | I2C 地址 `0x3C`（支持软件 I2C / 硬件 `I2C2` 切换） |
| **EC11 旋转编码器** | A 相 / B 相 | `PA6` / `PA7` | `TIM3_CH1` / `TIM3_CH2` 硬件 4 倍频上拉输入 |
| **EC11 按键** | KEY | `PB0` | 内部上拉，低电平按下 |
| **CAN1（bxCAN）** | RX / TX | `PB8` / `PB9` | 部分重映射 2，500 kbit/s，需外接 CAN 收发器（如 TJA1050/SN65HVD230），双节点测试时两端各加 120Ω 终端电阻 |
| **CAN 节点识别** | Node ID | `PB7` | 内部上拉输入，接 GND = Node A（主动发），悬空 = Node B（回传） |
| **板载 LED** | LED | `PC13` | 每完成一次有效 CAN 收发翻转，低电平点亮 |

---

## 目录结构

```text
├── CMakeLists.txt              # 顶层构建脚本（支持 SOFT / HARD I2C 切换）
├── CMakePresets.json           # Debug / Release Ninja 构建预设
├── BSP/
│   ├── Inc/ & Src/
│   │   ├── free_menu.h/.c      # 核心菜单引擎 + 声明式控件（可独立移植）
│   │   ├── menu_hal.h/.c       # 零依赖显示抽象层 + 可选 OLED 差分刷新适配器（可独立移植）
│   │   ├── app_menu_test.c     # 完整交互示例（外设控制 / 显示设置 / 实时监控 / 关于）
│   │   ├── ec11_port.h/.c      # TIM3 硬件正交编码器驱动
│   │   ├── oled.h/.c           # SSD1306 显存绘制驱动
│   │   ├── oled_port.h/.c      # OLED 总线适配层
│   │   ├── i2c_interface.h/.c  # 软件 / 硬件 I2C 统一接口
│   │   ├── multi_button.h/.c   # 裸机 MultiButton 按键状态机
│   │   ├── bsp_can.h/.c        # 板级 CAN 初始化（PB8/PB9 部分重映射、位时序、工作模式）
│   │   ├── can_bxcan.h/.c      # 寄存器级 bxCAN 驱动（发送/接收/滤波器/错误状态）
│   │   ├── can_frame.h         # 通用 CAN 帧结构与状态码定义
│   │   ├── app_can_test.h/.c   # CAN 双节点乒乓回传测试应用（4 模式 × 4 场景）
│   │   └── delay.h/.c          # SysTick 1ms + DWT 微秒时基
├── Core/                       # STM32CubeMX 生成启动与系统时钟代码
├── Drivers/                    # CMSIS + STM32F1xx LL 驱动库
└── docs/
    ├── README.md               # 一页式实验导航（时间线总表 + 常用入口 + 目录地图）
    ├── CAN_Experiment_Summary.md        # 全阶段实验台账 + 新项目移植速查
    ├── CAN_Gap_Analysis_and_Roadmap.md  # 初始差距分析与路线图
    ├── legacy/                 # 最早期定性报告（can_test_report.md）
    └── hw_verify/              # 各阶段报告与原始 CSV/日志/寄存器快照
```

---

## 快速上手：声明式菜单写法

只需定义静态 `MenuItem` 数组并绑定变量与回调，即可自动支持子菜单跳转、开关翻转、数值编辑高亮和实时监控：

```c
static bool    s_led_on   = false;
static int32_t s_contrast = 207;
static Menu    s_menu_main, s_menu_display;

static MenuItem s_items_display[] = {
    MENU_TITLE_ITEM("Display"),
    MENU_INT_ITEM("Bright", &s_contrast, 15, 255, 16, on_contrast_change),
    MENU_TOGGLE_ITEM("LED", &s_led_on, on_led_change),
    MENU_END_ITEM(),
};

static MenuItem s_items_main[] = {
    MENU_TITLE_ITEM("Main Menu"),
    MENU_SUBMENU_ITEM("Display", &s_menu_display),
    MENU_END_ITEM(),
};

/* 初始化 */
menu_hal_init_oled(&g_oled);
menu_init_widgets(&s_menu_display, s_items_display);
menu_init_widgets(&s_menu_main,    s_items_main);
menu_set_focus(&s_menu_main);

/* 主循环 */
if (menu_is_dirty()) {
    menu_render();
}
```

---

## 移植到其他屏幕（OLED / TFT / LCD）

1. 拷贝以下 **4 个文件** 到你的工程：
   - `BSP/Inc/free_menu.h`、`BSP/Src/free_menu.c`
   - `BSP/Inc/menu_hal.h`、`BSP/Src/menu_hal.c`（若不使用内置 OLED 驱动，定义 `-DMENU_HAL_ENABLE_OLED=0`）
2. 实现 `MenuDisplayOps` 并绑定 `MenuDisplay`：

```c
static const MenuDisplayOps tft_ops = {
    .clear       = tft_clear,
    .clear_area  = tft_fill_bg,
    .draw_string = tft_draw_str,
    .draw_cursor = tft_draw_highlight,
    .draw_rect   = tft_draw_rect,
    .flush       = NULL, /* 无显存直刷屏可置 NULL */
    .flush_area  = NULL,
};

static const MenuDisplay tft_disp = {
    .ctx = &g_tft,
    .cfg = {
        .width = 240, .height = 240,
        .menu_y = 0,  .menu_height = 240,
        .item_height = 24, .item_x_offset = 8,
        .font_width = 12,  .font_height = 24,
        .scroll_width = 4,
        .wrap_scroll = false,
        .anim_speed  = 1.0f,
    },
    .ops = &tft_ops,
};

menu_hal_bind(&tft_disp);
```

---

## 编译与烧录

需要安装 `arm-none-eabi-gcc`、`cmake`、`ninja`、`openocd`。

```bash
# 1. 配置与编译（默认软件 I2C；可传 -DOLED_I2C_BACKEND=HARD 切换硬件 I2C2）
cmake --preset Debug
cmake --build --preset Debug

# 2. 通过 ST-Link 烧录
openocd -f interface/stlink.cfg -f target/stm32f1x.cfg \
  -c "program build/Debug/can_menu.elf verify reset exit"
```

---

## CAN 双节点测试快速上手

1. 两块板子烧**同一份固件**。板子 A 的 `PB7` 接 GND，板子 B 的 `PB7` 悬空。
2. 两板 CANH-CANH、CANL-CANL 对接、共地，两端各接 120Ω 终端电阻。
3. OLED 进入 `Main Menu → Monitor`：
   - `CAN Mode` 切换工作模式（Normal / Loop / Silent / SilentLb）。
   - `Test` 切换测试场景（PingPong / DlcScan / ExtId / Stress）。
4. PingPong 场景下两块板 `Link=0`、`ACK` 与 `CAN Rx` 同步增长、`TEC=REC=0` 即链路正常。
5. 各场景的**预期现象、异常判读、实测结论**详见 [docs/legacy/can_test_report.md](docs/legacy/can_test_report.md)；完整实验时间线与各阶段报告入口见 [docs/README.md](docs/README.md)。

---

## 平台边界与 v2.0 演进（长期参考）

> 以下内容是给后续迭代/移植用的“不要越界”清单，详细论证与证据索引见 [CAN 实验总台账 §4](docs/CAN_Experiment_Summary.md#4-当前工程边界与剩余待做项)。

### 芯片与硬件平台边界（STM32F103C8T6）

| 边界 | 事实 | 后续含义 |
| :--- | :--- | :--- |
| **协议硬上限** | 片上 bxCAN 只有经典 CAN 2.0A/B：最高 1 Mbit/s、单帧 ≤ 8 B，**无 CAN FD 外设** | 需要 CAN FD、64 B 载荷或位速率切换时，**直接迁到 STM32G4 / H7（FDCAN）**，不在 F103 上软件模拟 |
| **Flash / RAM 余量** | 封版构建 **Flash 43,916 B / 64 KiB（67.01%）**、**RAM 8,864 B / 20 KiB（43.28%）** | 余量不适合再塞完整重型协议栈（完整 CANopen、UAVCAN/Cyphal、J1939 或 RTOS）；新增仍按 FLASH ≤ +2,048 B、RAM ≤ +512 B 单轮红线评估 |
| **电气隔离** | TJA1050 5 V **非隔离**板级收发器，无 TVS / 共模电感 | 长距离、强 EMI（大功率电机驱动等）场景需升级**隔离 CAN 收发器**并补齐总线 TVS/共模电感；现有结论不外推到这些场景 |

### 商用设备对象字典对接思路

现阶段驱动层**刻意零耦合、轻量化**，不预埋通用重型协议栈。后续接入伺服驱动器、电调、工业传感器等具体设备时，直接复用 `can_bxcan / bsp_can / can_proto / can_tp` 底座，按目标设备的 **EDS / 对象字典** 裁剪对接：优先 **NMT + 心跳** 完成启停与在线检测，再按实际数据流选择 **PDO**（周期/事件）与 **SDO**（参数读写），只编入真正用到的对象；私有调试帧与量产对接层分开。验收口径是“目标设备 EDS 子集可读写、可周期刷新”，不是 CiA 一致性测试通过。

### v2.0 可改进项（留档）

- **多节点与仲裁**：扩到 3+ 节点时验证 ID 优先级规划、仲裁延迟与低优先级饿死，并把业务/心跳/TP/诊断分流到 14 组硬件滤波器与 FIFO0/FIFO1。
- **物理层与外部抓包**：有示波器或 USB-CAN 分析仪后，补测 500 kbit/s 精确位宽、83.33% 采样点波形、60 Ω 终端与差分裕量，并做独立抓包解码。
- **固件细节**：RTT 直方图主桶 `uint16 → uint32`（解决 50% 负载 65,535 饱和）；CAN-TP 按需 CRC-8 → CRC-16、增加多会话或 Block Size/STmin 流控；补 UART/SWO 轻量日志通道；在非关键环境实测 HSE 失效降级路径。

---

## 致谢与协议

- 原始菜单核心基于 [AdamLoong/free_menu](https://gitee.com/AdamLoong)（MIT License）扩展重构。
- 本项目采用 [MIT License](LICENSE) 开源。
