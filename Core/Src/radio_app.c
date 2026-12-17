/** <U>
 * ============================================================================
 * @file    radio_app.c
 * @brief   数字调频收音机主应用模块实现（状态机、全频段自动扫频、收藏夹与三页面 UI）
 *
 * 【系统架构与交互逻辑】
 * 1. 三种界面模式（UiMode_t）：
 *    - UI_MODE_FREQ    ：频率主界面（顶部 FM 或 FM *、ST/MO、4 格 RSSI 信号条；中部 2 倍大字
 *                        频率；下部 RDS PS/PTY/PI 信息；底部临时反白提示条）。
 *    - UI_MODE_FAV_LIST：收藏夹选台列表（3 行滚动视窗，选中行整条反白高亮，支持旋钮
 *                        滚动与编码器中键确认收听）。
 *    - UI_MODE_SCANNING：全频段自动扫频界面（实时显示当前扫描频率、已发现电台数与进度条）。
 * 2. 全频段自动扫频状态机（Step_ScanMachine）：
 *    - 非阻塞两阶段循环（SCAN_PHASE_TUNE_WAIT <-> SCAN_PHASE_SEEKING），从 76.00 MHz
 *      扫至 108.00 MHz；每锁到一个有效台显式跨过边带推进 0.20 MHz 避免重锁同一台，
 *      扫完后将结果整体写入收藏夹并自动切入收藏夹页面。
 * 3. 非阻塞主循环调度（RadioApp_Task）：
 *    - 每次调用依次推进：扫频状态机 -> 编码器旋钮 -> 按键事件 -> 25ms 周期
 *      RDA5807M 状态与 RDS 轮询 -> 50ms 节流脏刷新（OLED 离线时每秒自动总线恢复重连）。
 * ============================================================================
 */
/* 应用层。把用户输入、收音芯片状态、RDS 解码结果组合成三种界面。 */
/* <U> 引入主应用接口及 OLED/Input/RDA5807M/RDS 驱动头文件 */
#include "radio_app.h"
/* <U> 引入 Flash 存档接口，用于开机恢复和运行期间保存。 */
#include "radio_store.h"
/* <U> 引入 snprintf 字符串格式化函数 */
#include <stdio.h>
/* <U> 引入 strlen 字符串长度函数 */
#include <string.h>

/* ============================================================================
 * 应用层调度周期与状态枚举定义
 * ============================================================================ */
/* <U> 后台轮询收音芯片状态与 RDS 数据的周期（25ms，40Hz） */
#define RDS_POLL_PERIOD_MS 25U

/* 界面模式：频率主界面 / 收藏夹选台界面 / 自动扫频界面 */
/* <U> 顶层 UI 页面状态枚举 */
typedef enum { UI_MODE_FREQ = 0, UI_MODE_FAV_LIST, UI_MODE_SCANNING } UiMode_t;

/* 内部扫频子状态 */
/* <U> 全频段自动扫频状态机子阶段 */
typedef enum {
  /* <U> 空闲态：未在扫频 */
  SCAN_PHASE_IDLE = 0,
  /* <U> 阶段一：显式调谐到新起点并等待 65ms 锁相环稳定 */
  SCAN_PHASE_TUNE_WAIT,
  /* <U> 阶段二：硬件向上搜台中，实时监控 STC 与跨 108MHz 回绕 */
  SCAN_PHASE_SEEKING
/* <U> 扫频子状态类型别名 */
} ScanPhase_t;

/* ============================================================================
 * 模块静态外设句柄与全局运行状态变量
 * ============================================================================ */
/* <U> OLED 显示屏驱动句柄 */
static OLED_HandleTypeDef s_oled;
/* <U> RDA5807M 收音芯片驱动句柄 */
static RDA5807_HandleTypeDef s_radio;
/* <U> 当前频点 RDS 协议解码器实例 */
static RDS_Decoder_t s_rds;
/* <U> 调试串口句柄指针（USART1，用于输出运行日志） */
static UART_HandleTypeDef *s_huart = NULL;

/* <U> 当前所处的 UI 页面模式，开机默认为频率主界面 */
static UiMode_t s_ui_mode = UI_MODE_FREQ;

/* <U> 只把正式收听频率和已确认的收藏写入 Flash。搜台有单独的临时数组。 */
/* <U> 没有有效存档时从 97.70 MHz 开始，收藏数量默认为零。 */
static RadioSettings s_settings = {.frequency = 9770U};
/* <U> 置位表示 RAM 中的设置还需要写入 Flash。 */
static bool s_save_pending;
/* <U> 记住最近一次变更或保存尝试的毫秒时刻。 */
static uint32_t s_save_requested_ms;
/* <U> 收藏夹界面中的高亮选中行索引 (0..s_settings.count-1) */
static uint8_t s_fav_cursor = 0U;

/* ---------------- 全频段自动扫频临时缓冲与控制变量 ---------------- */
/* 扫频临时缓冲（扫频结束后一次性清空收藏夹并拷入） */
/* <U> 扫频期间暂存有效台的临时数组（避免中途取消破坏旧收藏） */
static uint16_t s_scan_buf[RADIO_MAX_FAVORITES];
/* <U> 本次扫频已发现的有效电台计数 */
static uint8_t s_scan_found = 0U;
/* <U> 扫频状态机当前所处子阶段 */
static ScanPhase_t s_scan_phase = SCAN_PHASE_IDLE;
/* <U> 当前扫频子阶段的起始毫秒时间戳（用于延时和超时判断） */
static uint32_t s_scan_ms = 0U;
/* <U> 本轮硬件 SEEK 的显式起始频率（用于跨过边带与防回绕判断） */
static uint16_t s_last_seek_origin = RDA_FREQ_MIN_10KHZ;
/* <U> 本次扫频过程记录到的最高频率（用于检测跨 108MHz 回绕） */
static uint16_t s_scan_max_freq = RDA_FREQ_MIN_10KHZ;
/* <U> 进入扫频前正在收听的频率（取消或 0 发现时恢复） */
static uint16_t s_pre_scan_freq = 9770U;

/* ---------------- RDS 轮询、底部提示条与 UI 刷新节流状态 ---------------- */
/* RDS 与底部提示条状态 */
/* <U> 上一次轮询的 RDSR 标志，用于检测上升沿防重复读同一组 */
static bool s_prev_rdsr = false;
/* <U> 上一次执行后台状态/RDS 轮询的毫秒时间戳 */
static uint32_t s_last_rds_poll_ms = 0U;

