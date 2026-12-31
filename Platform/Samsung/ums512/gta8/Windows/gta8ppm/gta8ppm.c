/*
 * gta8ppm.c - Windows ARM64 CPPC helper + DVFS diagnostic driver for the
 * Samsung Galaxy Tab A8 10.5 (gta8 / SM-X200 / UMS512).
 *
 * The firmware ACPI table advertises CPPC (_CPC) with the performance
 * counters backed by a scratch MMIO page (0x9FFE2000).  Nothing in the
 * hardware updates those counters, so Windows reports % Processor
 * Performance = 0.  This driver:
 *   - reads the hardware DVFS work indices (LIT/BIG WORK_IDX registers),
 *   - synthesises the CPPC Reference/Delivered counters and clears the
 *     PerformanceLimited register in the scratch page at 100 kHz reference
 *     rate with Delivered incremented proportionally to the active OPP
 *     frequency (real OPP table, clock / 2002 MHz),
 *   - exposes an IOCTL interface for diagnostics / register dumps.
 *
 * Driver log: C:\gta8_ppm.log
 *
 * Copyright (c) 2026, Project Silicium contributors. All rights reserved.
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <wdm.h>
#include <ntstrsafe.h>

#define GTA8PPM_BUILD_ID "GTA8-PPM-WIN-r3-20261231"

#define GTA8PPM_DEVICE_NAME     L"\\Device\\Gta8Ppm"
#define GTA8PPM_SYMLINK_NAME    L"\\DosDevices\\Gta8Ppm"

#define GTA8PPM_STATE_MAGIC     0x47503850U
#define GTA8PPM_STATE_VERSION   1U

#define IOCTL_GTA8PPM_GET_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_GTA8PPM_READ_REG  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_GTA8PPM_WRITE_REG CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define GTA8PPM_LOG_BUF_SIZE    65536U
#define GTA8PPM_REF_HZ          100000ULL
#define GTA8PPM_TICK_MS         10U

/* Register offsets. */
#define CPUDVFS_AUTO_TUNE_EN       0x0018U
#define CPUDVFS_DFS_IDLE_DISABLE   0x001CU
#define CPUDVFS_CPU0_VOL_SW        0x0020U
#define CPUDVFS_CPU1_VOL_SW        0x0024U
#define CPUDVFS_LIT_WORK_IDX       0x0214U
#define CPUDVFS_BIG_WORK_IDX       0x0224U
#define CPUDVFS_SCU_WORK_IDX       0x022CU
#define CPUDVFS_MPLL0_CTL          0x0244U
#define CPUDVFS_MPLL1_CTL          0x0258U
#define CPUDVFS_MPLL2_CTL          0x026CU

#define TOP_DVFS_CPU0_CTL          0x0068U
#define TOP_DVFS_CPU1_CTL          0x0094U
#define TOP_DVFS_CPU1_VOL_MEET_BYP 0x0098U
#define TOP_DVFS_CPU1_I2C_STATE    0x009CU
#define TOP_DVFS_CPU0_ADI_STATE    0x0070U
#define TOP_DVFS_CPU0_SUBSYS_STATE 0x0044U
#define TOP_DVFS_CPU1_SUBSYS_STATE 0x004CU
#define TOP_DVFS_CPU1_JUDGE_REG    0x0138U
#define TOP_DVFS_SUBSYS_TUNE_CTL   0x0150U
#define TOP_DVFS_CPU1_SUPPLY_SEL   0x0120U
#define TOP_DVFS_IDLE_VOL_REG      0x016CU
#define TOP_DVFS_CPU0_VOL_GRADE0   0x00F4U
#define TOP_DVFS_CPU0_VOL_GRADE1   0x00F8U
#define TOP_DVFS_CPU0_VOL_GRADE2   0x00FCU
#define TOP_DVFS_CPU1_I2C_GRADE0   0x0128U
#define TOP_DVFS_CPU1_I2C_GRADE1   0x0130U
#define PMU_DVFS_BLK_SD_REG        0x04FCU

/* CPPC scratch layout (matches pep_lpi.asl). */
#define SCRATCH_LIT_REF            0x0000U
#define SCRATCH_LIT_DEL            0x0008U
#define SCRATCH_LIT_LIMITED        0x0010U
#define SCRATCH_BIG_REF            0x0020U
#define SCRATCH_BIG_DEL            0x0028U
#define SCRATCH_BIG_LIMITED        0x0030U

#define GTA8PPM_MAX_LIT_IDX        10U
#define GTA8PPM_MAX_BIG_IDX        6U
#define GTA8PPM_MAX_FREQ_KHZ       2002000ULL

/*
 * Real OPP frequencies per hardware DVFS work index (index 1..N, matching
 * T618LitBin/T618BigBin in SprdCpuDvfsDxe).  DeliveredCounter is scaled by
 * freq/MAX_FREQ, so Windows' CPPC model reports the actual clock instead of
 * a linear index (big idx 1 is 1228.8 MHz, not 333 MHz).
 */
