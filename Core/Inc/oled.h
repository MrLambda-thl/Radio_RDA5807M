/**
 * ============================================================================
 * @file    oled.h
 * @brief   1.3 寸 SH1106 / 0.96 寸 SSD1306 单色 OLED 屏幕驱动接口声明
 *
 * 【模块功能说明】
 * 1. 基于 STM32 HAL 库的硬件 I2C 外设驱动 128x64 单色 OLED 显示屏。
 * 2. 采用“全屏内存帧缓冲（Framebuffer）”绘图机制：所有画点、画线、画矩形
 *    和绘字符函数仅修改片内 RAM 缓冲区，调用 OLED_Update() 时一次性整屏
 *    推送至屏幕显存，避免画面闪烁与撕裂。
 * 3. 提供 I2C 地址自动扫描（兼容 0x3C / 0x3D）以及总线死锁恢复功能，用于
 *    上电自检及运行期间屏幕掉线后的自动拉起。
 * ============================================================================
 */
/* <U> 防止头文件被重复包含的宏卫士开始 */
#ifndef __OLED_H
/* <U> 定义头文件保护宏 */
#define __OLED_H

/* <U> 若在 C++ 编译环境下被包含 */
#ifdef __cplusplus
/* <U> 以 C 语言链接规范导出符号，防止名称修饰 */
extern "C" {
/* <U> 结束 C++ 兼容判断 */
#endif

/* <U> 引入 STM32F1 HAL 库头文件（含 I2C/GPIO 句柄类型） */
#include "stm32f1xx_hal.h"
/* <U> 引入标准布尔类型 bool / true / false */
#include <stdbool.h>
/* <U> 引入固定宽度整型 uint8_t / uint16_t 等 */
#include <stdint.h>

/* ============================================================================
 * 屏幕分辨率与显存偏移参数宏定义
 * ============================================================================ */
/* <U> OLED 屏幕水平像素宽度：128 像素 */
#define OLED_WIDTH  128U
/* <U> OLED 屏幕垂直像素高度：64 像素（8 页，每页 8 行） */
#define OLED_HEIGHT 64U

/* 默认按 1.3 寸 SH1106 配置列偏移为 2；若换用 0.96 寸 SSD1306 改为 0 即可 */
/* <U> SH1106 内部 RAM 为 132 列，居中显示 128 列需右偏 2 列 */
//#define OLED_DEFAULT_COL_OFFSET 2U
#define OLED_DEFAULT_COL_OFFSET 0U
/* <U> 使用0.96寸 SSD1306，列偏移为0 */

/* ============================================================================
 * OLED 设备句柄结构体
 * 用于保存单块屏幕绑定的硬件 I2C 外设、通信地址、显存列偏移及在线状态
 * ============================================================================ */
/* <U> 定义 OLED 驱动句柄结构体 */
typedef struct {
    /* <U> 指向底层硬件 I2C 句柄（本工程为 &hi2c2） */
    I2C_HandleTypeDef *hi2c;
    /* <U> 7 位 I2C 从机地址，常见为 0x3C 或 0x3D */
    uint8_t addr7;
    /* <U> 显存起始列偏移：SH1106 取 2，SSD1306 取 0 */
    uint8_t col_offset;
    /* <U> 屏幕在线标志：true 表示初始化及最近通信正常 */
    bool online;
/* <U> 句柄类型别名 */
} OLED_HandleTypeDef;

/* ============================================================================
 * 总线探测、恢复与设备初始化 / 整屏刷新接口
 * ============================================================================ */
/* 返回第一个应答的 7 位地址。返回 0 表示总线未发现设备。 */
/* <U> 扫描 I2C 总线上的 OLED 地址（优先 0x3C/0x3D，再全扫） */
uint8_t OLED_ScanAddress(I2C_HandleTypeDef *hi2c);
/* <U> 指定要恢复的 I²C 总线和时钟引脚。 */
void OLED_BusRecover(I2C_HandleTypeDef *hi2c, GPIO_TypeDef *scl_port, uint16_t scl_pin,
                     /* <U> 通过模拟 SCL 脉冲与 STOP 时序解除 I2C 从机拉死 SDA 的锁死状态 */
                     GPIO_TypeDef *sda_port, uint16_t sda_pin);

/* <U> 探测并初始化 OLED 控制器，清空屏幕 */
bool OLED_Init(OLED_HandleTypeDef *oled, I2C_HandleTypeDef *hi2c, uint8_t col_offset);
/* 把内存画面写到屏幕。绘图函数本身只修改缓冲区。 */
/* <U> 将 1024 字节内存帧缓冲按页刷入 OLED 显存 */
bool OLED_Update(OLED_HandleTypeDef *oled);

/* ============================================================================
 * 帧缓冲基础绘图与文本渲染接口
 * 坐标系：左上角为 (0, 0)，x 向右递增 (0..127)，y 向下递增 (0..63)
 * 颜色值：color = 1 点亮像素，color = 0 熄灭像素
 * ============================================================================ */
/* <U> 将整块内存帧缓冲清零（全黑） */
void OLED_Clear(void);
/* <U> 用指定颜色填充整块帧缓冲（0=全黑，非0=全白） */
void OLED_Fill(uint8_t color);
/* 坐标从屏幕左上角开始，x 向右、y 向下。颜色 1 为亮、0 为灭。 */
/* <U> 在指定像素坐标 (x, y) 绘制单个像素点 */
void OLED_DrawPixel(uint8_t x, uint8_t y, uint8_t color);
/* <U> 从 (x, y) 起向右绘制宽度为 w 的水平线段 */
void OLED_DrawHLine(uint8_t x, uint8_t y, uint8_t w, uint8_t color);
/* <U> 绘制空心矩形边框 */
void OLED_DrawRect(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint8_t color);
/* <U> 绘制实心填充矩形 */
void OLED_FillRect(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint8_t color);
/* <U> 按 5x7 点阵及 scale 倍缩放绘制单个 ASCII 字符 */
void OLED_DrawChar(uint8_t x, uint8_t y, char ch, uint8_t scale, uint8_t color);
/* <U> 绘制以 '\0' 结尾的 ASCII 字符串（超出右边界自动截断） */
void OLED_DrawString(uint8_t x, uint8_t y, const char *str, uint8_t scale, uint8_t color);

/* <U> 绘制频率、信号和 RDS 信息到帧缓冲。 */
void OLED_DrawFrequencyPage(uint16_t frequency, bool favorite, bool stereo, uint8_t rssi,
                            /* <U> ps 为空时显示无 RDS；badge 为空时隐藏提示条。 */
                            const char *ps, const char *pty, uint16_t pi, const char *badge);
/* <U> 绘制收藏列表及当前高亮行。 */
void OLED_DrawFavoritesPage(const uint16_t *favorites, uint16_t count,
                            /* <U> cursor 是选中项，frequency 用于标记正在播放的电台。 */
                            uint8_t cursor, uint16_t frequency);
/* <U> 绘制自动搜台的频率和进度。 */
void OLED_DrawScanPage(uint16_t cf, uint8_t found,
                       /* <U> 频段上下限以 10 kHz 为单位，用于计算进度。 */
                       uint16_t min_freq, uint16_t max_freq);

/* <U> 结束 C++ 兼容块判断 */
#ifdef __cplusplus
/* <U> 结束 extern "C" */
}
/* <U> 结束 #ifdef __cplusplus */
#endif

/* <U> 结束头文件保护宏 */
#endif
