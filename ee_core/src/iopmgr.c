/*
  Copyright 2009-2010, Ifcaro, jimmikaelkael & Polo
  Copyright 2006-2008 Polo
  Licenced under Academic Free License version 3.0
  Review OpenUsbLd README & LICENSE files for further details.

  Some parts of the code are taken from HD Project by Polo
*/

#include <iopcontrol.h>
#include <sifcmd.h>
#include <sifdma.h>

#include "ee_core.h"
#include "iopmgr.h"
#include "modules.h"
#include "modmgr.h"
#include "util.h"
#include "syshook.h"
#include "coreconfig.h"
#include "rc_uya.h"
#include "../../modules/iopcore/common/cdvd_config.h"

extern int _iop_reboot_count;
static int imgdrv_offset_ioprpimg = 0;
static int imgdrv_offset_ioprpsiz = 0;

/* 推表失败重试次数，重试间隔约零点几秒（delay(1) 为忙等，非精确计时）。
 * 内层绑定轮询共用同一预算：同为 delay(1) 步进，语义同属初始化耐心；
 * 总耐心为内外层相乘，仍在几十秒量级。 */
#define BDM_INIT_RETRIES      10
/* DMA 建通道/等完成上界：纯计数轮询，EE 主频固定下约数十毫秒到秒级；
 * 正常一次即成，只有 SIF 僵死才耗尽，耗尽返回 -1。
 * 注意不能复用 BDM_INIT_RETRIES：那是 delay(1) 步进的计数，
 * 放在紧轮询里 10 次只约数微秒，会把瞬时忙误判为僵死。 */
#define BDM_DMA_RETRIES       100000
#define BDM_DMA_WAIT_MAX      0x1000000
static SifRpcClientData_t bdm_fragment_rpc_client __attribute__((aligned(64)));
static struct bdm_fragment_rpc bdm_fragment_rpc_packet __attribute__((aligned(64)));

static int PushBDMFragmentTable(const struct EECoreConfig_t *config)
{
    int dma_id;
    int rpc_result;
    unsigned int bind_attempts, dma_attempts, dma_waits;
    SifDmaTransfer_t dma;

    if (config->BDMFragmentTable == NULL ||
        config->BDMFragmentTableBytes == 0 ||
        config->BDMFragmentTableCount == 0)
        return -1;

    memset(&bdm_fragment_rpc_client, 0, sizeof(bdm_fragment_rpc_client));
    bind_attempts = 0;
    while (1) {
        if (SifBindRpc(&bdm_fragment_rpc_client, BDM_FRAGMENT_RPC_ID, 0) >= 0 &&
            bdm_fragment_rpc_client.server != NULL)
            break;
        /* 服务不出现则有限等待，避免 IOP 侧没起来时无限黑屏。
         * 注册只依赖模块初始化，不涉及文件查找，大盘多文件不影响此等待。 */
        if (++bind_attempts >= BDM_INIT_RETRIES)
            return -1;
        delay(1);
    }

    memset(&bdm_fragment_rpc_packet, 0, sizeof(bdm_fragment_rpc_packet));
    bdm_fragment_rpc_packet.command = BDM_FRAGMENT_RPC_PREPARE;
    bdm_fragment_rpc_packet.fragment_count = config->BDMFragmentTableCount;
    bdm_fragment_rpc_packet.fragment_bytes = config->BDMFragmentTableBytes;
    rpc_result = SifCallRpc(&bdm_fragment_rpc_client, BDM_FRAGMENT_RPC_PREPARE, 0,
                            &bdm_fragment_rpc_packet, sizeof(bdm_fragment_rpc_packet),
                            &bdm_fragment_rpc_packet, sizeof(bdm_fragment_rpc_packet),
                            NULL, NULL);
    if (rpc_result < 0 || bdm_fragment_rpc_packet.result < 0 ||
        bdm_fragment_rpc_packet.iop_address == 0)
        return -1;

    SifWriteBackDCache(config->BDMFragmentTable, config->BDMFragmentTableBytes);
    dma.src = config->BDMFragmentTable;
    dma.dest = (void *)bdm_fragment_rpc_packet.iop_address;
    dma.size = bdm_fragment_rpc_packet.fragment_bytes;
    dma.attr = 0;
    /* 建通道加界：长期无空闲通道说明 SIF 已僵死，不无限等。 */
    dma_attempts = 0;
    do {
        dma_id = SifSetDma(&dma, 1);
        if (dma_id != 0)
            break;
        if (++dma_attempts >= BDM_DMA_RETRIES)
            return -1;
    } while (1);
    /* 等完成加界：同上，耗尽返回 -1。 */
    dma_waits = 0;
    while (SifDmaStat(dma_id) >= 0) {
        if (++dma_waits >= BDM_DMA_WAIT_MAX)
            return -1;
    }

    bdm_fragment_rpc_packet.command = BDM_FRAGMENT_RPC_COMMIT;
    rpc_result = SifCallRpc(&bdm_fragment_rpc_client, BDM_FRAGMENT_RPC_COMMIT, 0,
                            &bdm_fragment_rpc_packet, sizeof(bdm_fragment_rpc_packet),
                            &bdm_fragment_rpc_packet, sizeof(bdm_fragment_rpc_packet),
                            NULL, NULL);
    return (rpc_result >= 0 && bdm_fragment_rpc_packet.result == 0) ? 0 : -1;
}

