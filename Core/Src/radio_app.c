/* 应用层。把用户输入、收音芯片状态、RDS 解码结果组合成三种界面。 */
#include "radio_app.h"
#include <stdio.h>
#include <string.h>

#define RDS_POLL_PERIOD_MS 25U

/* 界面模式：频率主界面 / 收藏夹选台界面 / 自动扫频界面 */
typedef enum { UI_MODE_FREQ = 0, UI_MODE_FAV_LIST, UI_MODE_SCANNING } UiMode_t;

/* 内部扫频子状态 */
typedef enum {
  SCAN_PHASE_IDLE = 0,
  SCAN_PHASE_TUNE_WAIT, /* 显式调谐到新起点并等待稳定 */
  SCAN_PHASE_SEEKING    /* 硬件向上搜台中，实时监控 STC 与跨 108MHz 回绕 */
} ScanPhase_t;

static OLED_HandleTypeDef s_oled;
static RDA5807_HandleTypeDef s_radio;
static RDS_Decoder_t s_rds;
static UART_HandleTypeDef *s_huart = NULL;

static UiMode_t s_ui_mode = UI_MODE_FREQ;

/* 统一收藏夹（手动按 SW2 收藏，或按 SW4 扫频完成后自动覆盖存入） */
/* 收藏夹保存在 RAM 中，断电后不保存。光标索引与正在播放的频率分别维护。 */
static uint16_t s_fav_freqs[RADIO_MAX_FAVORITES];
static uint8_t s_fav_count = 0U;
static uint8_t s_fav_cursor = 0U; /* 收藏夹界面中的高亮选中行索引 */

/* 扫频临时缓冲（扫频结束后一次性清空收藏夹并拷入） */
static uint16_t s_scan_buf[RADIO_MAX_FAVORITES];
static uint8_t s_scan_found = 0U;
static ScanPhase_t s_scan_phase = SCAN_PHASE_IDLE;
static uint32_t s_scan_ms = 0U;
static uint16_t s_last_seek_origin = RDA_FREQ_MIN_10KHZ;
static uint16_t s_scan_max_freq = RDA_FREQ_MIN_10KHZ;
static uint16_t s_pre_scan_freq = 9770U;

/* RDS 与底部提示条状态 */
static bool s_prev_rdsr = false;
static uint32_t s_last_rds_poll_ms = 0U;

static char s_badge_msg[12] = "";
static uint32_t s_badge_until_ms = 0U;

/* 画面相关数据改变时置位，主循环在刷新间隔到达后统一重画。 */
static bool s_ui_dirty = true;
static uint32_t s_last_ui_ms = 0U;

static void App_Log(const char *msg) {
  if (s_huart != NULL && msg != NULL) {
    HAL_UART_Transmit(s_huart, (const uint8_t *)msg, (uint16_t)strlen(msg),
                      100U);
  }
}

static void Show_Badge(const char *msg, uint32_t now_ms, uint32_t duration_ms) {
  snprintf(s_badge_msg, sizeof(s_badge_msg), "%s", msg);
  s_badge_until_ms = now_ms + duration_ms;
  s_ui_dirty = true;
}

/* 统一处理应用主动换台。重新开始 RDS 确认，并安排一次屏幕刷新。 */
static void Tune_ToFrequency(uint16_t freq_10khz) {
  RDA5807_SetFrequency(&s_radio, freq_10khz);
  RDS_Reset(&s_rds);
  s_prev_rdsr = false;
  s_ui_dirty = true;
}

static int8_t Find_InFavorites(uint16_t freq) {
  for (uint8_t i = 0U; i < s_fav_count; i++) {
    if (s_fav_freqs[i] == freq) {
      return (int8_t)i;
    }
  }
  return -1;
}

static void Add_ScanHit(uint16_t freq) {
  if (freq < RDA_FREQ_MIN_10KHZ || freq > RDA_FREQ_MAX_10KHZ) {
    return;
  }
  for (uint8_t i = 0U; i < s_scan_found; i++) {
    if (s_scan_buf[i] == freq) {
      return;
    }
  }
  if (s_scan_found < RADIO_MAX_FAVORITES) {
    s_scan_buf[s_scan_found++] = freq;
  }
}

