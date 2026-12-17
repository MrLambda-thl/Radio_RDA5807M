/**
 * ============================================================================
 * @file    rda5807m.h
 * @brief   RDA5807M FM 收音芯片底层驱动接口声明（I2C 随机访问模式 0x11）
 *
 * 【模块功能说明】
 * 1. 通过 RDA5807M 的随机寄存器访问地址（7 位地址 0x11）读写 16 位控制与状态
 *    寄存器（Reg 0x02~0x07 写，Reg 0x00 / 0x0A~0x0F 读）。
 * 2. 支持宽频段调谐（76.00 MHz ~ 108.00 MHz，100 kHz 步进）、静音控制、硬件
 *    自动搜台（Seek）、实时信号强度（RSSI）/ 立体声 / 有效台标志（FM_TRUE）
 *    轮询，以及 RDS 4 块原始数据（Block A~D）与误码等级读取。
 * 3. 频率统一以“10 kHz”为最小整数单位表示，彻底避免浮点运算误差。
 * ============================================================================
 */
/* <U> 防止头文件重复包含的宏卫士开始 */
#ifndef __RDA5807M_H
/* <U> 定义头文件保护宏 */
#define __RDA5807M_H

/* <U> 若被 C++ 文件包含 */
#ifdef __cplusplus
/* <U> 以 C 链接方式声明接口 */
extern "C" {
/* <U> 结束 C++ 判断 */
#endif

/* <U> 引入 STM32F1 HAL 库头文件（I2C_HandleTypeDef 等） */
#include "stm32f1xx_hal.h"
/* <U> 引入标准布尔类型 bool */
#include <stdbool.h>
/* <U> 引入标准定宽整型 uint8_t / uint16_t */
#include <stdint.h>

/* ============================================================================
 * FM 频率范围与步进宏定义
 * 频率以 10kHz 为单位存储（如 104.30 MHz = 10430，88.70 MHz = 8870），便于精确格式化 XX.XX
 * ============================================================================ */
/* <U> 最低支持频率：76.00 MHz（宽频段 BAND=10 下限） */
#define RDA_FREQ_MIN_10KHZ 7600U
/* <U> 最高支持频率：108.00 MHz（全球 FM 频段上限） */
#define RDA_FREQ_MAX_10KHZ 10800U
/* <U> 调谐步进间隔：0.10 MHz（100 kHz，对应 SPACE=00） */
#define RDA_FREQ_STEP_10KHZ 10U

/* ============================================================================
 * RDA5807M 设备句柄结构体
 * 每个设备句柄保存 I2C 接口、控制寄存器副本和最近一次读到的接收状态。
 * ============================================================================ */
/* <U> 定义 RDA5807M 驱动句柄结构体 */
typedef struct {
  /* <U> 指向底层硬件 I2C 句柄（本工程为 &hi2c1） */
  I2C_HandleTypeDef *hi2c;
  /* <U> 从 Reg 0x00 读出的芯片 ID（RDA5807M 典型为 0x5804/0x5808） */
  uint16_t chip_id;
  /* <U> 上层最近一次下发的目标频率（单位 10 kHz） */
  uint16_t set_freq_10khz;
  /* <U> 从 Reg 0x0A READCHAN 回读换算的实际锁定频率（单位 10 kHz） */
  uint16_t read_freq_10khz;
  /* <U> 接收信号强度指示（0..127，数值越大信号越强） */
  uint8_t rssi;
  /* <U> 当前软件静音状态（true=已静音，对应 DMUTE=0） */
  bool muted;
  /* <U> 立体声锁定标志（true=立体声，false=单声道） */
  bool stereo;
  /* <U> 当前频点检测到有效电台载波标志（Reg 0x0B FM_TRUE） */
  bool fm_true;
  /* <U> Seek/Tune 完成标志（Reg 0x0A STC） */
  bool stc;
  /* <U> 自动搜台失败/到边界标志（Reg 0x0A SF） */
  bool seek_fail;
  /* <U> RDS 新数据组就绪标志（Reg 0x0A RDSR） */
  bool rds_ready;
  /* <U> RDS 帧同步锁定标志（Reg 0x0A RDSS） */
  bool rds_sync;
  /* <U> RBDS Block E 存在标志（Reg 0x0A BLK_E） */
  bool blk_e;
  /* <U> RDS Block A 误码等级 0..3（0=无错，3=不可纠正） */
  uint8_t bler_a;
  /* <U> RDS Block B 误码等级 0..3（0=无错，3=不可纠正） */
  uint8_t bler_b;
  /* <U> Reg 0x0A 原始 16 位状态值（便于日志调试） */
  uint16_t reg0a_raw;
  /* <U> Reg 0x0B 原始 16 位状态值（便于日志调试） */
  uint16_t reg0b_raw;
  /* <U> Reg 0x02 控制寄存器本地影子副本（电源/静音/RDS/搜台位） */
  uint16_t reg02_shadow;
  /* <U> Reg 0x03 调谐寄存器本地影子副本（CHAN/TUNE/BAND/SPACE） */
  uint16_t reg03_shadow;
  /* <U> Reg 0x04 系统配置寄存器本地影子副本（去加重/软静音/AFC） */
  uint16_t reg04_shadow;
  /* <U> 芯片在线标志：true 表示初始化成功且 I2C 通信正常 */
  bool online;
/* <U> 设备句柄类型别名 */
} RDA5807_HandleTypeDef;

/* ============================================================================
 * RDA5807M 控制与状态读取接口声明
 * ============================================================================ */
/* <U> 声明芯片初始化接口，传入设备与 I²C 句柄。 */
bool RDA5807_Init(RDA5807_HandleTypeDef *dev, I2C_HandleTypeDef *hi2c,
                  /* <U> 软复位并初始化芯片寄存器，随后调谐到指定初始频率 */
                  uint16_t init_freq_10khz);

/* 频率参数以 10 kHz 为单位。返回 true 表示写入成功，锁定状态需另读。 */
/* <U> 声明调频接口，dev 指定要控制的芯片。 */
bool RDA5807_SetFrequency(RDA5807_HandleTypeDef *dev,
                          /* <U> 触发调谐到指定频率（自动限幅到 76.00~108.00 MHz） */
                          uint16_t freq_10khz);
/* <U> 清除 Reg 0x03 的 TUNE 位（调谐锁定完成后调用） */
bool RDA5807_ClearTune(RDA5807_HandleTypeDef *dev);
/* <U> 设置或解除芯片音频输出静音（控制 Reg 0x02 DMUTE 位） */
bool RDA5807_SetMute(RDA5807_HandleTypeDef *dev, bool mute);
/* <U> 声明启动硬件搜台接口。 */
bool RDA5807_StartSeek(RDA5807_HandleTypeDef *dev,
                       /* <U> 启动硬件自动搜台（可指定向上/向下及到边界是否停止） */
                       bool seek_up, bool stop_at_limit);
/* <U> 清除 Reg 0x02 的 SEEK 位以中止当前硬件搜台 */
bool RDA5807_StopSeek(RDA5807_HandleTypeDef *dev);

/* 刷新句柄中的状态字段。调用前应已初始化设备句柄。 */
/* <U> 读取 Reg 0x0A/0x0B 并解析更新句柄中的全部接收状态 */
bool RDA5807_UpdateStatus(RDA5807_HandleTypeDef *dev);
/* <U> 声明读取一组 RDS 数据的接口。 */
bool RDA5807_ReadRdsBlocks(RDA5807_HandleTypeDef *dev,
                           /* <U> 调用者提供四个 16 位元素接收 A 至 D 块。 */
                           uint16_t blocks[4],
                           /* <U> 输出 C 块的误码等级，供解码器判断可信度。 */
                           uint8_t *out_bler_c,
                           /* <U> 读取 Reg 0x0C~0x0F 的 4 个 RDS 数据块及 Block C/D 误码等级 */
                           uint8_t *out_bler_d);

/* <U> 结束 C++ 兼容判断 */
#ifdef __cplusplus
/* <U> 结束 extern "C" */
}
/* <U> 结束 #ifdef __cplusplus */
#endif

/* <U> 结束头文件保护宏 */
#endif