/*
 * 只认 ROM UDNL 发起的游戏 IOPRP 请求（rom0:/rom1: 前缀都接受）。
 * 其余参数（包括 "rom0:UDNL rom0:EELOADCNF"）沿用 OPL 一贯行为：只装 OPL 自己的
 * IOPRP 镜像，不透传游戏路径。保持这一分流规则可避免 SIFCMD 未初始化。
 *
 * 此处同时统一两种 arglen 约定：可指向内容末尾，或把末尾 NUL 也计入长度。
 */
static int GetCDROMIOPRPArgs(const char *arg, int arglen, const char **args, unsigned int *argslen)
{
    static const char udnl_prefix0[] = "rom0:UDNL ";
    static const char udnl_prefix1[] = "rom1:UDNL ";
    const int prefix_len = sizeof(udnl_prefix0) - 1;

    if (arg == NULL || arglen < prefix_len + 5)
        return 0;

    if (arglen > RESET_ARG_MAX)
        arglen = RESET_ARG_MAX;

    if (_strncmp(arg, udnl_prefix0, prefix_len) && _strncmp(arg, udnl_prefix1, prefix_len))
        return 0;

    arg += prefix_len;
    arglen -= prefix_len;

    if (arglen > 0 && arg[arglen - 1] == '\0')
        arglen--;

    /* 仅把游戏 CDROM IOPRP 请求透传给单次 UDNL（游戏镜像 + host0: 一起装）。 */
    if (arglen < 5 || _strncmp(arg, "cdrom", 5))
        return 0;

    /* command 还需要一个分隔 NUL、"host0:" 和它的末尾 NUL。 */
    if (arglen > RESET_ARG_MAX - sizeof("host0:"))
        return 0;

    *args = arg;
    *argslen = arglen;
    return 1;
}

