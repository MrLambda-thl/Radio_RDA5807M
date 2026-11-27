/* 输入层。把 TIM2 计数和低电平按键转换成旋钮步数与按键事件。 */
#include "input.h"

#define KEY_SCAN_PERIOD_MS   5U
#define KEY_DEBOUNCE_TICKS   4U    /* 4 * 5ms = 20ms 稳定电平消抖 */
#define KEY_LONG_PRESS_MS    700U  /* 长按判定阈值 700ms */
#define ENC_BURST_RESET_MS   250U  /* 停顿超过 250ms 后下一次旋转重新统计单步差值 */

typedef struct {
    GPIO_TypeDef *port;
    uint16_t      pin;
    const char   *name;
    uint8_t       stable_cnt;
    bool          pressed;
    bool          long_fired;
    uint32_t      press_tick;
    uint32_t      press_count;
} KeyCtx_t;

static KeyCtx_t s_keys[KEY_ID_COUNT] = {
    {ENC_GPIO_Port,       ENC_Pin,       "ENC",       0U, false, false, 0U, 0U},
    {Collect_GPIO_Port,   Collect_Pin,   "Collect",   0U, false, false, 0U, 0U},
    {Favorites_GPIO_Port, Favorites_Pin, "Favorites", 0U, false, false, 0U, 0U},
    {Scan_GPIO_Port,      Scan_Pin,      "Scan",      0U, false, false, 0U, 0U}
};

static TIM_HandleTypeDef *s_htim_enc = NULL;
static uint16_t s_prev_hw_cnt = 0U;
static EncoderState_t s_enc_state = {0};
static uint32_t s_last_enc_move_ms = 0U;
static uint32_t s_last_key_scan_ms = 0U;
static int16_t  s_detent_rem = 0;

/* 简易事件队列，防止同一次扫描多键变化漏事件 */
#define EVT_QUEUE_SIZE 8U
static KeyEvent_t s_evt_q[EVT_QUEUE_SIZE];
static uint8_t s_evt_head = 0U;
static uint8_t s_evt_tail = 0U;

/* 环形队列用 head 写入、tail 读出，留一个空位区分空和满。队列满时丢弃新事件。 */
static void PushKeyEvent(KeyId_t id, KeyEventType_t type, uint32_t count)
{
    uint8_t next = (uint8_t)((s_evt_head + 1U) % EVT_QUEUE_SIZE);
    if (next != s_evt_tail) {
        s_evt_q[s_evt_head].id          = id;
        s_evt_q[s_evt_head].type        = type;
        s_evt_q[s_evt_head].press_count = count;
        s_evt_head = next;
    }
}

/* 开启 TIM2 两路编码器输入，并以当前计数和按键电平作为上电基准。 */
bool Input_Init(TIM_HandleTypeDef *htim_enc)
{
    if (htim_enc == NULL) {
        return false;
    }
    s_htim_enc = htim_enc;
    /* CubeMX 先配置 TIM2。这一行才开启两路输入，硬件根据旋钮 A/B 相自动加减计数。 */
    if (HAL_TIM_Encoder_Start(s_htim_enc, TIM_CHANNEL_ALL) != HAL_OK) {
        return false;
    }

    s_prev_hw_cnt = (uint16_t)__HAL_TIM_GET_COUNTER(s_htim_enc);
    s_enc_state.hw_cnt     = s_prev_hw_cnt;
    s_enc_state.total_raw  = 0;
    s_enc_state.last_diff  = 0;
    s_enc_state.step_delta = 0;

    uint32_t now = HAL_GetTick();
    s_last_enc_move_ms = now;
    s_last_key_scan_ms = now;

    /* 同步初始按键状态，避免上电瞬间误触发 */
    for (uint8_t i = 0; i < KEY_ID_COUNT; i++) {
        bool raw_down = (HAL_GPIO_ReadPin(s_keys[i].port, s_keys[i].pin) == GPIO_PIN_RESET);
        s_keys[i].pressed     = raw_down;
        s_keys[i].stable_cnt  = 0U;
        s_keys[i].long_fired  = raw_down;
        s_keys[i].press_tick  = now;
        s_keys[i].press_count = 0U;
    }

    s_evt_head = 0U;
    s_evt_tail = 0U;
    s_detent_rem = 0;
    return true;
}

