/* OLED 驱动。绘图先写内存，OLED_Update() 再通过 I2C 发送到屏幕。 */
#include "oled.h"
#include "oled_font.h"
#include <string.h>

#define OLED_I2C_TIMEOUT_MS 25U

/* 每页 8 行，数组的一个字节表示同一列中垂直排列的 8 个像素。 */
static uint8_t s_oled_gram[OLED_HEIGHT / 8U][OLED_WIDTH];
/* 保存已成功发送的画面，供下一次刷新比较。 */
static uint8_t s_oled_prev[OLED_HEIGHT / 8U][OLED_WIDTH];
static bool    s_force_full_sync = true;

static bool OLED_WriteCmd(OLED_HandleTypeDef *oled, uint8_t cmd)
{
    /* I2C 控制字节 0x00 表示后面是指令，0x40 表示后面是显示数据。 */
    uint8_t buf[2] = {0x00U, cmd};
    return (HAL_I2C_Master_Transmit(oled->hi2c, (uint16_t)(oled->addr7 << 1U),
                                    buf, sizeof(buf), OLED_I2C_TIMEOUT_MS) == HAL_OK);
}

/* 防止 STM32F1 硬件 I2C 在热复位后因从机拉低 SDA 触发 BUSY 锁死 */
void OLED_BusRecover(I2C_HandleTypeDef *hi2c, GPIO_TypeDef *scl_port, uint16_t scl_pin,
                     GPIO_TypeDef *sda_port, uint16_t sda_pin)
{
    if (__HAL_I2C_GET_FLAG(hi2c, I2C_FLAG_BUSY) == RESET &&
        HAL_GPIO_ReadPin(sda_port, sda_pin) == GPIO_PIN_SET) {
        return;
    }

    /* 暂时改为开漏 GPIO，手动给出 9 个时钟，尝试让从机结束未完成的传输。 */
    HAL_I2C_DeInit(hi2c);

    GPIO_InitTypeDef gpio = {0};
    gpio.Mode  = GPIO_MODE_OUTPUT_OD;
    gpio.Speed = GPIO_SPEED_FREQ_HIGH;
    gpio.Pin   = scl_pin;
    HAL_GPIO_Init(scl_port, &gpio);
    gpio.Pin   = sda_pin;
    HAL_GPIO_Init(sda_port, &gpio);

    HAL_GPIO_WritePin(sda_port, sda_pin, GPIO_PIN_SET);
    for (uint8_t i = 0; i < 9U; i++) {
        HAL_GPIO_WritePin(scl_port, scl_pin, GPIO_PIN_RESET);
        HAL_Delay(1);
        HAL_GPIO_WritePin(scl_port, scl_pin, GPIO_PIN_SET);
        HAL_Delay(1);
    }

    /* 发送 STOP 条件 */
    HAL_GPIO_WritePin(sda_port, sda_pin, GPIO_PIN_RESET);
    HAL_Delay(1);
    HAL_GPIO_WritePin(scl_port, scl_pin, GPIO_PIN_SET);
    HAL_Delay(1);
    HAL_GPIO_WritePin(sda_port, sda_pin, GPIO_PIN_SET);
    HAL_Delay(1);

    HAL_I2C_Init(hi2c);
}

uint8_t OLED_ScanAddress(I2C_HandleTypeDef *hi2c)
{
    /* 优先探测常见 OLED 地址 0x3C / 0x3D */
    const uint8_t preferred[2] = {0x3CU, 0x3DU};
    for (uint8_t i = 0; i < 2U; i++) {
        if (HAL_I2C_IsDeviceReady(hi2c, (uint16_t)(preferred[i] << 1U), 2U, 15U) == HAL_OK) {
            return preferred[i];
        }
    }
    for (uint8_t addr = 0x08U; addr <= 0x77U; addr++) {
        if (HAL_I2C_IsDeviceReady(hi2c, (uint16_t)(addr << 1U), 2U, 10U) == HAL_OK) {
            return addr;
        }
    }
    return 0x00U;
}