static const ULONG g_LitFreqKHz[GTA8PPM_MAX_LIT_IDX] = {
    614400UL, 768000UL, 962000UL, 1144000UL, 1228800UL,
    1482000UL, 1536000UL, 1716000UL, 1820000UL, 2002000UL
};

static const ULONG g_BigFreqKHz[GTA8PPM_MAX_BIG_IDX] = {
    1228800UL, 1482000UL, 1536000UL, 1742000UL, 1872000UL, 2002000UL
};

typedef struct _GTA8PPM_STATE {
    ULONG Magic;
    ULONG Version;
    ULONG LitRaw;
    ULONG BigRaw;
    ULONG LitIdx;
    ULONG BigIdx;
    ULONG TopCpu0Ctl;
    ULONG TopCpu1Ctl;
    ULONG TopCpu1VolMeetByp;
    ULONG TopSubsys;
    ULONG TopCpu1SupplySel;
    ULONG TopIdleVol;
    ULONG Cpu0VolSw;
    ULONG Cpu1VolSw;
    ULONG ScuWorkIdx;
    ULONG AutoTuneEn;
    ULONG DfsIdleDisable;
    ULONG Mpll0Ctl;
    ULONG Mpll1Ctl;
    ULONG Mpll2Ctl;
    ULONG PmuBlkSd;
    ULONG St70;
    ULONG St9c;
    ULONG St44;
    ULONG St4c;
    ULONG Top138;
    ULONG C38;
    ULONG C3c;
    ULONG C40;
    ULONG C30;
    ULONG C34;
    ULONG RefLit;
    ULONG DelLit;
    ULONG RefBig;
    ULONG DelBig;
    ULONG TickMs;
} GTA8PPM_STATE, *PGTA8PPM_STATE;

typedef struct _GTA8PPM_REG_REQ {
    ULONG Region;
    ULONG Offset;
    ULONG Size;
    ULONG Value;
} GTA8PPM_REG_REQ, *PGTA8PPM_REG_REQ;

typedef struct _GTA8PPM_REGION {
    ULONG Base;
    ULONG Size;
} GTA8PPM_REGION;

static const GTA8PPM_REGION g_Regions[] = {
    { 0x322A8000U, 0x00001000U }, /* 0: CPUDVFS */
    { 0x322A0000U, 0x00001000U }, /* 1: TOP_DVFS */
    { 0x9FFE2000U, 0x00001000U }, /* 2: CPPC scratch */
    { 0x32080000U, 0x00010000U }, /* 3: AON_CLK */
    { 0x327D0000U, 0x00010000U }, /* 4: AON_APB */
    { 0x327E0000U, 0x00010000U }, /* 5: PMU_APB */
    { 0x32060000U, 0x00001000U }, /* 6: AON_I2C */
    { 0x20200000U, 0x00008000U }, /* 7: AP_CLK */
    { 0x71000000U, 0x00010000U }, /* 8: AP_APB */
    { 0x32100000U, 0x00100000U }, /* 9: ADI */
    { 0x00000000U, 0x00001000U }, /* 10: EFUSE cache */
};

#define GTA8PPM_REGION_COUNT (sizeof(g_Regions) / sizeof(g_Regions[0]))
#define GTA8PPM_REGION_CPUDVFS 0U
#define GTA8PPM_REGION_TOP_DVFS 1U
#define GTA8PPM_REGION_SCRATCH 2U

typedef struct _GTA8PPM_GLOBAL {
    PDEVICE_OBJECT DeviceObject;
    PVOID RegionMap[GTA8PPM_REGION_COUNT];
    UINT64 PerfFreq;
    KEVENT StopEvent;
    volatile LONG StopRequest;
    PETHREAD ThreadObject;
    KSPIN_LOCK Lock;
    GTA8PPM_STATE State;

    UINT64 RefAccum;
    UINT64 LitFrac;
    UINT64 BigFrac;
    ULONG RefCounter;
    ULONG LitDelivered;
    ULONG BigRefCounter;
    ULONG BigDelivered;
    ULONG LastValidLit;
    ULONG LastValidBig;
    ULONG Iterations;

    char *LogBuf;
    SIZE_T LogLen;
    BOOLEAN LogDirty;

    BOOLEAN HavePrev;
    ULONG PrevLitRaw;
    ULONG PrevBigRaw;
    ULONG PrevTop68;
    ULONG PrevTop94;
    ULONG PrevTop98;
    ULONG PrevTop150;
    ULONG PrevTop138;
    ULONG PrevSt70;
    ULONG PrevSt9c;
    ULONG PrevSt44;
    ULONG PrevSt4c;
    ULONG PrevC30;
    ULONG PrevC34;
    ULONG PrevC38;
    ULONG PrevC3c;
    ULONG PrevC40;
} GTA8PPM_GLOBAL;

