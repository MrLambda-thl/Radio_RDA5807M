/* <U> 仅在本编译单元首次包含此头文件时展开。 */
#ifndef RADIO_STORE_H
/* <U> 定义头文件保护宏，防止重复声明结构体。 */
#define RADIO_STORE_H

/* <U> 引入布尔类型 bool 表示读写成功与否。 */
#include <stdbool.h>
/* <U> 引入 uint16_t 等固定位宽整数类型。 */
#include <stdint.h>

/* <U> 收藏表容量为 24，数组和数量检查共用这个上限。 */
#define RADIO_MAX_FAVORITES 24U

/* <U> 定义收听设置，RAM 里的状态与 Flash 里的有效数据使用相同布局。 */
typedef struct {
  /* <U> 以 10 kHz 为单位，例如 9770 表示 97.70 MHz。 */
  uint16_t frequency;
  /* <U> 有效收藏的数量，范围是 0 到 24。 */
  uint16_t count;
  /* <U> 按收藏顺序存储频率，只有前 count 项有效。 */
  uint16_t favorites[RADIO_MAX_FAVORITES];
/* <U> 为这组收听设置定义类型名。 */
} RadioSettings;

/* <U> 开机恢复最新有效设置，找不到时返回 false 且保留原值。 */
bool RadioStore_Load(RadioSettings *settings);
/* <U> 保存设置并校验写入结果，调用者的数据仅供读取。 */
bool RadioStore_Save(const RadioSettings *settings);

/* <U> 结束头文件保护。 */
#endif
