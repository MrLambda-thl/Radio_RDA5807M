/* 收音芯片驱动。把应用的频率与搜台操作转换为 RDA5807M 寄存器读写。 */
#include "rda5807m.h"

/* RDA5807M 7-bit 地址：0x11 为随机寄存器寻址，0x10 为连续寻址 */
#define RDA_ADDR_INDEXED_7B 0x11U
#define RDA_I2C_TIMEOUT_MS 30U

/* Register 0x02 位定义 */
#define RDA_R02_DHIZ (1U << 15)
#define RDA_R02_DMUTE (1U << 14)
#define RDA_R02_MONO (1U << 13)
#define RDA_R02_BASS (1U << 12)
#define RDA_R02_SEEKUP (1U << 9)
#define RDA_R02_SEEK (1U << 8)
#define RDA_R02_SKMODE (1U << 7)
#define RDA_R02_RDS_EN (1U << 3)
#define RDA_R02_NEW_METHOD (1U << 2)
#define RDA_R02_SOFT_RESET (1U << 1)
#define RDA_R02_ENABLE (1U << 0)

/* Register 0x03 位定义：BAND=10 (76~108MHz World Wide), SPACE=00 (100kHz) */
#define RDA_R03_TUNE (1U << 4)
#define RDA_R03_BAND_WW (2U << 2)
#define RDA_R03_SPACE_100K (0U << 0)

/* Register 0x04 位定义：50us 去加重（中国/欧洲标准）+ 软静音抗噪 */
#define RDA_R04_DE_50US (1U << 11)
#define RDA_R04_SOFTMUTE_EN (1U << 9)

/* Register 0x05 位定义：INT_MODE=1, SEEKTH=8, LNA_PORT=LNAP(10),
 * LNA_ICSEL=2.5mA(10), 固定满输出(0x0F) */
#define RDA_R05_DEFAULT 0x88AFU

/* Register 0x0A & 0x0B 状态位 */
#define RDA_R0A_RDSR (1U << 15)
#define RDA_R0A_STC (1U << 14)
#define RDA_R0A_SF (1U << 13)
#define RDA_R0A_RDSS (1U << 12)
#define RDA_R0A_BLK_E (1U << 11)
#define RDA_R0A_ST (1U << 10)
#define RDA_R0A_CHAN_MASK 0x03FFU
#define RDA_R0B_FM_TRUE (1U << 8)

/* 7 位从机地址左移一位传给 STM32 HAL。寄存器为 16 位，高字节先传。 */
static bool RDA_WriteReg(RDA5807_HandleTypeDef *dev, uint8_t reg,
                         uint16_t val) {
  /* 例：0xABCD 拆成 0xAB、0xCD。右移 8 位取高字节，与 0xFF 按位与取低字节。 */
  uint8_t buf[2] = {(uint8_t)(val >> 8U), (uint8_t)(val & 0xFFU)};
  return (HAL_I2C_Mem_Write(dev->hi2c, (uint16_t)(RDA_ADDR_INDEXED_7B << 1U),
                            reg, I2C_MEMADD_SIZE_8BIT, buf, 2U,
                            RDA_I2C_TIMEOUT_MS) == HAL_OK);
}

/* 先按寄存器编号读取两个字节，再按高、低字节合成一个值。 */
static bool RDA_ReadReg(RDA5807_HandleTypeDef *dev, uint8_t reg,
                        uint16_t *out_val) {
  uint8_t buf[2] = {0};
  if (HAL_I2C_Mem_Read(dev->hi2c, (uint16_t)(RDA_ADDR_INDEXED_7B << 1U), reg,
                       I2C_MEMADD_SIZE_8BIT, buf, 2U,
                       RDA_I2C_TIMEOUT_MS) != HAL_OK) {
    return false;
  }
  *out_val = (uint16_t)(((uint16_t)buf[0] << 8U) | buf[1]);
  return true;
}