bool OLED_Init(OLED_HandleTypeDef *oled, I2C_HandleTypeDef *hi2c, uint8_t col_offset)
{
    if (oled == NULL || hi2c == NULL) {
        return false;
    }

    oled->hi2c       = hi2c;
    oled->col_offset = col_offset;
    oled->online     = false;

    uint8_t detected = OLED_ScanAddress(hi2c);
    oled->addr7 = (detected != 0x00U) ? detected : 0x3CU;
    if (detected == 0x00U) {
        return false;
    }

    /* 同时兼容 SH1106 (1.3") 与 SSD1306 (0.96") 的页寻址初始化序列 */
    static const uint8_t init_cmds[] = {
        0xAEU,       /* 关闭显示 */
        0xD5U, 0x80U,/* 时钟分频与振荡频率 */
        0xA8U, 0x3FU,/* 多路复用率 1/64 */
        0xD3U, 0x00U,/* 显示垂直偏移 0 */
        0x40U,       /* 起始行 0 */
        0x8DU, 0x14U,/* 开启内部电荷泵（SSD1306 需要；SH1106 默认开启 DC-DC） */
        0xA1U,       /* 段重映射：正常左右方向 */
        0xC8U,       /* 行扫描方向：正常上下方向 */
        0xDAU, 0x12U,/* COM 引脚硬件配置 */
        0x81U, 0xCFU,/* 对比度 */
        0xD9U, 0xF1U,/* 预充电周期 */
        0xDBU, 0x40U,/* VCOMH 电压倍率 */
        0xA4U,       /* 正常依据 RAM 显示 */
        0xA6U,       /* 正常正显（非反色） */
        0xAFU        /* 开启显示 */
    };

    for (size_t i = 0; i < sizeof(init_cmds); i++) {
        if (!OLED_WriteCmd(oled, init_cmds[i])) {
            return false;
        }
    }

    OLED_Clear();
    s_force_full_sync = true;
    oled->online = OLED_Update(oled);
    return oled->online;
}

/* 逐页设置页号和起始列，再写入该页的像素。发送失败时标记下次全量同步。 */
bool OLED_Update(OLED_HandleTypeDef *oled)
{
    if (oled == NULL || oled->hi2c == NULL) {
        return false;
    }

    /* 每页宽 128 列，发送一页要用 1 个控制字节加 128 个像素字节。 */
    uint8_t tx_buf[1U + OLED_WIDTH];
    tx_buf[0] = 0x40U; /* Co=0, D/C#=1：连续写入 GDDRAM 数据 */

    for (uint8_t page = 0; page < (OLED_HEIGHT / 8U); page++) {
        /* 增量脏页刷新：仅发送内容发生变化的页，大幅缩短 I2C2 占用时间以防漏收 RDS 包 */
        if (!s_force_full_sync &&
            memcmp(s_oled_gram[page], s_oled_prev[page], OLED_WIDTH) == 0) {
            continue;
        }

        /* 页号决定纵向位置，列地址拆成高低四位分别发送。 */
        uint8_t col = oled->col_offset;
        uint8_t pos_cmds[4] = {
            0x00U,
            (uint8_t)(0xB0U | page),
            (uint8_t)(0x00U | (col & 0x0FU)),
            (uint8_t)(0x10U | ((col >> 4U) & 0x0FU))
        };

        if (HAL_I2C_Master_Transmit(oled->hi2c, (uint16_t)(oled->addr7 << 1U),
                                    pos_cmds, sizeof(pos_cmds), OLED_I2C_TIMEOUT_MS) != HAL_OK) {
            oled->online = false;
            s_force_full_sync = true;
            return false;
        }

        memcpy(&tx_buf[1], s_oled_gram[page], OLED_WIDTH);
        if (HAL_I2C_Master_Transmit(oled->hi2c, (uint16_t)(oled->addr7 << 1U),
                                    tx_buf, sizeof(tx_buf), OLED_I2C_TIMEOUT_MS * 2U) != HAL_OK) {
            oled->online = false;
            s_force_full_sync = true;
            return false;
        }
        /* 写成功后才记录这一页。下一帧这一页没变化，就可以跳过传输。 */
        memcpy(s_oled_prev[page], s_oled_gram[page], OLED_WIDTH);
    }

    s_force_full_sync = false;
    oled->online = true;
    return true;
}

void OLED_Clear(void)
{
    memset(s_oled_gram, 0x00, sizeof(s_oled_gram));
}