static GTA8PPM_GLOBAL g_Ppm;

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static PVOID PpmMap(ULONG Base, ULONG Size)
{
    PHYSICAL_ADDRESS pa;

    pa.QuadPart = (LONGLONG)Base;
    return MmMapIoSpaceEx(pa, Size, PAGE_READWRITE | PAGE_NOCACHE);
}

static PVOID PpmRegion(ULONG Region)
{
    if (Region >= GTA8PPM_REGION_COUNT) {
        return NULL;
    }
    return g_Ppm.RegionMap[Region];
}

static ULONG PpmRd32(ULONG Region, ULONG Off)
{
    PUCHAR base = (PUCHAR)PpmRegion(Region);

    if (base == NULL || Off + sizeof(ULONG) > g_Regions[Region].Size) {
        return 0;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)(base + Off));
}

static VOID PpmWr32(ULONG Region, ULONG Off, ULONG Val)
{
    PUCHAR base = (PUCHAR)PpmRegion(Region);

    if (base == NULL || Off + sizeof(ULONG) > g_Regions[Region].Size) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(base + Off), Val);
}

/* ------------------------------------------------------------------ */
/* Log file (C:\gta8_ppm.log)                                         */
/* ------------------------------------------------------------------ */

static VOID PpmFlushLog(VOID);

static VOID PpmLog(const char *Format, ...)
{
    va_list args;
    NTSTATUS status;
    size_t printed = 0;

    if (g_Ppm.LogBuf == NULL || Format == NULL) {
        return;
    }
    if (g_Ppm.LogLen > (GTA8PPM_LOG_BUF_SIZE - 1024U)) {
        g_Ppm.LogLen = 0;
    }

    va_start(args, Format);
    status = RtlStringCbVPrintfA(g_Ppm.LogBuf + g_Ppm.LogLen,
                                 GTA8PPM_LOG_BUF_SIZE - g_Ppm.LogLen,
                                 Format, args);
    va_end(args);
    if (NT_SUCCESS(status) || status == STATUS_BUFFER_OVERFLOW) {
        (VOID)RtlStringCbLengthA(g_Ppm.LogBuf + g_Ppm.LogLen,
                                 GTA8PPM_LOG_BUF_SIZE - g_Ppm.LogLen,
                                 &printed);
        g_Ppm.LogLen += printed;
    }
    g_Ppm.LogDirty = TRUE;
}

static VOID PpmFlushLog(VOID)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE handle = NULL;
    NTSTATUS status;
    static const WCHAR logPath[] = L"\\??\\C:\\gta8_ppm.log";

    if (g_Ppm.LogBuf == NULL || g_Ppm.LogLen == 0U) {
        return;
    }
    RtlInitUnicodeString(&us, logPath);
    InitializeObjectAttributes(&oa, &us,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                               NULL, NULL);

    status = ZwCreateFile(&handle,
                          FILE_WRITE_DATA | SYNCHRONIZE,
                          &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ, FILE_OVERWRITE_IF,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                          NULL, 0);
    if (NT_SUCCESS(status)) {
        status = ZwWriteFile(handle, NULL, NULL, NULL, &iosb,
                             g_Ppm.LogBuf, (ULONG)g_Ppm.LogLen, NULL, NULL);
        if (NT_SUCCESS(status)) {
            g_Ppm.LogDirty = FALSE;
        }
        ZwClose(handle);
    }
}

/* ------------------------------------------------------------------ */
/* Counter synthesis + snapshot                                       */
/* ------------------------------------------------------------------ */

static ULONG PpmSanitizeIdx(ULONG Raw, ULONG Max, ULONG *LastValid)
{
    ULONG idx = Raw & 0xFU;

    if (idx < 1U || idx > Max) {
        idx = *LastValid;
        if (idx < 1U || idx > Max) {
            idx = Max;
        }
    } else {
        *LastValid = idx;
    }
    return idx;
}