/* <U> 频率页底部临时反白提示文本（如 "SAVED!" / "STOPPED"） */
static char s_badge_msg[12] = "";
/* <U> 底部提示条的过期截止毫秒时间戳 */
static uint32_t s_badge_until_ms = 0U;

/* 画面相关数据改变时置位，主循环在刷新间隔到达后统一重画。 */
/* <U> 界面脏标记：true 表示下一刷新节拍需要重绘 OLED */
static bool s_ui_dirty = true;
/* <U> 上一次实际刷屏（或尝试重连 OLED）的毫秒时间戳 */
static uint32_t s_last_ui_ms = 0U;

/* ============================================================================
 * 基础工具函数：串口日志、底部临时提示条、统一换台与收藏查重
 * ============================================================================ */
/* <U> 通过初始化时绑定的串口发送一条调试消息。 */
static void App_Log(const char *msg) {
  /* <U> 串口句柄和消息字符串非空时才发送 */
  if (s_huart != NULL && msg != NULL) {
    /* <U> 阻塞发送调试字符串 */
    HAL_UART_Transmit(s_huart, (const uint8_t *)msg, (uint16_t)strlen(msg),
                      /* <U> 超时上限 100ms */
                      100U);
  /* <U> 结束当前代码块。 */
  }
/* <U> 函数执行到此结束。 */
}

/* <U> 设置 OLED 底部的临时提示及其显示时长。 */
static void Show_Badge(const char *msg, uint32_t now_ms, uint32_t duration_ms) {
  /* <U> 安全拷贝提示文案至底部条缓冲区 */
  snprintf(s_badge_msg, sizeof(s_badge_msg), "%s", msg);
  /* <U> 计算提示条自动消失的截止时间戳 */
  s_badge_until_ms = now_ms + duration_ms;
  /* <U> 请求尽快重绘以显示提示条 */
  s_ui_dirty = true;
/* <U> 函数执行到此结束。 */
}

/* <U> 保存失败保留 RAM 中的改动，稍后重试。串口可看到实际写入失败。 */
/* <U> 尝试保存当前收听状态，返回本次是否成功。 */
static bool Save_Settings(uint32_t now) {
  /* <U> 写入失败时保留待保存标志，主循环稍后重试。 */
  s_save_pending = !RadioStore_Save(&s_settings);
  /* <U> 从这次尝试重新计时，避免失败后每轮都写 Flash。 */
  s_save_requested_ms = now;
  /* <U> 保存失败时通过串口告知，有助于区分 Flash 故障和按键故障。 */
  if (s_save_pending) App_Log("[FLASH] Save failed, will retry\r\n");
  /* <U> 没有待重试项，说明本次保存已成功或内容本来就相同。 */
  return !s_save_pending;
/* <U> 函数执行到此结束。 */
}

