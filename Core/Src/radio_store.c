/* <U> 引入存档格式和读写接口。 */
#include "radio_store.h"
/* <U> 使用收音芯片的频段、步进常量及工程的 HAL 接口。 */
#include "rda5807m.h"
/* <U> 使用 memcpy 复制数据，使用 memcmp 比较写入结果。 */
#include <string.h>
/* <U> 使用 offsetof 获取校验字段在记录中的字节偏移。 */
#include <stddef.h>

/* <U> 链接器把程序与最后两个 1 KB 页分开。记录按半字写，与 F103 Flash 一致。 */
/* <U> 链接器提供存储区起点；此声明本身不分配 RAM。 */
extern uint16_t __radio_store_start[];
/* <U> 版本一的提交标记，写入时放在最后一个半字。 */
#define COMMIT_V1 0x5211U
/* <U> 定义一条完整的 Flash 记录，字段按下面的顺序排列。 */
typedef struct {
  /* <U> 每次保存递增，用来从两页中挑出最新记录。 */
  uint16_t sequence;
  /* <U> 当前收听频率、收藏数量和收藏频率表。 */
  RadioSettings data;
  /* <U> 保存计算出的校验值，用于开机检查记录是否完整。 */
  uint16_t crc;
  /* <U> 只有这个字段和校验都正确，启动时才会采信记录。 */
  uint16_t commit;
/* <U> 将这种Flash 记录布局命名为 Record。 */
} Record;
/* <U> 编译时核对长度，防止结构体变化后按错误的间隔读取旧存档。 */
_Static_assert(sizeof(Record) == 58, "Flash record layout changed");
/* <U> 确认所选芯片的 Flash 页大小和链接脚本一致。 */
_Static_assert(FLASH_PAGE_SIZE == 1024, "Expected STM32F103C8 pages");

/* <U> 每页能放 17 条完整记录，页尾不足一条的空间跳过。 */
#define SLOTS (FLASH_PAGE_SIZE / sizeof(Record))
/* <U> 根据页号和槽号定位记录，两个编号都从零开始。 */
static const Record *slot(unsigned page, unsigned index) {
  /* <U> 先把存储区起点转换为整数地址，下面按字节计算偏移。 */
  return (const Record *)((uintptr_t)__radio_store_start +
                          /* <U> 跨一页加 1024 字节，跨一个槽加一条记录的长度。 */
                          page * FLASH_PAGE_SIZE + index * sizeof(Record));
/* <U> 函数执行到此结束。 */
}

/* <U> CRC 覆盖序号、频率、数量和全部收藏槽。最后一个半字是独立的提交标记。 */
/* <U> 计算当前记录的 CRC-16 校验值。 */
static uint16_t checksum(const Record *record) {
  /* <U> 按字节读取记录，使序号和所有收藏槽都能参加校验。 */
  const unsigned char *bytes = (const unsigned char *)record;
  /* <U> 从 CRC 初值 0xFFFF 开始。 */
  uint16_t crc = 0xffffU;
  /* <U> 遍历到 crc 字段前为止，跳过校验值自身和提交标记。 */
  for (unsigned i = 0; i < offsetof(Record, crc); ++i) {
    /* <U> 把当前字节移到高八位，与已累积的 CRC 异或。 */
    crc ^= (uint16_t)bytes[i] << 8;
    /* <U> 对该字节的八个位逐位更新余数。 */
    for (unsigned bit = 0; bit < 8; ++bit) {
      /* <U> 左移一位，若原最高位为 1，再与多项式 0x1021 异或。 */
      crc = (uint16_t)((crc << 1) ^ ((crc & 0x8000U) ? 0x1021U : 0U));
    /* <U> 结束本轮循环体。 */
    }
  /* <U> 结束本轮循环体。 */
  }
  /* <U> 返回算出的 16 位校验值。 */
  return crc;
/* <U> 函数执行到此结束。 */
}

/* <U> 检查一个存档频率是否可以直接交给调谐逻辑。 */
static bool frequency_ok(uint16_t frequency) {
  /* <U> 要求频率落在 76.00 至 108.00 MHz，两个端点都有效。 */
  return frequency >= RDA_FREQ_MIN_10KHZ && frequency <= RDA_FREQ_MAX_10KHZ &&
         /* <U> 从频段起点算起必须正好落在一个 100 kHz 步进上。 */
         (frequency - RDA_FREQ_MIN_10KHZ) % RDA_FREQ_STEP_10KHZ == 0U;
/* <U> 函数执行到此结束。 */
}

