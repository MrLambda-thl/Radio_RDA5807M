/**
 * ============================================================================
 * @file    rda5807m.c
 * @brief   RDA5807M FM 收音芯片底层驱动实现（I2C 7 位随机寻址 0x11）
 *
 * 【实现架构】
 * 1. 通信协议：采用 RDA5807M 的随机寄存器寻址模式（7 位地址 0x11），每次读写
 *    指定 8 位寄存器地址并按大端序（高字节在前）收发 16 位数据。
 * 2. 影子寄存器（Shadow Registers）：在设备句柄中缓存 Reg 0x02/0x03/0x04 的最新
 *    写入值，后续单独修改静音、搜台、调谐等位时只需在影子副本上做位运算再回写，
 *    无需先读后改，避免误清其它控制位。
 * 3. 音频输出配置：本硬件由外部 PAM8403 功放旋钮控制音量，因此芯片内部 Reg 0x05
 *    固定为满幅输出（0x88AF），软件仅通过 Reg 0x02 的 DMUTE 位实现一键静音。
 * ============================================================================
 */
/* 收音芯片驱动。把应用的频率与搜台操作转换为 RDA5807M 寄存器读写。 */
/* <U> 引入本模块对外接口与句柄结构体定义 */
#include "rda5807m.h"

/* ============================================================================
 * I2C 从机地址与通信超时常量
 * ============================================================================ */
/* RDA5807M 7-bit 地址：0x11 为随机寄存器寻址，0x10 为连续寻址 */
/* <U> 随机寄存器访问模式 7 位 I2C 地址 */
#define RDA_ADDR_INDEXED_7B 0x11U
/* <U> 单次 I2C 寄存器读写超时时间（30ms） */
#define RDA_I2C_TIMEOUT_MS 30U

/* ============================================================================
 * RDA5807M 内部控制寄存器位掩码定义（对应芯片数据手册）
 * ============================================================================ */
/* Register 0x02 位定义：电源、音频输出、自动搜台、RDS 与复位控制 */
/* <U> bit15：1=正常音频输出，0=音频引脚高阻态 */
#define RDA_R02_DHIZ (1U << 15)
/* <U> bit14：1=解除静音（正常发声），0=静音 */
#define RDA_R02_DMUTE (1U << 14)
/* <U> bit13：1=强制单声道，0=允许立体声 */
#define RDA_R02_MONO (1U << 13)
/* <U> bit12：1=开启重低音增强，0=关闭 */
#define RDA_R02_BASS (1U << 12)
/* <U> bit9 ：1=向上（高频方向）搜台，0=向下搜台 */
#define RDA_R02_SEEKUP (1U << 9)
/* <U> bit8 ：1=触发硬件自动搜台，0=停止搜台 */
#define RDA_R02_SEEK (1U << 8)
/* <U> bit7 ：1=搜到频段边界停止，0=到边界后回绕继续 */
#define RDA_R02_SKMODE (1U << 7)
/* <U> bit3 ：1=使能片内 RDS/RBDS 解调器 */
#define RDA_R02_RDS_EN (1U << 3)
/* <U> bit2 ：1=启用新解调算法，提升弱信号灵敏度 */
#define RDA_R02_NEW_METHOD (1U << 2)
/* <U> bit1 ：1=触发芯片内部软件复位 */
#define RDA_R02_SOFT_RESET (1U << 1)
/* <U> bit0 ：1=芯片上电使能，0=低功耗掉电 */
#define RDA_R02_ENABLE (1U << 0)

/* Register 0x03 位定义：BAND=10 (76~108MHz World Wide), SPACE=00 (100kHz) */
/* <U> bit4 ：置 1 启动调谐到 CHAN 指定频点 */
#define RDA_R03_TUNE (1U << 4)
/* <U> bit3:2=10：全球宽频段 76~108 MHz */
#define RDA_R03_BAND_WW (2U << 2)
/* <U> bit1:0=00：频道步进间隔 100 kHz */
#define RDA_R03_SPACE_100K (0U << 0)

/* Register 0x04 位定义：50us 去加重（中国/欧洲标准）+ 软静音抗噪 */
/* <U> bit11：1=50us 去加重（中国/欧洲），0=75us（北美） */
#define RDA_R04_DE_50US (1U << 11)
/* <U> bit9 ：1=弱信号时自动压低背景底噪 */
#define RDA_R04_SOFTMUTE_EN (1U << 9)

