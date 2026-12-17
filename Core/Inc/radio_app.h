/**
 * ============================================================================
 * @file    radio_app.h
 * @brief   数字调频收音机主应用模块接口声明
 *
 * 【模块功能说明】
 * 1. 作为系统顶层业务逻辑入口，统一协调 OLED 显示、EC11/按键输入、RDA5807M
 *    收音芯片控制、RDS 实时解码、全频段自动搜台与收藏夹管理。
 * 2. 仅向 CubeMX 生成的 main.c 暴露两个极简接口：
 *    - RadioApp_Init()：上电外设初始化后调用一次；
 *    - RadioApp_Task()：主循环 while(1) 中无阻塞轮询调用。
 *    这种解耦设计可保证重新生成 CubeMX 工程时用户代码几乎零冲突。
 * ============================================================================
 */
/* <U> 防止头文件重复包含的宏卫士开始 */
#ifndef __RADIO_APP_H
/* <U> 定义头文件保护宏 */
#define __RADIO_APP_H

/* <U> 若在 C++ 编译环境下引用 */
#ifdef __cplusplus
/* <U> 以 C 链接方式声明接口 */
extern "C" {
/* <U> 结束 C++ 判断 */
#endif

/* <U> 引入 HAL 库及 CubeMX 生成的引脚定义 */
#include "main.h"
/* <U> 引入 OLED 显示驱动接口 */
#include "oled.h"
/* <U> 引入旋转编码器与按键输入驱动接口 */
#include "input.h"
/* <U> 引入 RDA5807M 收音芯片驱动接口 */
#include "rda5807m.h"
/* <U> 引入 RDS 协议解码器接口 */
#include "rds.h"

/* ============================================================================
 * 主应用生命周期接口声明
 * ============================================================================ */
/* CubeMX 外设初始化结束后调用一次，参数对应两个 I2C、编码器定时器和调试串口。 */
/* <U> I2C1 句柄：连接 RDA5807M 收音模块 */
void RadioApp_Init(I2C_HandleTypeDef *hi2c_radio,
                   /* <U> I2C2 句柄：连接 1.3 寸 OLED 显示屏 */
                   I2C_HandleTypeDef *hi2c_oled,
                   /* <U> TIM2 句柄：连接 EC11 编码器正交输入 */
                   TIM_HandleTypeDef *htim_enc,
                   /* <U> USART1 句柄：输出 115200bps 调试日志 */
                   UART_HandleTypeDef *huart_log);

/* 在 main 的 while 循环中反复调用。各项工作按 HAL 的毫秒计数安排执行。 */
/* <U> 非阻塞主任务调度函数（输入/搜台/状态/RDS/重绘） */
void RadioApp_Task(void);

/* <U> 结束 C++ 兼容判断 */
#ifdef __cplusplus
/* <U> 结束 extern "C" */
}
/* <U> 结束 #ifdef __cplusplus */
#endif

/* <U> 结束头文件保护宏 */
#endif
