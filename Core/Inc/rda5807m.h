#ifndef __RDA5807M_H
#define __RDA5807M_H

#ifdef __cplusplus
extern "C" {
#endif

#include "stm32f1xx_hal.h"
#include <stdbool.h>
#include <stdint.h>

/* 频率以 10kHz 为单位存储（如 104.30 MHz = 10430，88.70 MHz =
 * 8870），便于精确格式化 XX.XX */
#define RDA_FREQ_MIN_10KHZ 7600U  /* 76.00 MHz */
#define RDA_FREQ_MAX_10KHZ 10800U /* 108.00 MHz */
#define RDA_FREQ_STEP_10KHZ 10U   /* 0.10 MHz (100 kHz 步进) */

/* 每个设备句柄保存 I2C 接口、控制寄存器副本和最近一次读到的接收状态。 */
typedef struct {
  I2C_HandleTypeDef *hi2c;
  uint16_t chip_id;
  uint16_t set_freq_10khz;
  uint16_t read_freq_10khz;
  uint8_t rssi;   /* 0..127 */
  bool muted;
  bool stereo;
  bool fm_true;   /* 当前频点检测到有效电台载波 */
  bool stc;       /* Seek/Tune 完成标志 */
  bool seek_fail; /* 自动搜台失败标志 */
  bool rds_ready; /* RDS 新数据组就绪 */
  bool rds_sync;  /* RDS 同步标志 */
  bool blk_e;     /* RBDS Block E 标志 */
  uint8_t bler_a; /* Block A 误码等级 0..3 */
  uint8_t bler_b; /* Block B 误码等级 0..3 */
  uint16_t reg0a_raw;
  uint16_t reg0b_raw;
  uint16_t reg02_shadow;
  uint16_t reg03_shadow;
  uint16_t reg04_shadow;
  bool online;
} RDA5807_HandleTypeDef;

bool RDA5807_Init(RDA5807_HandleTypeDef *dev, I2C_HandleTypeDef *hi2c,
                  uint16_t init_freq_10khz);
                  /* 频率参数以 10 kHz 为单位。返回 true
                   * 表示写入成功，锁定状态需另读。 */
                  bool RDA5807_SetFrequency(RDA5807_HandleTypeDef *dev,
                                            uint16_t freq_10khz);
                  bool RDA5807_ClearTune(RDA5807_HandleTypeDef *dev);
                  bool RDA5807_SetMute(RDA5807_HandleTypeDef *dev, bool mute);
                  bool RDA5807_StartSeek(RDA5807_HandleTypeDef *dev,
                                         bool seek_up, bool stop_at_limit);
                  bool RDA5807_StopSeek(RDA5807_HandleTypeDef *dev);
                  /* 刷新句柄中的状态字段。调用前应已初始化设备句柄。 */
                  bool RDA5807_UpdateStatus(RDA5807_HandleTypeDef *dev);
                  bool RDA5807_ReadRdsBlocks(RDA5807_HandleTypeDef *dev,
                                             uint16_t blocks[4],
                                             uint8_t *out_bler_c,
                                             uint8_t *out_bler_d);

#ifdef __cplusplus
                  }
#endif

#endif /* __RDA5807M_H */
