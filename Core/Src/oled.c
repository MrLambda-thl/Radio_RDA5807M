/**
 * ============================================================================
 * @file    oled.c
 * @brief   1.3 寸 SH1106 / 0.96 寸 SSD1306 单色 OLED 显示驱动实现
 *
 * 【实现架构】
 * 1. 双缓冲差异刷新：维护当前显存 s_oled_gram[8][128] 与上次已发送显存
 *    s_oled_prev[8][128]。调用 OLED_Update() 时逐页对比，只通过 I2C 推送内容
 *    发生变化的页，显著降低 I2C2 总线占用时间，避免主循环阻塞漏收 RDS 包。
 * 2. I2C 总线容错恢复：提供 OLED_BusRecover()，当 STM32F1 硬件 I2C 因热复位
 *    或电源抖动陷入 BUSY 锁死时，临时将引脚切换为开漏输出，模拟 9 个 SCL 时钟
 *    脉冲 + STOP 时序释放从机，再重新初始化 I2C 外设。
 * 3. 基础图形与 5x7 缩放点阵字体：字模表独立存放于 oled_font.h，本文件提供
 *    画点、水平线、空心/实心矩形及任意整数倍放大 ASCII 字符与字符串绘制。
 * ============================================================================
 */
/* OLED 驱动。绘图先写内存，OLED_Update() 再通过 I2C 发送到屏幕。 */
/* <U> 引入本模块对外接口与句柄结构体定义 */
#include "oled.h"
/* <U> 引入 5x7 ASCII 点阵字模表 s_font5x7 */
#include "oled_font.h"
/* <U> 引入 memset / memcpy / memcmp 内存操作函数 */
#include <string.h>
/* <U> 使用 snprintf 格式化频率和 RDS 文本。 */
#include <stdio.h>

/* ============================================================================
 * 私有常量与模块级显存缓冲区
 * ============================================================================ */
/* <U> 单次 I2C 写命令超时上限（25 毫秒） */
#define OLED_I2C_TIMEOUT_MS 25U

/* 每页 8 行，数组的一个字节表示同一列中垂直排列的 8 个像素。 */
/* <U> 当前待显示帧缓冲：8 页 × 128 列 = 1024 字节 */
static uint8_t s_oled_gram[OLED_HEIGHT / 8U][OLED_WIDTH];
/* 保存已成功发送的画面，供下一次刷新比较。 */
/* <U> 上一帧已写入屏幕的影子缓冲，用于脏页比对 */
static uint8_t s_oled_prev[OLED_HEIGHT / 8U][OLED_WIDTH];
/* <U> 强制全量 8 页刷新标志（首次初始化或传输失败后置位） */
static bool    s_force_full_sync = true;

/* ============================================================================
 * 函数：OLED_WriteCmd
 * 功能：向 OLED 控制器发送单字节控制指令
 * 参数：oled - OLED 设备句柄指针；cmd - 8 位控制命令字
 * 返回：true 表示 I2C 发送成功，false 表示超时或无应答
 * ============================================================================ */