static void ResetIopSpecial(const char *args, unsigned int arglen)
{
    USE_LOCAL_EECORE_CONFIG;
    int i;
    void *pIOP_buffer, *IOPRP_img, *imgdrv_irx;
    unsigned int length_rounded, CommandLen, size_IOPRP_img, size_imgdrv_irx;
    char command[RESET_ARG_MAX + 1];

    if (arglen > RESET_ARG_MAX - sizeof("host0:")) {
        /* 防御性回落：没有空间安全附加 host0:。 */
        args = NULL;
        arglen = 0;
    }

    if (arglen > 0) {
        memcpy(command, args, arglen);
        command[arglen] = '\0'; /* In a normal IOP reset process, the IOP reset command line will be NULL-terminated properly somewhere.
                        Since we're now taking things into our own hands, NULL terminate it here.
                        Some games like SOCOM3 will use a command line that isn't NULL terminated, resulting in things like "cdrom0:\RUN\IRX\DNAS300.IMGG;1" */
        memcpy(&command[arglen + 1], "host0:", sizeof("host0:"));
        CommandLen = arglen + 7;
    } else {
        _strcpy(command, "host0:");
        CommandLen = 6;
    }

    GetOPLModInfo(OPL_MODULE_ID_IOPRP, &IOPRP_img, &size_IOPRP_img);
    GetOPLModInfo(OPL_MODULE_ID_IMGDRV, &imgdrv_irx, &size_imgdrv_irx);

    length_rounded = (size_IOPRP_img + 0xF) & ~0xF;
    pIOP_buffer = SifAllocIopHeap(length_rounded);

    CopyToIop(IOPRP_img, length_rounded, pIOP_buffer);

    if (imgdrv_offset_ioprpimg == 0 || imgdrv_offset_ioprpsiz == 0) {
        for (i = 0; i < size_imgdrv_irx; i += 4) {
            if (*(u32 *)((&((unsigned char *)imgdrv_irx)[i])) == 0xDEC1DEC1) {
                imgdrv_offset_ioprpimg = i;
            }
            if (*(u32 *)((&((unsigned char *)imgdrv_irx)[i])) == 0xDEC2DEC2) {
                imgdrv_offset_ioprpsiz = i;
            }
        }
    }

    *(void **)(UNCACHED_SEG(&((unsigned char *)imgdrv_irx)[imgdrv_offset_ioprpimg])) = pIOP_buffer;
    *(u32 *)(UNCACHED_SEG(&((unsigned char *)imgdrv_irx)[imgdrv_offset_ioprpsiz])) = size_IOPRP_img;

    LoadMemModule(0, imgdrv_irx, size_imgdrv_irx, 0, NULL);

    DIntr();
    ee_kmode_enter();
    Old_SifSetReg(SIF_REG_SMFLAG, SIF_STAT_BOOTEND);
    ee_kmode_exit();
    EIntr();

    LoadOPLModule(OPL_MODULE_ID_UDNL, SIF_RPC_M_NOWAIT, CommandLen, command);

    DIntr();
    ee_kmode_enter();
    Old_SifSetReg(SIF_REG_SMFLAG, SIF_STAT_SIFINIT);
    Old_SifSetReg(SIF_REG_SMFLAG, SIF_STAT_CMDINIT);
    Old_SifSetReg(SIF_SYSREG_RPCINIT, 0);
    Old_SifSetReg(SIF_SYSREG_SUBADDR, (int)NULL);
    ee_kmode_exit();
    EIntr();

    LoadFileExit(); // OPL's integrated LOADFILE RPC does not automatically unbind itself after IOP resets.

    _iop_reboot_count++; // increment reboot counter to allow RPC clients to detect unbinding!

    while (!SifIopSync()) {
        ;
    }

    SifInitRpc(0);
    SifInitIopHeap();
    LoadFileInit();
    sbv_patch_enable_lmb();

    /* 占位保留到下一次 IOP 重启，再重新申请，避免游戏运行时被后续模块复用。 */
    if (config->SOSIopPadBytes && !SifAllocIopHeap(config->SOSIopPadBytes))
        goto iop_setup_failed;

    DPRINTF("Loading extra IOP modules...\n");

    /* 单人由原 EE 补丁处理；只有多人 ELF 才在设备模块之前预留固定地址。 */
    if (RnC3_NeedsIopPatch())
        LoadOPLModule(OPL_MODULE_ID_IOP_PATCH, 0, 0, NULL);

#ifdef __LOAD_DEBUG_MODULES
#if !defined(TTY_PPC)
    LoadOPLModule(OPL_MODULE_ID_SMSTCPIP, 0, 0, NULL);
    LoadOPLModule(OPL_MODULE_ID_SMAP, 0, g_ipconfig_len, g_ipconfig);
#endif
#ifdef __DECI2_DEBUG
    LoadOPLModule(OPL_MODULE_ID_DRVTIF, 0, 0, NULL);
    LoadOPLModule(OPL_MODULE_ID_TIFINET, 0, 0, NULL);
#elif defined(TTY_UDP)
    LoadOPLModule(OPL_MODULE_ID_UDPTTY, 0, 0, NULL);
    LoadOPLModule(OPL_MODULE_ID_IOPTRAP, 0, 0, NULL);
#elif defined(TTY_PPC)
    LoadOPLModule(OPL_MODULE_ID_PPCTTY, 0, 0, NULL);
    LoadOPLModule(OPL_MODULE_ID_IOPTRAP, 0, 0, NULL);
#endif
#endif

#ifdef PADEMU
#define PADEMU_ARG || config->EnablePadEmuOp
#else
#define PADEMU_ARG
#endif
    if (config->GameMode == BDM_USB_MODE PADEMU_ARG) {
        LoadOPLModule(OPL_MODULE_ID_USBD, 0, 11, "thpri=2,3");
    }

    switch (config->GameMode) {
        case BDM_USB_MODE:
            LoadOPLModule(OPL_MODULE_ID_USBMASSBD, 0, 0, NULL);
            break;
        case ETH_MODE:
#ifndef __LOAD_DEBUG_MODULES
            LoadOPLModule(OPL_MODULE_ID_SMSTCPIP, 0, 0, NULL);
            LoadOPLModule(OPL_MODULE_ID_SMAP, 0, g_ipconfig_len, g_ipconfig);
#endif
            LoadOPLModule(OPL_MODULE_ID_SMBINIT, 0, 0, NULL);
            break;
        case HDD_MODE:
        case BDM_HDD_MODE:
            /* 仅白名单游戏（EnableHddUsbd）加载 USBD，与 EE 侧打包条件一致。 */
            if (config->EnableHddUsbd) {
                LoadOPLModule(OPL_MODULE_ID_USBD, 0, 11, "thpri=2,3");
                LoadOPLModule(OPL_MODULE_ID_USBMASSBD, 0, 0, NULL);
            }
            break;
        case BDM_ILK_MODE:
            LoadOPLModule(OPL_MODULE_ID_ILINK, 0, 0, NULL);
            LoadOPLModule(OPL_MODULE_ID_ILINKBD, 0, 0, NULL);
            break;
        case BDM_M4S_MODE:
            LoadOPLModule(OPL_MODULE_ID_MX4SIOBD, 0, sizeof("g"), "g");
            break;
    };

    /* logo 阶段也要推：PS2LOGO 自身虽不读盘，但它播完后交接游戏 ELF，
     * 读盘走的正是当前这套 IOP 栈（cdvdman + 碎片表），而交接发生在第二
     * 次 sysLoadElf 之前——那时只能用 logo 期推好的表。缺了它，走碎片表
     * 的链路（BDM/APA）会在交接读盘时卡死（logo 不出、停在青色）；SMB
     * 不走表所以没事。游戏 boot 那代照常推，之后每次 UDNL 重启清掉重推
     *（读盘必需）。sceCdInit 仍交由游戏自行初始化。 */
    if (config->BDMFragmentTable != NULL &&
        config->BDMFragmentTableBytes != 0 &&
        config->BDMFragmentTableCount != 0) {
        int attempt;

        for (attempt = 0; attempt < BDM_INIT_RETRIES; attempt++) {
            if (PushBDMFragmentTable(config) >= 0)
                break;
            DPRINTF("BDM fragment table preload attempt %d failed\n", attempt + 1);
            if (attempt < BDM_INIT_RETRIES - 1)
                delay(1);
        }
        if (attempt >= BDM_INIT_RETRIES) {
            /* 推表或占位失败都无法按预期条件继续实验，统一红屏停机。
             * GS BGCOLOR 低字节为 R，0x0000FF 即红色（与 igs_api.c 中的红色一致）。 */
        iop_setup_failed:
            DBGCOL(0x0000FF, IOPMGR, "IOP memory preparation failed");
            while (1)
                ;
        }
    }

}

