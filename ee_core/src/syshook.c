/*
  Copyright 2009-2010, Ifcaro, jimmikaelkael & Polo
  Copyright 2006-2008 Polo
  Licenced under Academic Free License version 3.0
  Review OpenUsbLd README & LICENSE files for further details.

  Some parts of the code are taken from HD Project by Polo
*/

#include <iopcontrol.h>

#include "ee_core.h"
#include "asm.h"
#include "iopmgr.h"
#include "modmgr.h"
#include "util.h"
#include "patches.h"
#include "padhook.h"
#include "syshook.h"
#include "coreconfig.h"
#include "rc_uya.h"

#include <syscallnr.h>
#include <ee_regs.h>
#include <ps2_reg_defs.h>

int set_reg_hook;
int set_reg_disabled;
int opl_game_started = 0;
int opl_game_resets = 0;

int padOpen_hooked = 0;
int disable_padOpen_hook = 1;

extern void *_end;

// Global data
u32 (*Old_SifSetDma)(SifDmaTransfer_t *sdd, s32 len);
int (*Old_SifSetReg)(u32 register_num, int register_value);
int (*Old_ExecPS2)(void *entry, void *gp, int num_args, char *args[]);
int (*Old_CreateThread)(ee_thread_t *thread_param);
void (*Old_Exit)(s32 exit_code);
void (*Old_SetOsdConfigParam)(ConfigParam *osdconfig);
void (*Old_GetOsdConfigParam)(ConfigParam *osdconfig);

/*----------------------------------------------------------------------------------------*/
/* This function is called when SifSetDma catches a reboot request.                       */
/*----------------------------------------------------------------------------------------*/
u32 New_SifSetDma(SifDmaTransfer_t *sdd, s32 len)
{
    // Hook padOpen function to install In Game Reset
    if (!(g_compat_mask & COMPAT_MODE_6) && padOpen_hooked == 0) {
        Install_IGR();
        padOpen_hooked = Install_PadOpen_Hook(0x00100000, 0x01ff0000, PADOPEN_HOOK);
    }

    struct _iop_reset_pkt *reset_pkt = (struct _iop_reset_pkt *)sdd->src;

    disable_padOpen_hook = 1;

    /* logo 阶段的重置直接吞掉：当前已是第一次 sysLoadElf 建好的 OPL 栈
     *（含碎片表，交接游戏 ELF 就靠它读盘），再做一次 UDNL 只会把表清掉，
     * 还把 RPC+DMA 流量塞进播片窗口。吞掉本次请求，仅吃掉随后 4 个握手
     * SifSetReg（Neutrino 对这类重复重置也是直接忽略）。游戏阶段请求
     * 不受影响，照常走单次 UDNL。 */
    if (!opl_game_started) {
        if (set_reg_disabled)
            set_reg_hook = 4;
        disable_padOpen_hook = 0;
        return 1;
    }

    // does IOP reset
    New_Reset_Iop(reset_pkt->arg, reset_pkt->arglen);

    disable_padOpen_hook = 0;

    return 1;
}