/* ==================== 业务操作：收藏与扫频 ==================== */

static void Action_SaveFavorite(uint32_t now_ms) {
  uint16_t cur = s_radio.set_freq_10khz;
  int8_t idx = Find_InFavorites(cur);

  if (idx >= 0) {
    s_fav_cursor = (uint8_t)idx;
    Show_Badge("SAVED", now_ms, 1000U);
    return;
  }

  /* 例：已有 3 台，新频率写到下标 3。写完才把数量加到 4，光标停在新台。 */
  if (s_fav_count < RADIO_MAX_FAVORITES) {
    s_fav_cursor = s_fav_count;
    s_fav_freqs[s_fav_count++] = cur;
    Show_Badge("SAVED!", now_ms, 1000U);
  } else {
    Show_Badge("FULL!", now_ms, 1000U);
  }
}

static void Start_ScanMode(uint32_t now_ms) {
  /* 记住扫频前的频道，结果先写临时表。取消时可继续听原频道并使用旧收藏。 */
  s_pre_scan_freq = s_radio.set_freq_10khz;
  s_scan_found = 0U;
  s_last_seek_origin = RDA_FREQ_MIN_10KHZ;
  s_scan_max_freq = RDA_FREQ_MIN_10KHZ;
  RDS_Reset(&s_rds);

  /* 先静音以减少跳频杂音，再调到频段下限开始扫描。 */
  RDA5807_SetMute(&s_radio, true);
  RDA5807_SetFrequency(&s_radio, RDA_FREQ_MIN_10KHZ);

  s_ui_mode = UI_MODE_SCANNING;
  s_scan_phase = SCAN_PHASE_TUNE_WAIT;
  s_scan_ms = now_ms;
  s_ui_dirty = true;
  App_Log("[SCAN] Start 76.00..108.00 MHz\r\n");
}

/* 取消时恢复原频率、保留旧收藏。正常结束时用搜台结果替换收藏。 */
static void Finish_ScanMode(uint32_t now_ms, bool aborted) {
  RDA5807_StopSeek(&s_radio);
  s_scan_phase = SCAN_PHASE_IDLE;

  if (aborted) {
    /* 用户中途取消扫频：保留原收藏夹，回到主界面 */
    Tune_ToFrequency(s_pre_scan_freq);
    RDA5807_SetMute(&s_radio, false);
    s_ui_mode = UI_MODE_FREQ;
    Show_Badge("STOPPED", now_ms, 1000U);
    return;
  }

  /* 扫频正常结束：清空收藏夹，并将扫描到的有效台全部存入收藏夹 */
  /* 收藏只读取前 s_fav_count 项。若搜到 0 台，列表会变空，随后会恢复原频率。 */
  s_fav_count = s_scan_found;
  s_fav_cursor = 0U;
  for (uint8_t i = 0U; i < s_scan_found; i++) {
    s_fav_freqs[i] = s_scan_buf[i];
  }

  if (s_fav_count > 0U) {
    Tune_ToFrequency(s_fav_freqs[0]);
    RDA5807_SetMute(&s_radio, false);
    /* 自动打开收藏夹界面直观展示扫到的有效台列表，可直接旋钮选台按确认收听 */
    s_ui_mode = UI_MODE_FAV_LIST;
  } else {
    Tune_ToFrequency(s_pre_scan_freq);
    RDA5807_SetMute(&s_radio, false);
    s_ui_mode = UI_MODE_FREQ;
    Show_Badge("0 FOUND", now_ms, 1200U);
  }
  s_ui_dirty = true;
}