/* Register 0x05 位定义：INT_MODE=1, SEEKTH=8, LNA_PORT=LNAP(10),
 * LNA_ICSEL=2.5mA(10), 固定满输出(0x0F) */
/* <U> 搜台门限=8，LNAP 天线端口，DAC 固定满幅 15 级 */
#define RDA_R05_DEFAULT 0x88AFU

/* Register 0x0A & 0x0B 状态位：只读接收与 RDS 状态标志 */
/* <U> 0x0A bit15：RDS 新数据组已就绪 */
#define RDA_R0A_RDSR (1U << 15)
/* <U> 0x0A bit14：Seek/Tune 操作完成 */
#define RDA_R0A_STC (1U << 14)
/* <U> 0x0A bit13：自动搜台失败/到达频段边界 */
#define RDA_R0A_SF (1U << 13)
/* <U> 0x0A bit12：RDS 比特流同步锁定 */
#define RDA_R0A_RDSS (1U << 12)
/* <U> 0x0A bit11：收到 RBDS Block E（非标准欧洲 RDS 组） */
#define RDA_R0A_BLK_E (1U << 11)
/* <U> 0x0A bit10：当前为立体声接收（0=单声道） */
#define RDA_R0A_ST (1U << 10)
/* <U> 0x0A bit9:0：当前实际锁定的 10 位频道编号 READCHAN */
#define RDA_R0A_CHAN_MASK 0x03FFU
/* <U> 0x0B bit8 ：当前频点为有效 FM 电台载波 */
#define RDA_R0B_FM_TRUE (1U << 8)

/* ============================================================================
 * 内部辅助函数：RDA_WriteReg / RDA_ReadReg
 * 功能：通过 I2C1 随机寻址（0x11）按大端序写入或读取单个 16 位寄存器
 * ============================================================================ */
/* 7 位从机地址左移一位传给 STM32 HAL。寄存器为 16 位，高字节先传。 */
/* <U> 按寄存器地址向收音芯片发送一个 16 位值。 */
static bool RDA_WriteReg(RDA5807_HandleTypeDef *dev, uint8_t reg,
                         /* <U> val 是要写入的寄存器内容。 */
                         uint16_t val) {
  /* 例：0xABCD 拆成 0xAB、0xCD。右移 8 位取高字节，与 0xFF 按位与取低字节。 */
  /* <U> 拆分 16 位值为大端字节序 [高字节, 低字节] */
  uint8_t buf[2] = {(uint8_t)(val >> 8U), (uint8_t)(val & 0xFFU)};
  /* <U> 发起 I2C 内存写事务 */
  return (HAL_I2C_Mem_Write(dev->hi2c, (uint16_t)(RDA_ADDR_INDEXED_7B << 1U),
                            /* <U> 目标 8 位寄存器地址，连续写入 2 字节 */
                            reg, I2C_MEMADD_SIZE_8BIT, buf, 2U,
                            /* <U> 返回是否写入成功 */
                            RDA_I2C_TIMEOUT_MS) == HAL_OK);
/* <U> 函数执行到此结束。 */
}

