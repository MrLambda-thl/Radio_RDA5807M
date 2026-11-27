# 基于 STM32 + RDA5807M 的数字调频收音机

基于 **STM32F103C8T6 + RDA5807M** 的便携式数字 FM 收音机开源项目，采用 STM32 HAL 库与 CMake/Ninja 构建，配套自制 PCB、I²C OLED 显示屏、EC11 旋转编码器、独立功能按键及外置 PAM8403 功放。

固件已实现完整的调频控制、全频段自动搜台、电台收藏夹与 RDS（Radio Data System）实时解码，主循环采用全非阻塞轮询与状态机设计。

## 核心特性

- **宽频段精准调频**：支持 76.00–108.00 MHz（World Wide 波段），0.10 MHz（100 kHz）步进，首尾自动回绕；开机默认调谐至 `97.70 MHz`。
- **硬件编码器滤波**：基于 `TIM2` 正交编码器模式，结合有符号 16 位补码防回绕与实测每格 3–5 脉冲吸附算法，旋转手感顺滑、防误跳。
- **全频段自动扫频**：基于 RDA5807M 硬件 SEEK 与状态机推进，扫频期间自动静音防杂音，实时显示当前频率、进度条与已发现台数；支持随时取消并恢复原频率与旧收藏。
- **电台收藏夹**：支持最多 **24 个**电台（手动收藏或全频段扫频自动填入），提供 3 行滚动反白选台界面。
- **强抗噪 RDS 解码**：支持 `Group 0A/0B`（8 字符电台名 PS、TP/TA/MS）与 `Group 4A`（CT 授时，已解码供扩展），主界面实时显示 **PS / PTY / PI**；采用同步标志、`BLER A/B/C/D` 误码等级、PI 连续 3 次零误码确认及 PS 分段二次一致校验，有效抑制弱信号乱码。
- **高效 OLED 驱动与自恢复**：兼容 1.3 寸 SH1106（默认列偏移 `2`）与 0.96 寸 SSD1306（列偏移 `0`）；采用脏页增量刷新 + 50 ms 节流防阻塞 RDS 轮询；内置 STM32F1 硬件 I²C `BUSY` 总线恢复机制，运行中 OLED 离线时自动每秒尝试恢复重连。
- **固定满量程音频输出**：RDA5807M 初始化为固定最大输出电平（`0x05 = 0x88AF`），音量直接由外置功放调节（仅在自动扫频期间自动硬件静音）。

## 按键与界面操作

系统包含 **频率主界面**、**收藏夹界面**、**自动扫频界面** 三种视图，所有按键均为消抖确认后单按触发：

| 控件 | 对应引脚 | 频率主界面 | 收藏夹界面 | 自动扫频界面 |
| --- | --- | --- | --- | --- |
| **EC11 旋转** | PA0 / PA1 | ±0.10 MHz 调频（76–108 MHz 回绕） | 上下滚动高亮光标（首尾回绕） | — |
| **EC11 按压** | PA2 | — | 确认收听当前高亮电台并返回主界面 | — |
| **SW2（Collect）** | PB12 | 收藏当前频率（底部提示 `SAVED!` / `SAVED` / `FULL!`） | 切回主界面并收藏当前频率 | — |
| **SW3（Favorites）** | PB13 | 进入收藏夹界面 | 返回频率主界面 | — |
| **SW4（Scan）** | PB14 | 启动 76.00–108.00 MHz 全频段自动扫频 | 启动全频段自动扫频 | 取消扫频，恢复原频率并保留旧收藏 |

> 扫频正常完成后会自动用扫到的有效电台更新收藏夹，若扫到至少 1 个电台则自动调谐到首个电台并进入收藏夹列表；若扫到 0 个则恢复原频率并提示 `0 FOUND`。

## 硬件组成

| 模块 | 方案 |
| --- | --- |
| 主控 | STM32F103C8T6 最小系统板（72 MHz，HSE 8 MHz × PLL 9） |
| 收音芯片 | RDA5807M（RRD-102 V2.0 模块，支持 RDS） |
| 备用收音 | 四针 TEA5767 成品模块，与 RDA5807M 二选一（注：普通 TEA5767 不支持 RDS） |
| 显示屏 | 128×64 I²C OLED（默认 1.3" SH1106；若换 0.96" SSD1306，将 `Core/Inc/oled.h` 中 `OLED_DEFAULT_COL_OFFSET` 改为 `0U`） |
| 人机输入 | EC11 旋转编码器（带按压）+ 3 个独立轻触按键 |
| 音频功放 | 外置 PAM8403 功放 + 4Ω 3W 扬声器 × 2 |
| 供电系统 | 单节带保护 18650 电池 + 5V 充放电模块 + 外置 3.3V 稳压模块 |

## 引脚分配

| 功能 | STM32 引脚 | 说明 |
| --- | --- | --- |
| I2C1 收音模块 SCL / SDA | `PB6` / `PB7` | 100 kHz，7-bit 地址 `0x11`（随机寄存器寻址） |
| I2C2 OLED SCL / SDA | `PB10` / `PB11` | 100 kHz，自动探测 `0x3C` / `0x3D` |
| TIM2 编码器 CH1 / CH2 | `PA0` / `PA1` | `TIM_ENCODERMODE_TI12`，硬件滤波 `ICFilter = 15` |
| 编码器按压（ENC） | `PA2` | 内部上拉输入，低电平有效 |
| 收藏（SW2 / Collect） | `PB12` | 内部上拉输入，低电平有效 |
| 收藏夹（SW3 / Favorites） | `PB13` | 内部上拉输入，低电平有效 |
| 扫频（SW4 / Scan） | `PB14` | 内部上拉输入，低电平有效 |
| USART1 TX / RX | `PA9` / `PA10` | 115200 8N1，调试日志输出 |
| SWDIO / SWCLK | `PA13` / `PA14` | ST-LINK 烧录与调试 |