bool RDA5807_Init(RDA5807_HandleTypeDef *dev, I2C_HandleTypeDef *hi2c,
                  uint16_t init_freq_10khz) {
  if (dev == NULL || hi2c == NULL) {
    return false;
  }

  dev->hi2c = hi2c;
  dev->online = false;

  if (HAL_I2C_IsDeviceReady(hi2c, (uint16_t)(RDA_ADDR_INDEXED_7B << 1U), 3U,
                            20U) != HAL_OK) {
    return false;
  }

  uint16_t cid = 0U;
  if (RDA_ReadReg(dev, 0x00U, &cid)) {
    dev->chip_id = cid;
  }

  /* 1. 软复位芯片 */
  if (!RDA_WriteReg(dev, 0x02U, RDA_R02_SOFT_RESET | RDA_R02_ENABLE)) {
    return false;
  }
  HAL_Delay(50);

  /* 2. 配置基础工作参数：立体声、重低音增强、RDS使能、新解调算法 */
  dev->muted = false;

  /* shadow 保存控制寄存器的副本，方便日后只改静音、搜台等指定位。 */
  dev->reg02_shadow = RDA_R02_DHIZ | RDA_R02_DMUTE | RDA_R02_BASS |
                      RDA_R02_RDS_EN | RDA_R02_NEW_METHOD | RDA_R02_ENABLE;
  dev->reg04_shadow = RDA_R04_DE_50US | RDA_R04_SOFTMUTE_EN;

  if (!RDA_WriteReg(dev, 0x02U, dev->reg02_shadow))
    return false;
  if (!RDA_WriteReg(dev, 0x04U, dev->reg04_shadow))
    return false;
  if (!RDA_WriteReg(dev, 0x05U, RDA_R05_DEFAULT))
    return false;
  HAL_Delay(30);

  /* 3. 调谐至初始频率 */
  if (!RDA5807_SetFrequency(dev, init_freq_10khz)) {
    return false;
  }

  HAL_Delay(60);
  dev->online = RDA5807_UpdateStatus(dev);
  return dev->online;
}

bool RDA5807_SetFrequency(RDA5807_HandleTypeDef *dev, uint16_t freq_10khz) {
  if (dev == NULL || dev->hi2c == NULL) {
    return false;
  }
  if (freq_10khz < RDA_FREQ_MIN_10KHZ) {
    freq_10khz = RDA_FREQ_MIN_10KHZ;
  } else if (freq_10khz > RDA_FREQ_MAX_10KHZ) {
    freq_10khz = RDA_FREQ_MAX_10KHZ;
  }

  /* 若此前处于 SEEK 模式，先清除 SEEK 位 */
  if ((dev->reg02_shadow & RDA_R02_SEEK) != 0U) {
    dev->reg02_shadow &= (uint16_t)(~RDA_R02_SEEK);
    RDA_WriteReg(dev, 0x02U, dev->reg02_shadow);
  }

  /* 芯片接收相对频段起点的频道编号。例如 97.70 MHz 对应 (9770 - 7600) / 10。 */
  uint16_t chan =
      (uint16_t)((freq_10khz - RDA_FREQ_MIN_10KHZ) / RDA_FREQ_STEP_10KHZ);
  /* 频道编号左移 6 位放入 CHAN。低六位包含调谐请求、频段和步进配置。 */
  dev->reg03_shadow = (uint16_t)((chan << 6U) | RDA_R03_TUNE | RDA_R03_BAND_WW |
                                 RDA_R03_SPACE_100K);

  if (!RDA_WriteReg(dev, 0x03U, dev->reg03_shadow)) {
    dev->online = false;
    return false;
  }

  dev->set_freq_10khz =
      (uint16_t)(RDA_FREQ_MIN_10KHZ + chan * RDA_FREQ_STEP_10KHZ);
  dev->online = true;
  return true;
}

/* 清除调谐请求位，供搜台状态机切换到 SEEK 前调用。 */
bool RDA5807_ClearTune(RDA5807_HandleTypeDef *dev) {
  if (dev == NULL || dev->hi2c == NULL) {
    return false;
  }
  dev->reg03_shadow &= (uint16_t)(~RDA_R03_TUNE);
  return RDA_WriteReg(dev, 0x03U, dev->reg03_shadow);
}

bool RDA5807_SetMute(RDA5807_HandleTypeDef *dev, bool mute) {
  if (dev == NULL || dev->hi2c == NULL) {
    return false;
  }
  dev->muted = mute;
  if (mute) {
    /* DMUTE 为 1 时解除静音，为 0 时静音。掩码取反后做按位与，只清这一位。 */
    dev->reg02_shadow &= (uint16_t)(~RDA_R02_DMUTE);
  } else {
    dev->reg02_shadow |= RDA_R02_DMUTE;
  }
  return RDA_WriteReg(dev, 0x02U, dev->reg02_shadow);
}