/* 先按寄存器编号读取两个字节，再按高、低字节合成一个值。 */
/* <U> 按地址读取芯片的一个 16 位寄存器。 */
static bool RDA_ReadReg(RDA5807_HandleTypeDef *dev, uint8_t reg,
                        /* <U> 通过输出指针返回读取的寄存器值。 */
                        uint16_t *out_val) {
  /* <U> 接收 2 字节大端数据缓冲区 */
  uint8_t buf[2] = {0};
  /* <U> 发起 I2C 内存读事务 */
  if (HAL_I2C_Mem_Read(dev->hi2c, (uint16_t)(RDA_ADDR_INDEXED_7B << 1U), reg,
                       /* <U> 指定 8 位寄存器地址，连续读出 2 字节 */
                       I2C_MEMADD_SIZE_8BIT, buf, 2U,
                       /* <U> 若总线超时或无应答 */
                       RDA_I2C_TIMEOUT_MS) != HAL_OK) {
    /* <U> 返回读取失败 */
    return false;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 按大端序拼合为 16 位无符号整数 */
  *out_val = (uint16_t)(((uint16_t)buf[0] << 8U) | buf[1]);
  /* <U> 读取成功 */
  return true;
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：RDA5807_Init
 * 功能：检测芯片在线、读取芯片 ID、软复位、写入工作寄存器并调谐到初始频率
 * 参数：dev - 句柄；hi2c - I2C1 句柄；init_freq_10khz - 初始频率（单位 10kHz）
 * 返回：true 表示初始化成功并成功读回初始接收状态
 * ============================================================================ */
/* <U> 绑定 I²C 总线并初始化 RDA5807M。 */
bool RDA5807_Init(RDA5807_HandleTypeDef *dev, I2C_HandleTypeDef *hi2c,
                  /* <U> 开机调谐频率以 10 kHz 为单位，由应用选择。 */
                  uint16_t init_freq_10khz) {
  /* <U> 空指针防呆检查 */
  if (dev == NULL || hi2c == NULL) {
    /* <U> 参数无效返回失败 */
    return false;
  /* <U> 结束当前代码块。 */
  }

  /* <U> 绑定底层硬件 I2C 句柄 */
  dev->hi2c = hi2c;
  /* <U> 初始默认离线，待全部配置完成后置位 */
  dev->online = false;

  /* <U> 探测 0x11 从机是否应答（重试 3 次） */
  if (HAL_I2C_IsDeviceReady(hi2c, (uint16_t)(RDA_ADDR_INDEXED_7B << 1U), 3U,    //！
                            /* <U> 每次超时 20ms */
                            20U) != HAL_OK) {
    /* <U> 芯片未响应，直接返回失败 */
    return false;
  /* <U> 结束当前代码块。 */
  }

  /* <U> 暂存读出的芯片 ID */
  uint16_t cid = 0U;
  /* <U> 读取 Reg 0x00 芯片型号寄存器 */
  if (RDA_ReadReg(dev, 0x00U, &cid)) {
    /* <U> 保存芯片 ID 供日志打印 */
    dev->chip_id = cid;
  /* <U> 结束当前代码块。 */
  }

  /* 1. 软复位芯片 */
  /* <U> 置位 SOFT_RESET 与 ENABLE 执行内部软复位 */
  if (!RDA_WriteReg(dev, 0x02U, RDA_R02_SOFT_RESET | RDA_R02_ENABLE)) {
    /* <U> 写入失败中止初始化 */
    return false;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 等待芯片内部模拟/数字电路复位稳定（50ms） */
  HAL_Delay(50);

  /* 2. 配置基础工作参数：立体声、重低音增强、RDS使能、新解调算法 */
  /* <U> 初始为非静音状态 */
  dev->muted = false;

  /* shadow 保存控制寄存器的副本，方便日后只改静音、搜台等指定位。 */
  /* <U> 使能音频输出、取消静音、开启重低音 */
  dev->reg02_shadow = RDA_R02_DHIZ | RDA_R02_DMUTE | RDA_R02_BASS |
                      /* <U> 开启 RDS 解调、新解调算法与芯片使能 */
                      RDA_R02_RDS_EN | RDA_R02_NEW_METHOD | RDA_R02_ENABLE;
  /* <U> 配置 50us 去加重并使能弱信号软静音 */
  dev->reg04_shadow = RDA_R04_DE_50US | RDA_R04_SOFTMUTE_EN;

  /* <U> 下发主控制寄存器 0x02 */
  if (!RDA_WriteReg(dev, 0x02U, dev->reg02_shadow))
    /* <U> 失败则返回 */
    return false;
  /* <U> 下发系统配置寄存器 0x04 */
  if (!RDA_WriteReg(dev, 0x04U, dev->reg04_shadow))
    /* <U> 失败则返回 */
    return false;
  /* <U> 下发 LNA/搜台门限/满幅输出寄存器 0x05 */
  if (!RDA_WriteReg(dev, 0x05U, RDA_R05_DEFAULT))
    /* <U> 失败则返回 */
    return false;
  /* <U> 等待内部 PLL 与时钟起振稳定（30ms） */
  HAL_Delay(30);

  /* 3. 调谐至初始频率 */
  /* <U> 写入 Reg 0x03 触发调谐至开机默认频点 */
  if (!RDA5807_SetFrequency(dev, init_freq_10khz)) {
    /* <U> 调谐命令发送失败 */
    return false;
  /* <U> 结束当前代码块。 */
  }

  /* <U> 等待初次频率锁定完成（60ms） */
  HAL_Delay(60);
  /* <U> 首次回读 Reg 0x0A/0x0B 状态并置位在线标志 */
  dev->online = RDA5807_UpdateStatus(dev);
  /* <U> 返回最终初始化状态 */
  return dev->online;
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：RDA5807_SetFrequency
 * 功能：将芯片调谐至指定频率（单位 10kHz，自动限幅在 76.00~108.00 MHz）
 * 说明：若芯片正处于 SEEK 状态会先清 SEEK 位；随后换算频道号写入 Reg 0x03
 *       并置位 TUNE 位触发锁相环调谐。
 * ============================================================================ */
/* <U> 将指定频率换算成芯片使用的频道编号并启动调谐。 */
bool RDA5807_SetFrequency(RDA5807_HandleTypeDef *dev, uint16_t freq_10khz) {
  /* <U> 句柄有效性检查 */
  if (dev == NULL || dev->hi2c == NULL) {
    /* <U> 设备或总线句柄无效，无法下发命令。 */
    return false;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 低于下限 76.00 MHz 时钳位至下限 */
  if (freq_10khz < RDA_FREQ_MIN_10KHZ) {
    /* <U> 低于下限时改用频段的最低频率。 */
    freq_10khz = RDA_FREQ_MIN_10KHZ;
  /* <U> 高于上限 108.00 MHz 时钳位至上限 */
  } else if (freq_10khz > RDA_FREQ_MAX_10KHZ) {
    /* <U> 高于上限时改用频段的最高频率。 */
    freq_10khz = RDA_FREQ_MAX_10KHZ;
  /* <U> 结束当前代码块。 */
  }

  /* 若此前处于 SEEK 模式，先清除 SEEK 位，避免硬件自动搜台与手动 TUNE 冲突 */
  /* <U> 检查影子寄存器中的 SEEK 位 */
  if ((dev->reg02_shadow & RDA_R02_SEEK) != 0U) {
    /* <U> 清除 SEEK 位 */
    dev->reg02_shadow &= (uint16_t)(~RDA_R02_SEEK);
    /* <U> 回写 Reg 0x02 停止硬件搜台 */
    RDA_WriteReg(dev, 0x02U, dev->reg02_shadow);
  /* <U> 结束当前代码块。 */
  }

  /* 芯片接收相对频段起点的频道编号。例如 97.70 MHz 对应 (9770 - 7600) / 10。 */
  /* <U> 用 16 位无符号数保存即将算出的频道编号。 */
  uint16_t chan =
      /* <U> 计算相对 76.00 MHz 的 100kHz 频道索引 */
      (uint16_t)((freq_10khz - RDA_FREQ_MIN_10KHZ) / RDA_FREQ_STEP_10KHZ);
  /* 频道编号左移 6 位放入 CHAN。低六位包含调谐请求、频段和步进配置。 */
  /* <U> 组装 Reg 0x03：CHAN[15:6] + TUNE + 宽频段 */
  dev->reg03_shadow = (uint16_t)((chan << 6U) | RDA_R03_TUNE | RDA_R03_BAND_WW |
                                 /* <U> + 100kHz 步进配置 */
                                 RDA_R03_SPACE_100K);

  /* <U> 写入 Reg 0x03 启动硬件调谐 */
  if (!RDA_WriteReg(dev, 0x03U, dev->reg03_shadow)) {
    /* <U> I2C 通信失败时标记离线 */
    dev->online = false;
    /* <U> 寄存器写入失败，向上层报告调谐失败。 */
    return false;
  /* <U> 结束当前代码块。 */
  }

  /* <U> 设备接受命令后，记录与实际频道编号对应的频率。 */
  dev->set_freq_10khz =
      /* <U> 记录按 100kHz 对齐后的实际目标频率 */
      (uint16_t)(RDA_FREQ_MIN_10KHZ + chan * RDA_FREQ_STEP_10KHZ);
  /* <U> 通信成功，确认在线 */
  dev->online = true;
  /* <U> 调谐命令已成功写入。 */
  return true;
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：RDA5807_ClearTune
 * 功能：清除 Reg 0x03 的 TUNE 位（调谐锁定完成后或切换硬件搜台前调用）
 * ============================================================================ */
/* 清除调谐请求位，供搜台状态机切换到 SEEK 前调用。 */
/* <U> 清除调谐请求，便于之后启动硬件搜台。 */
bool RDA5807_ClearTune(RDA5807_HandleTypeDef *dev) {
  /* <U> 句柄检查 */
  if (dev == NULL || dev->hi2c == NULL) {
    /* <U> 缺少有效设备句柄，无法清除请求。 */
    return false;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 仅清零影子副本的 bit4 (TUNE)，保留当前 CHAN/BAND/SPACE */
  dev->reg03_shadow &= (uint16_t)(~RDA_R03_TUNE);
  /* <U> 写回 Reg 0x03 */
  return RDA_WriteReg(dev, 0x03U, dev->reg03_shadow);
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：RDA5807_SetMute
 * 功能：通过控制 Reg 0x02 的 DMUTE 位切换静音 / 恢复发声
 * ============================================================================ */
/* <U> 根据 mute 参数控制芯片静音状态。 */
bool RDA5807_SetMute(RDA5807_HandleTypeDef *dev, bool mute) {
  /* <U> 句柄检查 */
  if (dev == NULL || dev->hi2c == NULL) {
    /* <U> 句柄无效，无法修改静音寄存器。 */
    return false;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 更新句柄中的静音状态记录 */
  dev->muted = mute;
  /* <U> 需要静音 */
  if (mute) {
    /* DMUTE 为 1 时解除静音，为 0 时静音。掩码取反后做按位与，只清这一位。 */
    /* <U> 清零 DMUTE 位以关闭音频输出 */
    dev->reg02_shadow &= (uint16_t)(~RDA_R02_DMUTE);
  /* <U> 需要取消静音 */
  } else {
    /* <U> 置位 DMUTE 位以恢复音频输出 */
    dev->reg02_shadow |= RDA_R02_DMUTE;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 回写 Reg 0x02 使静音状态立即生效 */
  return RDA_WriteReg(dev, 0x02U, dev->reg02_shadow);
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：RDA5807_StartSeek / RDA5807_StopSeek
 * 功能：启动或中止芯片硬件自动搜台
 * 参数：seek_up - true 向上搜台，false 向下搜台；
 *       stop_at_limit - true 到频段边界停下，false 到边界回绕循环
 * ============================================================================ */
/* SEEKUP 选择方向，SKMODE 决定是否在频段边界停止，最后设置 SEEK 请求。 */
/* <U> 启动硬件搜台，seek_up 决定搜索方向。 */
bool RDA5807_StartSeek(RDA5807_HandleTypeDef *dev, bool seek_up,
                       /* <U> stop_at_limit 决定到达频段边界后是否停止。 */
                       bool stop_at_limit) {
  /* <U> 句柄检查 */
  if (dev == NULL || dev->hi2c == NULL) {
    /* <U> 设备未绑定可用的 I²C 总线。 */
    return false;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 先在寄存器影子值中清除旧的搜台控制位。 */
  dev->reg02_shadow &=
      /* <U> 先清零方向、边界模式和搜台启动位 */
      (uint16_t)(~(RDA_R02_SEEKUP | RDA_R02_SKMODE | RDA_R02_SEEK));
  /* <U> 若指定向上搜台 */
  if (seek_up) {
    /* <U> 置位 SEEKUP */
    dev->reg02_shadow |= RDA_R02_SEEKUP;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 若指定到达频段端点即停止 */
  if (stop_at_limit) {
    /* <U> 置位 SKMODE */
    dev->reg02_shadow |= RDA_R02_SKMODE;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 置位 SEEK 启动硬件自动搜台 */
  dev->reg02_shadow |= RDA_R02_SEEK;
  /* <U> 写入 Reg 0x02 */
  return RDA_WriteReg(dev, 0x02U, dev->reg02_shadow);
/* <U> 函数执行到此结束。 */
}

/* <U> 终止芯片正在执行的硬件搜索。 */
bool RDA5807_StopSeek(RDA5807_HandleTypeDef *dev) {
  /* <U> 句柄检查 */
  if (dev == NULL || dev->hi2c == NULL) {
    /* <U> 缺少有效句柄，返回停止失败。 */
    return false;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 清除 SEEK 位 */
  dev->reg02_shadow &= (uint16_t)(~RDA_R02_SEEK);
  /* <U> 写入 Reg 0x02 中止硬件搜台 */
  return RDA_WriteReg(dev, 0x02U, dev->reg02_shadow);
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：RDA5807_UpdateStatus
 * 功能：一次连续读取 Reg 0x0A 与 Reg 0x0B（共 4 字节），解析并刷新句柄中的
 *       RDS 就绪/同步、调谐完成、立体声、实际频点、RSSI 信号强度、有效台标志
 *       以及 Block A/B 误码等级。
 * ============================================================================ */
/* 读取 0x0A 和 0x0B。应用层用这些状态判断搜台完成，并显示接收质量。 */
/* <U> 读回硬件状态，更新当前频率、立体声和信号强度。 */
bool RDA5807_UpdateStatus(RDA5807_HandleTypeDef *dev) {
  /* <U> 句柄检查 */
  if (dev == NULL || dev->hi2c == NULL) {
    /* <U> 句柄无效，不能读取状态寄存器。 */
    return false;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 接收 0x0A(2B) + 0x0B(2B) 共 4 字节 */
  uint8_t buf[4] = {0};
  /* <U> 从 Reg 0x0A 起连读 4 字节 */
  if (HAL_I2C_Mem_Read(dev->hi2c, (uint16_t)(RDA_ADDR_INDEXED_7B << 1U), 0x0AU,
                       /* <U> 寄存器地址占一个字节，本次接收四个字节。 */
                       I2C_MEMADD_SIZE_8BIT, buf, 4U,
                       /* <U> 通信失败处理 */
                       RDA_I2C_TIMEOUT_MS) != HAL_OK) {
    /* <U> 标记芯片离线 */
    dev->online = false;
    /* <U> 总线读取失败，不能解析本次状态。 */
    return false;
  /* <U> 结束当前代码块。 */
  }

  /* <U> 大端拼合 Reg 0x0A */
  uint16_t reg0a = (uint16_t)(((uint16_t)buf[0] << 8U) | buf[1]);
  /* <U> 大端拼合 Reg 0x0B */
  uint16_t reg0b = (uint16_t)(((uint16_t)buf[2] << 8U) | buf[3]);

  /* <U> 保存 0x0A 原始值供调试 */
  dev->reg0a_raw = reg0a;
  /* <U> 保存 0x0B 原始值供调试 */
  dev->reg0b_raw = reg0b;
  /* <U> 解析 bit15：RDS 新组就绪标志 */
  dev->rds_ready = ((reg0a & RDA_R0A_RDSR) != 0U);
  /* <U> 解析 bit14：Seek/Tune 完成标志 */
  dev->stc = ((reg0a & RDA_R0A_STC) != 0U);
  /* <U> 解析 bit13：搜台失败/到边界标志 */
  dev->seek_fail = ((reg0a & RDA_R0A_SF) != 0U);
  /* <U> 解析 bit12：RDS 同步锁定标志 */
  dev->rds_sync = ((reg0a & RDA_R0A_RDSS) != 0U);
  /* <U> 解析 bit11：RBDS Block E 标志 */
  dev->blk_e = ((reg0a & RDA_R0A_BLK_E) != 0U);
  /* <U> 解析 bit10：立体声锁定标志 */
  dev->stereo = ((reg0a & RDA_R0A_ST) != 0U);

  /* set_freq 记录写入的目标，read_freq 则根据芯片返回的频道编号回算。 */
  /* <U> 提取 0x0A[9:0] 实际频道编号 READCHAN */
  uint16_t read_chan = (uint16_t)(reg0a & RDA_R0A_CHAN_MASK);
  /* <U> 将芯片读回的频道号换算为以 10 kHz 为单位的频率。 */
  dev->read_freq_10khz =
      /* <U> 换算为 10kHz 单位的实际频率 */
      (uint16_t)(RDA_FREQ_MIN_10KHZ + read_chan * RDA_FREQ_STEP_10KHZ);

  /* <U> 提取 0x0B[15:9] 7 位信号强度 RSSI (0..127) */
  dev->rssi = (uint8_t)(reg0b >> 9U);
  /* <U> 提取 0x0B[8] 有效电台载波标志 FM_TRUE */
  dev->fm_true = ((reg0b & RDA_R0B_FM_TRUE) != 0U);
  /* <U> 提取 0x0B[3:2] Block A 误码等级 (0..3) */
  dev->bler_a = (uint8_t)((reg0b >> 2U) & 0x03U);
  /* <U> 提取 0x0B[1:0] Block B 误码等级 (0..3) */
  dev->bler_b = (uint8_t)(reg0b & 0x03U);
  /* <U> 状态刷新成功，确认芯片在线 */
  dev->online = true;
  /* <U> 状态寄存器读取和解析完成。 */
  return true;
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：RDA5807_ReadRdsBlocks
 * 功能：从 Reg 0x0C 起连续读取 5 个 16 位寄存器（0x0C~0x10，共 10 字节），
 *       提取 RDS Block A/B/C/D 数据块及 Reg 0x10 中的 Block C/D 误码等级。
 * ============================================================================ */
/* <U> 读出 RDS 的 A、B、C、D 四个数据块。 */
bool RDA5807_ReadRdsBlocks(RDA5807_HandleTypeDef *dev, uint16_t blocks[4],
                           /* <U> 两个输出指针用于返回 C 块和 D 块的误码等级。 */
                           uint8_t *out_bler_c, uint8_t *out_bler_d) {
  /* <U> 参数空指针保护 */
  if (dev == NULL || dev->hi2c == NULL || blocks == NULL) {
    /* <U> 输入参数无效，无法接收本组 RDS 数据。 */
    return false;
  /* <U> 结束当前代码块。 */
  }
  /* 连读 0x0C..0x10 共 5 个寄存器(10字节)，其中 0x10 高4位包含 BLERC[15:14] 与
   * BLERD[13:12] */
  /* <U> 10 字节连读缓冲区 */
  uint8_t buf[10] = {0};
  /* <U> 从 Reg 0x0C 起连读 10 字节 */
  if (HAL_I2C_Mem_Read(dev->hi2c, (uint16_t)(RDA_ADDR_INDEXED_7B << 1U), 0x0CU,
                       /* <U> 从八位寄存器地址开始，连续读十个字节。 */
                       I2C_MEMADD_SIZE_8BIT, buf, 10U,
                       /* <U> 若总线通信失败 */
                       RDA_I2C_TIMEOUT_MS) != HAL_OK) {
    /* <U> 读取不完整，丢弃这一组数据。 */
    return false;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 循环拼合前 8 字节为 4 个 16 位 RDS 数据块 */
  for (uint8_t i = 0U; i < 4U; i++) {
    /* <U> blocks[0..3] 对应 Block A..D */
    blocks[i] = (uint16_t)(((uint16_t)buf[i * 2U] << 8U) | buf[i * 2U + 1U]);
  /* <U> 结束本轮循环体。 */
  }
  /* 前 8 字节是 A/B/C/D，最后 2 字节用于提取 C/D 块的误码等级。 */
  /* <U> 大端拼合 Reg 0x10 */
  uint16_t reg10 = (uint16_t)(((uint16_t)buf[8] << 8U) | buf[9]);
  /* <U> 若调用方需要 Block C 误码等级 */
  if (out_bler_c != NULL) {
    /* <U> 提取 0x10[15:14] BLERC */
    *out_bler_c = (uint8_t)((reg10 >> 14U) & 0x03U);
  /* <U> 结束当前代码块。 */
  }
  /* <U> 若调用方需要 Block D 误码等级 */
  if (out_bler_d != NULL) {
    /* <U> 提取 0x10[13:12] BLERD */
    *out_bler_d = (uint8_t)((reg10 >> 12U) & 0x03U);
  /* <U> 结束当前代码块。 */
  }
  /* <U> 读取完成 */
  return true;
/* <U> 函数执行到此结束。 */
}