/*----------------------------------------------------------------*/
/* Reset IOP to include our modules.                              */
/*----------------------------------------------------------------*/
int New_Reset_Iop(const char *arg, int arglen)
{
    USE_LOCAL_EECORE_CONFIG;
    const char *ioprp_args;
    unsigned int ioprp_arglen;
    DPRINTF("New_Reset_Iop start!\n");
    if (EnableDebug)
        DBGCOL(0xFF00FF, IOPMGR, "New_Reset_Iop()");

    SifInitRpc(0);
    SifInitIopHeap();
    LoadFileInit();
    sbv_patch_enable_lmb();

    /* 只数游戏阶段的重启：logo 阶段（PS2LOGO 及其被截获的重启）不计数，
     * 这样 MCEMU/PADEMU 与模式 3 解钩只看游戏自己的重启次数。 */
    if (opl_game_started)
        opl_game_resets++;

    /*
     * 一次重启请求只做一次 UDNL 重启：游戏要自己的 IOPRP，就一次 UDNL 把
     * “游戏镜像 + OPL 镜像（host0:)”一起装上，落地即是可用栈；不再先裸重启，
     * 也不再先做一次 OPL 单镜像重启。裸重启只在 sysLoadElf（菜单态 IOP 切游戏）
     * 做一次；游戏运行中的重启不再重复，以免破坏设备时序。
     * （SLPM_625.15 选关后手柄失灵即因此修复；Neutrino 默认行为亦是如此。）
     */
    if (arglen > 0 && GetCDROMIOPRPArgs(arg, arglen, &ioprp_args, &ioprp_arglen)) {
        ResetIopSpecial(ioprp_args, ioprp_arglen);
        if (EnableDebug)
            DBGCOL(0x00FFFF, IOPMGR, "ResetIopSpecial (with args) finished!");
    } else {
        ResetIopSpecial(NULL, 0);
        if (EnableDebug)
            DBGCOL(0x00A5FF, IOPMGR, "ResetIopSpecial (without args) finished!");
    }

    /* 游戏跑起来之后，每一代 IOP 栈都要装（重启会清空上一代）。
     * 这里只问“是不是游戏阶段”，第几次由下面的计数器管。 */
    if (opl_game_started) {
#ifdef PADEMU
        config->PadEmuSettings |= (LoadOPLModule(OPL_MODULE_ID_MCEMU, 0, 0, NULL) > 0) << 24;
#else
        LoadOPLModule(OPL_MODULE_ID_MCEMU, 0, 0, NULL);
#endif
    }

#ifdef PADEMU
    if (opl_game_started && config->EnablePadEmuOp) {
        char args_for_pademu[8];
        memcpy(args_for_pademu, &config->PadEmuSettings, 4);
        memcpy(args_for_pademu + 4, &config->PadMacroSettings, 4);
        LoadOPLModule(OPL_MODULE_ID_PADEMU, 0, sizeof(args_for_pademu), args_for_pademu);
    }
#endif

    DPRINTF("Exiting services...\n");
    SifExitIopHeap();
    LoadFileExit();
    SifExitRpc();

    DPRINTF("New_Reset_Iop complete!\n");
    // we have 4 SifSetReg calls to skip in ELF's SifResetIop, not when we use it ourselves
    if (set_reg_disabled)
        set_reg_hook = 4;

    /* [黑屏定位] IOP 重启和推表全部完成：青色（原为设黑） */
    if (EnableDebug)
        DBGCOL(0xFFFF00, IOPMGR, "New_Reset_Iop() complete");

    return 1;
}