static VOID PpmRefreshState(ULONG LitRaw, ULONG BigRaw, ULONG LitIdx, ULONG BigIdx,
                            UINT64 Now)
{
    GTA8PPM_STATE s;
    KIRQL irql;

    RtlZeroMemory(&s, sizeof(s));
    s.Magic = GTA8PPM_STATE_MAGIC;
    s.Version = GTA8PPM_STATE_VERSION;
    s.LitRaw = LitRaw;
    s.BigRaw = BigRaw;
    s.LitIdx = LitIdx;
    s.BigIdx = BigIdx;
    s.TopCpu0Ctl = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU0_CTL);
    s.TopCpu1Ctl = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU1_CTL);
    s.TopCpu1VolMeetByp = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU1_VOL_MEET_BYP);
    s.TopSubsys = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_SUBSYS_TUNE_CTL);
    s.TopCpu1SupplySel = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU1_SUPPLY_SEL);
    s.TopIdleVol = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_IDLE_VOL_REG);
    s.Cpu0VolSw = PpmRd32(GTA8PPM_REGION_CPUDVFS, CPUDVFS_CPU0_VOL_SW);
    s.Cpu1VolSw = PpmRd32(GTA8PPM_REGION_CPUDVFS, CPUDVFS_CPU1_VOL_SW);
    s.ScuWorkIdx = PpmRd32(GTA8PPM_REGION_CPUDVFS, CPUDVFS_SCU_WORK_IDX);
    s.AutoTuneEn = PpmRd32(GTA8PPM_REGION_CPUDVFS, CPUDVFS_AUTO_TUNE_EN);
    s.DfsIdleDisable = PpmRd32(GTA8PPM_REGION_CPUDVFS, CPUDVFS_DFS_IDLE_DISABLE);
    s.Mpll0Ctl = PpmRd32(GTA8PPM_REGION_CPUDVFS, CPUDVFS_MPLL0_CTL);
    s.Mpll1Ctl = PpmRd32(GTA8PPM_REGION_CPUDVFS, CPUDVFS_MPLL1_CTL);
    s.Mpll2Ctl = PpmRd32(GTA8PPM_REGION_CPUDVFS, CPUDVFS_MPLL2_CTL);
    s.PmuBlkSd = PpmRd32(5U, PMU_DVFS_BLK_SD_REG);
    s.St70 = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU0_ADI_STATE);
    s.St9c = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU1_I2C_STATE);
    s.St44 = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU0_SUBSYS_STATE);
    s.St4c = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU1_SUBSYS_STATE);
    s.Top138 = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU1_JUDGE_REG);
    s.C38 = PpmRd32(GTA8PPM_REGION_CPUDVFS, 0x0038U);
    s.C3c = PpmRd32(GTA8PPM_REGION_CPUDVFS, 0x003CU);
    s.C40 = PpmRd32(GTA8PPM_REGION_CPUDVFS, 0x0040U);
    s.C30 = PpmRd32(GTA8PPM_REGION_CPUDVFS, 0x0030U);
    s.C34 = PpmRd32(GTA8PPM_REGION_CPUDVFS, 0x0034U);
    s.RefLit = g_Ppm.RefCounter;
    s.DelLit = g_Ppm.LitDelivered;
    s.RefBig = g_Ppm.BigRefCounter;
    s.DelBig = g_Ppm.BigDelivered;
    if (g_Ppm.PerfFreq != 0U) {
        s.TickMs = (ULONG)((Now * 1000ULL) / g_Ppm.PerfFreq);
    }

    KeAcquireSpinLock(&g_Ppm.Lock, &irql);
    g_Ppm.State = s;
    KeReleaseSpinLock(&g_Ppm.Lock, irql);
}

static VOID PpmUpdateCounters(LARGE_INTEGER Now, LARGE_INTEGER Prev,
                              ULONG *OutLitRaw, ULONG *OutBigRaw,
                              ULONG *OutLitIdx, ULONG *OutBigIdx)
{
    UINT64 delta = (UINT64)(Now.QuadPart - Prev.QuadPart);
    UINT64 freq = g_Ppm.PerfFreq;
    ULONG litRaw;
    ULONG bigRaw;
    ULONG litIdx;
    ULONG bigIdx;
    ULONG refDelta;
    ULONG litDelta;
    ULONG bigDelta;

    litRaw = PpmRd32(GTA8PPM_REGION_CPUDVFS, CPUDVFS_LIT_WORK_IDX);
    bigRaw = PpmRd32(GTA8PPM_REGION_CPUDVFS, CPUDVFS_BIG_WORK_IDX);
    litIdx = PpmSanitizeIdx(litRaw, GTA8PPM_MAX_LIT_IDX, &g_Ppm.LastValidLit);
    bigIdx = PpmSanitizeIdx(bigRaw, GTA8PPM_MAX_BIG_IDX, &g_Ppm.LastValidBig);

    if (freq != 0U && delta != 0U) {
        g_Ppm.RefAccum += delta * GTA8PPM_REF_HZ;
        refDelta = (ULONG)(g_Ppm.RefAccum / freq);
        g_Ppm.RefAccum %= freq;

        g_Ppm.LitFrac += (UINT64)refDelta * g_LitFreqKHz[litIdx - 1U];
        litDelta = (ULONG)(g_Ppm.LitFrac / GTA8PPM_MAX_FREQ_KHZ);
        g_Ppm.LitFrac %= GTA8PPM_MAX_FREQ_KHZ;

        g_Ppm.BigFrac += (UINT64)refDelta * g_BigFreqKHz[bigIdx - 1U];
        bigDelta = (ULONG)(g_Ppm.BigFrac / GTA8PPM_MAX_FREQ_KHZ);
        g_Ppm.BigFrac %= GTA8PPM_MAX_FREQ_KHZ;

        g_Ppm.RefCounter += refDelta;
        g_Ppm.LitDelivered += litDelta;
        g_Ppm.BigRefCounter += refDelta;
        g_Ppm.BigDelivered += bigDelta;

        PpmWr32(GTA8PPM_REGION_SCRATCH, SCRATCH_LIT_REF, g_Ppm.RefCounter);
        PpmWr32(GTA8PPM_REGION_SCRATCH, SCRATCH_LIT_DEL, g_Ppm.LitDelivered);
        PpmWr32(GTA8PPM_REGION_SCRATCH, SCRATCH_LIT_LIMITED, 0U);
        PpmWr32(GTA8PPM_REGION_SCRATCH, SCRATCH_BIG_REF, g_Ppm.BigRefCounter);
        PpmWr32(GTA8PPM_REGION_SCRATCH, SCRATCH_BIG_DEL, g_Ppm.BigDelivered);
        PpmWr32(GTA8PPM_REGION_SCRATCH, SCRATCH_BIG_LIMITED, 0U);
    }

    *OutLitRaw = litRaw;
    *OutBigRaw = bigRaw;
    *OutLitIdx = litIdx;
    *OutBigIdx = bigIdx;
}