/* <U> 检查整组设置是否适合写入或恢复。 */
static bool settings_ok(const RadioSettings *data) {
  /* <U> 先检查收听频率和收藏数，避免按损坏的数量访问数组。 */
  if (!frequency_ok(data->frequency) || data->count > RADIO_MAX_FAVORITES)
    /* <U> 任一条件不满足，就丢弃这组设置。 */
    return false;
  /* <U> 只检查数量字段标明的有效收藏项。 */
  for (unsigned i = 0; i < data->count; ++i)
    /* <U> 任意一个收藏频率越界或不在步进上，整组设置无效。 */
    if (!frequency_ok(data->favorites[i])) return false;
  /* <U> 所有有效项都通过了检查。 */
  return true;
/* <U> 函数执行到此结束。 */
}

/* <U> 查找最新有效记录，并通过指针告诉调用方它在哪一页。 */
static const Record *latest(unsigned *active_page) {
  /* <U> 初始为空，表示还没找到能用的记录。 */
  const Record *best = NULL;
  /* <U> 两页都要读，因为上次掉电可能发生在换页期间。 */
  for (unsigned page = 0; page < 2; ++page) {
    /* <U> 逐个检查这一页的槽，写坏的槽后面仍可能有好记录。 */
    for (unsigned i = 0; i < SLOTS; ++i) {
      /* <U> 取得当前候选记录的 Flash 地址。 */
      const Record *r = slot(page, i);
      /* <U> 依次检查提交标记、CRC 和字段取值，任何一项出错都跳过。 */
      if (r->commit != COMMIT_V1 || checksum(r) != r->crc || !settings_ok(&r->data))
        /* <U> 继续找下一条，让上一条完整存档仍有机会被恢复。 */
        continue;
      /* <U> 两页合计只保留几十条记录，16 位序号回绕后仍可比较新旧。 */
      /* <U> 首次找到有效记录，或候选序号比当前最新序号更新时替换。 */
      if (!best || (int16_t)(r->sequence - best->sequence) > 0) {
        /* <U> 记住目前最新记录的地址，无须复制整条记录。 */
        best = r;
        /* <U> 同时记住页号，供下次保存时在这一页追加。 */
        *active_page = page;
      /* <U> 结束当前代码块。 */
      }
    /* <U> 结束本轮循环体。 */
    }
  /* <U> 结束本轮循环体。 */
  }
  /* <U> 返回最新记录的地址；找不到时返回空指针。 */
  return best;
/* <U> 函数执行到此结束。 */
}

/* <U> 开机时读取最近一次完整提交的设置。 */
bool RadioStore_Load(RadioSettings *settings) {
  /* <U> 为查找函数提供接收页号的变量。 */
  unsigned page = 0;
  /* <U> 扫描两页，取得可以安全恢复的最新记录。 */
  const Record *r = latest(&page);
  /* <U> 首次开机或两页都没有有效记录时，保留调用者已有的默认值。 */
  if (!r) return false;
  /* <U> 复制到 RAM；运行期间调频和收藏都操作这份数据。 */
  *settings = r->data;
  /* <U> 通知应用已成功恢复存档。 */
  return true;
/* <U> 函数执行到此结束。 */
}

/* <U> 判断整个槽是否都处于擦除状态。 */
static bool blank(const Record *r) {
  /* <U> 将槽视作连续字节，逐字节检查。 */
  const unsigned char *p = (const unsigned char *)r;
  /* <U> 检查范围包含记录末尾的 CRC 和提交标记。 */
  for (unsigned i = 0; i < sizeof(*r); ++i)
    /* <U> 任何字节偏离 0xFF 都说明槽已被写过，不能直接复用。 */
    if (p[i] != 0xffU) return false;
  /* <U> 整个槽都为空，可以直接编程。 */
  return true;
/* <U> 函数执行到此结束。 */
}