/* 每轮只推进当前阶段。先等待调谐稳定，再启动并轮询芯片的硬件搜台。 */
static void Step_ScanMachine(uint32_t now_ms) {
  static uint32_t s_last_poll_ms = 0U;

  switch (s_scan_phase) {
  case SCAN_PHASE_IDLE:
    break;

  /* 阶段一：给调谐留出 65 ms。没到时间就回到主循环，仍可读取取消按键。 */
  case SCAN_PHASE_TUNE_WAIT:
    if ((now_ms - s_scan_ms) >= 65U) {
      RDA5807_UpdateStatus(&s_radio);
      /* 若新推进的起点本身恰好也是有效台（且与上一个台间隔 >=
       * 0.20MHz），同样收入 */
      if (s_radio.fm_true &&
          (s_scan_found == 0U ||
           s_last_seek_origin >=
               (uint16_t)(s_scan_buf[s_scan_found - 1U] + 20U))) {
        Add_ScanHit(s_last_seek_origin);
      }

      if (s_last_seek_origin >= RDA_FREQ_MAX_10KHZ ||
          s_scan_found >= RADIO_MAX_FAVORITES) {
        Finish_ScanMode(now_ms, false);
        break;
      }

      s_scan_max_freq = s_last_seek_origin;
      /* 先清除 0x03 的 TUNE 位使 STC 彻底归零，再启动硬件向上连续搜索 */
      RDA5807_ClearTune(&s_radio);
      RDA5807_StartSeek(&s_radio, true, false);
      s_scan_phase = SCAN_PHASE_SEEKING;
      s_scan_ms = now_ms;
      s_last_poll_ms = now_ms;
      s_ui_dirty = true;
    }
    break;

  /* 阶段二：启动硬件搜台后至少等 40 ms 才读状态，之后两次读取至少隔 25 ms。 */
  case SCAN_PHASE_SEEKING:
    if ((now_ms - s_scan_ms) >= 40U && (now_ms - s_last_poll_ms) >= 25U) {
      s_last_poll_ms = now_ms;
      if (!RDA5807_UpdateStatus(&s_radio)) {
        break;
      }

      uint16_t cf = s_radio.read_freq_10khz;
      s_ui_dirty = true;

      /* 检测频率跨过 108.00 MHz 回绕到 76.xx MHz：说明全频段已完整扫完 */
      if ((cf + 200U) < s_scan_max_freq || cf < s_last_seek_origin) {
        Finish_ScanMode(now_ms, false);
        break;
      }
      if (cf > s_scan_max_freq) {
        s_scan_max_freq = cf;
      }

      /* STC
       * 表示芯片操作完成。成功读到状态后，也会检查本轮搜索是否已等了至少 3.5
       * 秒。 */
      if (s_radio.stc || (now_ms - s_scan_ms) >= 3500U) {
        /* 务必在调用 StopSeek 清零 SEEK 位之前先保存状态标志与锁定频点 */
        bool sf = s_radio.seek_fail;
        bool is_true = s_radio.fm_true;

        RDA5807_StopSeek(&s_radio);

        if (sf) {
          Finish_ScanMode(now_ms, false);
          break;
        }

        if (is_true) {
          Add_ScanHit(cf);
        }

        if (cf >= RDA_FREQ_MAX_10KHZ || s_scan_found >= RADIO_MAX_FAVORITES) {
          Finish_ScanMode(now_ms, false);
          break;
        }

        /* 显式向后推进 0.10 MHz（若刚锁台则跨过边带推进 0.20 MHz
         * 防重锁同一台），同步更新 0x03 寄存器 CHAN */
        /* 频率单位是 10 kHz，所以 +10 对应 0.10 MHz，+20 对应 0.20 MHz。 */
        uint16_t step_inc = is_true ? 20U : 10U;
        uint16_t base_f = (cf > s_last_seek_origin) ? cf : s_last_seek_origin;
        uint16_t next_f = (uint16_t)(base_f + step_inc);

        if (next_f > RDA_FREQ_MAX_10KHZ) {
          Finish_ScanMode(now_ms, false);
        }
        else if (RDA5807_SetFrequency(&s_radio, next_f) ||
                 RDA5807_SetFrequency(&s_radio, next_f)) {
          s_last_seek_origin = next_f;
          s_scan_phase = SCAN_PHASE_TUNE_WAIT;
          s_scan_ms = now_ms;
        }
        else {
          Finish_ScanMode(now_ms, false);
        }
      }
    }
    break;
  }
}