static VOID PpmPollLog(ULONG litRaw, ULONG bigRaw, ULONG litIdx, ULONG bigIdx, ULONG tickMs)
{
    ULONG top68 = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU0_CTL);
    ULONG top94 = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU1_CTL);
    ULONG top98 = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU1_VOL_MEET_BYP);
    ULONG top150 = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_SUBSYS_TUNE_CTL);
    ULONG top138 = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU1_JUDGE_REG);
    ULONG st70 = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU0_ADI_STATE);
    ULONG st9c = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU1_I2C_STATE);
    ULONG st44 = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU0_SUBSYS_STATE);
    ULONG st4c = PpmRd32(GTA8PPM_REGION_TOP_DVFS, TOP_DVFS_CPU1_SUBSYS_STATE);
    ULONG c30 = PpmRd32(GTA8PPM_REGION_CPUDVFS, 0x0030U);
    ULONG c34 = PpmRd32(GTA8PPM_REGION_CPUDVFS, 0x0034U);
    ULONG c38 = PpmRd32(GTA8PPM_REGION_CPUDVFS, 0x0038U);
    ULONG c3c = PpmRd32(GTA8PPM_REGION_CPUDVFS, 0x003CU);
    ULONG c40 = PpmRd32(GTA8PPM_REGION_CPUDVFS, 0x0040U);
    BOOLEAN changed;

    changed = !g_Ppm.HavePrev ||
              litRaw != g_Ppm.PrevLitRaw ||
              bigRaw != g_Ppm.PrevBigRaw ||
              top68 != g_Ppm.PrevTop68 ||
              top94 != g_Ppm.PrevTop94 ||
              top98 != g_Ppm.PrevTop98 ||
              top150 != g_Ppm.PrevTop150 ||
              top138 != g_Ppm.PrevTop138 ||
              st70 != g_Ppm.PrevSt70 ||
              st9c != g_Ppm.PrevSt9c ||
              st44 != g_Ppm.PrevSt44 ||
              st4c != g_Ppm.PrevSt4c ||
              c30 != g_Ppm.PrevC30 ||
              c34 != g_Ppm.PrevC34 ||
              c38 != g_Ppm.PrevC38 ||
              c3c != g_Ppm.PrevC3c ||
              c40 != g_Ppm.PrevC40;

    if (changed) {
        PpmLog("ppm[%u] tick=%u lit=%08x(idx=%u) big=%08x(idx=%u) "
               "top68=%08x top94=%08x top98=%08x top150=%08x top138=%08x "
               "st70=%08x st9c=%08x st44=%08x st4c=%08x "
               "c30=%08x c34=%08x c38=%08x c3c=%08x c40=%08x "
               "ref=%u del=%u bref=%u bdel=%u\r\n",
               g_Ppm.Iterations, tickMs, litRaw, litIdx, bigRaw, bigIdx,
               top68, top94, top98, top150, top138,
               st70, st9c, st44, st4c,
               c30, c34, c38, c3c, c40,
               g_Ppm.RefCounter, g_Ppm.LitDelivered,
               g_Ppm.BigRefCounter, g_Ppm.BigDelivered);
        g_Ppm.HavePrev = TRUE;
        g_Ppm.PrevLitRaw = litRaw;
        g_Ppm.PrevBigRaw = bigRaw;
        g_Ppm.PrevTop68 = top68;
        g_Ppm.PrevTop94 = top94;
        g_Ppm.PrevTop98 = top98;
        g_Ppm.PrevTop150 = top150;
        g_Ppm.PrevTop138 = top138;
        g_Ppm.PrevSt70 = st70;
        g_Ppm.PrevSt9c = st9c;
        g_Ppm.PrevSt44 = st44;
        g_Ppm.PrevSt4c = st4c;
        g_Ppm.PrevC30 = c30;
        g_Ppm.PrevC34 = c34;
        g_Ppm.PrevC38 = c38;
        g_Ppm.PrevC3c = c3c;
        g_Ppm.PrevC40 = c40;
    }

    if ((g_Ppm.Iterations % 200U) == 0U) {
        PpmLog("ppm-alive[%u] tick=%u lit=%u big=%u ref=%u del=%u bref=%u bdel=%u "
               "top138=%08x st9c=%08x st4c=%08x\r\n",
               g_Ppm.Iterations, tickMs, litIdx, bigIdx,
               g_Ppm.RefCounter, g_Ppm.LitDelivered,
               g_Ppm.BigRefCounter, g_Ppm.BigDelivered,
               top138, st9c, st4c);
    }
}

