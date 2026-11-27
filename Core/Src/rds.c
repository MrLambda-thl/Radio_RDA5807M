/* RDS 解码层。接收驱动读出的 A/B/C/D 四个数据块，并保留跨组的拼接状态。 */
#include "rds.h"
#include <string.h>

static const char *const s_pty_names[32] = {
    "None",     "News",    "Affairs",  "Info",    "Sport",   "Educate",
    "Drama",    "Culture", "Science",  "Varied",  "Pop M",   "Rock M",
    "Easy M",   "Light M", "Classics", "Other M", "Weather", "Finance",
    "Children", "Social",  "Religion", "PhoneIn", "Travel",  "Leisure",
    "Jazz",     "Country", "Nation M", "Oldies",  "Folk M",  "Document",
    "TEST",     "ALARM!"};

/* 严格校验电台呼号字符（仅接受标准字母、数字及常见电台连接符，拒绝怪异噪声符号）
 */
static bool Is_CleanStationChar(uint8_t c) {
  if (c >= 'A' && c <= 'Z')
    return true;
  if (c >= 'a' && c <= 'z')
    return true;
  if (c >= '0' && c <= '9')
    return true;
  if (c == ' ' || c == '-' || c == '.' || c == '_' || c == '/' || c == '+' ||
      c == '&' || c == ':') {
    return true;
  }
  return false;
}

static bool Has_Alnum(const char *s, size_t len) {
  for (size_t i = 0U; i < len && s[i] != '\0'; i++) {
    char c = s[i];
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9')) {
      return true;
    }
  }
  return false;
}

/* 调到新频点时清空旧电台信息，避免把前一台的片段拼进当前台名。 */
void RDS_Reset(RDS_Decoder_t *rds) {
  if (rds == NULL) {
    return;
  }
  memset(rds, 0, sizeof(*rds));
  memset(rds->ps, ' ', 8U);
  rds->ps[8] = '\0';
  memset(rds->ps_stage, ' ', 8U);
  memset(rds->rt, ' ', 64U);
  rds->rt[0] = '\0';
}

const char *RDS_GetPtyName(uint8_t pty) { return s_pty_names[pty & 0x1FU]; }