/* ==================== RDS 轮询 ==================== */

static void Poll_RadioStatusAndRds(uint32_t now_ms) {
  static uint32_t s_last_sig_ui_ms = 0U;
  bool prev_stereo = s_radio.stereo;
  bool prev_true = s_radio.fm_true;

  if (!RDA5807_UpdateStatus(&s_radio)) {
    return;
  }

  /* 立体声或锁台状态变化时请求重画。状态不变时也每秒更新一次信号条。 */
  if (s_radio.stereo != prev_stereo || s_radio.fm_true != prev_true ||
      (now_ms - s_last_sig_ui_ms) >= 1000U) {
    s_last_sig_ui_ms = now_ms;
    if (s_ui_mode == UI_MODE_FREQ) {
      s_ui_dirty = true;
    }
  }

  /* 在就绪标志由低变高时读组，避免标志持续为高时重复处理。 */
  if (s_radio.rds_ready && !s_prev_rdsr) {
    uint16_t blocks[4];
    uint8_t bler_c = 3U;
    uint8_t bler_d = 3U;
    if (RDA5807_ReadRdsBlocks(&s_radio, blocks, &bler_c, &bler_d)) {
      if (RDS_ProcessGroup(&s_rds, blocks, s_radio.rds_sync, s_radio.blk_e,
                           s_radio.bler_a, s_radio.bler_b, bler_c, bler_d)) {
        s_ui_dirty = true;
      }
    }
  }
  s_prev_rdsr = s_radio.rds_ready;
}

/* ==================== 极简三页面 UI 绘制 ==================== */

static void Draw_SignalBars(uint8_t rssi) {
  /* 四格共用底边，达到对应 RSSI 阈值时填满该格。 */
  static const uint8_t thresholds[] = {15U, 30U, 45U, 60U};
  for (uint8_t i = 0U; i < sizeof(thresholds); i++) {
    uint8_t x = (uint8_t)(104U + i * 6U);
    uint8_t h = (uint8_t)(3U + i * 2U);
    uint8_t y = (uint8_t)(11U - h);
    if (rssi >= thresholds[i]) {
      OLED_FillRect(x, y, 4U, h, 1U);
    } else {
      OLED_DrawRect(x, y, 4U, h, 1U);
    }
  }
}

/* 1. 频率主界面 */
static void Render_FreqMode(uint32_t now_ms) {
  char buf[24];

  OLED_Clear();

  OLED_DrawString(4U, 3U,
                  Find_InFavorites(s_radio.set_freq_10khz) >= 0 ? "FM *" : "FM",
                  1U, 1U);
  OLED_DrawString(86U, 3U, s_radio.stereo ? "ST" : "MO", 1U, 1U);
  Draw_SignalBars(s_radio.rssi);
  OLED_DrawHLine(4U, 13U, 120U, 1U);

  snprintf(buf, sizeof(buf), "%02u.%02u MHz",
           (unsigned int)(s_radio.set_freq_10khz / 100U),
           (unsigned int)(s_radio.set_freq_10khz % 100U));
  /* 每个大字宽 6×2 像素，把屏幕剩余宽度平分到两侧。频率整数和小数来自除以 100
   * 的商与余数。 */
  uint8_t freq_width = (uint8_t)(strlen(buf) * 12U);
  OLED_DrawString((uint8_t)((OLED_WIDTH - freq_width) / 2U), 17U, buf, 2U, 1U);
  OLED_DrawHLine(4U, 35U, 120U, 1U);

  if (s_rds.has_rds) {
    snprintf(buf, sizeof(buf), "PS: %.8s",
             s_rds.ps_ready ? s_rds.ps : "Syncing.");
    OLED_DrawString(4U, 39U, buf, 1U, 1U);

    snprintf(buf, sizeof(buf), "PTY:%.8s", RDS_GetPtyName(s_rds.pty));
    OLED_DrawString(4U, 48U, buf, 1U, 1U);
    snprintf(buf, sizeof(buf), "PI:%04X", (unsigned int)s_rds.pi);
    OLED_DrawString(82U, 48U, buf, 1U, 1U);
  } else {
    OLED_DrawString(4U, 39U, "PS: No RDS Signal", 1U, 1U);
    OLED_DrawString(4U, 48U, "PTY:--", 1U, 1U);
    OLED_DrawString(82U, 48U, "PI:----", 1U, 1U);
  }

  if (s_badge_msg[0] != '\0' && (int32_t)(s_badge_until_ms - now_ms) > 0) {
    OLED_FillRect(0U, 56U, OLED_WIDTH, 8U, 1U);
    OLED_DrawString(4U, 56U, s_badge_msg, 1U, 0U);
  } else {
    s_badge_msg[0] = '\0';
  }

  OLED_Update(&s_oled);
}