static VOID PpmThread(PVOID Context)
{
    LARGE_INTEGER prev;
    LARGE_INTEGER now;
    LARGE_INTEGER timeout;
    LARGE_INTEGER freq;
    NTSTATUS waitStatus;
    ULONG litRaw = 0;
    ULONG bigRaw = 0;
    ULONG litIdx;
    ULONG bigIdx;
    ULONG tickMs;

    UNREFERENCED_PARAMETER(Context);

    prev = KeQueryPerformanceCounter(&freq);
    g_Ppm.PerfFreq = (UINT64)freq.QuadPart;
    timeout.QuadPart = -(LONGLONG)(GTA8PPM_TICK_MS * 10000ULL);

    PpmLog("ppm thread start build=%s qpcFreq=%I64u\r\n",
           GTA8PPM_BUILD_ID, g_Ppm.PerfFreq);
    PpmUpdateCounters(prev, prev, &litRaw, &bigRaw, &litIdx, &bigIdx);
    PpmRefreshState(litRaw, bigRaw, litIdx, bigIdx, (UINT64)prev.QuadPart);
    PpmFlushLog();

    for (;;) {
        waitStatus = KeWaitForSingleObject(&g_Ppm.StopEvent, Executive,
                                           KernelMode, FALSE, &timeout);
        if (waitStatus == STATUS_SUCCESS || g_Ppm.StopRequest != 0) {
            break;
        }
        now = KeQueryPerformanceCounter(NULL);
        PpmUpdateCounters(now, prev, &litRaw, &bigRaw, &litIdx, &bigIdx);
        prev = now;
        g_Ppm.Iterations++;
        tickMs = (g_Ppm.PerfFreq != 0U)
                     ? (ULONG)(((UINT64)now.QuadPart * 1000ULL) / g_Ppm.PerfFreq)
                     : 0U;
        PpmRefreshState(litRaw, bigRaw, litIdx, bigIdx, (UINT64)now.QuadPart);
        PpmPollLog(litRaw, bigRaw, litIdx, bigIdx, tickMs);
        if (g_Ppm.LogDirty && ((g_Ppm.Iterations % 64U) == 0U)) {
            PpmFlushLog();
        }
    }

    PpmLog("ppm thread exit iterations=%u\r\n", g_Ppm.Iterations);
    PpmFlushLog();
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ------------------------------------------------------------------ */
/* IRP dispatch                                                       */
/* ------------------------------------------------------------------ */

static NTSTATUS PpmDispatchCreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS PpmDispatchDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION stack;
    ULONG code;
    ULONG inLen;
    ULONG outLen;
    PVOID buffer;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG info = 0;
    KIRQL irql;

    UNREFERENCED_PARAMETER(DeviceObject);

    stack = IoGetCurrentIrpStackLocation(Irp);
    code = stack->Parameters.DeviceIoControl.IoControlCode;
    inLen = stack->Parameters.DeviceIoControl.InputBufferLength;
    outLen = stack->Parameters.DeviceIoControl.OutputBufferLength;
    buffer = Irp->AssociatedIrp.SystemBuffer;

    switch (code) {
    case IOCTL_GTA8PPM_GET_STATE:
        if (buffer == NULL || outLen < sizeof(GTA8PPM_STATE)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        KeAcquireSpinLock(&g_Ppm.Lock, &irql);
        RtlCopyMemory(buffer, &g_Ppm.State, sizeof(GTA8PPM_STATE));
        KeReleaseSpinLock(&g_Ppm.Lock, irql);
        info = sizeof(GTA8PPM_STATE);
        status = STATUS_SUCCESS;
        break;

    case IOCTL_GTA8PPM_READ_REG: {
        GTA8PPM_REG_REQ req;
        PUCHAR base;
        ULONG val = 0;

        if (buffer == NULL || inLen < sizeof(req) || outLen < sizeof(ULONG)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        RtlCopyMemory(&req, buffer, sizeof(req));
        base = (PUCHAR)PpmRegion(req.Region);
        if (base == NULL || req.Size == 0U || req.Size > 4U ||
            req.Offset > g_Regions[req.Region].Size ||
            req.Size > g_Regions[req.Region].Size - req.Offset) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        if (req.Size == 4U) {
            val = READ_REGISTER_ULONG((volatile ULONG *)(base + req.Offset));
        } else if (req.Size == 2U) {
            val = READ_REGISTER_USHORT((volatile USHORT *)(base + req.Offset));
        } else {
            val = READ_REGISTER_UCHAR((volatile UCHAR *)(base + req.Offset));
        }
        RtlCopyMemory(buffer, &val, sizeof(ULONG));
        info = sizeof(ULONG);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_GTA8PPM_WRITE_REG: {
        GTA8PPM_REG_REQ req;
        PUCHAR base;

        if (buffer == NULL || inLen < sizeof(req)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        RtlCopyMemory(&req, buffer, sizeof(req));
        base = (PUCHAR)PpmRegion(req.Region);
        if (base == NULL || req.Size == 0U || req.Size > 4U ||
            req.Offset > g_Regions[req.Region].Size ||
            req.Size > g_Regions[req.Region].Size - req.Offset) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        if (req.Size == 4U) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(base + req.Offset), req.Value);
        } else if (req.Size == 2U) {
            WRITE_REGISTER_USHORT((volatile USHORT *)(base + req.Offset),
                                  (USHORT)req.Value);
        } else {
            WRITE_REGISTER_UCHAR((volatile UCHAR *)(base + req.Offset),
                                 (UCHAR)req.Value);
        }
        status = STATUS_SUCCESS;
        break;
    }

    default:
        break;
    }

    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

static VOID PpmUnload(DRIVER_OBJECT *DriverObject)
{
    UNICODE_STRING symLink;
    NTSTATUS status;
    ULONG i;

    UNREFERENCED_PARAMETER(DriverObject);

    InterlockedExchange(&g_Ppm.StopRequest, 1);
    KeSetEvent(&g_Ppm.StopEvent, IO_NO_INCREMENT, FALSE);
    if (g_Ppm.ThreadObject != NULL) {
        KeWaitForSingleObject(g_Ppm.ThreadObject, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(g_Ppm.ThreadObject);
        g_Ppm.ThreadObject = NULL;
    }
    PpmFlushLog();

    RtlInitUnicodeString(&symLink, GTA8PPM_SYMLINK_NAME);
    IoDeleteSymbolicLink(&symLink);
    if (g_Ppm.DeviceObject != NULL) {
        IoDeleteDevice(g_Ppm.DeviceObject);
        g_Ppm.DeviceObject = NULL;
    }
    for (i = 0; i < GTA8PPM_REGION_COUNT; i++) {
        if (g_Ppm.RegionMap[i] != NULL) {
            MmUnmapIoSpace(g_Ppm.RegionMap[i], g_Regions[i].Size);
            g_Ppm.RegionMap[i] = NULL;
        }
    }
    if (g_Ppm.LogBuf != NULL) {
        ExFreePoolWithTag(g_Ppm.LogBuf, 'gPpG');
        g_Ppm.LogBuf = NULL;
    }
    status = STATUS_SUCCESS;
    UNREFERENCED_PARAMETER(status);
}

/* ------------------------------------------------------------------ */
/* Driver entry                                                       */
/* ------------------------------------------------------------------ */

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    NTSTATUS status;
    UNICODE_STRING devName;
    UNICODE_STRING symLink;
    HANDLE threadHandle = NULL;
    ULONG i;
    ULONG litRef;
    ULONG litDel;
    ULONG bigRef;
    ULONG bigDel;

    UNREFERENCED_PARAMETER(RegistryPath);

    RtlZeroMemory(&g_Ppm, sizeof(g_Ppm));
    KeInitializeEvent(&g_Ppm.StopEvent, NotificationEvent, FALSE);
    KeInitializeSpinLock(&g_Ppm.Lock);
    g_Ppm.LastValidLit = GTA8PPM_MAX_LIT_IDX;
    g_Ppm.LastValidBig = GTA8PPM_MAX_BIG_IDX;

    g_Ppm.LogBuf = ExAllocatePoolWithTag(NonPagedPool, GTA8PPM_LOG_BUF_SIZE, 'gPpG');
    PpmLog("ppm driver entry build=%s\r\n", GTA8PPM_BUILD_ID);

    for (i = 0; i < GTA8PPM_REGION_COUNT; i++) {
        g_Ppm.RegionMap[i] = PpmMap(g_Regions[i].Base, g_Regions[i].Size);
        PpmLog("map[%u] base=%08x size=%05x -> %p\r\n",
               i, g_Regions[i].Base, g_Regions[i].Size, g_Ppm.RegionMap[i]);
    }

    if (g_Ppm.RegionMap[GTA8PPM_REGION_CPUDVFS] == NULL ||
        g_Ppm.RegionMap[GTA8PPM_REGION_TOP_DVFS] == NULL ||
        g_Ppm.RegionMap[GTA8PPM_REGION_SCRATCH] == NULL) {
        PpmLog("essential mapping failed\r\n");
        PpmFlushLog();
        status = STATUS_UNSUCCESSFUL;
        goto fail_maps;
    }

    litRef = PpmRd32(GTA8PPM_REGION_SCRATCH, SCRATCH_LIT_REF);
    litDel = PpmRd32(GTA8PPM_REGION_SCRATCH, SCRATCH_LIT_DEL);
    bigRef = PpmRd32(GTA8PPM_REGION_SCRATCH, SCRATCH_BIG_REF);
    bigDel = PpmRd32(GTA8PPM_REGION_SCRATCH, SCRATCH_BIG_DEL);
    g_Ppm.RefCounter = 0U;
    g_Ppm.LitDelivered = 0U;
    g_Ppm.BigRefCounter = 0U;
    g_Ppm.BigDelivered = 0U;
    PpmLog("scratch initial lit=%08x/%08x big=%08x/%08x (reset to 0)\r\n",
           litRef, litDel, bigRef, bigDel);
    PpmWr32(GTA8PPM_REGION_SCRATCH, SCRATCH_LIT_REF, 0U);
    PpmWr32(GTA8PPM_REGION_SCRATCH, SCRATCH_LIT_DEL, 0U);
    PpmWr32(GTA8PPM_REGION_SCRATCH, SCRATCH_LIT_LIMITED, 0U);
    PpmWr32(GTA8PPM_REGION_SCRATCH, SCRATCH_BIG_REF, 0U);
    PpmWr32(GTA8PPM_REGION_SCRATCH, SCRATCH_BIG_DEL, 0U);
    PpmWr32(GTA8PPM_REGION_SCRATCH, SCRATCH_BIG_LIMITED, 0U);
    g_Ppm.State.Magic = GTA8PPM_STATE_MAGIC;
    g_Ppm.State.Version = GTA8PPM_STATE_VERSION;

    RtlInitUnicodeString(&devName, GTA8PPM_DEVICE_NAME);
    status = IoCreateDevice(DriverObject, 0, &devName, FILE_DEVICE_UNKNOWN,
                            0, FALSE, &g_Ppm.DeviceObject);
    if (!NT_SUCCESS(status)) {
        PpmLog("IoCreateDevice failed: 0x%08x\r\n", status);
        PpmFlushLog();
        goto fail_maps;
    }
    g_Ppm.DeviceObject->Flags |= DO_BUFFERED_IO;

    RtlInitUnicodeString(&symLink, GTA8PPM_SYMLINK_NAME);
    status = IoCreateSymbolicLink(&symLink, &devName);
    if (!NT_SUCCESS(status)) {
        PpmLog("IoCreateSymbolicLink failed: 0x%08x\r\n", status);
        PpmFlushLog();
        IoDeleteDevice(g_Ppm.DeviceObject);
        g_Ppm.DeviceObject = NULL;
        goto fail_maps;
    }

    DriverObject->MajorFunction[IRP_MJ_CREATE] = PpmDispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = PpmDispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP] = PpmDispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = PpmDispatchDeviceControl;
    DriverObject->DriverUnload = PpmUnload;

    status = PsCreateSystemThread(&threadHandle, THREAD_ALL_ACCESS, NULL,
                                  NULL, NULL, PpmThread, NULL);
    if (!NT_SUCCESS(status)) {
        PpmLog("PsCreateSystemThread failed: 0x%08x\r\n", status);
        PpmFlushLog();
        goto fail_device;
    }
    status = ObReferenceObjectByHandle(threadHandle, THREAD_ALL_ACCESS,
                                       *PsThreadType, KernelMode,
                                       (PVOID *)&g_Ppm.ThreadObject, NULL);
    ZwClose(threadHandle);
    if (!NT_SUCCESS(status)) {
        PpmLog("ObReferenceObjectByHandle failed: 0x%08x\r\n", status);
        g_Ppm.ThreadObject = NULL;
        InterlockedExchange(&g_Ppm.StopRequest, 1);
        KeSetEvent(&g_Ppm.StopEvent, IO_NO_INCREMENT, FALSE);
        goto fail_device;
    }

    g_Ppm.DeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;

fail_device:
    RtlInitUnicodeString(&symLink, GTA8PPM_SYMLINK_NAME);
    IoDeleteSymbolicLink(&symLink);
    if (g_Ppm.DeviceObject != NULL) {
        IoDeleteDevice(g_Ppm.DeviceObject);
        g_Ppm.DeviceObject = NULL;
    }
fail_maps:
    for (i = 0; i < GTA8PPM_REGION_COUNT; i++) {
        if (g_Ppm.RegionMap[i] != NULL) {
            MmUnmapIoSpace(g_Ppm.RegionMap[i], g_Regions[i].Size);
            g_Ppm.RegionMap[i] = NULL;
        }
    }
    if (g_Ppm.LogBuf != NULL) {
        ExFreePoolWithTag(g_Ppm.LogBuf, 'gPpG');
        g_Ppm.LogBuf = NULL;
    }
    return STATUS_UNSUCCESSFUL;
}