bool RDS_ProcessGroup(RDS_Decoder_t *rds, const uint16_t blocks[4],
                      bool rds_sync, bool blk_e, uint8_t bler_a, uint8_t bler_b,
                      uint8_t bler_c, uint8_t bler_d) {
  if (rds == NULL || blocks == NULL) {
    return false;
  }

  for (uint8_t i = 0U; i < 4U; i++) {
    rds->raw_blocks[i] = blocks[i];
  }

  /* 1. 先检查硬件同步和头块误码等级，减少噪声被当作 RDS 数据的机会。 */
  if (!rds_sync || blk_e || bler_a > 1U || bler_b > 1U) {
    return false;
  }

  /* A 块携带 PI。B 块包含组号、A/B 版本和 PTY，C/D 的含义随组类型变化。 */
  uint16_t blk_a = blocks[0];
  uint16_t blk_b = blocks[1];
  uint16_t blk_c = blocks[2];
  uint16_t blk_d = blocks[3];

  if (blk_a == 0x0000U || blk_a == 0xFFFFU) {
    return false;
  }

  /* 2. 在符合检查条件的组中，累计三次相同的候选 PI 后确认电台。 */
  /* 例：合格组的 PI 依次为 0x1234、0x5678、0x5678，候选次数就是 1、1、2。 */
  if (!rds->has_rds) {
    if (bler_a != 0U || bler_b != 0U) {
      return false;
    }
    if (blk_a == rds->cand_pi) {
      rds->cand_pi_hits++;
    } else {
      rds->cand_pi = blk_a;
      rds->cand_pi_hits = 1U;
    }
    if (rds->cand_pi_hits < 3U) {
      return false;
    }
    rds->has_rds = true;
    rds->pi = blk_a;
  } else if (blk_a != rds->pi) {
    /* PI 不一致说明该包受多径干扰串码，直接丢弃整包 */
    return false;
  }

  bool changed = (rds->valid_groups == 0U);
  rds->valid_groups++;

  /* 右移把目标字段移到最低位，再用掩码取需要的位。0x0F 取四位，0x1F 取五位。 */
  uint8_t gtype = (uint8_t)((blk_b >> 12U) & 0x0FU);
  bool ver_b = (((blk_b >> 11U) & 0x01U) != 0U);
  bool tp = (((blk_b >> 10U) & 0x01U) != 0U);
  uint8_t pty = (uint8_t)((blk_b >> 5U) & 0x1FU);

  rds->last_group_type = gtype;
  rds->last_version_b = ver_b;

  if (bler_b == 0U && (rds->tp != tp || rds->pty != pty)) {
    rds->tp = tp;
    rds->pty = pty;
    changed = true;
  }

  /* ==================== Group 0A / 0B: PS 电台名（要求 Block D 零误码 +
   * 双次一致） ==================== */
  if (gtype == 0U && bler_d == 0U) {
    if (!ver_b || (bler_c == 0U && blk_c == rds->pi)) {
      bool ta = (((blk_b >> 4U) & 0x01U) != 0U);
      bool ms = (((blk_b >> 3U) & 0x01U) != 0U);
      if (rds->ta != ta || rds->ms != ms) {
        rds->ta = ta;
        rds->ms = ms;
        changed = true;
      }

      uint8_t raw0 = (uint8_t)(blk_d >> 8U);
      uint8_t raw1 = (uint8_t)(blk_d & 0xFFU);

      if (Is_CleanStationChar(raw0) && Is_CleanStationChar(raw1)) {
        /* 8 字符台名分 4 组传输。每组带两个字符及它们在台名中的位置。 */
        uint8_t seg = (uint8_t)(blk_b & 0x03U);
        /* 例：seg=2 表示第 3 段，存到下标 4 和 5，也就是台名第 5、6 个字符。 */
        uint8_t pos = (uint8_t)(seg * 2U);
        char c0 = (char)raw0;
        char c1 = (char)raw1;
        uint8_t bit = (uint8_t)(1U << seg);

        /* stage
         * 暂存候选字符。同一段再收到相同的两个字符，才将它们写入正式台名。 */
        if ((rds->ps_seg_seen_mask & bit) != 0U && rds->ps_stage[pos] == c0 &&
            rds->ps_stage[pos + 1U] == c1) {
          if (rds->ps[pos] != c0 || rds->ps[pos + 1U] != c1) {
            rds->ps[pos] = c0;
            rds->ps[pos + 1U] = c1;
            rds->ps[8] = '\0';
            changed = true;
          }
          rds->ps_seg_lock_mask |= bit;
          /* 4 个片段全部经二次确认且至少包含字母/数字后，才正式点亮台名显示 */
          /* 0x0F 的低四位全为 1，代表四段台名都已确认。 */
            if (!rds->ps_ready && rds->ps_seg_lock_mask == 0x0FU &&
                Has_Alnum(rds->ps, 8U)) {
              rds->ps_ready = true;
              changed = true;
            }
          } else {
            rds->ps_stage[pos] = c0;
            rds->ps_stage[pos + 1U] = c1;
            rds->ps_seg_seen_mask |= bit;
          }
        }
      }
    }
    /* ==================== Group 4A: CT 授时（要求 A/B/C/D 全零误码）
       ==================== */
    else if (gtype == 4U && !ver_b && bler_a == 0U && bler_b == 0U &&
             bler_c == 0U && bler_d == 0U) {
      /* 小时字段跨 C/D 两块，本地时差以半小时为单位。 */
      uint8_t utc_h =
          (uint8_t)(((blk_c & 0x01U) << 4U) | ((blk_d >> 12U) & 0x0FU));
      uint8_t utc_m = (uint8_t)((blk_d >> 6U) & 0x3FU);
      bool neg = (((blk_d >> 5U) & 0x01U) != 0U);
      uint8_t off = (uint8_t)(blk_d & 0x1FU);

      if (utc_h < 24U && utc_m < 60U && off <= 28U) {
        /* 先换算成总分钟再加时差。例：结果为 -30 分钟，加 1440 后就是前一天
         * 23:30。 */
        int32_t total_min = (int32_t)utc_h * 60 + (int32_t)utc_m +
                            (neg ? -1 : 1) * (int32_t)off * 30;
        while (total_min < 0)
          total_min += 1440;
        while (total_min >= 1440)
          total_min -= 1440;
        rds->ct_hour = (uint8_t)(total_min / 60);
        rds->ct_min = (uint8_t)(total_min % 60);
        rds->ct_valid = true;
        changed = true;
      }
    }

    /* true 表示有字段更新，应用可请求重画。false 也可能只是收到了重复数据。 */
    return changed;
  }