/* 2. 收藏夹选台界面（每屏 3 行整条反白高亮列表） */
static void Render_FavListMode(void) {
  char buf[24];

  OLED_Clear();

  OLED_DrawString(2U, 2U, "FAVORITES", 1U, 1U);
  if (s_fav_count > 0U) {
    snprintf(buf, sizeof(buf), "%02u/%02u", (unsigned int)(s_fav_cursor + 1U),
             (unsigned int)s_fav_count);
    OLED_DrawString(96U, 2U, buf, 1U, 1U);
  }
  OLED_DrawHLine(0U, 12U, OLED_WIDTH, 1U);

  if (s_fav_count == 0U) {
    OLED_DrawString(34U, 28U, "Empty List", 1U, 1U);
    OLED_DrawString(16U, 42U, "SW2:Save SW4:Scan", 1U, 1U);
    OLED_Update(&s_oled);
    return;
  }

  /* 3 行滚动视窗，使光标始终居中跟随 */
  uint8_t start_idx = 0U;
  if (s_fav_count > 3U) {
    if (s_fav_cursor >= 1U) {
      start_idx = (uint8_t)(s_fav_cursor - 1U);
    }
    if (start_idx + 3U > s_fav_count) {
      start_idx = (uint8_t)(s_fav_count - 3U);
    }
  }

  for (uint8_t row = 0U; row < 3U; row++) {
    uint8_t idx = (uint8_t)(start_idx + row);
    if (idx >= s_fav_count) {
      break;
    }
    uint16_t f = s_fav_freqs[idx];
    bool selected = (idx == s_fav_cursor);
    bool playing = (f == s_radio.set_freq_10khz);
    uint8_t ry = (uint8_t)(16U + row * 16U);

    if (selected) {
      OLED_FillRect(0U, (uint8_t)(ry - 2U), OLED_WIDTH, 12U, 1U);
    }

    snprintf(buf, sizeof(buf), " %02u   %02u.%02u MHz %c",
             (unsigned int)(idx + 1U), (unsigned int)(f / 100U),
             (unsigned int)(f % 100U), playing ? '*' : ' ');
    OLED_DrawString(4U, ry, buf, 1U, selected ? 0U : 1U);
  }

  OLED_Update(&s_oled);
}

/* 3. 自动扫频界面（极简进度视图） */
static void Render_ScanMode(void) {
  char buf[24];

  OLED_Clear();

  OLED_DrawString(2U, 2U, "SCANNING...", 1U, 1U);
  snprintf(buf, sizeof(buf), "Found:%u", (unsigned int)s_scan_found);
  uint8_t rx = (uint8_t)(126U - strlen(buf) * 6U);
  OLED_DrawString(rx, 2U, buf, 1U, 1U);
  OLED_DrawHLine(0U, 12U, OLED_WIDTH, 1U);

  uint16_t cf = s_radio.read_freq_10khz;
  if (cf < RDA_FREQ_MIN_10KHZ)
    cf = RDA_FREQ_MIN_10KHZ;
  if (cf > RDA_FREQ_MAX_10KHZ)
    cf = RDA_FREQ_MAX_10KHZ;

  snprintf(buf, sizeof(buf), "%02u.%02u MHz", (unsigned int)(cf / 100U),
           (unsigned int)(cf % 100U));
  uint8_t fw = (uint8_t)(strlen(buf) * 12U);
  OLED_DrawString((uint8_t)((OLED_WIDTH - fw) / 2U), 22U, buf, 2U, 1U);

  /* 底部居中细长进度条 */
  OLED_DrawRect(8U, 48U, 112U, 8U, 1U);
  uint8_t fill_w = (uint8_t)((uint32_t)(cf - RDA_FREQ_MIN_10KHZ) * 108U /
                             (RDA_FREQ_MAX_10KHZ - RDA_FREQ_MIN_10KHZ));
  if (fill_w > 0U) {
    OLED_FillRect(10U, 50U, fill_w, 4U, 1U);
  }

  OLED_Update(&s_oled);
}

