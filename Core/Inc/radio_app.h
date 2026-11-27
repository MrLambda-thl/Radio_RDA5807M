#ifndef __RADIO_APP_H
#define __RADIO_APP_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"
#include "oled.h"
#include "input.h"
#include "rda5807m.h"
#include "rds.h"

/* 收藏夹最大容量设为 24，足以容纳手动收藏及全频段自动扫频扫出的全部有效电台 */
#define RADIO_MAX_FAVORITES  24U

/* CubeMX 外设初始化结束后调用一次，参数对应两个 I2C、编码器定时器和调试串口。 */
void RadioApp_Init(I2C_HandleTypeDef *hi2c_radio,
                   I2C_HandleTypeDef *hi2c_oled,
                   TIM_HandleTypeDef *htim_enc,
                   UART_HandleTypeDef *huart_log);

/* 在 main 的 while 循环中反复调用。各项工作按 HAL 的毫秒计数安排执行。 */
void RadioApp_Task(void);

#ifdef __cplusplus
}
#endif

#endif /* __RADIO_APP_H */