/* SEEKUP 选择方向，SKMODE 决定是否在频段边界停止，最后设置 SEEK 请求。 */
bool RDA5807_StartSeek(RDA5807_HandleTypeDef *dev, bool seek_up,
                       bool stop_at_limit) {
  if (dev == NULL || dev->hi2c == NULL) {
    return false;
  }
  dev->reg02_shadow &=
      (uint16_t)(~(RDA_R02_SEEKUP | RDA_R02_SKMODE | RDA_R02_SEEK));
  if (seek_up) {
    dev->reg02_shadow |= RDA_R02_SEEKUP;
  }
  if (stop_at_limit) {
    dev->reg02_shadow |= RDA_R02_SKMODE;
  }
  dev->reg02_shadow |= RDA_R02_SEEK;
  return RDA_WriteReg(dev, 0x02U, dev->reg02_shadow);
}

bool RDA5807_StopSeek(RDA5807_HandleTypeDef *dev) {
  if (dev == NULL || dev->hi2c == NULL) {
    return false;
  }
  dev->reg02_shadow &= (uint16_t)(~RDA_R02_SEEK);
  return RDA_WriteReg(dev, 0x02U, dev->reg02_shadow);
}

/* 读取 0x0A 和 0x0B。应用层用这些状态判断搜台完成，并显示接收质量。 */
bool RDA5807_UpdateStatus(RDA5807_HandleTypeDef *dev) {
  if (dev == NULL || dev->hi2c == NULL) {
    return false;
  }
  uint8_t buf[4] = {0};
  if (HAL_I2C_Mem_Read(dev->hi2c, (uint16_t)(RDA_ADDR_INDEXED_7B << 1U), 0x0AU,
                       I2C_MEMADD_SIZE_8BIT, buf, 4U,
                       RDA_I2C_TIMEOUT_MS) != HAL_OK) {
    dev->online = false;
    return false;
  }

  uint16_t reg0a = (uint16_t)(((uint16_t)buf[0] << 8U) | buf[1]);
  uint16_t reg0b = (uint16_t)(((uint16_t)buf[2] << 8U) | buf[3]);

  dev->reg0a_raw = reg0a;
  dev->reg0b_raw = reg0b;
  dev->rds_ready = ((reg0a & RDA_R0A_RDSR) != 0U);
  dev->stc = ((reg0a & RDA_R0A_STC) != 0U);
  dev->seek_fail = ((reg0a & RDA_R0A_SF) != 0U);
  dev->rds_sync = ((reg0a & RDA_R0A_RDSS) != 0U);
  dev->blk_e = ((reg0a & RDA_R0A_BLK_E) != 0U);
  dev->stereo = ((reg0a & RDA_R0A_ST) != 0U);

  /* set_freq 记录写入的目标，read_freq 则根据芯片返回的频道编号回算。 */
  uint16_t read_chan = (uint16_t)(reg0a & RDA_R0A_CHAN_MASK);
  dev->read_freq_10khz =
      (uint16_t)(RDA_FREQ_MIN_10KHZ + read_chan * RDA_FREQ_STEP_10KHZ);

  dev->rssi = (uint8_t)(reg0b >> 9U);
  dev->fm_true = ((reg0b & RDA_R0B_FM_TRUE) != 0U);
  dev->bler_a = (uint8_t)((reg0b >> 2U) & 0x03U);
  dev->bler_b = (uint8_t)(reg0b & 0x03U);
  dev->online = true;
  return true;
}

bool RDA5807_ReadRdsBlocks(RDA5807_HandleTypeDef *dev, uint16_t blocks[4],
                           uint8_t *out_bler_c, uint8_t *out_bler_d) {
  if (dev == NULL || dev->hi2c == NULL || blocks == NULL) {
    return false;
  }
  /* 连读 0x0C..0x10 共 5 个寄存器(10字节)，其中 0x10 高4位包含 BLERC[15:14] 与
   * BLERD[13:12] */
  uint8_t buf[10] = {0};
  if (HAL_I2C_Mem_Read(dev->hi2c, (uint16_t)(RDA_ADDR_INDEXED_7B << 1U), 0x0CU,
                       I2C_MEMADD_SIZE_8BIT, buf, 10U,
                       RDA_I2C_TIMEOUT_MS) != HAL_OK) {
    return false;
  }
  for (uint8_t i = 0U; i < 4U; i++) {
    blocks[i] = (uint16_t)(((uint16_t)buf[i * 2U] << 8U) | buf[i * 2U + 1U]);
  }
  /* 前 8 字节是 A/B/C/D，最后 2 字节用于提取 C/D 块的误码等级。 */
  uint16_t reg10 = (uint16_t)(((uint16_t)buf[8] << 8U) | buf[9]);
  if (out_bler_c != NULL) {
    *out_bler_c = (uint8_t)((reg10 >> 14U) & 0x03U);
  }
  if (out_bler_d != NULL) {
    *out_bler_d = (uint8_t)((reg10 >> 12U) & 0x03U);
  }
  return true;
}