/*----------------------------------------------------------------------------------------*/
/* Reset IOP. This function replaces SifIopReset from the PS2SDK                          */
/*----------------------------------------------------------------------------------------*/
int Reset_Iop(const char *arg, int mode)
{
    static SifCmdResetData_t reset_pkt __attribute__((aligned(64)));
    struct t_SifDmaTransfer dmat;
    int arglen;

    _iop_reboot_count++; // increment reboot counter to allow RPC clients to detect unbinding!

    /*    SifStopDma();        For the sake of IGR (Which uses this function), don't disable SIF0 (IOP -> EE)
                because some games will be still spamming DMA transfers across SIF0 when IGR is invoked.
                SCE documents that DMA transfers should be stopped before IOP resets, but has neglected
                to explain the effects of not doing so.
                So far, it seems like the SIF (at least SIF0) will stop functioning properly.

                2 commits before this one, OPL appears to have worked around this problem by preventing
                the SIF BOOTEND flag from being set,
                which allowed SifInitCmd() to run ASAP (Even before the IOP finishes rebooting.
                That caused SifSetDChain() to be run ASAP, which re-enables SIF0.
                I don't find that a good workaround because it may result in a timing problem.    */

    for (arglen = 0; arg[arglen] != '\0'; arglen++)
        reset_pkt.arg[arglen] = arg[arglen];

    reset_pkt.header.psize = sizeof reset_pkt; // dsize is not initialized (and not processed, even on the IOP).
    reset_pkt.header.cid = SIF_CMD_RESET_CMD;
    reset_pkt.arglen = arglen;
    reset_pkt.mode = mode;

    dmat.src = &reset_pkt;
    dmat.dest = (void *)SifGetReg(SIF_SYSREG_SUBADDR);
    dmat.size = sizeof(reset_pkt);
    dmat.attr = SIF_DMA_ERT | SIF_DMA_INT_O;
    SifWriteBackDCache(&reset_pkt, sizeof(reset_pkt));

    DIntr();
    ee_kmode_enter();
    Old_SifSetReg(SIF_REG_SMFLAG, SIF_STAT_BOOTEND);

    if (!Old_SifSetDma(&dmat, 1)) {
        ee_kmode_exit();
        EIntr();
        return 0;
    }

    Old_SifSetReg(SIF_REG_SMFLAG, SIF_STAT_SIFINIT);
    Old_SifSetReg(SIF_REG_SMFLAG, SIF_STAT_CMDINIT);
    Old_SifSetReg(SIF_SYSREG_RPCINIT, 0);
    Old_SifSetReg(SIF_SYSREG_SUBADDR, (int)NULL);
    ee_kmode_exit();
    EIntr();

    return 1;
}