/* <U> 向 OLED 控制器发送一个命令字节。 */
static bool OLED_WriteCmd(OLED_HandleTypeDef *oled, uint8_t cmd)
/* <U> 从这里开始执行上方定义的代码块。 */
{
    /* I2C 控制字节 0x00 表示后面是指令，0x40 表示后面是显示数据。 */
    /* <U> 构造 2 字节 I2C 帧：[控制字 0x00, 命令字节] */
    uint8_t buf[2] = {0x00U, cmd};
    /* <U> 7 位地址左移 1 位转为 HAL 要求的 8 位写地址 */
    return (HAL_I2C_Master_Transmit(oled->hi2c, (uint16_t)(oled->addr7 << 1U),
                                    /* <U> 发送命令并返回是否成功 */
                                    buf, sizeof(buf), OLED_I2C_TIMEOUT_MS) == HAL_OK);
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：OLED_BusRecover
 * 功能：解除 STM32F1 硬件 I2C 总线 BUSY 锁死或从机拉低 SDA 导致的卡死
 * 原理：若检测到 I2C 处于 BUSY 或 SDA 为低，先反初始化硬件 I2C，将 SCL/SDA
 *       临时配置为开漏 GPIO，输出 9 个 SCL 时钟脉冲让从机吐完未完成字节并释放
 *       SDA，再模拟标准 STOP 条件，最后重新初始化硬件 I2C。
 * ============================================================================ */
/* 防止 STM32F1 硬件 I2C 在热复位后因从机拉低 SDA 触发 BUSY 锁死 */
/* <U> 指定要恢复的总线和 SCL 引脚，准备释放被占用的 I²C 总线。 */
void OLED_BusRecover(I2C_HandleTypeDef *hi2c, GPIO_TypeDef *scl_port, uint16_t scl_pin,
                     /* <U> 指定同一条总线上的 SDA 数据引脚。 */
                     GPIO_TypeDef *sda_port, uint16_t sda_pin)
/* <U> 从这里开始执行上方定义的代码块。 */
{
    /* <U> 若 I2C 外设未置位 BUSY 标志 */
    if (__HAL_I2C_GET_FLAG(hi2c, I2C_FLAG_BUSY) == RESET &&
        /* <U> 且 SDA 数据线处于正常空闲高电平 */
        HAL_GPIO_ReadPin(sda_port, sda_pin) == GPIO_PIN_SET) {
        /* <U> 总线状态健康，无需恢复直接返回 */
        return;
    /* <U> 结束当前代码块。 */
    }

    /* 暂时改为开漏 GPIO，手动给出 9 个时钟，尝试让从机结束未完成的传输。 */
    /* <U> 先关闭硬件 I2C 外设以释放对引脚的复用接管 */
    HAL_I2C_DeInit(hi2c);

    /* <U> 定义并清零 GPIO 初始化配置结构体 */
    GPIO_InitTypeDef gpio = {0};
    /* <U> 配置为通用开漏输出（符合 I2C 线与电气规范） */
    gpio.Mode  = GPIO_MODE_OUTPUT_OD;
    /* <U> 设置高速翻转驱动能力 */
    gpio.Speed = GPIO_SPEED_FREQ_HIGH;
    /* <U> 选中 SCL 时钟引脚 */
    gpio.Pin   = scl_pin;
    /* <U> 将 SCL 引脚初始化为开漏输出 */
    HAL_GPIO_Init(scl_port, &gpio);
    /* <U> 选中 SDA 数据引脚 */
    gpio.Pin   = sda_pin;
    /* <U> 将 SDA 引脚初始化为开漏输出 */
    HAL_GPIO_Init(sda_port, &gpio);

    /* <U> 释放 SDA 为高阻（由外部上拉电阻拉高） */
    HAL_GPIO_WritePin(sda_port, sda_pin, GPIO_PIN_SET);
    /* <U> 循环产生 9 个 SCL 时钟周期（8 位数据 + 1 位 ACK） */
    for (uint8_t i = 0; i < 9U; i++) {
        /* <U> 拉低 SCL */
        HAL_GPIO_WritePin(scl_port, scl_pin, GPIO_PIN_RESET);
        /* <U> 保持低电平 1ms */
        HAL_Delay(1);
        /* <U> 释放 SCL 为高电平 */
        HAL_GPIO_WritePin(scl_port, scl_pin, GPIO_PIN_SET);
        /* <U> 保持高电平 1ms */
        HAL_Delay(1);
    /* <U> 结束本轮循环体。 */
    }

    /* 发送 STOP 条件：在 SCL 为高电平期间，让 SDA 由低跳变为高 */
    /* <U> 先拉低 SDA */
    HAL_GPIO_WritePin(sda_port, sda_pin, GPIO_PIN_RESET);
    /* <U> 保持建立时间 1ms */
    HAL_Delay(1);
    /* <U> 拉高 SCL */
    HAL_GPIO_WritePin(scl_port, scl_pin, GPIO_PIN_SET);
    /* <U> 保持建立时间 1ms */
    HAL_Delay(1);
    /* <U> 在 SCL 高电平时释放 SDA 产生 STOP 信号 */
    HAL_GPIO_WritePin(sda_port, sda_pin, GPIO_PIN_SET);
    /* <U> 等待总线稳定 1ms */
    HAL_Delay(1);

    /* <U> 重新初始化硬件 I2C 外设并恢复引脚复用功能 */
    HAL_I2C_Init(hi2c);
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：OLED_ScanAddress
 * 功能：在 I2C 总线上自动探测 OLED 的 7 位从机地址
 * 策略：优先尝试最常见的 0x3C / 0x3D 以加速启动；若均无应答，再遍历有效 7 位
 *       地址空间 0x08 ~ 0x77。
 * 返回：找到的 7 位地址；返回 0x00 表示总线上无任何设备应答
 * ============================================================================ */
/* <U> 探测 OLED 可能响应的 I²C 地址。 */
uint8_t OLED_ScanAddress(I2C_HandleTypeDef *hi2c)
/* <U> 从这里开始执行上方定义的代码块。 */
{
    /* 优先探测常见 OLED 地址 0x3C / 0x3D */
    /* <U> 常见 OLED 模块默认 SA0=0 (0x3C) 或 SA0=1 (0x3D) */
    const uint8_t preferred[2] = {0x3CU, 0x3DU};
    /* <U> 依次检测两个优先地址 */
    for (uint8_t i = 0; i < 2U; i++) {
        /* <U> 尝试 2 次握手，超时 15ms */
        if (HAL_I2C_IsDeviceReady(hi2c, (uint16_t)(preferred[i] << 1U), 2U, 15U) == HAL_OK) {
            /* <U> 收到 ACK，立即返回该 7 位地址 */
            return preferred[i];
        /* <U> 结束当前代码块。 */
        }
    /* <U> 结束本轮循环体。 */
    }
    /* <U> 遍历标准 7 位 I2C 合法设备地址区间 0x08..0x77 */
    for (uint8_t addr = 0x08U; addr <= 0x77U; addr++) {
        /* <U> 尝试 2 次握手，超时 10ms */
        if (HAL_I2C_IsDeviceReady(hi2c, (uint16_t)(addr << 1U), 2U, 10U) == HAL_OK) {
            /* <U> 发现应答设备，返回其 7 位地址 */
            return addr;
        /* <U> 结束当前代码块。 */
        }
    /* <U> 结束本轮循环体。 */
    }
    /* <U> 全总线无应答，返回 0 表示未发现屏幕 */
    return 0x00U;
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：OLED_Init
 * 功能：绑定 I2C 句柄与列偏移，自动探测地址，下发控制器初始化序列并清屏
 * 参数：oled - 设备句柄；hi2c - 硬件 I2C 句柄；col_offset - 列偏移（SH1106=2）
 * 返回：true 表示初始化并首帧刷屏成功，false 表示设备离线或通信失败
 * ============================================================================ */
/* <U> 绑定屏幕总线并按给定列偏移初始化控制器。 */
bool OLED_Init(OLED_HandleTypeDef *oled, I2C_HandleTypeDef *hi2c, uint8_t col_offset)
/* <U> 从这里开始执行上方定义的代码块。 */
{
    /* <U> 空指针防呆检查 */
    if (oled == NULL || hi2c == NULL) {
        /* <U> 参数无效直接返回失败 */
        return false;
    /* <U> 结束当前代码块。 */
    }

    /* <U> 保存底层 I2C 外设句柄 */
    oled->hi2c       = hi2c;
    /* <U> 保存显存起始列偏移（1.3 寸 SH1106 为 2） */
    oled->col_offset = col_offset;
    /* <U> 初始标记为离线，待完整初始化后再置位 */
    oled->online     = false;

    /* <U> 扫描总线查找 OLED 7 位地址 */
    uint8_t detected = OLED_ScanAddress(hi2c);
    /* <U> 扫到则使用实测地址，否则默认填 0x3C */
    oled->addr7 = (detected != 0x00U) ? detected : 0x3CU;
    /* <U> 若未扫描到任何 I2C 从机 */
    if (detected == 0x00U) {
        /* <U> 直接返回初始化失败 */
        return false;
    /* <U> 结束当前代码块。 */
    }

    /* 同时兼容 SH1106 (1.3") 与 SSD1306 (0.96") 的页寻址初始化序列 */
    /* <U> 只读常量初始化指令表 */
    static const uint8_t init_cmds[] = {
        /* <U> 0xAE：关闭显示（初始化期间防止花屏） */
        0xAEU,
        /* <U> 0xD5 0x80：设置显示时钟分频比与内部振荡频率默认值 */
        0xD5U, 0x80U,
        /* <U> 0xA8 0x3F：设置多路复用率 MUX 为 1/64（64 行） */
        0xA8U, 0x3FU,
        /* <U> 0xD3 0x00：设置显示垂直偏移为 0 行 */
        0xD3U, 0x00U,
        /* <U> 0x40：设置显存显示起始行为第 0 行 */
        0x40U,
        /* <U> 0x8D 0x14：开启内部电荷泵（SSD1306 必需；SH1106 忽略或默认开启） */
        0x8DU, 0x14U,
        /* <U> 0xA1：段重映射（列地址 127 映射到 SEG0，实现正常左右方向） */
        0xA1U,
        /* <U> 0xC8：COM 输出扫描方向反向（从 COM63 到 COM0，实现正常上下方向） */
        0xC8U,
        /* <U> 0xDA 0x12：设置 COM 引脚硬件配置（交替模式，禁用左右反置） */
        0xDAU, 0x12U,
        /* <U> 0x81 0xCF：设置屏幕亮度/对比度为较高值 0xCF */
        0x81U, 0xCFU,
        /* <U> 0xD9 0xF1：设置预充电周期（Phase1=1, Phase2=15） */
        0xD9U, 0xF1U,
        /* <U> 0xDB 0x40：设置 VCOMH 取消选择电平倍率 */
        0xDBU, 0x40U,
        /* <U> 0xA4：退出全亮测试，恢复按 GDDRAM 内容正常显示 */
        0xA4U,
        /* <U> 0xA6：设置为正常正显模式（1=点亮，0=熄灭） */
        0xA6U,
        /* <U> 0xAF：开启 OLED 显示输出 */
        0xAFU
    /* <U> 结束这组数据的定义。 */
    };

    /* <U> 逐字节下发全部初始化指令 */
    for (size_t i = 0; i < sizeof(init_cmds); i++) {
        /* <U> 若任意一条指令发送失败 */
        if (!OLED_WriteCmd(oled, init_cmds[i])) {
            /* <U> 中止初始化并返回失败 */
            return false;
        /* <U> 结束当前代码块。 */
        }
    /* <U> 结束本轮循环体。 */
    }

    /* <U> 清空片内 1024 字节帧缓冲为全黑 */
    OLED_Clear();
    /* <U> 标记下一帧强制全量 8 页同步以清掉屏幕残留噪点 */
    s_force_full_sync = true;
    /* <U> 立即执行首帧刷屏并根据结果设置在线状态 */
    oled->online = OLED_Update(oled);
    /* <U> 返回最终初始化结果 */
    return oled->online;
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：OLED_Update
 * 功能：将内存帧缓冲 s_oled_gram 同步到 OLED 显存（支持按页差异增量刷新）
 * 流程：遍历 0..7 页，若未强制全刷且与上一帧 s_oled_prev 一致则跳过；否则
 *       先发页/列寻址命令，再一次连续发送 128 字节该页像素数据。
 * 返回：true 表示全部脏页写入成功，false 表示总线出错并标记离线
 * ============================================================================ */
/* 逐页设置页号和起始列，再写入该页的像素。发送失败时标记下次全量同步。 */
/* <U> 将帧缓冲中需要更新的页发送给 OLED。 */
bool OLED_Update(OLED_HandleTypeDef *oled)
/* <U> 从这里开始执行上方定义的代码块。 */
{
    /* <U> 句柄有效性检查 */
    if (oled == NULL || oled->hi2c == NULL) {
        /* <U> 无效句柄直接返回 */
        return false;
    /* <U> 结束当前代码块。 */
    }

    /* 每页宽 128 列，发送一页要用 1 个控制字节加 128 个像素字节。 */
    /* <U> 构造单页数据发送缓冲区（129 字节） */
    uint8_t tx_buf[1U + OLED_WIDTH];
    /* <U> Co=0, D/C#=1：后续全部字节连续写入 GDDRAM 显存 */
    tx_buf[0] = 0x40U;

    /* <U> 循环处理第 0 页至第 7 页（每页 8 像素高） */
    for (uint8_t page = 0; page < (OLED_HEIGHT / 8U); page++) {
        /* 增量脏页刷新：仅发送内容发生变化的页，大幅缩短 I2C2 占用时间以防漏收 RDS 包 */
        /* <U> 若当前不需要强制全屏同步 */
        if (!s_force_full_sync &&
            /* <U> 且本页 128 字节与上次已发画面完全一致 */
            memcmp(s_oled_gram[page], s_oled_prev[page], OLED_WIDTH) == 0) {
            /* <U> 跳过本页 I2C 传输，节省总线时间 */
            continue;
        /* <U> 结束当前代码块。 */
        }

        /* 页号决定纵向位置，列地址拆成高低四位分别发送。 */
        /* <U> 取出起始列偏移（SH1106 为 2，SSD1306 为 0） */
        uint8_t col = oled->col_offset;
        /* <U> 打包 3 条寻址命令为 1 次 I2C 连续事务 */
        uint8_t pos_cmds[4] = {
            /* <U> 控制字节 0x00：后续全部为命令字节 */
            0x00U,
            /* <U> 0xB0~0xB7：设置当前目标页地址 */
            (uint8_t)(0xB0U | page),
            /* <U> 0x00~0x0F：设置起始列地址的低 4 位 */
            (uint8_t)(0x00U | (col & 0x0FU)),
            /* <U> 0x10~0x1F：设置起始列地址的高 4 位 */
            (uint8_t)(0x10U | ((col >> 4U) & 0x0FU))
        /* <U> 结束这组数据的定义。 */
        };

        /* <U> 发送页/列定位命令包 */
        if (HAL_I2C_Master_Transmit(oled->hi2c, (uint16_t)(oled->addr7 << 1U),
                                    /* <U> 检查是否超时或 NACK */
                                    pos_cmds, sizeof(pos_cmds), OLED_I2C_TIMEOUT_MS) != HAL_OK) {
            /* <U> 标记屏幕掉线，供主循环触发恢复 */
            oled->online = false;
            /* <U> 恢复后强制全量重绘全部 8 页 */
            s_force_full_sync = true;
            /* <U> 本次刷新失败 */
            return false;
        /* <U> 结束当前代码块。 */
        }

        /* <U> 将本页 128 字节像素数据拷贝到发送缓冲区偏移 1 处 */
        memcpy(&tx_buf[1], s_oled_gram[page], OLED_WIDTH);
        /* <U> 连续发送 129 字节（控制字 + 128 像素列） */
        if (HAL_I2C_Master_Transmit(oled->hi2c, (uint16_t)(oled->addr7 << 1U),
                                    /* <U> 数据包较长，超时放宽为 2 倍（50ms） */
                                    tx_buf, sizeof(tx_buf), OLED_I2C_TIMEOUT_MS * 2U) != HAL_OK) {
            /* <U> 标记屏幕掉线 */
            oled->online = false;
            /* <U> 下次恢复后强制全量同步 */
            s_force_full_sync = true;
            /* <U> 本次刷新失败 */
            return false;
        /* <U> 结束当前代码块。 */
        }
        /* 写成功后才记录这一页。下一帧这一页没变化，就可以跳过传输。 */
        /* <U> 更新本页影子缓存，记录屏幕最新内容 */
        memcpy(s_oled_prev[page], s_oled_gram[page], OLED_WIDTH);
    /* <U> 结束本轮循环体。 */
    }

    /* <U> 全部脏页发送成功，清除强制全刷标志 */
    s_force_full_sync = false;
    /* <U> 确认屏幕在线 */
    oled->online = true;
    /* <U> 返回刷新成功 */
    return true;
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 基础清屏与填充函数
 * ============================================================================ */
/* <U> 将画面缓冲清为黑色。 */
void OLED_Clear(void)
/* <U> 从这里开始执行上方定义的代码块。 */
{
    /* <U> 将 1024 字节显存全部清零（熄灭所有像素） */
    memset(s_oled_gram, 0x00, sizeof(s_oled_gram));
/* <U> 函数执行到此结束。 */
}

/* <U> 按给定颜色填满画面缓冲。 */
void OLED_Fill(uint8_t color)
/* <U> 从这里开始执行上方定义的代码块。 */
{
    /* <U> color 非 0 填 0xFF（全亮），否则填 0x00（全黑） */
    memset(s_oled_gram, color ? 0xFF : 0x00, sizeof(s_oled_gram));
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：OLED_DrawPixel
 * 功能：在内存帧缓冲中绘制单个像素点
 * 参数：(x, y) 为像素坐标；color=1 点亮，color=0 熄灭
 * ============================================================================ */
/* <U> 修改坐标 (x,y) 对应的一个像素。 */
void OLED_DrawPixel(uint8_t x, uint8_t y, uint8_t color)
/* <U> 从这里开始执行上方定义的代码块。 */
{
    /* <U> 越界裁剪检查：超出 128x64 范围直接忽略 */
    if (x >= OLED_WIDTH || y >= OLED_HEIGHT) {
        /* <U> 防止数组越界写坏内存 */
        return;
    /* <U> 结束当前代码块。 */
    }
    /* y 除以 8 得到页号，余数定位该字节内的位。只修改目标像素。 */
    /* 例：y=10 对应下标为 1 的页和 bit 2。点亮用按位或，熄灭用掩码取反后按位与。 */
    /* <U> 计算 y % 8 对应的单比特位掩码 */
    uint8_t mask = (uint8_t)(1U << (y & 0x07U));
    /* <U> 若需点亮像素 */
    if (color) {
        /* <U> 对应页（y / 8）、列 x 的目标位置 1 */
        s_oled_gram[y >> 3U][x] |= mask;
    /* <U> 若需熄灭像素 */
    } else {
        /* <U> 对应页、列 x 的目标位清 0 */
        s_oled_gram[y >> 3U][x] &= (uint8_t)(~mask);
    /* <U> 结束当前代码块。 */
    }
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：OLED_DrawHLine / OLED_DrawRect / OLED_FillRect
 * 功能：基础二维几何图形绘制（水平线、空心矩形边框、实心矩形填充）
 * ============================================================================ */
/* <U> 从指定坐标绘制一条宽 w 像素的水平线。 */
void OLED_DrawHLine(uint8_t x, uint8_t y, uint8_t w, uint8_t color)
/* <U> 从这里开始执行上方定义的代码块。 */
{
    /* <U> 从左到右依次遍历 w 个像素列 */
    for (uint8_t dx = 0U; dx < w; dx++) {
        /* <U> 绘制水平线上的每一个像素 */
        OLED_DrawPixel((uint8_t)(x + dx), y, color);
    /* <U> 结束本轮循环体。 */
    }
/* <U> 函数执行到此结束。 */
}

/* <U> 绘制矩形的四条边。 */
void OLED_DrawRect(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint8_t color)
/* <U> 从这里开始执行上方定义的代码块。 */
{
    /* <U> 宽或高为 0 时无需绘制，同时避免 h-1 / w-1 下溢 */
    if (w == 0U || h == 0U) {
        /* <U> 直接返回 */
        return;
    /* <U> 结束当前代码块。 */
    }
    /* <U> 绘制矩形的上下两条水平边 */
    for (uint8_t dx = 0; dx < w; dx++) {
        /* <U> 上边框像素 */
        OLED_DrawPixel((uint8_t)(x + dx), y, color);
        /* <U> 下边框像素 */
        OLED_DrawPixel((uint8_t)(x + dx), (uint8_t)(y + h - 1U), color);
    /* <U> 结束本轮循环体。 */
    }
    /* <U> 绘制矩形的左右两条垂直边 */
    for (uint8_t dy = 0; dy < h; dy++) {
        /* <U> 左边框像素 */
        OLED_DrawPixel(x, (uint8_t)(y + dy), color);
        /* <U> 右边框像素 */
        OLED_DrawPixel((uint8_t)(x + w - 1U), (uint8_t)(y + dy), color);
    /* <U> 结束本轮循环体。 */
    }
/* <U> 函数执行到此结束。 */
}

/* <U> 填充宽 w、高 h 的矩形区域。 */
void OLED_FillRect(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint8_t color)
/* <U> 从这里开始执行上方定义的代码块。 */
{
    /* <U> 外层循环遍历矩形高度方向每一行 */
    for (uint8_t dy = 0U; dy < h; dy++) {
        /* <U> 内层循环遍历矩形宽度方向每一列 */
        for (uint8_t dx = 0U; dx < w; dx++) {
            /* <U> 填充矩形内部像素 */
            OLED_DrawPixel((uint8_t)(x + dx), (uint8_t)(y + dy), color);
        /* <U> 结束本轮循环体。 */
        }
    /* <U> 结束本轮循环体。 */
    }
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：OLED_DrawChar
 * 功能：在 (x, y) 处按 5x7 字模 + 1 列字距 + 1 行行距（共 6x8 单元格）绘制字符
 * 参数：ch - ASCII 字符；scale - 整数放大倍数（1=6x8，2=12x16）；color - 前景色
 * 说明：采用不透明背景覆盖绘制（背景色自动取前景反色），直接覆盖旧字无需先清区
 * ============================================================================ */
/* (x, y) 是字符左上角。scale 是整数放大倍数，color 是字形颜色。 */
/* <U> 按给定倍率绘制一个字模字符。 */
void OLED_DrawChar(uint8_t x, uint8_t y, char ch, uint8_t scale, uint8_t color)
/* <U> 从这里开始执行上方定义的代码块。 */
{
    /* <U> 防止调用方传入 0 倍缩放导致字符不可见 */
    if (scale == 0U) {
        /* <U> 修正为最小 1 倍 */
        scale = 1U;
    /* <U> 结束当前代码块。 */
    }
    /* 找不到字模时显示问号。空格是字模表的第 0 项。 */
    /* <U> 超出可打印 ASCII 范围 (0x20..0x7E) */
    if (ch < ' ' || ch > '~') {
        /* <U> 替换为 '?' 防止字模数组越界 */
        ch = '?';
    /* <U> 结束当前代码块。 */
    }
    /* <U> 查表定位该字符对应的 5 字节列字模首地址 */
    const uint8_t *glyph = s_font5x7[(uint8_t)(ch - ' ')];

    /* 前五列来自字模，第六列留作字间距。第八行也是背景。 */
    /* <U> 遍历字符单元格的 6 列（0..4 字形，5 为字距） */
    for (uint8_t col = 0; col < 6U; col++) {
        /* <U> 取当前列 8 位像素掩码，第 6 列固定为全背景 0x00 */
        uint8_t bits = (col < 5U) ? glyph[col] : 0x00U;
        /* <U> 遍历该列的 8 行（bit0 为最顶行，bit7 为底行行距） */
        for (uint8_t row = 0; row < 8U; row++) {
            /* 取出这一行对应的位，背景用与字形相反的颜色。 */
            /* 若这一列是 0x5F，取 bit 5 得到 0，于是这一行写背景色，形成感叹号中间的空行。 */
            /* <U> 提取第 row 行的点阵位（1=前景笔画，0=背景） */
            uint8_t px_on = (bits >> row) & 0x01U;
            /* <U> 前景用 color，背景取反色（支持反白胶囊标签） */
            uint8_t draw_val = px_on ? color : (color ? 0U : 1U);
            /* 放大时用 scale × scale 的方块绘制一个字模像素。 */
            /* <U> 纵向放大循环 */
            for (uint8_t sy = 0; sy < scale; sy++) {
                /* <U> 横向放大循环 */
                for (uint8_t sx = 0; sx < scale; sx++) {
                    /* <U> 计算放大后目标像素 X 坐标 */
                    OLED_DrawPixel((uint8_t)(x + col * scale + sx),
                                   /* <U> 计算放大后目标像素 Y 坐标 */
                                   (uint8_t)(y + row * scale + sy),
                                   /* <U> 写入帧缓冲 */
                                   draw_val);
                /* <U> 结束本轮循环体。 */
                }
            /* <U> 结束本轮循环体。 */
            }
        /* <U> 结束本轮循环体。 */
        }
    /* <U> 结束本轮循环体。 */
    }
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 函数：OLED_DrawString
 * 功能：从 (x, y) 起横向连续绘制 ASCII 字符串，遇到 '\0' 或屏幕右边界停止
 * ============================================================================ */
/* <U> 依次绘制字符串中的字符，使用指定缩放倍率和颜色。 */
void OLED_DrawString(uint8_t x, uint8_t y, const char *str, uint8_t scale, uint8_t color)
/* <U> 从这里开始执行上方定义的代码块。 */
{
    /* <U> 空字符串指针保护 */
    if (str == NULL) {
        /* <U> 直接返回 */
        return;
    /* <U> 结束当前代码块。 */
    }
    /* <U> 缩放倍数防呆 */
    if (scale == 0U) {
        /* <U> 默认 1 倍 */
        scale = 1U;
    /* <U> 结束当前代码块。 */
    }
    /* 按字符总宽度推进光标，右侧放不下整个字符时停止。 */
    /* <U> 每个字符占用的水平步进像素数（6 列 × 缩放倍数） */
    uint8_t step = (uint8_t)(6U * scale);
    /* <U> 初始化当前字符绘制横坐标光标 */
    uint8_t cx = x;
    /* <U> 循环直到遇到字符串结束符 '\0' */
    while (*str != '\0') {
        /* <U> 若剩余水平空间不足以完整放下当前字符 */
        if ((uint16_t)cx + step > OLED_WIDTH) {
            /* <U> 停止绘制，避免字符在右边界被半截截断 */
            break;
        /* <U> 结束当前代码块。 */
        }
        /* <U> 绘制当前单个字符 */
        OLED_DrawChar(cx, y, *str, scale, color);
        /* <U> 光标向右推进一个字符宽度 */
        cx = (uint8_t)(cx + step);
        /* <U> 指针移向下一个字符 */
        str++;
    /* <U> 结束本轮循环体。 */
    }
/* <U> 函数执行到此结束。 */
}

/* ============================================================================
 * 极简三页面 UI 绘制模块
 * 包含：4 格信号强度条、频率主界面、收藏夹选台列表、自动扫频进度界面
 * ============================================================================ */

/* <U> 把 RSSI 换算为主界面的四级阶梯信号条。 */
static void Draw_SignalBars(uint8_t rssi) {
  /* 四格共用底边，达到对应 RSSI 阈值时填满该格，未达到则画空心框。 */
  /* <U> 4 格信号柱对应的 RSSI 点亮门限 */
  static const uint8_t thresholds[] = {15U, 30U, 45U, 60U};
  /* <U> 从左到右绘制第 0..3 格阶梯柱 */
  for (uint8_t i = 0U; i < sizeof(thresholds); i++) {
    /* <U> 横坐标：104, 110, 116, 122（每格宽 4，间隔 2） */
    uint8_t x = (uint8_t)(104U + i * 6U);
    /* <U> 柱高递增：3, 5, 7, 9 像素 */
    uint8_t h = (uint8_t)(3U + i * 2U);
    /* <U> 统一底边对齐在 y=10，向上计算顶边坐标 */
    uint8_t y = (uint8_t)(11U - h);
    /* <U> 当前信号强度达到该格门限 */
    if (rssi >= thresholds[i]) {
      /* <U> 绘制实心亮格 */
      OLED_FillRect(x, y, 4U, h, 1U);
    /* <U> 未达到该格门限 */
    } else {
      /* <U> 绘制空心边框格 */
      OLED_DrawRect(x, y, 4U, h, 1U);
    /* <U> 结束当前代码块。 */
    }
  /* <U> 结束本轮循环体。 */
  }
/* <U> 函数执行到此结束。 */
}

/* ----------------------------------------------------------------------------
 * 页面 1：频率主界面（OLED_DrawFrequencyPage）
 * 布局（128x64）：
 *   y=3..11  ：顶栏（左 "FM" / "FM *"，右 "ST"/"MO" + 4 格信号条）+ y=13 分割线
 *   y=17..32 ：居中 2 倍大字频率 "XX.XX MHz" + y=35 分割线
 *   y=39..55 ：RDS 信息两行（PS 台名 + PTY 节目类型 / PI 电台码）
 *   y=56..63 ：临时反白提示条（收藏/停止等操作反馈，超时自动隐藏）
 * ---------------------------------------------------------------------------- */
/* <U> 绘制频率主界面和当前有效的 RDS 字段。 */
void OLED_DrawFrequencyPage(uint16_t frequency, bool favorite, bool stereo, uint8_t rssi,
                            /* <U> ps 为空时显示无 RDS；badge 为空时隐藏提示条。 */
                            const char *ps, const char *pty, uint16_t pi, const char *badge) {
  /* <U> 临时字符串格式化缓冲区 */
  char buf[24];

  /* <U> 清空片内显存帧缓冲 */
  OLED_Clear();

  /* <U> 左上角绘制模式标识，若当前台已收藏则附带星号 "*" */
  OLED_DrawString(4U, 3U,
                  /* <U> 已收藏的频道在 FM 后显示星号，其他频道显示 FM。 */
                  favorite ? "FM *" : "FM",
                  /* <U> 按一倍字号和亮色像素绘制这个标签。 */
                  1U, 1U);
  /* <U> 右上角绘制立体声(ST) / 单声道(MO) 标识 */
  OLED_DrawString(86U, 3U, stereo ? "ST" : "MO", 1U, 1U);
  /* <U> 最右上角绘制 4 格 RSSI 信号强度柱 */
  Draw_SignalBars(rssi);
  /* <U> 绘制顶栏下方水平分割线 */
  OLED_DrawHLine(4U, 13U, 120U, 1U);

  /* <U> 格式化大字频率字符串，如 "97.70 MHz" */
  snprintf(buf, sizeof(buf), "%02u.%02u MHz",
           /* <U> 整数部分（MHz） */
           (unsigned int)(frequency / 100U),
           /* <U> 小数部分（两位，单位 0.01 MHz） */
           (unsigned int)(frequency % 100U));
  /* 每个大字宽 6×2 像素，把屏幕剩余宽度平分到两侧。频率整数和小数来自除以 100 的商与余数。 */
  /* <U> 计算 2 倍放大后的字符串总像素宽度 */
  uint8_t freq_width = (uint8_t)(strlen(buf) * 12U);
  /* <U> 水平居中绘制 2 倍大字频率 */
  OLED_DrawString((uint8_t)((OLED_WIDTH - freq_width) / 2U), 17U, buf, 2U, 1U);
  /* <U> 绘制频率区下方水平分割线 */
  OLED_DrawHLine(4U, 35U, 120U, 1U);

  /* <U> 当前频点已确认收到有效 RDS 数据 */
  if (ps != NULL) {
    /* <U> 格式化第 1 行：PS 电台名（未锁齐前显示 Syncing.） */
    snprintf(buf, sizeof(buf), "PS: %.8s",
             /* <U> 台名拼接并确认后显示 PS，否则显示等待同步的提示。 */
             ps);
    /* <U> 绘制 PS 行 */
    OLED_DrawString(4U, 39U, buf, 1U, 1U);

    /* <U> 格式化第 2 行左半：节目类型名称 */
    snprintf(buf, sizeof(buf), "PTY:%.8s", pty);
    /* <U> 绘制 PTY 字段 */
    OLED_DrawString(4U, 48U, buf, 1U, 1U);
    /* <U> 格式化第 2 行右半：4 位十六进制 PI 码 */
    snprintf(buf, sizeof(buf), "PI:%04X", (unsigned int)pi);
    /* <U> 绘制 PI 字段 */
    OLED_DrawString(82U, 48U, buf, 1U, 1U);
  /* <U> 当前频点暂无有效 RDS 信号 */
  } else {
    /* <U> 提示无 RDS 信号 */
    OLED_DrawString(4U, 39U, "PS: No RDS Signal", 1U, 1U);
    /* <U> PTY 占位符 */
    OLED_DrawString(4U, 48U, "PTY:--", 1U, 1U);
    /* <U> PI 占位符 */
    OLED_DrawString(82U, 48U, "PI:----", 1U, 1U);
  /* <U> 结束当前代码块。 */
  }

  /* <U> 若有未过期的底部临时提示文案 */
  if (badge != NULL) {
    /* <U> 在屏幕底部绘制反白提示条。 */
    OLED_FillRect(0U, 56U, OLED_WIDTH, 8U, 1U);
    /* <U> 在亮色背景上绘制深色文字。 */
    OLED_DrawString(4U, 56U, badge, 1U, 0U);
  }
}

/* ----------------------------------------------------------------------------
 * 页面 2：收藏夹选台界面（OLED_DrawFavoritesPage）
 * 每屏展示 3 行电台条目，选中行整条反白高亮，滚动视窗自动让光标居中跟随
 * ---------------------------------------------------------------------------- */
/* <U> 绘制可滚动的收藏夹列表和当前选中项。 */
void OLED_DrawFavoritesPage(const uint16_t *favorites, uint16_t count,
                            /* <U> cursor 是选中项，frequency 用于标记正在播放的电台。 */
                            uint8_t cursor, uint16_t frequency) {
  /* <U> 格式化缓冲区 */
  char buf[24];

  /* <U> 清空帧缓冲 */
  OLED_Clear();

  /* <U> 左上角绘制页面标题 */
  OLED_DrawString(2U, 2U, "FAVORITES", 1U, 1U);
  /* <U> 收藏夹非空时在右上角显示 "当前序号/总数" */
  if (count > 0U) {
    /* <U> 格式化列表页码：用户看到的序号从 1 开始。 */
    snprintf(buf, sizeof(buf), "%02u/%02u", (unsigned int)(cursor + 1U),
             /* <U> 斜杠后显示当前收藏总数。 */
             (unsigned int)count);
    /* <U> 绘制页码计数 */
    OLED_DrawString(96U, 2U, buf, 1U, 1U);
  /* <U> 结束当前代码块。 */
  }
  /* <U> 绘制标题栏分割线 */
  OLED_DrawHLine(0U, 12U, OLED_WIDTH, 1U);

  /* <U> 收藏夹为空时显示操作引导 */
  if (count == 0U) {
    /* <U> 居中提示空列表 */
    OLED_DrawString(34U, 28U, "Empty List", 1U, 1U);
    /* <U> 提示按 SW2 收藏或 SW4 自动扫频 */
    OLED_DrawString(16U, 42U, "SW2:Save SW4:Scan", 1U, 1U);
    /* <U> 空列表界面已处理，本次无需再绘制电台行。 */
    return;
  /* <U> 结束当前代码块。 */
  }

  /* 3 行滚动视窗，使光标始终居中跟随 */
  /* <U> 本屏第 1 行对应的收藏夹起始下标 */
  uint8_t start_idx = 0U;
  /* <U> 仅当总数超过 3 台时才需要滚动窗口 */
  if (count > 3U) {
    /* <U> 光标不在首项时尽量将光标放在中间第 2 行 */
    if (cursor >= 1U) {
      /* <U> 把窗口起点放在光标前一项，尽量让选中台位于中间。 */
      start_idx = (uint8_t)(cursor - 1U);
    /* <U> 结束当前代码块。 */
    }
    /* <U> 底部触底钳位：防止末尾出现空白行 */
    if (start_idx + 3U > count) {
      /* <U> 靠近末尾时从倒数第三项起画，保持三行可见。 */
      start_idx = (uint8_t)(count - 3U);
    /* <U> 结束当前代码块。 */
    }
  /* <U> 结束当前代码块。 */
  }

  /* <U> 依次渲染视窗内的最多 3 行 */
  for (uint8_t row = 0U; row < 3U; row++) {
    /* <U> 计算本行对应的收藏夹数组下标 */
    uint8_t idx = (uint8_t)(start_idx + row);
    /* <U> 少于 3 台时提前结束循环 */
    if (idx >= count) {
      /* <U> 已经到达有效收藏末尾，停止绘制剩余行。 */
      break;
    /* <U> 结束当前代码块。 */
    }
    /* <U> 取出该项电台频率 */
    uint16_t f = favorites[idx];
    /* <U> 判断是否为当前光标高亮选中行 */
    bool selected = (idx == cursor);
    /* <U> 判断是否为当前正在播放的频道 */
    bool playing = (f == frequency);
    /* <U> 计算该行文字纵向坐标（行高 16 像素） */
    uint8_t ry = (uint8_t)(16U + row * 16U);

    /* <U> 若为选中行 */
    if (selected) {
      /* <U> 绘制整行反白高亮底条（高 12 像素） */
      OLED_FillRect(0U, (uint8_t)(ry - 2U), OLED_WIDTH, 12U, 1U);
    /* <U> 结束当前代码块。 */
    }

    /* <U> 格式化条目：" 01   97.70 MHz *" */
    snprintf(buf, sizeof(buf), " %02u   %02u.%02u MHz %c",
             /* <U> 传入从 1 开始的行号和以 MHz 表示的频率整数部分。 */
             (unsigned int)(idx + 1U), (unsigned int)(f / 100U),
             /* <U> 正在播放的台在右侧标 '*' */
             (unsigned int)(f % 100U), playing ? '*' : ' ');
    /* <U> 选中行用黑字反显，其余行用白字正显 */
    OLED_DrawString(4U, ry, buf, 1U, selected ? 0U : 1U);
  /* <U> 结束本轮循环体。 */
  }

/* <U> 函数执行到此结束。 */
}

/* ----------------------------------------------------------------------------
 * 页面 3：自动扫频界面（OLED_DrawScanPage）
 * 显示扫描标题、已发现台数、2 倍大字当前扫描频率及底部进度条
 * ---------------------------------------------------------------------------- */
/* <U> 绘制搜台过程中的频率、已发现台数与进度。 */
void OLED_DrawScanPage(uint16_t cf, uint8_t found,
                       /* <U> 频段上下限以 10 kHz 为单位，用于计算进度。 */
                       uint16_t min_freq, uint16_t max_freq) {
  /* <U> 格式化缓冲区 */
  char buf[24];

  /* <U> 清空帧缓冲 */
  OLED_Clear();

  /* <U> 左上角绘制扫描中标题 */
  OLED_DrawString(2U, 2U, "SCANNING...", 1U, 1U);
  /* <U> 格式化已发现台数 */
  snprintf(buf, sizeof(buf), "Found:%u", (unsigned int)found);
  /* <U> 右对齐计算 X 坐标 */
  uint8_t rx = (uint8_t)(126U - strlen(buf) * 6U);
  /* <U> 右上角绘制已发现台数 */
  OLED_DrawString(rx, 2U, buf, 1U, 1U);
  /* <U> 绘制标题分割线 */
  OLED_DrawHLine(0U, 12U, OLED_WIDTH, 1U);

  /* <U> 下限保护，避免进度条计算下溢 */
  if (cf < min_freq)
    /* <U> 低于下限时按 76.00 MHz 计算进度。 */
    cf = min_freq;
  /* <U> 上限保护，避免进度条溢出外框 */
  if (cf > max_freq)
    /* <U> 高于上限时按 108.00 MHz 计算进度。 */
    cf = max_freq;

  /* <U> 格式化当前扫描频点 */
  snprintf(buf, sizeof(buf), "%02u.%02u MHz", (unsigned int)(cf / 100U),
           /* <U> 取频率的后两位填入小数部分，例如 9770 显示为 97.70。 */
           (unsigned int)(cf % 100U));
  /* <U> 计算 2 倍大字宽度 */
  uint8_t fw = (uint8_t)(strlen(buf) * 12U);
  /* <U> 居中绘制大字实时频率 */
  OLED_DrawString((uint8_t)((OLED_WIDTH - fw) / 2U), 22U, buf, 2U, 1U);

  /* 底部居中细长进度条（外框 112x8，内部最大填充宽 108x4） */
  /* <U> 绘制进度条空心外框 */
  OLED_DrawRect(8U, 48U, 112U, 8U, 1U);
  /* <U> 按当前频率占 76..108MHz 的比例换算填充像素宽度 */
  uint8_t fill_w = (uint8_t)((uint32_t)(cf - min_freq) * 108U /
                             /* <U> 除以整个频段跨度，把频率位置映射为进度条宽度。 */
                             (max_freq - min_freq));
  /* <U> 宽度大于 0 时才填充进度实心条 */
  if (fill_w > 0U) {
    /* <U> 绘制进度条内部实心块 */
    OLED_FillRect(10U, 50U, fill_w, 4U, 1U);
  /* <U> 结束当前代码块。 */
  }

/* <U> 函数执行到此结束。 */
}
