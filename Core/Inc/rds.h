#ifndef __RDS_H
#define __RDS_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>

/* 当前调谐频点的解码状态。切频后用 RDS_Reset() 重新开始组装。 */
typedef struct {
  bool has_rds; /* 当前频道已确认收到有效 RDS 数据 */
  uint16_t pi;  /* 16位电台识别码 (PI) */
  uint8_t pty;  /* 5位节目类型码 (0..31) */
  bool tp;      /* 交通节目识别 (TP) */
  bool ta;      /* 交通广播插播标志 (TA) */
  bool ms;      /* 音乐/语音标志 (1=Music, 0=Speech) */

  /* PS 电台名称 (8 字符 + '\0') */
  char ps[9];
  bool ps_ready; /* 4 个 PS 片段均经二次确认且含字母/数字 */
  char ps_stage[8];
  uint8_t ps_seg_seen_mask; /* bit0..3 首次片段记录 */
  uint8_t ps_seg_lock_mask; /* bit0..3 二次一致确认掩码 */

  /* 字段为后续 RT 拼接预留，当前解码器未处理 Group 2。 */
  /* RT 广播文本 (64 字符 + '\0') */
  char rt[65];
  bool rt_ready;
  uint8_t rt_ab_flag;
  bool rt_ab_init;

  /* CT 时钟时间 (Group 4A) */
  bool ct_valid;
  uint8_t ct_hour;
  uint8_t ct_min;

  /* 诊断与无信号展示用原始组信息（满足“无RDS信号显示相关解析代码”） */
  uint16_t raw_blocks[4];
  uint8_t last_group_type; /* 0..15 */
  bool last_version_b;     /* false='A', true='B' */
  uint32_t valid_groups;   /* 累计通过校验的 RDS 组计数 */

  /* PI 防噪二次确认 */
  uint16_t cand_pi;
  uint8_t cand_pi_hits;
} RDS_Decoder_t;

void RDS_Reset(RDS_Decoder_t *rds);

/* 输入 4 个 16-bit 寄存器块 (0x0C..0x0F) 及误码等级，若有字段更新返回 true */
bool RDS_ProcessGroup(RDS_Decoder_t *rds, const uint16_t blocks[4],
                      bool rds_sync, bool blk_e, uint8_t bler_a, uint8_t bler_b,
                      uint8_t bler_c, uint8_t bler_d);

const char *RDS_GetPtyName(uint8_t pty);

#ifdef __cplusplus
}
#endif

#endif /* __RDS_H */
