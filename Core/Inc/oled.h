#ifndef __OLED_H
#define __OLED_H

#ifdef __cplusplus
extern "C" {
#endif

#include "stm32f1xx_hal.h"
#include <stdbool.h>
#include <stdint.h>

#define OLED_WIDTH  128U
#define OLED_HEIGHT 64U

/* 默认按 1.3 寸 SH1106 配置列偏移为 2；若换用 0.96 寸 SSD1306 改为 0 即可 */
#define OLED_DEFAULT_COL_OFFSET 2U

typedef struct {
    I2C_HandleTypeDef *hi2c;
    uint8_t addr7;      /* 7-bit I2C 地址，常见为 0x3C 或 0x3D */
    uint8_t col_offset; /* 显存列偏移：SH1106=2, SSD1306=0 */
    bool online;
} OLED_HandleTypeDef;

/* 返回第一个应答的 7 位地址。返回 0 表示总线未发现设备。 */
uint8_t OLED_ScanAddress(I2C_HandleTypeDef *hi2c);
void OLED_BusRecover(I2C_HandleTypeDef *hi2c, GPIO_TypeDef *scl_port, uint16_t scl_pin,
                     GPIO_TypeDef *sda_port, uint16_t sda_pin);

bool OLED_Init(OLED_HandleTypeDef *oled, I2C_HandleTypeDef *hi2c, uint8_t col_offset);
/* 把内存画面写到屏幕。绘图函数本身只修改缓冲区。 */
bool OLED_Update(OLED_HandleTypeDef *oled);

void OLED_Clear(void);
void OLED_Fill(uint8_t color);
/* 坐标从屏幕左上角开始，x 向右、y 向下。颜色 1 为亮、0 为灭。 */
void OLED_DrawPixel(uint8_t x, uint8_t y, uint8_t color);
void OLED_DrawHLine(uint8_t x, uint8_t y, uint8_t w, uint8_t color);
void OLED_DrawRect(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint8_t color);
void OLED_FillRect(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint8_t color);
void OLED_DrawChar(uint8_t x, uint8_t y, char ch, uint8_t scale, uint8_t color);
void OLED_DrawString(uint8_t x, uint8_t y, const char *str, uint8_t scale, uint8_t color);

#ifdef __cplusplus
}
#endif

#endif /* __OLED_H */