void OLED_Fill(uint8_t color)
{
    memset(s_oled_gram, color ? 0xFF : 0x00, sizeof(s_oled_gram));
}

void OLED_DrawPixel(uint8_t x, uint8_t y, uint8_t color)
{
    if (x >= OLED_WIDTH || y >= OLED_HEIGHT) {
        return;
    }
    /* y 除以 8 得到页号，余数定位该字节内的位。只修改目标像素。 */
    /* 例：y=10 对应下标为 1 的页和 bit 2。点亮用按位或，熄灭用掩码取反后按位与。 */
    uint8_t mask = (uint8_t)(1U << (y & 0x07U));
    if (color) {
        s_oled_gram[y >> 3U][x] |= mask;
    } else {
        s_oled_gram[y >> 3U][x] &= (uint8_t)(~mask);
    }
}

void OLED_DrawHLine(uint8_t x, uint8_t y, uint8_t w, uint8_t color)
{
    for (uint8_t dx = 0U; dx < w; dx++) {
        OLED_DrawPixel((uint8_t)(x + dx), y, color);
    }
}

void OLED_DrawRect(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint8_t color)
{
    if (w == 0U || h == 0U) {
        return;
    }
    for (uint8_t dx = 0; dx < w; dx++) {
        OLED_DrawPixel((uint8_t)(x + dx), y, color);
        OLED_DrawPixel((uint8_t)(x + dx), (uint8_t)(y + h - 1U), color);
    }
    for (uint8_t dy = 0; dy < h; dy++) {
        OLED_DrawPixel(x, (uint8_t)(y + dy), color);
        OLED_DrawPixel((uint8_t)(x + w - 1U), (uint8_t)(y + dy), color);
    }
}

void OLED_FillRect(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint8_t color)
{
    for (uint8_t dy = 0U; dy < h; dy++) {
        for (uint8_t dx = 0U; dx < w; dx++) {
            OLED_DrawPixel((uint8_t)(x + dx), (uint8_t)(y + dy), color);
        }
    }
}

/* (x, y) 是字符左上角。scale 是整数放大倍数，color 是字形颜色。 */
void OLED_DrawChar(uint8_t x, uint8_t y, char ch, uint8_t scale, uint8_t color)
{
    if (scale == 0U) {
        scale = 1U;
    }
    /* 找不到字模时显示问号。空格是字模表的第 0 项。 */
    if (ch < ' ' || ch > '~') {
        ch = '?';
    }
    const uint8_t *glyph = s_font5x7[(uint8_t)(ch - ' ')];

    /* 前五列来自字模，第六列留作字间距。第八行也是背景。 */
    for (uint8_t col = 0; col < 6U; col++) {
        uint8_t bits = (col < 5U) ? glyph[col] : 0x00U;
        for (uint8_t row = 0; row < 8U; row++) {
            /* 取出这一行对应的位，背景用与字形相反的颜色。 */
            /* 若这一列是 0x5F，取 bit 5 得到 0，于是这一行写背景色，形成感叹号中间的空行。 */
            uint8_t px_on = (bits >> row) & 0x01U;
            uint8_t draw_val = px_on ? color : (color ? 0U : 1U);
            /* 放大时用 scale × scale 的方块绘制一个字模像素。 */
            for (uint8_t sy = 0; sy < scale; sy++) {
                for (uint8_t sx = 0; sx < scale; sx++) {
                    OLED_DrawPixel((uint8_t)(x + col * scale + sx),
                                   (uint8_t)(y + row * scale + sy),
                                   draw_val);
                }
            }
        }
    }
}

void OLED_DrawString(uint8_t x, uint8_t y, const char *str, uint8_t scale, uint8_t color)
{
    if (str == NULL) {
        return;
    }
    if (scale == 0U) {
        scale = 1U;
    }
    /* 按字符总宽度推进光标，右侧放不下整个字符时停止。 */
    uint8_t step = (uint8_t)(6U * scale);
    uint8_t cx = x;
    while (*str != '\0') {
        if ((uint16_t)cx + step > OLED_WIDTH) {
            break;
        }
        OLED_DrawChar(cx, y, *str, scale, color);
        cx = (uint8_t)(cx + step);
        str++;
    }
}