## PCB 接线与硬件注意事项

- **H13**：1 KEY、2 GND、3 充放电模块 5V 输出。
- **H2**：1 +5V、2 GND，连接外置稳压模块输入。
- **H3**：1 +3.3V、2 GND，接稳压模块输出。
- **H4 / H5**：最小系统板插座，两排中心距 15.24 mm。
- **H6**：1 GND、2 +5V，连接功放电源。
- **H7**：1 左音频、2 GND、3 右音频，连接功放输入。
- **H11**：1 TX、2 RX、3 GND，连接 3.3V TTL 串口。
- **H12**：1 +5V、2 SDA、3 SCL、4 GND，连接备用 TEA5767 小板；音频从模块插座引出。

> 接线请按引脚编号与丝印核对，不要仅凭图片左右顺序判断。

### I²C 上拉跳帽

| 接口 | 线路 | 短接 1–2 | 短接 2–3 |
| --- | --- | --- | --- |
| H1，经 R3 | PB7 SDA | 3.3V 上拉 | 5V 上拉 |
| H14，经 R4 | PB6 SCL | 3.3V 上拉 | 5V 上拉 |

- **RDA5807M 必须选择 3.3V 档。** TEA5767 须核实模块接口电平及板载上拉后选档。每组只装一个跳帽，断电切换，两组保持相同档位。

### 供电与音频注意事项

- 当前方案从外部输入 3.3V；主板 `+5V` 与系统板侧 `+5V_1` 保持分开，避免多路稳压器并联供电。
- SW1 保留安装位；采用充放电模块 KEY 控制时，按已确认方案旁路其第 1、4 脚，并使用可承受整机电流的导线。SW6、C5 可先不焊。
- PAM8403 每个扬声器接对应声道的正负输出；负输出不能互连或接 GND。H7 是功放输入接口。
- 首次通电先验证 5V、3.3V，再逐一接入主控、显示和收音模块，最后接功放。

## 软件架构与工程结构

```text
Core/
├── Inc/
│   ├── main.h             引脚宏定义与 HAL 头文件
│   ├── radio_app.h        应用层对外接口与收藏容量配置
│   ├── input.h            旋钮与按键输入层接口
│   ├── oled.h / oled_font.h  OLED 驱动接口与 5x7 ASCII 字库
│   ├── rda5807m.h         RDA5807M 驱动句柄与接口
│   └── rds.h              RDS 解码器结构体与接口
└── Src/
    ├── main.c             CubeMX 外设初始化与主循环入口
    ├── radio_app.c        三界面 UI、收藏夹、扫频状态机、RDS 轮询调度
    ├── input.c            TIM2 编码器步进换算、20ms 消抖与环形按键事件队列
    ├── oled.c             I2C 总线恢复、页寻址初始化、脏页增量刷新与基础绘图
    ├── rda5807m.c         RDA5807M 寄存器读写、调频、静音、硬件 SEEK 与状态读取
    └── rds.c              RDS Group 0A/0B/4A 协议解析与多级抗噪校验
Drivers/                   STM32F1xx HAL 与 CMSIS
cmake/                     Arm GNU 交叉编译工具链与 CubeMX CMake 配置
Radio_RDA5807M.ioc         STM32CubeMX 工程配置文件
CMakeLists.txt             CMake 构建入口
CMakePresets.json          Debug / Release 构建预设
```

## 构建与烧录

### 环境要求

- CMake ≥ 3.22
- Ninja
- Arm GNU Toolchain（`arm-none-eabi-gcc` / `arm-none-eabi-gdb`，若使用 Cortex-Debug 调试需 GDB ≥ 9）
- OpenOCD（或 STM32CubeProgrammer）+ ST-LINK V2

### 命令行构建

在工程根目录执行：

```sh
cmake --preset Debug
cmake --build --preset Debug
```

构建产物位于 `build/Debug/Radio_RDA5807M.elf`（典型占用约 RAM 4.5 KB / Flash 28.4 KB）。

### ST-LINK 烧录

使用 OpenOCD 烧录并校验复位：

```sh
openocd -f interface/stlink.cfg -c "set CPUTAPID 0" -f target/stm32f1x.cfg \
  -c "program build/Debug/Radio_RDA5807M.elf verify reset exit"
```

若使用 VS Code / Antigravity IDE，可直接使用 `.vscode/tasks.json` 中的 `Build Firmware (Debug)` 与 `Flash via ST-LINK (OpenOCD)` 任务，或按 `F5` 启动 Cortex-Debug 调试。

## 已知说明与扩展方向

- **断电保存**：当前收藏夹与频率仅保存在 RAM 中，断电后恢复默认 `97.70 MHz`，后续可接入片内 Flash 最后一页或外部 EEPROM。
- **RDS 扩展**：`rds.c` 已完成 `Group 4A`（CT 授时）解码并在结构体中预留了 `RT`（RadioText）字段，可在 `radio_app.c` 中直接扩展界面展示。
- **按键长按**：`input.c` 已实现 700 ms 长按事件检测（`KEY_EVT_LONG_PRESS`），可用于扩展删除单条收藏或切换显示页。

## 开源许可证

本项目原创代码与文档采用 [MIT License](LICENSE) 开源。

`Drivers/` 目录下的 STM32 HAL、CMSIS 等第三方库保留其原有版权与许可证（详见各自目录下的 `LICENSE.txt`）。芯片数据手册及厂商参考资料不因本项目而变更授权。