/* 统一处理应用主动换台。重新开始 RDS 确认，并安排一次屏幕刷新。 */
/* <U> 应用主动换台时统一更新调谐、待保存频率和 RDS 状态。 */
static void Tune_ToFrequency(uint16_t freq_10khz) {
  /* <U> 芯片没有接受调频命令就提前返回，保留原来待保存的频率。 */
  if (!RDA5807_SetFrequency(&s_radio, freq_10khz)) return;
  /* <U> 仅当驱动确认的新频率与 RAM 记录不同才安排写入。 */
  if (s_settings.frequency != s_radio.set_freq_10khz) {
    /* <U> 以驱动实际接受的频率更新收听记录。 */
    s_settings.frequency = s_radio.set_freq_10khz;
    /* <U> 以最后一次成功换台的时刻作为延时保存的起点。 */
    s_save_requested_ms = HAL_GetTick();
    /* <U> 标记需要保存，连续转动时可以合并多次变化。 */
    s_save_pending = true;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 清空上一频道的 RDS 解码状态防止台名串扰 */
  RDS_Reset(&s_rds);
  /* <U> 复位 RDSR 边沿检测记忆 */
  s_prev_rdsr = false;
  /* <U> 标记界面需要重绘新频率 */
  s_ui_dirty = true;
/* <U> 函数执行到此结束。 */
}

/* <U> 在有效收藏中查找指定频率，找不到时返回 -1。 */
static int8_t Find_InFavorites(uint16_t freq) {
  /* <U> 线性遍历当前收藏夹数组 */
  for (uint8_t i = 0U; i < s_settings.count; i++) {
    /* <U> 找到完全匹配的频点 */
    if (s_settings.favorites[i] == freq) {
      /* <U> 返回其所在数组下标 (0..23) */
      return (int8_t)i;
    /* <U> 结束当前代码块。 */
    }
  /* <U> 结束本轮循环体。 */
  }
  /* <U> 未在收藏夹中找到该频点，返回 -1 */
  return -1;
/* <U> 函数执行到此结束。 */
}

/* <U> 将本次扫描找到的有效频率加入临时列表。 */
static void Add_ScanHit(uint16_t freq) {
  /* <U> 过滤超出合法 FM 频段范围的异常频点 */
  if (freq < RDA_FREQ_MIN_10KHZ || freq > RDA_FREQ_MAX_10KHZ) {
    /* <U> 频率越界，跳过这次搜台结果。 */
    return;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 去重检查：遍历本次扫频已记录的临时列表 */
  for (uint8_t i = 0U; i < s_scan_found; i++) {
    /* <U> 若该频点已记录过则直接忽略 */
    if (s_scan_buf[i] == freq) {
      /* <U> 临时列表已经有这个台，避免重复添加。 */
      return;
    /* <U> 结束当前代码块。 */
    }
  /* <U> 结束本轮循环体。 */
  }
  /* <U> 临时缓冲尚未满 24 台 */
  if (s_scan_found < RADIO_MAX_FAVORITES) {
    /* <U> 追加写入新发现的电台频点并递增计数 */
    s_scan_buf[s_scan_found++] = freq;
  /* <U> 结束当前代码块。 */
  }
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 业务操作：手动收藏当前电台（SW2）与全频段自动扫频启停（SW4）
 * ============================================================================ */

/* <U> 处理一次手动收藏操作，并给出保存结果。 */
static void Action_SaveFavorite(uint32_t now_ms) {
  /* <U> 获取当前正在收听的目标频率 */
  uint16_t cur = s_settings.frequency;
  /* <U> 查询该频率是否已在收藏夹中 */
  int8_t idx = Find_InFavorites(cur);

  /* <U> 若当前频点已被收藏 */
  if (idx >= 0) {
    /* <U> 将收藏夹光标同步定位到该台 */
    s_fav_cursor = (uint8_t)idx;
    /* <U> 底部提示已收藏，持续 1 秒 */
    Show_Badge(Save_Settings(now_ms) ? "SAVED" : "SAVE ERROR", now_ms, 1000U);
    /* <U> 已有此台，提示后返回，避免追加重复项。 */
    return;
  /* <U> 结束当前代码块。 */
  }

  /* 例：已有 3 台，新频率写到下标 3。写完才把数量加到 4，光标停在新台。 */
  /* <U> 若收藏夹未满 24 台 */
  if (s_settings.count < RADIO_MAX_FAVORITES) {
    /* <U> 光标指向即将追加的新槽位 */
    s_fav_cursor = s_settings.count;
    /* <U> 存入当前频率并递增收藏数量 */
    s_settings.favorites[s_settings.count++] = cur;
    /* <U> 底部提示收藏成功，持续 1 秒 */
    Show_Badge(Save_Settings(now_ms) ? "SAVED!" : "SAVE ERROR", now_ms, 1000U);
  /* <U> 收藏夹已满 24 台 */
  } else {
    /* <U> 底部提示已满，持续 1 秒 */
    Show_Badge("FULL!", now_ms, 1000U);
  /* <U> 结束当前代码块。 */
  }
/* <U> 函数执行到此结束。 */
}

/* <U> 进入自动搜台，搜索过程使用独立的临时数据。 */
static void Start_ScanMode(uint32_t now_ms) {
  /* 记住扫频前的频道，结果先写临时表。取消时可继续听原频道并使用旧收藏。 */
  /* <U> 开始扫频前先尝试写入刚才手动选定的频道。 */
  if (s_save_pending) Save_Settings(now_ms);
  /* <U> 备份扫频前的收听频点 */
  s_pre_scan_freq = s_settings.frequency;
  /* <U> 清零本次扫频已发现台数 */
  s_scan_found = 0U;
  /* <U> 起始搜索点设为频段最低端 76.00 MHz */
  s_last_seek_origin = RDA_FREQ_MIN_10KHZ;
  /* <U> 历史最高扫过频率复位为 76.00 MHz */
  s_scan_max_freq = RDA_FREQ_MIN_10KHZ;
  /* <U> 清空 RDS 状态 */
  RDS_Reset(&s_rds);

  /* 先静音以减少跳频杂音，再调到频段下限开始扫描。 */
  /* <U> 扫频期间静音，避免高频跳台产生刺耳沙沙声 */
  RDA5807_SetMute(&s_radio, true);
  /* <U> 调谐至 76.00 MHz 起点 */
  RDA5807_SetFrequency(&s_radio, RDA_FREQ_MIN_10KHZ);

  /* <U> 切换顶层界面为扫频进度页 */
  s_ui_mode = UI_MODE_SCANNING;
  /* <U> 进入状态机第一阶段：等待起点调谐稳定 */
  s_scan_phase = SCAN_PHASE_TUNE_WAIT;
  /* <U> 记录阶段起始时间戳 */
  s_scan_ms = now_ms;
  /* <U> 立即请求刷出扫频界面 */
  s_ui_dirty = true;
  /* <U> 串口打印扫频启动日志 */
  App_Log("[SCAN] Start 76.00..108.00 MHz\r\n");
/* <U> 函数执行到此结束。 */
}

/* 取消时恢复原频率、保留旧收藏。正常结束时用搜台结果替换收藏。 */
/* <U> 结束扫频；aborted 指明是取消还是正常完成。 */
static void Finish_ScanMode(uint32_t now_ms, bool aborted) {
  /* <U> 确保硬件 SEEK 位已清零停止 */
  RDA5807_StopSeek(&s_radio);
  /* <U> 扫频状态机回到空闲态 */
  s_scan_phase = SCAN_PHASE_IDLE;

  /* <U> 若为用户中途按 SW4 手动取消 */
  if (aborted) {
    /* 用户中途取消扫频：保留原收藏夹，回到主界面 */
    /* <U> 切回扫频前正在听的频道 */
    Tune_ToFrequency(s_pre_scan_freq);
    /* <U> 解除静音恢复声音 */
    RDA5807_SetMute(&s_radio, false);
    /* <U> 返回频率主界面 */
    s_ui_mode = UI_MODE_FREQ;
    /* <U> 底部提示已停止 */
    Show_Badge("STOPPED", now_ms, 1000U);
    /* <U> 取消路径在此结束，后面的替换收藏逻辑不会执行。 */
    return;
  /* <U> 结束当前代码块。 */
  }

  /* 扫频正常结束：清空收藏夹，并将扫描到的有效台全部存入收藏夹 */
  /* <U> 收藏只读取前 s_settings.count 项。若搜到 0 台，列表会变空，随后会恢复原频率。 */
  /* <U> 用本次扫到的总数覆盖收藏夹计数 */
  s_settings.count = s_scan_found;
  /* <U> 收藏夹光标复位至第 1 台 */
  s_fav_cursor = 0U;
  /* <U> 将临时扫频结果逐项拷贝入正式收藏夹 */
  for (uint8_t i = 0U; i < s_scan_found; i++) {
    /* <U> 把本次搜到的第 i 个台复制到正式收藏夹。 */
    s_settings.favorites[i] = s_scan_buf[i];
  /* <U> 结束本轮循环体。 */
  }

  /* <U> 至少扫到 1 个有效电台 */
  if (s_settings.count > 0U) {
    /* <U> 自动调谐播放扫到的第 1 个电台 */
    Tune_ToFrequency(s_settings.favorites[0]);
    /* <U> 解除静音 */
    RDA5807_SetMute(&s_radio, false);
    /* 自动打开收藏夹界面直观展示扫到的有效台列表，可直接旋钮选台按确认收听 */
    /* <U> 自动跳转至收藏夹列表页供用户选台 */
    s_ui_mode = UI_MODE_FAV_LIST;
  /* <U> 全频段未发现任何有效台 */
  } else {
    /* <U> 恢复扫频前的原频点 */
    Tune_ToFrequency(s_pre_scan_freq);
    /* <U> 解除静音 */
    RDA5807_SetMute(&s_radio, false);
    /* <U> 回到频率主界面 */
    s_ui_mode = UI_MODE_FREQ;
    /* <U> 底部提示未搜到电台 */
    Show_Badge("0 FOUND", now_ms, 1200U);
  /* <U> 结束当前代码块。 */
  }
  /* <U> 完整扫描一次性提交；取消路径在上方提前返回。 */
  Save_Settings(now_ms);
  /* <U> 标记界面需要刷新 */
  s_ui_dirty = true;
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：Step_ScanMachine
 * 功能：非阻塞推进全频段自动扫频状态机（在 UI_MODE_SCANNING 下每轮调用）
 * 设计要点：
 *   - 阶段一（TUNE_WAIT）：等待显式调谐 65ms 稳定，顺带检测起点本身是否为有效台，
 *     随后清除 TUNE 位并启动芯片向上连续 SEEK（SKMODE=0 允许回绕，由软件检测回绕）。
 *   - 阶段二（SEEKING）：每 25ms 轮询一次状态；检测到跨 108MHz 回绕、SF 失败或
 *     STC 完成（或 3.5 秒超时）时停止 SEEK；若有效则收入列表，再显式步进 0.20MHz
 *     （空台步进 0.10MHz）回到阶段一继续扫下一个台，彻底解决芯片反复重锁同一台的问题。
 * ============================================================================ */
/* 每轮只推进当前阶段。先等待调谐稳定，再启动并轮询芯片的硬件搜台。 */
/* <U> 主循环每次只推进当前搜台阶段，期间仍可读取按键。 */
static void Step_ScanMachine(uint32_t now_ms) {
  /* <U> 阶段二轮询芯片状态的节流时间戳 */
  static uint32_t s_last_poll_ms = 0U;

  /* <U> 根据当前扫频子阶段分派处理 */
  switch (s_scan_phase) {
  /* <U> 空闲态不做任何动作 */
  case SCAN_PHASE_IDLE:
    /* <U> 空闲阶段直接退出本次状态机分派。 */
    break;

  /* 阶段一：给调谐留出 65 ms。没到时间就回到主循环，仍可读取取消按键。 */
  /* <U> 等待显式调谐结束，再检查这个起始频点。 */
  case SCAN_PHASE_TUNE_WAIT:
    /* <U> 显式调谐稳定时间 65ms 已到 */
    if ((now_ms - s_scan_ms) >= 65U) {
      /* <U> 读回当前起点的 FM_TRUE 等状态 */
      RDA5807_UpdateStatus(&s_radio);
      /* 若新推进的起点本身恰好也是有效台（且与上一个台间隔 >= 0.20MHz），同样收入 */
      /* <U> 起点频点本身满足有效载波条件 */
      if (s_radio.fm_true &&
          /* <U> 是首个发现的台 */
          (s_scan_found == 0U ||
           /* <U> 将当前起点与上一已收录电台加上最小间距后的频率比较。 */
           s_last_seek_origin >=
               /* <U> 或距上一个已收录台至少间隔 0.20 MHz */
               (uint16_t)(s_scan_buf[s_scan_found - 1U] + 20U))) {
        /* <U> 将该起点频点收入临时列表 */
        Add_ScanHit(s_last_seek_origin);
      /* <U> 结束当前代码块。 */
      }

      /* <U> 已抵达 108.00 MHz 频段上限 */
      if (s_last_seek_origin >= RDA_FREQ_MAX_10KHZ ||
          /* <U> 或临时列表已满 24 台 */
          s_scan_found >= RADIO_MAX_FAVORITES) {
        /* <U> 正常结束全频段扫频 */
        Finish_ScanMode(now_ms, false);
        /* <U> 已经结束扫描，本轮无需再启动硬件搜索。 */
        break;
      /* <U> 结束当前代码块。 */
      }

      /* <U> 更新本轮出发前的最高频率基准 */
      s_scan_max_freq = s_last_seek_origin;
      /* 先清除 0x03 的 TUNE 位使 STC 彻底归零，再启动硬件向上连续搜索 */
      /* <U> 清零 TUNE 位避免旧 STC 标志干扰 */
      RDA5807_ClearTune(&s_radio);
      /* <U> 启动硬件向上 SEEK（边界回绕模式，由软件判定回绕） */
      RDA5807_StartSeek(&s_radio, true, false);
      /* <U> 切入阶段二：监控硬件搜台进程 */
      s_scan_phase = SCAN_PHASE_SEEKING;
      /* <U> 记录本轮 SEEK 启动时刻 */
      s_scan_ms = now_ms;
      /* <U> 初始化轮询节流时间戳 */
      s_last_poll_ms = now_ms;
      /* <U> 请求刷新进度视图 */
      s_ui_dirty = true;
    /* <U> 结束当前代码块。 */
    }
    /* <U> 本轮起点处理完毕，等下次调用继续。 */
    break;

  /* 阶段二：启动硬件搜台后至少等 40 ms 才读状态，之后两次读取至少隔 25 ms。 */
  /* <U> 硬件搜索进行中，按轮询周期检查是否已锁台或回绕。 */
  case SCAN_PHASE_SEEKING:
    /* <U> 满足启动保护 40ms 且距上次轮询满 25ms */
    if ((now_ms - s_scan_ms) >= 40U && (now_ms - s_last_poll_ms) >= 25U) {
      /* <U> 更新轮询时间戳 */
      s_last_poll_ms = now_ms;
      /* <U> 读取 Reg 0x0A/0x0B 状态 */
      if (!RDA5807_UpdateStatus(&s_radio)) {
        /* <U> I2C 偶发失败时本轮跳过，下次重试 */
        break;
      /* <U> 结束当前代码块。 */
      }

      /* <U> 取得芯片当前正在扫描/锁定的实际频率 */
      uint16_t cf = s_radio.read_freq_10khz;
      /* <U> 刷新屏幕上的实时频率与进度条 */
      s_ui_dirty = true;

      /* 检测频率跨过 108.00 MHz 回绕到 76.xx MHz：说明全频段已完整扫完 */
      /* <U> 当前频率显著回退超过 2MHz 或低于出发起点 */
      if ((cf + 200U) < s_scan_max_freq || cf < s_last_seek_origin) {
        /* <U> 判定已绕完整个频段，正常结束扫频 */
        Finish_ScanMode(now_ms, false);
        /* <U> 检测到回绕，完成收尾后退出当前阶段。 */
        break;
      /* <U> 结束当前代码块。 */
      }
      /* <U> 刷新本次扫频见过的最高频率 */
      if (cf > s_scan_max_freq) {
        /* <U> 记住扫到的最高频率，用于下次检测回绕。 */
        s_scan_max_freq = cf;
      /* <U> 结束当前代码块。 */
      }

      /* STC 表示芯片操作完成。成功读到状态后，也会检查本轮搜索是否已等了至少 3.5 秒。 */
      /* <U> 硬件报告搜台停下（STC=1）或单轮搜索超过 3.5 秒超时 */
      if (s_radio.stc || (now_ms - s_scan_ms) >= 3500U) {
        /* 务必在调用 StopSeek 清零 SEEK 位之前先保存状态标志与锁定频点 */
        /* <U> 备份硬件搜台失败/到边界标志 SF */
        bool sf = s_radio.seek_fail;
        /* <U> 备份当前锁定点是否为有效电台标志 FM_TRUE */
        bool is_true = s_radio.fm_true;

        /* <U> 清除 Reg 0x02 SEEK 位结束本次硬件搜索 */
        RDA5807_StopSeek(&s_radio);

        /* <U> 若芯片报告搜台失败（全段无台或触顶） */
        if (sf) {
          /* <U> 结束全频段扫频 */
          Finish_ScanMode(now_ms, false);
          /* <U> 硬件报告搜索结束，本轮无需继续推进频率。 */
          break;
        /* <U> 结束当前代码块。 */
        }

        /* <U> 若锁定频点确为有效 FM 电台 */
        if (is_true) {
          /* <U> 收入临时扫频结果表 */
          Add_ScanHit(cf);
        /* <U> 结束当前代码块。 */
        }

        /* <U> 已到 108.00 MHz 或已收满 24 台 */
        if (cf >= RDA_FREQ_MAX_10KHZ || s_scan_found >= RADIO_MAX_FAVORITES) {
          /* <U> 正常结束扫频 */
          Finish_ScanMode(now_ms, false);
          /* <U> 频段或收藏容量已到上限，结束本轮处理。 */
          break;
        /* <U> 结束当前代码块。 */
        }

        /* 显式向后推进 0.10 MHz（若刚锁台则跨过边带推进 0.20 MHz 防重锁同一台），同步更新 0x03 寄存器 CHAN */
        /* 频率单位是 10 kHz，所以 +10 对应 0.10 MHz，+20 对应 0.20 MHz。 */
        /* <U> 有效台跨边带 +0.20MHz，非有效台步进 +0.10MHz */
        uint16_t step_inc = is_true ? 20U : 10U;
        /* <U> 取当前频点与原起点较大者，确保单调前进 */
        uint16_t base_f = (cf > s_last_seek_origin) ? cf : s_last_seek_origin;
        /* <U> 计算下一轮搜索的新起点频率 */
        uint16_t next_f = (uint16_t)(base_f + step_inc);

        /* <U> 新起点已超出 108.00 MHz 上限 */
        if (next_f > RDA_FREQ_MAX_10KHZ) {
          /* <U> 正常结束扫频 */
          Finish_ScanMode(now_ms, false);
        /* <U> 结束当前代码块。 */
        }
        /* <U> 下发显式调谐命令（失败时自动重试一次防 I2C 偶发毛刺） */
        else if (RDA5807_SetFrequency(&s_radio, next_f) ||
                 /* <U> 第一次写调谐寄存器失败时再试一次。 */
                 RDA5807_SetFrequency(&s_radio, next_f)) {
          /* <U> 记录新的出发起点 */
          s_last_seek_origin = next_f;
          /* <U> 切回阶段一等待新起点稳定 */
          s_scan_phase = SCAN_PHASE_TUNE_WAIT;
          /* <U> 重置阶段计时器 */
          s_scan_ms = now_ms;
        /* <U> 结束当前代码块。 */
        }
        /* <U> 连续两次调谐写入均失败（总线故障） */
        else {
          /* <U> 总线故障，丢弃未完成的扫描 */
          Finish_ScanMode(now_ms, true);
        /* <U> 结束当前代码块。 */
        }
      /* <U> 结束当前代码块。 */
      }
    /* <U> 结束当前代码块。 */
    }
    /* <U> 结束本轮搜台分派，控制权交还主循环。 */
    break;
  /* <U> 结束当前状态的分派。 */
  }
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：Poll_RadioStatusAndRds
 * 功能：非扫频状态下每 25ms 轮询一次 RDA5807M 状态寄存器；监控立体声/锁台变化、
 *       每秒刷新一次 RSSI 信号条，并在 RDSR 上升沿读取并解码一组 RDS 数据块。
 * ============================================================================ */

/* <U> 轮询收音芯片并把新到的 RDS 组送给解码器。 */
static void Poll_RadioStatusAndRds(uint32_t now_ms) {
  /* <U> 上一次触发 RSSI 信号条刷新的时间戳 */
  static uint32_t s_last_sig_ui_ms = 0U;
  /* <U> 保存刷新前的立体声状态用于变化检测 */
  bool prev_stereo = s_radio.stereo;
  /* <U> 保存刷新前的有效载波状态用于变化检测 */
  bool prev_true = s_radio.fm_true;

  /* <U> 读取 Reg 0x0A/0x0B 更新句柄 */
  if (!RDA5807_UpdateStatus(&s_radio)) {
    /* <U> 通信失败则跳过本次处理 */
    return;
  /* <U> 结束当前代码块。 */
  }

  /* 立体声或锁台状态变化时请求重画。状态不变时也每秒更新一次信号条。 */
  /* <U> 立体声或有效台状态发生跳变 */
  if (s_radio.stereo != prev_stereo || s_radio.fm_true != prev_true ||
      /* <U> 或距离上次信号条刷新已满 1 秒 */
      (now_ms - s_last_sig_ui_ms) >= 1000U) {
    /* <U> 更新信号条刷新时间戳 */
    s_last_sig_ui_ms = now_ms;
    /* <U> 仅在频率主界面需要刷新顶部信号指示 */
    if (s_ui_mode == UI_MODE_FREQ) {
      /* <U> 置位脏标记请求重绘 */
      s_ui_dirty = true;
    /* <U> 结束当前代码块。 */
    }
  /* <U> 结束当前代码块。 */
  }

  /* 在就绪标志由低变高时读组，避免标志持续为高时重复处理。 */
  /* <U> 检测到 RDSR 上升沿（有新 RDS 组到达） */
  if (s_radio.rds_ready && !s_prev_rdsr) {
    /* <U> 存放读取出的 A/B/C/D 四个 16 位块 */
    uint16_t blocks[4];
    /* <U> Block C 误码等级初值设为最差（3） */
    uint8_t bler_c = 3U;
    /* <U> Block D 误码等级初值设为最差（3） */
    uint8_t bler_d = 3U;
    /* <U> 连读 0x0C~0x10 取得数据块与 C/D 误码 */
    if (RDA5807_ReadRdsBlocks(&s_radio, blocks, &bler_c, &bler_d)) {
      /* <U> 送入 RDS 协议状态机解码 */
      if (RDS_ProcessGroup(&s_rds, blocks, s_radio.rds_sync, s_radio.blk_e,
                           /* <U> 把四个块的误码等级交给解码器，返回值决定是否重绘。 */
                           s_radio.bler_a, s_radio.bler_b, bler_c, bler_d)) {
        /* <U> 若有 PS/PTY/PI 等显示字段更新，请求重绘 */
        s_ui_dirty = true;
      /* <U> 结束当前代码块。 */
      }
    /* <U> 结束当前代码块。 */
    }
  /* <U> 结束当前代码块。 */
  }
  /* <U> 记录本次 RDSR 电平供下一次边沿检测 */
  s_prev_rdsr = s_radio.rds_ready;
/* <U> 函数执行到此结束。 */
}

/* <U> 按当前页面传递显示数据，待 OLED 画完后统一发送帧缓冲。 */
static void Render_UI(uint32_t now_ms) {
  /* <U> 扫频页显示当前频率和已找到的电台数。 */
  if (s_ui_mode == UI_MODE_SCANNING) {
    /* <U> 扫频进度使用当前频率和频段上下限计算。 */
    OLED_DrawScanPage(s_radio.read_freq_10khz, s_scan_found,
                      /* <U> 传入收音模块使用的 FM 频段上下限。 */
                      RDA_FREQ_MIN_10KHZ, RDA_FREQ_MAX_10KHZ);
  /* <U> 收藏页使用正式收藏列表和当前光标。 */
  } else if (s_ui_mode == UI_MODE_FAV_LIST) {
    /* <U> 传入当前收听频率，以便画出正在播放的标记。 */
    OLED_DrawFavoritesPage(s_settings.favorites, s_settings.count,
                           /* <U> 光标位置用于反白选中行。 */
                           s_fav_cursor, s_radio.set_freq_10khz);
  /* <U> 其余情况绘制正常收听页面。 */
  } else {
    /* <U> 等待台名拼接时显示 Syncing.，收不到 RDS 时传空指针。 */
    const char *ps = NULL;
    /* <U> 只有收到 RDS 才需要节目类型文字。 */
    const char *pty = NULL;
    /* <U> 收到 RDS 时准备台名和节目类型。 */
    if (s_rds.has_rds) {
      /* <U> 台名确认后改用实际的 PS。 */
      ps = s_rds.ps_ready ? s_rds.ps : "Syncing.";
      /* <U> 将节目类型编号转换为可显示的文字。 */
      pty = RDS_GetPtyName(s_rds.pty);
    /* <U> RDS 显示数据已准备好。 */
    }
    /* <U> 提示条到期时清除文案。 */
    if ((int32_t)(s_badge_until_ms - now_ms) <= 0) {
      /* <U> 空字符串表示当前没有提示。 */
      s_badge_msg[0] = '\0';
    /* <U> 提示条有效期检查结束。 */
    }
    /* <U> 检查当前频率是否已收藏，决定 FM 旁是否显示星号。 */
    bool favorite = Find_InFavorites(s_radio.set_freq_10khz) >= 0;
    /* <U> 将收听状态、RDS 文字和有效提示交给 OLED 绘制。 */
    OLED_DrawFrequencyPage(s_radio.set_freq_10khz, favorite, s_radio.stereo,
                           /* <U> 无提示时传空指针。 */
                           s_radio.rssi, ps, pty, s_rds.pi,
                           /* <U> 只有非空文案才会画成提示条。 */
                           s_badge_msg[0] != '\0' ? s_badge_msg : NULL);
  /* <U> 对应页面已写入帧缓冲。 */
  }
  /* <U> 将有变化的画面发送给 OLED。 */
  OLED_Update(&s_oled);
/* <U> 本次刷新结束。 */
}

/* ============================================================================
 * 对外接口 1：RadioApp_Init
 * 功能：执行 I2C1/I2C2 上电总线防锁死恢复，依次初始化 RDS、OLED、输入与收音芯片
 * ============================================================================ */

/* <U> 接收收音模块与 OLED 各自使用的 I²C 句柄。 */
void RadioApp_Init(I2C_HandleTypeDef *hi2c_radio, I2C_HandleTypeDef *hi2c_oled,
                   /* <U> 接收编码器定时器与日志串口，开始应用初始化。 */
                   TIM_HandleTypeDef *htim_enc, UART_HandleTypeDef *huart_log) {
  /* <U> 绑定串口日志输出句柄 */
  s_huart = huart_log;
  /* <U> 上电延时 100ms，等待 OLED 升压电路与收音模块电源完全建立 */
  HAL_Delay(100);

  /* 初始化模块前分别检查两条 I2C 总线，处理重启后可能残留的 BUSY 状态。 */
  /* <U> 恢复 I2C1（PB6=SCL, PB7=SDA，接 RDA5807M） */
  OLED_BusRecover(hi2c_radio, GPIOB, GPIO_PIN_6, GPIOB, GPIO_PIN_7);
  /* <U> 恢复 I2C2（PB10=SCL, PB11=SDA，接 OLED） */
  OLED_BusRecover(hi2c_oled, GPIOB, GPIO_PIN_10, GPIOB, GPIO_PIN_11);

  /* <U> 初始化清空 RDS 解码器 */
  RDS_Reset(&s_rds);
  /* <U> 探测并初始化 1.3 寸 SH1106 OLED 屏幕 */
  OLED_Init(&s_oled, hi2c_oled, OLED_DEFAULT_COL_OFFSET);
  /* <U> 启动 TIM2 正交编码器并同步 4 路按键初态 */
  Input_Init(htim_enc);

  /* <U> 开机直接进入频率模式，首次启动默认 97.70 MHz */
  /* <U> 设置开机界面为频率主界面 */
  s_ui_mode = UI_MODE_FREQ;
  /* <U> 空白或校验失败时沿用初始值。 */
  RadioStore_Load(&s_settings);
  /* <U> 使用刚恢复的收听频率初始化芯片；无存档则使用默认值。 */
  RDA5807_Init(&s_radio, hi2c_radio, s_settings.frequency);

  /* <U> 初始化后台轮询基准时间戳 */
  s_last_rds_poll_ms = HAL_GetTick();
  /* <U> 置位脏标记，使主循环首轮立即绘制画面 */
  s_ui_dirty = true;
/* <U> 函数执行到此结束。 */
}

/* <U> ============================================================================
 * 对外接口 2：RadioApp_Task
 * 功能：非阻塞协作式主任务调度器（在 main.c 的 while(1) 中无限循环调用）
 * 调度顺序：
 *   1. 扫频状态机推进（仅扫频模式生效）；
 *   2. 编码器旋转步数处理（频率页调频 0.10MHz/格，收藏页上下移动光标）；
 *   3. 按键事件消费（单按触发：SW2 收藏、SW3 进出收藏夹、ENC 确认、SW4 扫频/取消）；
 *   4. 每 25ms 后台轮询收音芯片状态与 RDS 组，并检查底部提示条过期；
 *   5. 50ms 节流刷新 OLED（若屏幕掉线则每秒自动执行一次 I2C2 恢复与重新初始化）。
 * ============================================================================ */

/* <U> 主循环反复调用此函数，处理输入、搜索、存档和显示。 */
void RadioApp_Task(void) {
  /* <U> 读取当前系统毫秒节拍（全函数统一使用同一时间基准） */
  uint32_t now = HAL_GetTick();

  /* ---------------- 1. 扫频状态机推进 ---------------- */
  /* <U> 仅在自动扫频模式下运行 */
  if (s_ui_mode == UI_MODE_SCANNING) {
    /* <U> 推进当前扫频子阶段 */
    Step_ScanMachine(now);
  /* <U> 结束当前代码块。 */
  }

  /* ---------------- 2. 旋钮编码器处理 ---------------- */
  /* 频率模式下调频，收藏夹模式下移动选台光标 */
  /* <U> 读取本轮换算后的物理定位格有符号步数 */
  int16_t detents = Input_PollEncoderDetent(now);
  /* <U> 检测到旋钮至少转动了 1 格 */
  if (detents != 0) {
    /* <U> 频率主界面：步进调谐 */
    if (s_ui_mode == UI_MODE_FREQ) {
      /* 旋钮每步调 0.10 MHz。例：从 97.70 正转两步，目标为 97.90 MHz。 */
      /* <U> 以当前目标频率为基准 */
      int32_t next_f = (int32_t)s_radio.set_freq_10khz +
                       /* <U> 加上 步数 × 10 (100kHz) */
                       (int32_t)detents * (int32_t)RDA_FREQ_STEP_10KHZ;
      /* 频段两端回绕，允许一次旋转跨过多个频道。 */
      /* 回绕长度多加一个步进，因为两端都算有效频点。108.00 再往上一步会回到 76.00。 */
      /* <U> 超过 108.00 MHz 时回绕至 76.00 MHz 端 */
      while (next_f > (int32_t)RDA_FREQ_MAX_10KHZ) {
        /* <U> 超过上限时减去整个可选频点范围的宽度。 */
        next_f -= (int32_t)(RDA_FREQ_MAX_10KHZ - RDA_FREQ_MIN_10KHZ +
                            /* <U> 额外包含一个步进，使 108.00 MHz 的下一格正好回到 76.00 MHz。 */
                            RDA_FREQ_STEP_10KHZ);
      /* <U> 结束本轮循环体。 */
      }
      /* <U> 低于 76.00 MHz 时回绕至 108.00 MHz 端 */
      while (next_f < (int32_t)RDA_FREQ_MIN_10KHZ) {
        /* <U> 低于下限时加上整个可选频点范围的宽度。 */
        next_f += (int32_t)(RDA_FREQ_MAX_10KHZ - RDA_FREQ_MIN_10KHZ +
                            /* <U> 把两端频点也计入，使 76.00 MHz 的上一格正好回到 108.00 MHz。 */
                            RDA_FREQ_STEP_10KHZ);
      /* <U> 结束本轮循环体。 */
      }
      /* <U> 执行调频并复位 RDS */
      Tune_ToFrequency((uint16_t)next_f);
    /* <U> 收藏夹列表页且非空：循环移动高亮光标 */
    } else if (s_ui_mode == UI_MODE_FAV_LIST && s_settings.count > 0U) {
      /* 收藏光标也会回绕，从第一项往上一步会选中最后一项。 */
      /* <U> 计算目标光标下标 */
      int32_t next_idx = (int32_t)s_fav_cursor + (int32_t)detents;
      /* <U> 负值时加上总数回绕到列表末尾 */
      while (next_idx < 0) {
        /* <U> 光标越过第一项时加回收藏数量，允许回绕到列表末尾。 */
        next_idx += (int32_t)s_settings.count;
      /* <U> 结束本轮循环体。 */
      }
      /* <U> 取模确保下标落在 0..s_settings.count-1 */
      next_idx %= (int32_t)s_settings.count;
      /* <U> 更新收藏夹高亮光标 */
      s_fav_cursor = (uint8_t)next_idx;
      /* <U> 请求重绘收藏列表 */
      s_ui_dirty = true;
    /* <U> 结束当前代码块。 */
    }
  /* <U> 结束当前代码块。 */
  }

  /* ---------------- 3. 按键事件处理（单按触发，直观无记忆负担） ---------------- */
  /* <U> 接收本次按下的按键编号。 */
  KeyId_t key;
  /* <U> 逐个取出已消抖的按下事件，直到没有待处理键。 */
  while (Input_PollKeys(now, &key)) {
    /* <U> 扫频期间屏蔽其他按键，仅响应 SW4 取消 */
    if (s_ui_mode == UI_MODE_SCANNING) {
      /* 扫频途中再按 SW4 可取消扫频返回主界面 */
      /* <U> 按下 Scan 键 */
      if (key == KEY_ID_SCAN) {
        /* <U> 中止扫频并恢复原频率与旧收藏 */
        Finish_ScanMode(now, true);
      /* <U> 结束当前代码块。 */
      }
      /* <U> 搜台页的按键已处理，跳过普通界面的操作。 */
      continue;
    /* <U> 结束当前代码块。 */
    }

    /* <U> 按键 2 (SW2 Collect)：单按收藏当前频率 */
    if (key == KEY_ID_COLLECT) {
      /* 若在收藏夹中按 SW2，切回频率模式并收藏当前播放频点 */
      /* <U> 切回频率主界面 */
      s_ui_mode = UI_MODE_FREQ;
      /* <U> 执行收藏并弹出底部提示 */
      Action_SaveFavorite(now);
    /* <U> 按键 3 (SW3 Favorites)：切换收藏夹列表与频率主界面 */
    } else if (key == KEY_ID_FAVORITES) {
      /* <U> 若已在收藏夹页，再按一次返回频率主界面 */
      if (s_ui_mode == UI_MODE_FAV_LIST) {
        /* <U> 从收藏页切回频率主界面。 */
        s_ui_mode = UI_MODE_FREQ;
      /* <U> 从频率页进入收藏夹 */
      } else {
        /* <U> 若当前台在收藏夹中，自动定位光标到该台 */
        int8_t cur_in_fav = Find_InFavorites(s_radio.set_freq_10khz);
        /* <U> 当前频道也在收藏夹中，打开列表时可直接定位。 */
        if (cur_in_fav >= 0) {
          /* <U> 将光标放在当前正在收听的收藏项。 */
          s_fav_cursor = (uint8_t)cur_in_fav;
        /* <U> 防呆：光标越界时归零 */
        } else if (s_fav_cursor >= s_settings.count) {
          /* <U> 原光标越界时从列表首项开始。 */
          s_fav_cursor = 0U;
        /* <U> 结束当前代码块。 */
        }
        /* <U> 切入收藏夹列表模式 */
        s_ui_mode = UI_MODE_FAV_LIST;
      /* <U> 结束当前代码块。 */
      }
      /* <U> 请求重绘新页面 */
      s_ui_dirty = true;
    /* <U> 编码器中键 (ENC)：收藏夹中确认选台 */
    } else if (key == KEY_ID_ENC) {
      /* 在收藏夹中按下即收听所选电台并返回频率主界面 */
      /* <U> 编码器中键在收藏页用于确认选择。 */
      if (s_ui_mode == UI_MODE_FAV_LIST) {
        /* <U> 列表非空时调谐至光标所选电台 */
        if (s_settings.count > 0U) {
          /* <U> 调到光标选中的收藏频率，并触发正常的延时保存流程。 */
          Tune_ToFrequency(s_settings.favorites[s_fav_cursor]);
        /* <U> 结束当前代码块。 */
        }
        /* <U> 返回频率主界面 */
        s_ui_mode = UI_MODE_FREQ;
        /* <U> 请求重绘 */
        s_ui_dirty = true;
      /* <U> 结束当前代码块。 */
      }
    /* <U> 按键 4 (SW4 Scan)：启动全频段自动扫频 */
    } else if (key == KEY_ID_SCAN) {
      /* <U> 从 76.00 MHz 开始扫描至 108.00 MHz */
      Start_ScanMode(now);
    /* <U> 结束当前代码块。 */
    }
  /* <U> 结束本轮循环体。 */
  }

  /* <U> Tune_ToFrequency 可能在本轮更新了时戳，这里重新读时钟。 */
  /* <U> 重新读取时钟，避免本轮刚调频时使用较早的时间戳。 */
  now = HAL_GetTick();
  /* <U> 有待写改动且已满一秒才落盘，失败后也按此间隔重试。 */
  if (s_save_pending && now - s_save_requested_ms >= 1000U) Save_Settings(now);

  /* ---------------- 4. 后台 25ms 轮询信号与 RDS ---------------- */
  /* <U> 扫频期间由状态机接管 I2C1，不并行轮询 RDS */
  if (s_ui_mode != UI_MODE_SCANNING &&
      /* <U> 满足 25ms 周期 */
      (now - s_last_rds_poll_ms) >= RDS_POLL_PERIOD_MS) {
    /* <U> 更新轮询时间戳 */
    s_last_rds_poll_ms = now;
    /* <U> 刷新 RSSI/ST 状态并解码新 RDS 组 */
    Poll_RadioStatusAndRds(now);

    /* <U> 若底部提示条已到达过期时间 */
    if (s_badge_msg[0] != '\0' && (int32_t)(now - s_badge_until_ms) >= 0) {
      /* <U> 清空提示文案 */
      s_badge_msg[0] = '\0';
      /* <U> 请求重绘以擦除底部反白条 */
      s_ui_dirty = true;
    /* <U> 结束当前代码块。 */
    }
  /* <U> 结束本轮循环体。 */
  }

  /* ---------------- 5. 刷新屏幕与 OLED 离线自动恢复 ---------------- */
  /* 刷新最短间隔是 50 ms。合并多次画面变化，减少 OLED 占用 I2C 的时间。 */
  /* 若 OLED 离线，则每秒尝试一次 I2C2 总线恢复与重连 */
  /* <U> 检测到屏幕处于离线态 */
  if (!s_oled.online) {
    /* <U> 每 1000ms 重试一次，避免频繁阻塞主循环 */
    if (s_oled.hi2c != NULL && (now - s_last_ui_ms) >= 1000U) {
      /* <U> 更新重试时间戳 */
      s_last_ui_ms = now;
      /* <U> 先执行 I2C2 总线防锁死恢复 */
      OLED_BusRecover(s_oled.hi2c, GPIOB, GPIO_PIN_10, GPIOB, GPIO_PIN_11);
      /* <U> 重新探测并初始化 OLED */
      if (OLED_Init(&s_oled, s_oled.hi2c, OLED_DEFAULT_COL_OFFSET)) {
        /* <U> 清除脏标记 */
        s_ui_dirty = false;
        /* <U> 重连成功后立即恢复当前页面显示 */
        Render_UI(now);
      /* <U> 结束当前代码块。 */
      }
    /* <U> 结束当前代码块。 */
    }
  /* <U> 屏幕在线、存在未绘制变化且距上次刷屏满 50ms */
  } else if (s_ui_dirty && (now - s_last_ui_ms) >= 50U) {
    /* <U> 记录本次刷屏时间戳 */
    s_last_ui_ms = now;
    /* <U> 清除脏标记 */
    s_ui_dirty = false;
    /* <U> 按当前模式执行整屏重绘与脏页推送 */
    Render_UI(now);
  /* <U> 结束当前代码块。 */
  }
/* <U> 函数执行到此结束。 */
}
