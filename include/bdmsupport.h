#ifndef __BDM_SUPPORT_H
#define __BDM_SUPPORT_H

#include "include/iosupport.h"

#define BDM_MODE_UPDATE_DELAY MENU_UPD_DELAY_GENREFRESH

#include "include/mcemu.h"

/* 与 mcemu 侧 McImageSpec(BDM 变体)逐字段对应，靠魔数覆盖写入 IRX。
 * u64 固定放 8 偏移：EE/IOP 两套工具链对 u64 对齐要求可能不同，
 * 8 同时是 4 和 8 的倍数，两边布局恒一致；下面断言锁死。 */
typedef struct
{
    int active;       /* Activation flag */
    int flags;        /* Card flag */
    u64 start_sector; /* Start sector of vmc file */
    vmc_spec_t specs; /* Card specifications */
} bdm_vmc_infos_t;

_Static_assert(sizeof(bdm_vmc_infos_t) == 24, "bdm_vmc_infos_t 布局漂移，与 mcemu 侧不一致");
_Static_assert(__builtin_offsetof(bdm_vmc_infos_t, start_sector) == 8, "start_sector 偏移漂移");

#define MAX_BDM_DEVICES 5

#define BDM_TYPE_UNKNOWN -1
#define BDM_TYPE_USB     0
#define BDM_TYPE_ILINK   1
#define BDM_TYPE_SDC     2
#define BDM_TYPE_ATA     3

typedef struct
{
    int massDeviceIndex; // Underlying device index backing the mass fs partition, ex: usb0 = 0, usb1 = 1, etc.
    char bdmPrefix[40];  // Contains the full path to the folder where all the games are.
    int bdmULSizePrev;
    time_t bdmModifiedCDPrev;
    time_t bdmModifiedDVDPrev;
    int bdmGameCount;
    base_game_info_t *bdmGames;
    char bdmDriver[32];
    int bdmDeviceType;      // Type of BDM device, see BDM_TYPE_* above
    int bdmDeviceTick;      // Used alongside BdmGeneration to tell if device data needs to be refreshed
    int bdmHddIsLBA48;      // 1 if the HDD supports LBA48, 0 if the HDD only supports LBA28
    int ataHighestUDMAMode; // Highest UDMA mode supported by the HDD
    unsigned char ThemesLoaded;
    unsigned char LanguagesLoaded;
    unsigned char ForceRefresh;
    unsigned char DeviceRemoved;
    unsigned char Art2Probed; // 本轮挂载是否已在目录能打开后探测过 ART2 与 zip
} bdm_device_data_t;

void bdmInit(item_list_t *itemList);
int bdmFindPartition(char *target, const char *name, int write);
void bdmLoadModules(void);
void bdmLoadDeviceModules(void);
void bdmResetModuleFlags(void);
int bdmGetLoadedTypeMask(void);
int bdmIsIlinkSupported(void);
void bdmLaunchGame(item_list_t *itemList, int id, config_set_t *configSet);

void bdmInitSemaphore();
void bdmEnumerateDevices();

void bdmResolveLBA_UDMA(bdm_device_data_t *pDeviceData);

int bdmUpdateDeviceData(item_list_t *itemList, int discoveryOnly);
int bdmHasDeviceEvent(item_list_t *itemList);
void bdmRequestDeviceCheck(item_list_t *itemList);
int bdmGetDeviceType(int mode);
extern int bdmDefaultNeedsCorrection;
// 自动模式启动探测结束且无设备时，激活BDM0保底空页
void bdmTryActivateStartupPlaceholder(void);

#endif