// ------------------------------------------------------------------------
void sysLoadElf(char *filename, int argc, char **argv)
{
    USE_LOCAL_EECORE_CONFIG;
    int r;
    t_ExecData elf;

    SifInitRpc(0);

    DPRINTF("t_loadElf()\n");

    DPRINTF("t_loadElf: Resetting IOP...\n");

    /* 必须在重启 IOP 前识别下一 ELF，否则单人也会预留多人缓冲区。 */
    RnC3_SetCurrentElf(config->GameID, filename);

    set_reg_disabled = 0;

    /* 只有装入的不是 PS2LOGO，才算游戏开始跑；logo 阶段的重启不计入游戏重启。
     * 用 _strcmp：ee_core 不链接 libc（见 util.c），strcmp 会导致链接失败。 */
    opl_game_started = (filename != NULL) && (_strcmp(filename, "rom0:PS2LOGO") != 0);

    /* 菜单态 IOP 先裸重启一次清场，再由 New_Reset_Iop 做一次 UDNL 落到 OPL 栈。
     * 游戏运行中的重启不再重复裸重启（见 New_Reset_Iop），以免破坏设备时序。 */
    while (!Reset_Iop("", 0)) {
        ;
    }
    while (!SifIopSync()) {
        ;
    }

    New_Reset_Iop(NULL, 0);
    set_reg_disabled = 1;

    SifInitRpc(0);
    /* [黑屏定位] SifInitRpc 已返回、LoadFileInit 之前：灰色；LoadFileInit 返回后为下面的绿色 */
    if (EnableDebug)
        DBGCOL(0x808080, SYSHOOK, "SifInitRpc() done");
    LoadFileInit();

    DPRINTF("t_loadElf: elf path = '%s'\n", filename);

    if (EnableDebug)
        DBGCOL(0x00FF00, SYSHOOK, "WipeUserMemory()");

    DPRINTF("t_loadElf: cleaning user memory...");

    // wipe user memory
    WipeUserMemory((void *)&_end, (void *)config->ModStorageStart);
    // The upper half (from ModStorageEnd to GetMemorySize()) is taken care of by LoadExecPS2().
    // WipeUserMemory((void *)ModStorageEnd, (void *)GetMemorySize());

    FlushCache(0);

    DPRINTF(" done\n");

    DPRINTF("t_loadElf: loading elf...");
    r = LoadElf(filename, &elf);

    if (!r) {
        DPRINTF(" done\n");

        DPRINTF("t_loadElf: trying to apply patches...\n");
        // applying needed patches
        apply_patches(filename);

        FlushCache(0);
        FlushCache(2);

        DPRINTF("t_loadElf: exiting services...\n");
        // exit services
        SifExitIopHeap();
        LoadFileExit();
        SifExitRpc();

        disable_padOpen_hook = 0;

        DPRINTF("t_loadElf: executing...\n");
        CleanExecPS2((void *)elf.epc, (void *)elf.gp, argc, argv);
    }

    DPRINTF(" failed\n");

    // Error
    DBGCOL(0xFFFFFF, LOADELF, "sysLoadElf() error. hitting function end");
    SleepThread();
}

static void unpatchEELOADCopy(void)
{
    USE_LOCAL_EECORE_CONFIG;
    vu32 *p = (vu32 *)config->eeloadCopy;

    p[1] = 0x0240302D; /* daddu    a2, s2, zero */
    p[2] = 0x8FA50014; /* lw       a1, 0x0014(sp) */
    p[3] = 0x8C67000C; /* lw       a3, 0x000C(v1) */
}

static void unpatchInitUserMemory(void)
{
    USE_LOCAL_EECORE_CONFIG;
    vu16 *p = (vu16 *)config->initUserMemory;

    /*
     * Reset the start of user memory to 0x00082000, by changing the immediate value being loaded into $a0.
     *  lui  $a0, 0x0008
     *  jal  InitializeUserMemory
     *  ori  $a0, $a0, 0x2000
     */
    p[0] = 0x0008;
    p[4] = 0x2000;
}

void sysExit(s32 exit_code)
{
    Remove_Kernel_Hooks();
    IGR_Exit(exit_code);
}

void hook_SetOsdConfigParam(ConfigParam *osdconfig)
{
    USE_LOCAL_EECORE_CONFIG;

    DPRINTF("%s: called\n", __func__);
    config->CustomOSDConfigParam.spdifMode = osdconfig->spdifMode;
    config->CustomOSDConfigParam.screenType = osdconfig->screenType;
    config->CustomOSDConfigParam.videoOutput = osdconfig->videoOutput;
    config->CustomOSDConfigParam.japLanguage = osdconfig->japLanguage;
    config->CustomOSDConfigParam.ps1drvConfig = osdconfig->ps1drvConfig;
    config->CustomOSDConfigParam.version = osdconfig->version;
    config->CustomOSDConfigParam.language = osdconfig->language;
    config->CustomOSDConfigParam.timezoneOffset = osdconfig->timezoneOffset;
}

