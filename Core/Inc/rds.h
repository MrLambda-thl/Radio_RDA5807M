/**
 * ============================================================================
 * @file    rds.h
 * @brief   IEC 62106 标准 FM RDS（无线数据系统）协议解码器接口声明
 *
 * 【模块功能说明】
 * 1. 对 RDA5807M 读出的 4 组 16 位 RDS 数据块（Block A/B/C/D）及其误码等级
 *    （BLER A~D）进行严格校验与状态机拼装。
 * 2. 当前已实现解码字段：
 *    - PI（Program Identification，16 位电台唯一识别码，带 3 次连续一致防噪确认）
 *    - PTY（Program Type，5 位节目类型编号 0..31，可转为英文短名称）
 *    - TP / TA / MS（交通节目、交通插播、音乐/语音标志）
 *    - PS（Program Service，8 字符电台台名，来自 Group 0A/0B，带 4 段 2 次确认）
 *    - CT（Clock Time，广播授时时分，来自 Group 4A，含本地时区偏移换算）
 * 3. 切频时必须调用 RDS_Reset() 清空上一电台的残余缓存，防止不同电台数据串扰。
 * ============================================================================
 */
/* <U> 防止头文件重复包含的宏卫士开始 */
#ifndef __RDS_H
/* <U> 定义头文件保护宏 */
#define __RDS_H

/* <U> 若在 C++ 编译环境下引用 */
#ifdef __cplusplus
/* <U> 以 C 链接规范导出接口 */
extern "C" {
/* <U> 结束 C++ 判断 */
#endif

/* <U> 引入布尔类型 bool */
#include <stdbool.h>
/* <U> 引入标准定宽整型 */
#include <stdint.h>

/* ============================================================================
 * RDS 解码器上下文结构体
 * 当前调谐频点的解码状态。切频后用 RDS_Reset() 重新开始组装。
 * ============================================================================ */
/* <U> 定义 RDS 解码器状态结构体 */
typedef struct {
  /* <U> 当前频道是否已确认收到有效 RDS 数据 */
  bool has_rds;
  /* <U> 16 位电台识别码 (Program Identification, PI) */
  uint16_t pi;
  /* <U> 5 位节目类型码 (Program Type, 0..31) */
  uint8_t pty;
  /* <U> 交通节目识别标志 (Traffic Program, TP) */
  bool tp;
  /* <U> 交通广播正在插播标志 (Traffic Announcement, TA) */
  bool ta;
  /* <U> 音乐/语音标志 (1=Music 音乐, 0=Speech 语音) */
  bool ms;

  /* ---------------- PS 电台名称 (8 字符 + '\0') ---------------- */
  /* <U> 已确认可显示的 8 字节电台名称字符串（含结尾 '\0'） */
  char ps[9];
  /* <U> 4 个 PS 片段均经二次确认且包含字母/数字时置为 true */
  bool ps_ready;
  /* <U> 暂存首次收到的 4 个 2 字符片段，用于二次比对防乱码 */
  char ps_stage[8];
  /* <U> bit0..3：标记对应段索引 0..3 是否已收到过第一次数据 */
  uint8_t ps_seg_seen_mask;
  /* <U> bit0..3：标记对应段索引 0..3 是否已通过二次一致确认 */
  uint8_t ps_seg_lock_mask;

  /* ---------------- CT 广播时钟时间 (Group 4A) ---------------- */
  /* <U> 是否已收到合法的广播授时数据 */
  bool ct_valid;
  /* <U> 本地小时（0..23，已叠加协议中的本地时区偏移） */
  uint8_t ct_hour;
  /* <U> 本地分钟（0..59） */
  uint8_t ct_min;

  /* ---------------- 诊断与调试用原始组信息 ---------------- */
  /* 诊断与无信号展示用原始组信息（满足“无RDS信号显示相关解析代码”） */
  /* <U> 最近一次通过校验的 4 个 16 位原始块数据 (A/B/C/D) */
  uint16_t raw_blocks[4];
  /* <U> 最近一次解析的 RDS 组类型编号 (0..15) */
  uint8_t last_group_type;
  /* <U> 最近一次解析的组版本：false 表示 A 版，true 表示 B 版 */
  bool last_version_b;
  /* <U> 当前频点累计通过校验的有效 RDS 组总数 */
  uint32_t valid_groups;

  /* ---------------- PI 防噪三次确认缓存 ---------------- */
  /* <U> 候选 PI 码：用于与后续收到的 PI 比对 */
  uint16_t cand_pi;
  /* <U> 候选 PI 连续一致命中次数（达到 3 次后正式采信） */
  uint8_t cand_pi_hits;
/* <U> RDS 解码器类型别名 */
} RDS_Decoder_t;

/* ============================================================================
 * RDS 解码器对外接口函数声明
 * ============================================================================ */
/* <U> 重置解码器全部状态与缓存（切频或搜台后调用） */
void RDS_Reset(RDS_Decoder_t *rds);

/* 输入 4 个 16-bit 寄存器块 (0x0C..0x0F) 及误码等级，若有字段更新返回 true */
/* <U> 传入解码器状态和 RDS 的四个原始块。 */
bool RDS_ProcessGroup(RDS_Decoder_t *rds, const uint16_t blocks[4],
                      /* <U> 同步、块类型与 A/B 块误码等级共同决定本组能否采信。 */
                      bool rds_sync, bool blk_e, uint8_t bler_a, uint8_t bler_b,
                      /* <U> 送入一组 RDS 原始块执行协议解码与校验 */
                      uint8_t bler_c, uint8_t bler_d);

/* <U> 将 5 位 PTY 编码（0..31）映射为简短英文节目类型名称 */
const char *RDS_GetPtyName(uint8_t pty);

/* <U> 结束 C++ 兼容判断 */
#ifdef __cplusplus
/* <U> 结束 extern "C" */
}
/* <U> 结束 #ifdef __cplusplus */
#endif

/* <U> 结束头文件保护宏 */
#endif
