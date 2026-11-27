#ifndef __INPUT_H
#define __INPUT_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    KEY_ID_ENC = 0,       /* PA2: 编码器按压 */
    KEY_ID_COLLECT,       /* PB12: Collect 收藏 */
    KEY_ID_FAVORITES,     /* PB13: Favorites 切换收藏 */
    KEY_ID_SCAN,          /* PB14: Scan 自动搜台 */
    KEY_ID_COUNT
} KeyId_t;

typedef enum {
    KEY_EVT_NONE = 0,
    KEY_EVT_PRESS,        /* 消抖确认按下（单次触发） */
    KEY_EVT_LONG_PRESS,   /* 按住达到长按阈值（单次触发） */
    KEY_EVT_RELEASE       /* 消抖确认松开 */
} KeyEventType_t;

typedef struct {
    KeyId_t id;
    KeyEventType_t type;
    uint32_t press_count; /* 该按键累计消抖按下次数 */
} KeyEvent_t;

typedef struct {
    uint16_t hw_cnt;      /* TIM2->CNT 原始 16 位计数值 (0..65535) */
    int32_t  total_raw;   /* 上电以来带符号累计原始增量（自动处理回绕） */
    int16_t  last_diff;   /* 最近一次轮询的非零差值 */
    int16_t  step_delta;  /* 单次扭动(停顿>250ms后重新扭动)累计差值，用于测单定位增量 */
} EncoderState_t;

/* 以下轮询接口使用 HAL_GetTick() 的毫秒值。初始化需要传入编码器定时器。 */
bool Input_Init(TIM_HandleTypeDef *htim_enc);
/* 返回本轮读取的原始增量。out_state 可为空。同一轮选择一个编码器轮询接口。 */
int16_t Input_PollEncoder(uint32_t now_ms, EncoderState_t *out_state);
/* 返回本轮换算出的有符号定位步数，0 表示还没有完成一步。 */
int16_t Input_PollEncoderDetent(uint32_t now_ms);
/* 返回 true 时表示取出一个按键事件，事件内容写入 out_evt。 */
bool Input_PollKeys(uint32_t now_ms, KeyEvent_t *out_evt);
bool Input_IsKeyPressed(KeyId_t id);
const char *Input_GetKeyName(KeyId_t id);

#ifdef __cplusplus
}
#endif

#endif /* __INPUT_H */