/* <U> 把当前收听状态作为一条记录写入片内 Flash。 */
bool RadioStore_Save(const RadioSettings *settings) {
  /* <U> 先验证输入，避免错误的频率或数量替换有效存档。 */
  if (!settings_ok(settings)) return false;
  /* <U> 没有历史记录时从第零页开始。 */
  unsigned page = 0;
  /* <U> 查到旧记录时，page 同时变为它所在的页号。 */
  const Record *old = latest(&page);
  /* <U> 把待写记录清零，未使用的收藏槽也得到确定值。 */
  Record next = {0};
  /* <U> 复制正在收听的频率。 */
  next.data.frequency = settings->frequency;
  /* <U> 复制有效收藏的数量。 */
  next.data.count = settings->count;
  /* <U> 只复制实际收藏的电台，空槽仍为零。 */
  memcpy(next.data.favorites, settings->favorites, settings->count * sizeof(uint16_t));
  /* <U> 和上次设置完全相同时直接成功返回，省一次 Flash 写入。 */
  if (old && memcmp(&next.data, &old->data, sizeof(next.data)) == 0) return true;
  /* <U> 第一次保存用序号零，以后每次加一。 */
  next.sequence = old ? (uint16_t)(old->sequence + 1U) : 0U;
  /* <U> 先计算并填好校验值，再写整条记录。 */
  next.crc = checksum(&next);
  /* <U> 在 RAM 中准备提交标记，真正写 Flash 时它排在最后。 */
  next.commit = COMMIT_V1;

  /* <U> 从本页第一个槽开始找空位。 */
  unsigned i = 0;
  /* <U> 跳过已经用过或因断电只写了一部分的槽。 */
  while (i < SLOTS && !blank(slot(page, i))) ++i;
  /* <U> 解锁失败则退出，此时还未启动擦除或编程。 */
  if (HAL_FLASH_Unlock() != HAL_OK) return false;
  /* <U> 清除上次操作留下的完成、编程错误和写保护错误标志。 */
  __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_EOP | FLASH_FLAG_PGERR | FLASH_FLAG_WRPERR);
  /* <U> 跟踪本次擦除和各半字写入是否成功。 */
  bool ok = true;
  /* <U> 若没找到空槽，就切到另一页继续保存。 */
  if (i == SLOTS) {
    /* <U> 当前页已满，只擦另一页。掉电时原页的最后一条仍可恢复。 */
    /* <U> 页号只有 0 和 1，异或 1 即可切换。 */
    page ^= 1U;
    /* <U> 从目标页的第一个槽开始写。 */
    i = 0;
    /* <U> 配置 HAL 执行按页擦除。 */
    FLASH_EraseInitTypeDef erase = {.TypeErase = FLASH_TYPEERASE_PAGES,
        /* <U> 指定目标页首地址，擦除数量为一页。 */
        .PageAddress = (uintptr_t)slot(page, 0), .NbPages = 1};
    /* <U> 由 HAL 返回擦除出错的页地址。 */
    uint32_t error;
    /* <U> 擦除成功才允许进入下面的编程循环。 */
    ok = HAL_FLASHEx_Erase(&erase, &error) == HAL_OK;
  /* <U> 结束当前代码块。 */
  }
  /* <U> 计算本次写入目标槽的首地址。 */
  const Record *target = slot(page, i);
  /* <U> 每轮写两个字节，若某次写入失败则立即停止循环。 */
  for (unsigned offset = 0; ok && offset < sizeof(next); offset += 2) {
    /* <U> 临时存放即将写入的 16 位半字。 */
    uint16_t value;
    /* <U> 从 RAM 记录的当前字节偏移安全取出一个半字。 */
    memcpy(&value, (const unsigned char *)&next + offset, sizeof(value));
    /* <U> 请求 HAL 在目标地址写一个半字，地址按字节偏移推进。 */
    ok = HAL_FLASH_Program(FLASH_TYPEPROGRAM_HALFWORD, (uintptr_t)target + offset,
                           /* <U> 检查 HAL 返回值，最后一轮写入的半字才是提交标记。 */
                           value) == HAL_OK;
  /* <U> 结束本轮循环体。 */
  }
  /* <U> 结束 Flash 编程并恢复写保护锁。 */
  HAL_FLASH_Lock();
  /* <U> 写入均成功后再读回整条记录逐字节比较。 */
  return ok && memcmp(target, &next, sizeof(next)) == 0;
/* <U> 函数执行到此结束。 */
}