void hook_GetOsdConfigParam(ConfigParam *osdconfig)
{
    USE_LOCAL_EECORE_CONFIG;

    DPRINTF("%s: called\n", __func__);
    osdconfig->spdifMode = config->CustomOSDConfigParam.spdifMode;
    osdconfig->screenType = config->CustomOSDConfigParam.screenType;
    osdconfig->videoOutput = config->CustomOSDConfigParam.videoOutput;
    osdconfig->japLanguage = config->CustomOSDConfigParam.japLanguage;
    osdconfig->ps1drvConfig = config->CustomOSDConfigParam.ps1drvConfig;
    osdconfig->version = config->CustomOSDConfigParam.version;
    osdconfig->language = config->CustomOSDConfigParam.language;
    osdconfig->timezoneOffset = config->CustomOSDConfigParam.timezoneOffset;
}

/*----------------------------------------------------------------------------------------*/
/* Replace SifSetDma, SifSetReg, LoadExecPS2 syscalls in kernel. (Game Loader)            */
/* Replace CreateThread and ExecPS2 syscalls in kernel. (In Game Reset)                   */
/*----------------------------------------------------------------------------------------*/
void Install_Kernel_Hooks(void)
{
    USE_LOCAL_EECORE_CONFIG;
    if (config->enforceLanguage) {
        Old_SetOsdConfigParam = GetSyscallHandler(__NR_SetOsdConfigParam);
        SetSyscall(__NR_SetOsdConfigParam, &hook_SetOsdConfigParam);
        Old_GetOsdConfigParam = GetSyscallHandler(__NR_GetOsdConfigParam);
        SetSyscall(__NR_GetOsdConfigParam, &hook_GetOsdConfigParam);
    }

    Old_SifSetDma = GetSyscallHandler(__NR_SifSetDma);
    SetSyscall(__NR_SifSetDma, &Hook_SifSetDma);

    Old_SifSetReg = GetSyscallHandler(__NR_SifSetReg);
    SetSyscall(__NR_SifSetReg, &Hook_SifSetReg);

    // If IGR is enabled hook ExecPS2 & CreateThread syscalls
    if (!(g_compat_mask & COMPAT_MODE_6)) {
        Old_CreateThread = GetSyscallHandler(__NR_CreateThread);
        SetSyscall(__NR_CreateThread, &Hook_CreateThread);

        Old_ExecPS2 = GetSyscallHandler(__NR__ExecPS2);
        SetSyscall(__NR__ExecPS2, &Hook_ExecPS2);
    }

    Old_Exit = GetSyscallHandler(__NR_KExit);
    SetSyscall(__NR_KExit, &Hook_Exit);
}

/*----------------------------------------------------------------------------------------------*/
/* Restore original SifSetDma, SifSetReg, LoadExecPS2, Exit syscalls in kernel. (Game loader)   */
/* Restore original CreateThread and ExecPS2 syscalls in kernel. (In Game Reset)                */
/*----------------------------------------------------------------------------------------------*/
void Remove_Kernel_Hooks(void)
{
    USE_LOCAL_EECORE_CONFIG;
    if (config->enforceLanguage) {
        SetSyscall(__NR_SetOsdConfigParam, Old_SetOsdConfigParam);
        SetSyscall(__NR_GetOsdConfigParam, Old_GetOsdConfigParam);
    }
    SetSyscall(__NR_SifSetDma, Old_SifSetDma);
    SetSyscall(__NR_SifSetReg, Old_SifSetReg);
    SetSyscall(__NR_KExit, Old_Exit);

    DI();
    ee_kmode_enter();

    unpatchEELOADCopy();
    unpatchInitUserMemory();

    ee_kmode_exit();
    EI();

    // If IGR is enabled unhook ExecPS2 & CreateThread syscalls
    if (!(g_compat_mask & COMPAT_MODE_6)) {
        SetSyscall(__NR_CreateThread, Old_CreateThread);
        SetSyscall(__NR__ExecPS2, Old_ExecPS2);
    }

    FlushCache(0);
    FlushCache(2);
}