static void Render_UI(uint32_t now_ms) {
  if (s_ui_mode == UI_MODE_SCANNING) {
    Render_ScanMode();
  } else if (s_ui_mode == UI_MODE_FAV_LIST) {
    Render_FavListMode();
  } else {
    Render_FreqMode(now_ms);
  }
}

/* ==================== 对外初始化与主任务循环 ==================== */

void RadioApp_Init(I2C_HandleTypeDef *hi2c_radio, I2C_HandleTypeDef *hi2c_oled,
                   TIM_HandleTypeDef *htim_enc, UART_HandleTypeDef *huart_log) {
  s_huart = huart_log;
  HAL_Delay(100);

  /* 初始化模块前分别检查两条 I2C 总线，处理重启后可能残留的 BUSY 状态。 */
  OLED_BusRecover(hi2c_radio, GPIOB, GPIO_PIN_6, GPIOB, GPIO_PIN_7);
  OLED_BusRecover(hi2c_oled, GPIOB, GPIO_PIN_10, GPIOB, GPIO_PIN_11);

  RDS_Reset(&s_rds);
  OLED_Init(&s_oled, hi2c_oled, OLED_DEFAULT_COL_OFFSET);
  Input_Init(htim_enc);

  /* 开机直接进入频率模式，默认 97.70 MHz */
  s_ui_mode = UI_MODE_FREQ;
  RDA5807_Init(&s_radio, hi2c_radio, 9770U);

  s_last_rds_poll_ms = HAL_GetTick();
  s_ui_dirty = true;
}