/* 以 4 个原始计数为一个定位步，暂存不足一格的有符号余量。 */
int16_t Input_PollEncoderDetent(uint32_t now_ms)
{
    int16_t diff = Input_PollEncoder(now_ms, NULL);
    int16_t steps = 0;

    if (diff != 0) {
        /* 例：先读到 +3，还不够一步。下一次再读到 +2，累计 +5，返回 +1 步并留下 +1。 */
        s_detent_rem = (int16_t)(s_detent_rem + diff);
        while (s_detent_rem >= 4) {
            steps++;
            s_detent_rem = (int16_t)(s_detent_rem - 4);
        }
        while (s_detent_rem <= -4) {
            steps--;
            s_detent_rem = (int16_t)(s_detent_rem + 4);
        }
    } else if (s_detent_rem != 0 && (now_ms - s_last_enc_move_ms) >= 70U) {
        /* 适配实测每定位 3~5 脉冲：停顿 70ms 后，±3 吸附为 1 步，±1/±2 余量清零防误跳 */
        if (s_detent_rem >= 3) {
            steps++;
        } else if (s_detent_rem <= -3) {
            steps--;
        }
        s_detent_rem = 0;
    }

    return steps;
}

int16_t Input_PollEncoder(uint32_t now_ms, EncoderState_t *out_state)
{
    if (s_htim_enc == NULL) {
        return 0;
    }

    uint16_t cur_cnt = (uint16_t)__HAL_TIM_GET_COUNTER(s_htim_enc);
    /* 利用有符号 16 位补码减法天然处理 0 <-> 65535 计数器回绕 */
    /* 例：计数从 65534 跳到 1，实际前进 3 格。差值 -65533 取低 16 位后为 +3。
     * 反向同理得到 -3，前提是两次轮询之间的净变化少于 32768。 */
    int16_t diff = (int16_t)(cur_cnt - s_prev_hw_cnt);
    s_prev_hw_cnt = cur_cnt;
    s_enc_state.hw_cnt = cur_cnt;

    if (diff != 0) {
        if ((now_ms - s_last_enc_move_ms) > ENC_BURST_RESET_MS) {
            s_enc_state.step_delta = diff;
        } else {
            s_enc_state.step_delta = (int16_t)(s_enc_state.step_delta + diff);
        }
        s_last_enc_move_ms    = now_ms;
        s_enc_state.last_diff = diff;
        s_enc_state.total_raw += (int32_t)diff;
    }

    if (out_state != NULL) {
        *out_state = s_enc_state;
    }
    return diff;
}

/* 先按时间间隔采样，再弹出一个事件。调用方可循环读取，直到队列为空。 */
bool Input_PollKeys(uint32_t now_ms, KeyEvent_t *out_evt)
{
    if ((now_ms - s_last_key_scan_ms) >= KEY_SCAN_PERIOD_MS) {
        s_last_key_scan_ms = now_ms;

        for (uint8_t i = 0; i < KEY_ID_COUNT; i++) {
            KeyCtx_t *k = &s_keys[i];
            /* 本板按键有上拉。松开为高电平，按下接地时读到 GPIO_PIN_RESET。 */
            bool raw_down = (HAL_GPIO_ReadPin(k->port, k->pin) == GPIO_PIN_RESET);

            /* 连续四次采样不同才改变确认状态，抖回原电平就清零。 */
            if (raw_down != k->pressed) {
                k->stable_cnt++;
                /* 两次采样至少隔 5 ms，连续 4 次都读到新状态才确认。中途抖回去，计数会清零。 */
                if (k->stable_cnt >= KEY_DEBOUNCE_TICKS) {
                    k->stable_cnt = 0U;
                    k->pressed    = raw_down;
                    if (raw_down) {
                        k->press_tick = now_ms;
                        k->long_fired = false;
                        k->press_count++;
                        PushKeyEvent((KeyId_t)i, KEY_EVT_PRESS, k->press_count);
                    } else {
                        PushKeyEvent((KeyId_t)i, KEY_EVT_RELEASE, k->press_count);
                    }
                }
            } else {
                k->stable_cnt = 0U;
                /* 从确认按下起计算约 700 ms，long_fired 确保按住期间只发一次长按事件。 */
                if (k->pressed && !k->long_fired &&
                    (now_ms - k->press_tick) >= KEY_LONG_PRESS_MS) {
                    k->long_fired = true;
                    PushKeyEvent((KeyId_t)i, KEY_EVT_LONG_PRESS, k->press_count);
                }
            }
        }
    }

    /* 读写位置不同表示队列里还有事件。取模让读位置走到数组末尾后回到开头。 */
    if (s_evt_tail != s_evt_head) {
        if (out_evt != NULL) {
            *out_evt = s_evt_q[s_evt_tail];
        }
        s_evt_tail = (uint8_t)((s_evt_tail + 1U) % EVT_QUEUE_SIZE);
        return true;
    }
    return false;
}

bool Input_IsKeyPressed(KeyId_t id)
{
    if (id >= KEY_ID_COUNT) {
        return false;
    }
    return s_keys[id].pressed;
}

const char *Input_GetKeyName(KeyId_t id)
{
    if (id >= KEY_ID_COUNT) {
        return "?";
    }
    return s_keys[id].name;
}