void RadioApp_Task(void) {
  uint32_t now = HAL_GetTick();

  /* 1. 扫频推进 */
  if (s_ui_mode == UI_MODE_SCANNING) {
    Step_ScanMachine(now);
  }

  /* 2. 旋钮编码器处理：频率模式下调频，收藏夹模式下移动选台光标 */
  int16_t detents = Input_PollEncoderDetent(now);
  if (detents != 0) {
    if (s_ui_mode == UI_MODE_FREQ) {
      /* 旋钮每步调 0.10 MHz。例：从 97.70 正转两步，目标为 97.90 MHz。 */
      int32_t next_f = (int32_t)s_radio.set_freq_10khz +
                       (int32_t)detents * (int32_t)RDA_FREQ_STEP_10KHZ;
      /* 频段两端回绕，允许一次旋转跨过多个频道。 */
      /* 回绕长度多加一个步进，因为两端都算有效频点。108.00
       * 再往上一步会回到 76.00。 */
      while (next_f > (int32_t)RDA_FREQ_MAX_10KHZ) {
        next_f -= (int32_t)(RDA_FREQ_MAX_10KHZ - RDA_FREQ_MIN_10KHZ +
                            RDA_FREQ_STEP_10KHZ);
      }
      while (next_f < (int32_t)RDA_FREQ_MIN_10KHZ) {
        next_f += (int32_t)(RDA_FREQ_MAX_10KHZ - RDA_FREQ_MIN_10KHZ +
                            RDA_FREQ_STEP_10KHZ);
      }
      Tune_ToFrequency((uint16_t)next_f);
    } else if (s_ui_mode == UI_MODE_FAV_LIST && s_fav_count > 0U) {
      /* 收藏光标也会回绕，从第一项往上一步会选中最后一项。 */
      int32_t next_idx = (int32_t)s_fav_cursor + (int32_t)detents;
      while (next_idx < 0) {
        next_idx += (int32_t)s_fav_count;
      }
      next_idx %= (int32_t)s_fav_count;
      s_fav_cursor = (uint8_t)next_idx;
      s_ui_dirty = true;
    }
  }

  /* 3. 按键处理（全部采用单按触发，直观无记忆负担） */
  KeyEvent_t kev;
  while (Input_PollKeys(now, &kev)) {
    /* 输入层也报告松开和长按，本应用用消抖确认的按下事件执行操作。 */
    if (kev.type != KEY_EVT_PRESS) {
      continue;
    }

    if (s_ui_mode == UI_MODE_SCANNING) {
      /* 扫频途中再按 SW4 可取消扫频返回主界面 */
      if (kev.id == KEY_ID_SCAN) {
        Finish_ScanMode(now, true);
      }
      continue;
    }

    if (kev.id == KEY_ID_COLLECT) {
      /* 按键 2 (SW2)：单按收藏当前频率（若在收藏夹中按 SW2 切回频率模式并收藏）
       */
      s_ui_mode = UI_MODE_FREQ;
      Action_SaveFavorite(now);
    } else if (kev.id == KEY_ID_FAVORITES) {
      /* 按键 3 (SW3)：进入收藏夹（若已在收藏夹中再按 SW3 则返回频率主界面） */
      if (s_ui_mode == UI_MODE_FAV_LIST) {
        s_ui_mode = UI_MODE_FREQ;
      } else {
        int8_t cur_in_fav = Find_InFavorites(s_radio.set_freq_10khz);
        if (cur_in_fav >= 0) {
          s_fav_cursor = (uint8_t)cur_in_fav;
        } else if (s_fav_cursor >= s_fav_count) {
          s_fav_cursor = 0U;
        }
        s_ui_mode = UI_MODE_FAV_LIST;
      }
      s_ui_dirty = true;
    } else if (kev.id == KEY_ID_ENC) {
      /* 编码器按键：在收藏夹中按下即收听所选电台并返回频率主界面 */
      if (s_ui_mode == UI_MODE_FAV_LIST) {
        if (s_fav_count > 0U) {
          Tune_ToFrequency(s_fav_freqs[s_fav_cursor]);
        }
        s_ui_mode = UI_MODE_FREQ;
        s_ui_dirty = true;
      }
    } else if (kev.id == KEY_ID_SCAN) {
      /* 按键 4 (SW4)：进入全频段自动扫频 */
      Start_ScanMode(now);
    }
  }

  /* 4. 后台 25ms 轮询信号与 RDS */
  if (s_ui_mode != UI_MODE_SCANNING &&
      (now - s_last_rds_poll_ms) >= RDS_POLL_PERIOD_MS) {
    s_last_rds_poll_ms = now;
    Poll_RadioStatusAndRds(now);

    if (s_badge_msg[0] != '\0' && (int32_t)(now - s_badge_until_ms) >= 0) {
      s_badge_msg[0] = '\0';
      s_ui_dirty = true;
    }
  }

  /* 刷新最短间隔是 50 ms。合并多次画面变化，减少 OLED 占用 I2C 的时间。 */
    /* 5. 刷新屏幕（若 OLED 离线，则每秒尝试一次 I2C2 总线恢复与重连） */
    if (!s_oled.online) {
      if (s_oled.hi2c != NULL && (now - s_last_ui_ms) >= 1000U) {
        s_last_ui_ms = now;
        OLED_BusRecover(s_oled.hi2c, GPIOB, GPIO_PIN_10, GPIOB, GPIO_PIN_11);
        if (OLED_Init(&s_oled, s_oled.hi2c, OLED_DEFAULT_COL_OFFSET)) {
          s_ui_dirty = false;
          Render_UI(now);
        }
      }
    } else if (s_ui_dirty && (now - s_last_ui_ms) >= 50U) {
      s_last_ui_ms = now;
      s_ui_dirty = false;
      Render_UI(now);
    }
  }
