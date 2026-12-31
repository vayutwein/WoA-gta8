/*
 * gta8batt.c - Windows ARM64 battery/charger miniport driver for the
 * Samsung Galaxy Tab A8 10.5 (gta8 / SM-X200 / UMS512).
 *
 * The driver binds to ACPI\SPRD0033 (DSDT device CHG0 under I2C4).  It talks
 * directly to the hardware, without relying on the ACPI I2C4 resource, using:
 *   - AP I2C4 controller (0x70700000, addr 0x6a) -> TI BQ25890 charger
 *   - SC2730 PMIC ADI bus (0x32100000)          -> fuel gauge (FGU)
 *   - AP clock/gate registers (0x20200000 / 0x71000000) for I2C4
 *
 * It implements a KMDF battery miniport (battc.sys class driver) and reports
 * battery state to Windows (PowerState/Capacity/Voltage/Rate/Temperature).
 * A kernel thread polls the hardware once per second and calls
 * BatteryClassStatusNotify() when the power state or capacity changes.
 *
 * Driver log: C:\gta8_batt.log
 *
 * Ported from the mainline Linux drivers power/supply/bq25890_charger.c,
 * power/supply/sc27xx_fuel_gauge.c, i2c/busses/i2c-sprd.c and the UEFI
 * SprdPmicDxe / Gta8ResetSystemLib ADI helpers (GPL-2.0-only).
 *
 * Copyright (c) 2026, Project Silicium contributors. All rights reserved.
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <wdm.h>
#include <wdf.h>
#include <batclass.h>
#include <wmistr.h>
#include <wmilib.h>
#include <ntstrsafe.h>

#define GTA8BATT_BUILD_ID "GTA8-BATT-WIN-r4-20261231"

/* ------------------------------------------------------------------ */
/* Platform resources                                                 */
/* ------------------------------------------------------------------ */

#define GTA8_I2C4_BASE          0x70700000U
#define GTA8_AP_CLK_BASE        0x20200000U
#define GTA8_AP_APB_BASE        0x71000000U
#define GTA8_AP_APB_SIZE        0x3000U
#define GTA8_AP_APB_GATE_SET    0x1000U
#define GTA8_I2C4_GATE_BIT      (1U << 13)
#define GTA8_AP_I2C4_CLK_REG    0x44U
#define GTA8_AP_CLK_MUX_MASK    0x00000003U
#define GTA8_AP_CLK_DIV_MASK    0x00000700U
#define GTA8_ADI_BASE           0x32100000U
#define GTA8_ADI_SIZE           0x00100000U
#define GTA8_ADI_SLAVE_BASE     0x32120000U
#define GTA8_ADI_FGU_OFF        0x0C00U

#define GTA8BATT_LOG_BUF_SIZE   32768U
#define GTA8BATT_POLL_PERIOD_MS 1000U
#define GTA8BATT_LOG_PERIOD_TICKS 5U

/* ------------------------------------------------------------------ */
/* SPRD I2C controller (sc9860-i2c)                                   */
/* ------------------------------------------------------------------ */

#define I2C_CTL                 0x00U
#define I2C_ADDR_CFG            0x04U
#define I2C_COUNT               0x08U
#define I2C_RX                  0x0CU
#define I2C_TX                  0x10U
#define I2C_STATUS              0x14U
#define I2C_HSMODE_CFG          0x18U
#define I2C_VERSION             0x1CU
#define I2C_ADDR_DVD0           0x20U
#define I2C_ADDR_DVD1           0x24U
#define I2C_ADDR_STA0_DVD       0x28U
#define I2C_ADDR_RST            0x2CU

#define I2C_NACK_EN             (1U << 22)
#define I2C_TRANS_EN            (1U << 21)
#define I2C_STP_EN              (1U << 20)
#define I2C_AF_LVL_MASK         (0xFU << 16)
#define I2C_AF_LVL_SHIFT        16U
#define I2C_AE_LVL_MASK         (0xFU << 12)
#define I2C_AE_LVL_SHIFT        12U
#define I2C_DMA_EN              (1U << 11)
#define I2C_FULL_INTEN          (1U << 10)
#define I2C_EMPTY_INTEN         (1U << 9)
#define I2C_DVD_OPT             (1U << 8)
#define I2C_OUT_OPT             (1U << 7)
#define I2C_TRIM_OPT            (1U << 6)
#define I2C_HS_MODE             (1U << 4)
#define I2C_MODE                (1U << 3)
#define I2C_EN                  (1U << 2)
#define I2C_INT_EN              (1U << 1)
#define I2C_START               (1U << 0)

#define I2C_ST_SDA_IN           (1U << 21)
#define I2C_ST_SCL_IN           (1U << 20)
#define I2C_ST_FIFO_FULL        (1U << 4)
#define I2C_ST_FIFO_EMPTY       (1U << 3)
#define I2C_ST_INT              (1U << 2)
#define I2C_ST_RX_ACK           (1U << 1)
#define I2C_ST_BUSY             (1U << 0)

#define I2C_ST_RST              (1U << 0)
#define I2C_FIFO_DEEP           12U
#define I2C_FIFO_FULL_THLD      15U
#define I2C_FIFO_EMPTY_THLD     4U
#define I2C_SRC_CLK_HZ          26000000U
#define I2C_BUS_FREQ_HZ         400000U
#define I2C_POLL_ITERS          100000U
#define I2C_POLL_STALL_US       10U

/* ------------------------------------------------------------------ */
/* SC2730 ADI / PMIC / FGU                                            */
/* ------------------------------------------------------------------ */

#define ADI_RD_CMD              0x28U
#define ADI_RD_DATA             0x2CU
#define ADI_FIFO_STS            0x30U
#define ADI_RD_BUSY             (1U << 31)
#define ADI_FIFO_FULL           (1U << 11)
#define ADI_FIFO_EMPTY          (1U << 10)

#define SC2730_MODULE_EN0       0x1808U
#define SC2730_CLK_EN0          0x1810U
#define SC27XX_FGU_EN           (1U << 7)
#define SC27XX_FGU_RTC_EN       (1U << 6)
#define SC2730_CHARGER_PD       0x1B98U
#define SC2730_CHARGER_PD_MASK  (1U << 0)
#define SC2730_CHARGER_STATUS   0x1B9CU
#define SC2730_VBUS_MASK        ((1U << 5) | (1U << 6) | (1U << 7) | \
                                 (1U << 8) | (1U << 9) | (1U << 11))

#define FGU_START               0x00U
#define FGU_CONFIG              0x04U
#define FGU_ADC_CONFIG          0x08U
#define FGU_STATUS              0x0CU
#define FGU_INT_EN              0x10U
#define FGU_INT_CLR             0x14U
#define FGU_INT_STS             0x1CU
#define FGU_VOLTAGE             0x20U
#define FGU_OCV                 0x24U
#define FGU_POCV                0x28U
#define FGU_CURRENT             0x2CU
#define FGU_LOW_OVERLOAD        0x34U
#define FGU_CLBCNT_SETH         0x50U
#define FGU_CLBCNT_SETL         0x54U
#define FGU_CLBCNT_DELTH        0x58U
#define FGU_CLBCNT_DELTL        0x5CU
#define FGU_CLBCNT_VALH         0x68U
#define FGU_CLBCNT_VALL         0x6CU
#define FGU_CLBCNT_QMAXL        0x74U
#define FGU_USER_AREA_SET       0xA0U
#define FGU_USER_AREA_CLEAR     0xA4U
#define FGU_USER_AREA_STATUS    0xA8U
#define FGU_VOLTAGE_BUF         0xD0U
#define FGU_CURRENT_BUF         0xF0U

#define FGU_WRITE_SELCLB_EN     (1U << 0)
#define FGU_CLBCNT_MASK         0xFFFFU
#define FGU_MODE_AREA_MASK      0xF000U
#define FGU_CAP_AREA_MASK       0x0FFFU
#define FGU_CAP_INTEGER_MASK    0x00FFU
#define FGU_MODE_SHIFT          12U
#define FGU_FIRST_POWERTON      0x0FU
#define FGU_DEFAULT_CAP         0x0FFFU
#define FGU_NORMAL_POWERTON     0x5U
#define FGU_INT_MASK            0x03FFU
#define FGU_LOW_OVERLOAD_MASK   0x1FFFU
#define FGU_CUR_BASIC_ADC       8192
#define FGU_SAMPLE_HZ           2
#define FGU_VOL_1000MV_ADC      680
#define FGU_CUR_1000MA_ADC      1360
#define FGU_TOTAL_CAP_MAH       6804
#define FGU_INTERNAL_RESIST_MOHM 120

/* ------------------------------------------------------------------ */
/* TI BQ25890 charger (I2C addr 0x6a)                                 */
/* ------------------------------------------------------------------ */

#define BQ_ADDR                 0x6AU
#define BQ_NUM_REGS             0x15U
#define BQ_CHIP_ID              3U

#define BQ_REG_EN_HIZ           0x00U
#define BQ_REG_VINDPM           0x01U
#define BQ_REG_ADC_CFG          0x02U
#define BQ_REG_CHG_CFG          0x03U
#define BQ_REG_ICHG             0x04U
#define BQ_REG_ITERM_IPRECHG    0x05U
#define BQ_REG_VREG             0x06U
#define BQ_REG_WD_TMR           0x07U
#define BQ_REG_TREG_VCLAMP      0x08U
#define BQ_REG_BATFET           0x09U
#define BQ_REG_BOOST            0x0AU
#define BQ_REG_STATUS           0x0BU
#define BQ_REG_FAULT            0x0CU
#define BQ_REG_VINDPM_DYN       0x0DU
#define BQ_REG_BATV             0x0EU
#define BQ_REG_SYSV             0x0FU
#define BQ_REG_TSPCT            0x10U
#define BQ_REG_VBUSV            0x11U
#define BQ_REG_ICHGR            0x12U
#define BQ_REG_IDPM             0x13U
#define BQ_REG_ID              0x14U

/* BQ25890 register fields (reg, shift, mask) */
#define BF_REG(f)   ((f) >> 16)
#define BF_SHIFT(f) (((f) >> 8) & 0xFFU)
#define BF_MASK(f)  ((f) & 0xFFU)
#define BF(reg, shift, mask) (((UINT32)(reg) << 16) | ((UINT32)(shift) << 8) | (UINT32)(mask))

#define F_EN_HIZ        BF(0x00, 7, 0x01)
#define F_EN_ILIM       BF(0x00, 6, 0x01)
#define F_IINLIM        BF(0x00, 0, 0x3F)
#define F_CONV_RATE     BF(0x02, 6, 0x01)
#define F_BOOSTF        BF(0x02, 5, 0x01)
#define F_ICO_EN        BF(0x02, 4, 0x01)
#define F_AUTO_DPDM_EN  BF(0x02, 0, 0x01)
#define F_CHG_CFG       BF(0x03, 4, 0x01)
#define F_SYSVMIN       BF(0x03, 1, 0x07)
#define F_ICHG          BF(0x04, 0, 0x7F)
#define F_IPRECHG       BF(0x05, 4, 0x0F)
#define F_ITERM         BF(0x05, 0, 0x0F)
#define F_VREG          BF(0x06, 2, 0x3F)
#define F_WD            BF(0x07, 4, 0x03)
#define F_TREG          BF(0x08, 0, 0x03)
#define F_VCLAMP        BF(0x08, 2, 0x07)
#define F_BATCMP        BF(0x08, 5, 0x07)
#define F_BOOSTV        BF(0x0A, 4, 0x0F)
#define F_BOOSTI        BF(0x0A, 0, 0x07)
#define F_REG_RST       BF(0x14, 7, 0x01)
#define F_PN            BF(0x14, 3, 0x07)
#define F_DEV_REV       BF(0x14, 0, 0x03)

/* BQ25890 init values from the gta8 device tree / Linux bq25890 driver */
#define BQ_INIT_IINLIM  63U     /* 3250 mA (max) */
/* On this board D+/D- are handled by the SC2730 Type-C/PD block, not by the
   BQ25890: the charger sees an "Unknown Adapter" after plug-in and overwrites
   IINLIM with 0x08 (500 mA).  Windows has no Type-C/PD stack, so re-apply the
   maximum input limit while VBUS is present; VINDPM (4.6 V) folds the current
   back if the adapter cannot supply it. */
#define BQ_ONLINE_IINLIM 63U    /* 3250 mA */
#define BQ_INIT_ICHG    45U     /* 2880 mA (2900 mA request) */
#define BQ_INIT_VREG    35U     /* 4400 mV */
#define BQ_INIT_ITERM   1U      /* 128 mA */
#define BQ_INIT_IPRECHG 2U      /* 192 mA */
#define BQ_INIT_SYSVMIN 5U      /* 3500 mV */
#define BQ_INIT_BOOSTV  7U      /* 5000 mV */
#define BQ_INIT_BOOSTI  2U      /* 1100 mA */
#define BQ_INIT_TREG    3U      /* 120 C */

/* ------------------------------------------------------------------ */
/* Battery constants                                                  */
/* ------------------------------------------------------------------ */

#define GTA8_BAT_DESIGN_CAP_MWH     26195U  /* 6804 mAh * 3.85 V */
#define GTA8_BAT_ALERT1_MWH         2619U   /* 10 % */
#define GTA8_BAT_ALERT2_MWH         1310U   /* 5 % */
#define GTA8_BAT_TEMP_ROOM_K10      2982U   /* 25.0 C */

typedef struct {
    INT32 OcvUv;
    UINT8 Capacity;
} GTA8_OCV_POINT;

/* ocv-capacity-table-0 from ums512-samsung-gta8.dts (descending OCV) */
static const GTA8_OCV_POINT g_Gta8OcvTable[] = {
    { 4354000, 100 }, { 4293000, 95 }, { 4236000, 90 }, { 4180000, 85 },
    { 4126000, 80 },  { 4075000, 75 }, { 4027000, 70 }, { 3985000, 65 },
    { 3942000, 60 },  { 3887000, 55 }, { 3854000, 50 }, { 3830000, 45 },
    { 3811000, 40 },  { 3796000, 35 }, { 3782000, 30 }, { 3765000, 25 },
    { 3746000, 20 },  { 3722000, 15 }, { 3693000, 10 }, { 3681000, 5 },
    { 3400000, 0 },
};
#define GTA8_OCV_TABLE_LEN (sizeof(g_Gta8OcvTable) / sizeof(g_Gta8OcvTable[0]))

/* bq25890_tspct_tbl from Linux: TS percentage -> 0.1 C */
static const INT16 g_BqTspctTbl[128] = {
    850, 840, 830, 820, 810, 800, 790, 780,
    770, 760, 750, 740, 730, 720, 710, 700,
    690, 685, 680, 675, 670, 660, 650, 645,
    640, 630, 620, 615, 610, 600, 590, 585,
    580, 570, 565, 560, 550, 540, 535, 530,
    520, 515, 510, 500, 495, 490, 480, 475,
    470, 460, 455, 450, 440, 435, 430, 425,
    420, 410, 405, 400, 390, 385, 380, 370,
    365, 360, 355, 350, 340, 335, 330, 320,
    310, 305, 300, 290, 285, 280, 275, 270,
    260, 250, 245, 240, 230, 225, 220, 210,
    205, 200, 190, 180, 175, 170, 160, 150,
    145, 140, 130, 120, 115, 110, 100, 90,
    80, 70, 60, 50, 40, 30, 20, 10,
    0, -10, -20, -30, -40, -60, -70, -80,
    -90, -100, -120, -140, -150, -170, -190, -210,
};

/* ------------------------------------------------------------------ */
/* Contexts                                                           */
/* ------------------------------------------------------------------ */

typedef struct {
    UNICODE_STRING RegistryPath;
} GTA8BATT_GLOBAL_DATA, *PGTA8BATT_GLOBAL_DATA;

typedef struct _DEVICE_CONTEXT {
    WDFDEVICE Device;

    /* Battery class registration */
    PVOID ClassHandle;
    WDFWAITLOCK ClassInitLock;
    WMILIB_CONTEXT WmiLibContext;

    /* Battery state (protected by StateLock) */
    WDFWAITLOCK StateLock;
    ULONG BatteryTag;
    BATTERY_INFORMATION BatteryInfo;
    BATTERY_STATUS BatteryStatus;
    BATTERY_NOTIFY StatusNotify;
    BATTERY_REPORTING_SCALE GranularityScale[4];
    ULONG GranularityCount;
    ULONG Temperature;
    ULONG MaxCurrentDraw;
    WCHAR DeviceName[MAX_BATTERY_STRING_SIZE];
    WCHAR ManufacturerName[MAX_BATTERY_STRING_SIZE];
    WCHAR SerialNumber[MAX_BATTERY_STRING_SIZE];
    WCHAR UniqueId[MAX_BATTERY_STRING_SIZE];

    /* Mapped hardware */
    PUCHAR I2cBase;
    PUCHAR AdiBase;
    PUCHAR ApClkBase;
    PUCHAR ApApbBase;
    BOOLEAN Mapped;

    /* Hardware state (touched only by init + poll thread) */
    BOOLEAN BqPresent;
    BOOLEAN FguReady;
    ULONG InitCap;
    UINT32 InitClbcnt;
    LONG LastSavedCap;
    UINT32 BqFailStreak;
    UINT32 I2cErrors;
    UINT32 BqReadErrors;
    UINT32 FguErrors;
    UINT32 LastVbusStatus;
    BOOLEAN LastVbusValid;
    UINT32 Tick;
    UINT32 Polls;
    UINT32 Notifies;
    UINT32 Changes;
    UINT32 OnlineTicks;
    BOOLEAN FirstSample;

    /* Log */
    char *LogBuf;
    SIZE_T LogLen;
    BOOLEAN LogDirty;

    /* Poll thread */
    KEVENT StopEvent;
    PETHREAD ThreadObj;
    BOOLEAN ThreadStarted;
    volatile LONG StopRequest;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(GTA8BATT_GLOBAL_DATA, Gta8BattGetGlobalData)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, Gta8BattGetContext)

/* ------------------------------------------------------------------ */
/* Small helpers                                                      */
/* ------------------------------------------------------------------ */

static INT64 Gta8RoundDiv64(INT64 Num, INT64 Den)
{
    if (Num >= 0) {
        return (Num + Den / 2) / Den;
    }
    return -((-Num + Den / 2) / Den);
}

static int Gta8FixpLinear(INT32 X0, int Y0, INT32 X1, int Y1, INT32 X)
{
    if (Y0 == Y1 || X == X0) {
        return Y0;
    }
    if (X1 == X0 || X == X1) {
        return Y1;
    }
    return Y0 + (int)(((INT64)(Y1 - Y0) * (INT64)(X - X0)) / (INT64)(X1 - X0));
}

static int Gta8OcvToCap(INT64 OcvUv)
{
    ULONG i;
    int High, Low;

    for (i = 0; i < GTA8_OCV_TABLE_LEN; i++) {
        if (OcvUv > (INT64)g_Gta8OcvTable[i].OcvUv) {
            break;
        }
    }
    if (i == 0) {
        High = Low = 0;
    } else if (i == GTA8_OCV_TABLE_LEN) {
        High = Low = (int)(GTA8_OCV_TABLE_LEN - 1);
    } else {
        Low = (int)i;
        High = (int)i - 1;
    }
    return Gta8FixpLinear(g_Gta8OcvTable[Low].OcvUv,
                          g_Gta8OcvTable[Low].Capacity,
                          g_Gta8OcvTable[High].OcvUv,
                          g_Gta8OcvTable[High].Capacity,
                          (INT32)OcvUv);
}

/* ------------------------------------------------------------------ */
/* Log file (C:\gta8_batt.log)                                        */
/* ------------------------------------------------------------------ */

static VOID Gta8BattFlushLog(PDEVICE_CONTEXT Ctx);

static VOID Gta8BattLog(PDEVICE_CONTEXT Ctx, const char *Format, ...)
{
    va_list args;
    NTSTATUS status;
    size_t printed = 0;

    if (Ctx == NULL || Ctx->LogBuf == NULL || Format == NULL) {
        return;
    }
    if (Ctx->LogLen > (GTA8BATT_LOG_BUF_SIZE - 1024U)) {
        Ctx->LogLen = 0;
    }

    va_start(args, Format);
    status = RtlStringCbVPrintfA(Ctx->LogBuf + Ctx->LogLen,
                                 GTA8BATT_LOG_BUF_SIZE - Ctx->LogLen,
                                 Format, args);
    va_end(args);
    if (NT_SUCCESS(status) || status == STATUS_BUFFER_OVERFLOW) {
        (VOID)RtlStringCbLengthA(Ctx->LogBuf + Ctx->LogLen,
                                 GTA8BATT_LOG_BUF_SIZE - Ctx->LogLen, &printed);
        Ctx->LogLen += printed;
    }
    Ctx->LogDirty = TRUE;
}

static VOID Gta8BattFlushLog(PDEVICE_CONTEXT Ctx)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE handle = NULL;
    NTSTATUS status;
    static const WCHAR logPath[] = L"\\??\\C:\\gta8_batt.log";

    if (Ctx == NULL || Ctx->LogBuf == NULL || Ctx->LogLen == 0U) {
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
                             Ctx->LogBuf, (ULONG)Ctx->LogLen, NULL, NULL);
        if (NT_SUCCESS(status)) {
            Ctx->LogDirty = FALSE;
        }
        ZwClose(handle);
    }
}

/* ------------------------------------------------------------------ */
/* Register access                                                    */
/* ------------------------------------------------------------------ */

static ULONG IoRd32(PUCHAR Base, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static VOID IoWr32(PUCHAR Base, ULONG Off, ULONG Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Val);
}

static UCHAR IoRd8(PUCHAR Base, ULONG Off)
{
    return READ_REGISTER_UCHAR((volatile UCHAR *)(Base + Off));
}

static VOID IoWr8(PUCHAR Base, ULONG Off, UCHAR Val)
{
    WRITE_REGISTER_UCHAR((volatile UCHAR *)(Base + Off), Val);
}

/* ------------------------------------------------------------------ */
/* SC2730 ADI                                                         */
/* ------------------------------------------------------------------ */

static VOID AdiDelay(VOID)
{
    ULONG Index;

    for (Index = 0; Index < 2000U; Index++) {
        KeMemoryBarrier();
    }
}

static NTSTATUS AdiRead16(PDEVICE_CONTEXT Ctx, UINT32 Addr, UINT16 *Value)
{
    ULONG Data;
    ULONG Count;

    IoWr32(Ctx->AdiBase, ADI_RD_CMD, Addr);
    KeMemoryBarrier();
    for (Count = 0; Count < 2000U; Count++) {
        Data = IoRd32(Ctx->AdiBase, ADI_RD_DATA);
        if ((Data & ADI_RD_BUSY) == 0U) {
            *Value = (UINT16)Data;
            return STATUS_SUCCESS;
        }
        AdiDelay();
    }
    return STATUS_TIMEOUT;
}

static NTSTATUS AdiWrite16(PDEVICE_CONTEXT Ctx, UINT32 Addr, UINT16 Value)
{
    ULONG Count;

    for (Count = 0; Count < 100000U; Count++) {
        if ((IoRd32(Ctx->AdiBase, ADI_FIFO_STS) & ADI_FIFO_EMPTY) != 0U) {
            break;
        }
        AdiDelay();
    }
    for (Count = 0; Count < 100000U; Count++) {
        if ((IoRd32(Ctx->AdiBase, ADI_FIFO_STS) & ADI_FIFO_FULL) == 0U) {
            break;
        }
        AdiDelay();
    }

    /* PMIC register write window (0x32120000 + reg). */
    IoWr32(Ctx->AdiBase, (GTA8_ADI_SLAVE_BASE - GTA8_ADI_BASE) + (Addr - GTA8_ADI_SLAVE_BASE),
           (ULONG)Value);
    KeMemoryBarrier();
    AdiDelay();

    for (Count = 0; Count < 100000U; Count++) {
        if ((IoRd32(Ctx->AdiBase, ADI_FIFO_STS) & ADI_FIFO_EMPTY) != 0U) {
            break;
        }
        AdiDelay();
    }
    return STATUS_SUCCESS;
}

static NTSTATUS PmicRead(PDEVICE_CONTEXT Ctx, UINT32 Reg, UINT16 *Value)
{
    return AdiRead16(Ctx, GTA8_ADI_SLAVE_BASE + Reg, Value);
}

static VOID PmicUpdateBits(PDEVICE_CONTEXT Ctx, UINT32 Reg, UINT16 Mask, UINT16 Value)
{
    UINT16 Old = 0;
    UINT16 NewValue;

    if (!NT_SUCCESS(PmicRead(Ctx, Reg, &Old))) {
        return;
    }
    NewValue = (UINT16)((Old & (UINT16)~Mask) | (Value & Mask));
    if (NewValue != Old) {
        (VOID)AdiWrite16(Ctx, GTA8_ADI_SLAVE_BASE + Reg, NewValue);
    }
}

static NTSTATUS FguRead(PDEVICE_CONTEXT Ctx, UINT32 Off, UINT16 *Value)
{
    return AdiRead16(Ctx, GTA8_ADI_SLAVE_BASE + GTA8_ADI_FGU_OFF + Off, Value);
}

static NTSTATUS FguWrite(PDEVICE_CONTEXT Ctx, UINT32 Off, UINT16 Value)
{
    return AdiWrite16(Ctx, GTA8_ADI_SLAVE_BASE + GTA8_ADI_FGU_OFF + Off, Value);
}

static NTSTATUS FguUpdateBits(PDEVICE_CONTEXT Ctx, UINT32 Off, UINT16 Mask, UINT16 Value)
{
    UINT16 Old = 0;
    UINT16 NewValue;
    NTSTATUS Status;

    Status = FguRead(Ctx, Off, &Old);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    NewValue = (UINT16)((Old & (UINT16)~Mask) | (Value & Mask));
    if (NewValue != Old) {
        Status = FguWrite(Ctx, Off, NewValue);
    }
    return Status;
}

/* ------------------------------------------------------------------ */
/* Fuel gauge (SC2730 FGU)                                            */
/* ------------------------------------------------------------------ */

static UINT32 FguCapToClbcnt(int Capacity)
{
    INT64 CurCap;

    CurCap = Gta8RoundDiv64((INT64)FGU_TOTAL_CAP_MAH * (INT64)Capacity, 100);
    return (UINT32)Gta8RoundDiv64(CurCap * 36 * FGU_CUR_1000MA_ADC * FGU_SAMPLE_HZ, 10);
}

static VOID FguSaveLastCap(PDEVICE_CONTEXT Ctx, int Cap)
{
    (VOID)FguUpdateBits(Ctx, FGU_USER_AREA_CLEAR, FGU_CAP_AREA_MASK, FGU_CAP_AREA_MASK);
    KeStallExecutionProcessor(200);
    (VOID)FguUpdateBits(Ctx, FGU_USER_AREA_SET, FGU_CAP_AREA_MASK, (UINT16)Cap);
    KeStallExecutionProcessor(200);
    (VOID)FguUpdateBits(Ctx, FGU_USER_AREA_CLEAR, FGU_CAP_AREA_MASK, 0);
}

static VOID FguSaveBootMode(PDEVICE_CONTEXT Ctx, UINT16 Mode)
{
    (VOID)FguUpdateBits(Ctx, FGU_USER_AREA_CLEAR, FGU_MODE_AREA_MASK, FGU_MODE_AREA_MASK);
    KeStallExecutionProcessor(200);
    (VOID)FguUpdateBits(Ctx, FGU_USER_AREA_SET, FGU_MODE_AREA_MASK,
                        (UINT16)(Mode << FGU_MODE_SHIFT));
    KeStallExecutionProcessor(200);
    (VOID)FguUpdateBits(Ctx, FGU_USER_AREA_CLEAR, FGU_MODE_AREA_MASK, 0);
}

static VOID FguSetClbcnt(PDEVICE_CONTEXT Ctx, UINT32 Clbcnt)
{
    (VOID)FguUpdateBits(Ctx, FGU_CLBCNT_SETL, FGU_CLBCNT_MASK, (UINT16)(Clbcnt & 0xFFFFU));
    (VOID)FguUpdateBits(Ctx, FGU_CLBCNT_SETH, FGU_CLBCNT_MASK, (UINT16)(Clbcnt >> 16));
    (VOID)FguUpdateBits(Ctx, FGU_START, FGU_WRITE_SELCLB_EN, FGU_WRITE_SELCLB_EN);
}

static NTSTATUS Gta8BattFguInit(PDEVICE_CONTEXT Ctx)
{
    NTSTATUS Status = STATUS_SUCCESS;
    UINT16 ModuleEn = 0, ClkEn = 0, ChargerPd = 0, ChargerStatus = 0;
    UINT16 UserArea = 0, Qmaxl = 0, Pocv = 0;
    INT64 CurRaw, OciMa, VoltMv, OcvUv, OcvCap;
    int Cap, Mode, CapArea;
    BOOLEAN FirstPoweron;
    UINT32 Clbcnt;

    if (NT_SUCCESS(PmicRead(Ctx, SC2730_MODULE_EN0, &ModuleEn))) {
        Gta8BattLog(Ctx, "fgu: module_en0(pre)=0x%04x\r\n", (UINT32)ModuleEn);
    } else {
        Gta8BattLog(Ctx, "fgu: read module_en0 failed\r\n");
    }
    if (!NT_SUCCESS(PmicRead(Ctx, SC2730_CLK_EN0, &ClkEn))) {
        ClkEn = 0;
    }
    Gta8BattLog(Ctx, "fgu: clk_en0=0x%04x\r\n", ClkEn);

    /* Enable FGU module and its RTC clock. */
    PmicUpdateBits(Ctx, SC2730_MODULE_EN0, SC27XX_FGU_EN, SC27XX_FGU_EN);
    PmicUpdateBits(Ctx, SC2730_CLK_EN0, SC27XX_FGU_RTC_EN, SC27XX_FGU_RTC_EN);
    if (NT_SUCCESS(PmicRead(Ctx, SC2730_MODULE_EN0, &ModuleEn)) &&
        NT_SUCCESS(PmicRead(Ctx, SC2730_CLK_EN0, &ClkEn))) {
        Gta8BattLog(Ctx, "fgu: module_en0=0x%04x clk_en0=0x%04x (enabled)\r\n",
                    ModuleEn, ClkEn);
    }

    /* Charger power path: BQ25890 is the only charger on gta8, the PMIC
       charger must keep the power path closed (CHARGER_PD bit0 = 0). */
    if (NT_SUCCESS(PmicRead(Ctx, SC2730_CHARGER_PD, &ChargerPd))) {
        Gta8BattLog(Ctx, "pmic: charger_pd=0x%04x\r\n", ChargerPd);
        if ((ChargerPd & SC2730_CHARGER_PD_MASK) != 0U) {
            PmicUpdateBits(Ctx, SC2730_CHARGER_PD, SC2730_CHARGER_PD_MASK, 0);
            (VOID)PmicRead(Ctx, SC2730_CHARGER_PD, &ChargerPd);
            Gta8BattLog(Ctx, "pmic: charger_pd cleared -> 0x%04x\r\n", ChargerPd);
        }
    } else {
        Gta8BattLog(Ctx, "pmic: read charger_pd failed\r\n");
    }
    if (NT_SUCCESS(PmicRead(Ctx, SC2730_CHARGER_STATUS, &ChargerStatus))) {
        Ctx->LastVbusStatus = ChargerStatus;
        Ctx->LastVbusValid = TRUE;
        Gta8BattLog(Ctx, "pmic: charger_status=0x%04x vbus=%u\r\n",
                    ChargerStatus,
                    (ChargerStatus & SC2730_VBUS_MASK) != 0U ? 1U : 0U);
    }

    /* Clear FGU interrupts. */
    Status = FguUpdateBits(Ctx, FGU_INT_CLR, FGU_INT_MASK, FGU_INT_MASK);
    if (!NT_SUCCESS(Status)) {
        Gta8BattLog(Ctx, "fgu: clear int failed: 0x%08x\r\n", Status);
        return Status;
    }

    /* Low voltage alarm threshold (~3456 mV). */
    (VOID)FguUpdateBits(Ctx, FGU_LOW_OVERLOAD, FGU_LOW_OVERLOAD_MASK,
                        (UINT16)((3456U * FGU_VOL_1000MV_ADC + 500U) / 1000U));

    /* 1 % capacity delta threshold (as Linux does). */
    Clbcnt = FguCapToClbcnt(1);
    (VOID)FguUpdateBits(Ctx, FGU_CLBCNT_DELTL, FGU_CLBCNT_MASK, (UINT16)(Clbcnt & 0xFFFFU));
    (VOID)FguUpdateBits(Ctx, FGU_CLBCNT_DELTH, FGU_CLBCNT_MASK, (UINT16)(Clbcnt >> 16));

    if (!NT_SUCCESS(FguRead(Ctx, FGU_USER_AREA_STATUS, &UserArea)) ||
        !NT_SUCCESS(FguRead(Ctx, FGU_CLBCNT_QMAXL, &Qmaxl)) ||
        !NT_SUCCESS(FguRead(Ctx, FGU_POCV, &Pocv))) {
        Gta8BattLog(Ctx, "fgu: read boot capacity regs failed\r\n");
        return STATUS_IO_DEVICE_ERROR;
    }

    Mode = (UserArea & FGU_MODE_AREA_MASK) >> FGU_MODE_SHIFT;
    CapArea = UserArea & FGU_CAP_AREA_MASK;
    FirstPoweron = (BOOLEAN)(Mode == (int)FGU_FIRST_POWERTON ||
                             CapArea == (int)FGU_DEFAULT_CAP);

    CurRaw = (INT64)Qmaxl << 1;
    OciMa = Gta8RoundDiv64((CurRaw - FGU_CUR_BASIC_ADC) * 1000, FGU_CUR_1000MA_ADC);
    VoltMv = Gta8RoundDiv64((INT64)Pocv * 1000, FGU_VOL_1000MV_ADC);
    OcvUv = VoltMv * 1000 - OciMa * FGU_INTERNAL_RESIST_MOHM;
    OcvCap = (INT64)Gta8OcvToCap(OcvUv);

    if (!FirstPoweron) {
        int LastCap = CapArea & FGU_CAP_INTEGER_MASK;
        if ((INT64)LastCap < OcvCap - 5) {
            Cap = (int)(OcvCap - 5);
        } else if ((INT64)LastCap > OcvCap + 5) {
            Cap = (int)(OcvCap + 5);
        } else {
            Cap = LastCap;
        }
    } else {
        Cap = (int)OcvCap;
    }
    if (Cap < 0) {
        Cap = 0;
    } else if (Cap > 100) {
        Cap = 100;
    }

    Gta8BattLog(Ctx, "fgu: user_area=0x%04x mode=0x%x cap_area=0x%03x first=%u\r\n",
                UserArea, (UINT32)Mode, (UINT32)CapArea, FirstPoweron ? 1U : 0U);
    Gta8BattLog(Ctx, "fgu: qmaxl=0x%04x(%d) pocv=0x%04x -> oci=%d mA volt=%d mV ocv=%d uV ocv_cap=%d\r\n",
                Qmaxl, (int)Qmaxl, Pocv, (int)OciMa, (int)VoltMv, (int)OcvUv, (int)OcvCap);
    Gta8BattLog(Ctx, "fgu: boot capacity=%d%% (save, mode=0x%x)\r\n",
                Cap, (UINT32)FGU_NORMAL_POWERTON);

    FguSaveLastCap(Ctx, Cap);
    FguSaveBootMode(Ctx, FGU_NORMAL_POWERTON);

    Ctx->InitCap = (ULONG)Cap;
    Ctx->InitClbcnt = FguCapToClbcnt(Cap);
    Ctx->LastSavedCap = Cap;
    FguSetClbcnt(Ctx, Ctx->InitClbcnt);
    Ctx->FguReady = TRUE;
    Gta8BattLog(Ctx, "fgu: init_clbcnt=%u (0x%08x)\r\n", Ctx->InitClbcnt, Ctx->InitClbcnt);
    return STATUS_SUCCESS;
}

static int FguGetCapacity(PDEVICE_CONTEXT Ctx)
{
    UINT16 Vall = 0, Valh = 0;
    UINT32 Clbcnt;
    INT32 Delta;
    INT64 Temp, Cur, DeltaCap;
    int Cap;

    if (!NT_SUCCESS(FguRead(Ctx, FGU_CLBCNT_VALL, &Vall)) ||
        !NT_SUCCESS(FguRead(Ctx, FGU_CLBCNT_VALH, &Valh))) {
        Ctx->FguErrors++;
        return -1;
    }
    Clbcnt = ((UINT32)Vall & FGU_CLBCNT_MASK) |
             (((UINT32)Valh & FGU_CLBCNT_MASK) << 16);
    Delta = (INT32)(Clbcnt - Ctx->InitClbcnt);

    /* Same conversion as sc27xx_fgu_get_capacity(). */
    Temp = Gta8RoundDiv64((INT64)Delta * 10, 36 * FGU_SAMPLE_HZ);
    Temp = Temp / 1000;
    Cur = Gta8RoundDiv64(Temp * 1000, FGU_CUR_1000MA_ADC);
    DeltaCap = Gta8RoundDiv64(Cur * 100, FGU_TOTAL_CAP_MAH);
    Cap = (int)DeltaCap + (int)Ctx->InitCap;
    if (Cap < 0) {
        Cap = 0;
    } else if (Cap > 100) {
        Cap = 100;
    }
    return Cap;
}

/* ------------------------------------------------------------------ */
/* SPRD I2C4 controller                                               */
/* ------------------------------------------------------------------ */

static NTSTATUS I2cHandleMsg(PDEVICE_CONTEXT Ctx, UINT8 Addr, BOOLEAN IsRead,
                             const UINT8 *Tx, UINT8 *Rx, ULONG Len, BOOLEAN IsLastMsg,
                             UINT32 *StatusOut)
{
    ULONG Ctl;
    ULONG Status = 0;
    ULONG Count;
    ULONG i;
    BOOLEAN Ack;
    BOOLEAN Done = FALSE;
    NTSTATUS Result = STATUS_SUCCESS;

    *StatusOut = 0;

    /* reset FIFO, set address / count */
    IoWr32(Ctx->I2cBase, I2C_ADDR_RST, I2C_ST_RST);
    IoWr32(Ctx->I2cBase, I2C_ADDR_CFG, (ULONG)Addr << 1);
    IoWr32(Ctx->I2cBase, I2C_COUNT, Len);

    if (IsRead) {
        /* opt_mode(1) */
        Ctl = IoRd32(Ctx->I2cBase, I2C_CTL);
        Ctl &= ~I2C_MODE;
        Ctl |= I2C_MODE;
        IoWr32(Ctx->I2cBase, I2C_CTL, Ctl);
        /* send_stop(1): clear STP_EN (generates STOP) */
        Ctl = IoRd32(Ctx->I2cBase, I2C_CTL);
        Ctl &= ~I2C_STP_EN;
        IoWr32(Ctx->I2cBase, I2C_CTL, Ctl);
        /* enable RX FIFO full interrupt */
        Ctl = IoRd32(Ctx->I2cBase, I2C_CTL);
        Ctl |= I2C_FULL_INTEN;
        IoWr32(Ctx->I2cBase, I2C_CTL, Ctl);
    } else {
        /* opt_mode(0) */
        Ctl = IoRd32(Ctx->I2cBase, I2C_CTL);
        Ctl &= ~I2C_MODE;
        IoWr32(Ctx->I2cBase, I2C_CTL, Ctl);
        /* send_stop(!!is_last_msg): set STP_EN for non-final messages */
        Ctl = IoRd32(Ctx->I2cBase, I2C_CTL);
        if (IsLastMsg) {
            Ctl &= ~I2C_STP_EN;
        } else {
            Ctl |= I2C_STP_EN;
        }
        IoWr32(Ctx->I2cBase, I2C_CTL, Ctl);
        /* fill TX FIFO (Len <= I2C_FIFO_DEEP) */
        for (i = 0; i < Len; i++) {
            IoWr8(Ctx->I2cBase, I2C_TX, Tx[i]);
        }
    }

    /* opt_start */
    Ctl = IoRd32(Ctx->I2cBase, I2C_CTL);
    Ctl |= I2C_START;
    IoWr32(Ctx->I2cBase, I2C_CTL, Ctl);

    for (Count = 0; Count < I2C_POLL_ITERS; Count++) {
        Status = IoRd32(Ctx->I2cBase, I2C_STATUS);
        if ((Status & (I2C_ST_INT | I2C_ST_RX_ACK)) != 0U) {
            Done = TRUE;
            break;
        }
        KeStallExecutionProcessor(I2C_POLL_STALL_US);
    }
    *StatusOut = Status;

    if (!Done) {
        Result = STATUS_IO_TIMEOUT;
    } else {
        Ack = (Status & I2C_ST_RX_ACK) == 0U;
        if (!Ack) {
            Result = STATUS_IO_DEVICE_ERROR;
        } else if (IsRead) {
            for (i = 0; i < Len; i++) {
                Rx[i] = IoRd8(Ctx->I2cBase, I2C_RX);
            }
        }
    }

    /* clear ack, IRQ, START and FIFO interrupts */
    Status = IoRd32(Ctx->I2cBase, I2C_STATUS);
    IoWr32(Ctx->I2cBase, I2C_STATUS, Status & ~I2C_ST_RX_ACK);
    Status = IoRd32(Ctx->I2cBase, I2C_STATUS);
    IoWr32(Ctx->I2cBase, I2C_STATUS, Status & ~I2C_ST_INT);
    Ctl = IoRd32(Ctx->I2cBase, I2C_CTL);
    IoWr32(Ctx->I2cBase, I2C_CTL, Ctl & ~I2C_START);
    Ctl = IoRd32(Ctx->I2cBase, I2C_CTL);
    IoWr32(Ctx->I2cBase, I2C_CTL, Ctl & ~(I2C_FULL_INTEN | I2C_EMPTY_INTEN));

    if (!NT_SUCCESS(Result)) {
        Ctx->I2cErrors++;
        if (Ctx->I2cErrors <= 8U || (Ctx->I2cErrors % 64U) == 0U) {
            Gta8BattLog(Ctx, "i2c4 err=0x%08x addr=0x%02x rd=%u len=%u last=%u st=0x%08x ctl=0x%08x ver=0x%08x dvd0=0x%08x scl=%u sda=%u (err#%u)\r\n",
                        Result, (UINT32)Addr, IsRead ? 1U : 0U, Len,
                        IsLastMsg ? 1U : 0U,
                        IoRd32(Ctx->I2cBase, I2C_STATUS),
                        IoRd32(Ctx->I2cBase, I2C_CTL),
                        IoRd32(Ctx->I2cBase, I2C_VERSION),
                        IoRd32(Ctx->I2cBase, I2C_ADDR_DVD0),
                        (IoRd32(Ctx->I2cBase, I2C_STATUS) & I2C_ST_SCL_IN) ? 1U : 0U,
                        (IoRd32(Ctx->I2cBase, I2C_STATUS) & I2C_ST_SDA_IN) ? 1U : 0U,
                        Ctx->I2cErrors);
        }
    }
    return Result;
}

static VOID Gta8BattI2cInit(PDEVICE_CONTEXT Ctx)
{
    ULONG Ctl;
    ULONG Status;
    ULONG Dvd, High, Low;

    Gta8BattLog(Ctx, "i2c4: initial ver=0x%08x ctl=0x%08x st=0x%08x\r\n",
                IoRd32(Ctx->I2cBase, I2C_VERSION),
                IoRd32(Ctx->I2cBase, I2C_CTL),
                IoRd32(Ctx->I2cBase, I2C_STATUS));

    /* sprd_i2c_enable() sequence */
    IoWr32(Ctx->I2cBase, I2C_CTL, I2C_DVD_OPT);

    Ctl = IoRd32(Ctx->I2cBase, I2C_CTL);
    Ctl &= ~I2C_AF_LVL_MASK;
    Ctl |= (I2C_FIFO_FULL_THLD << I2C_AF_LVL_SHIFT);
    IoWr32(Ctx->I2cBase, I2C_CTL, Ctl);

    Ctl = IoRd32(Ctx->I2cBase, I2C_CTL);
    Ctl &= ~I2C_AE_LVL_MASK;
    Ctl |= (I2C_FIFO_EMPTY_THLD << I2C_AE_LVL_SHIFT);
    IoWr32(Ctx->I2cBase, I2C_CTL, Ctl);

    /* sprd_i2c_set_clk(): 26 MHz / (4 * 400 kHz) - 1 = 15 */
    Dvd = I2C_SRC_CLK_HZ / (4U * I2C_BUS_FREQ_HZ) - 1U;
    High = ((Dvd << 1) * 2U) / 5U;
    Low = ((Dvd << 1) * 3U) / 5U;
    IoWr32(Ctx->I2cBase, I2C_ADDR_DVD0, ((High & 0xFFFFU) << 16) | (Low & 0xFFFFU));
    IoWr32(Ctx->I2cBase, I2C_ADDR_DVD1, 0);
    IoWr32(Ctx->I2cBase, I2C_ADDR_STA0_DVD, (6U * I2C_SRC_CLK_HZ) / 10000000U);

    IoWr32(Ctx->I2cBase, I2C_ADDR_RST, I2C_ST_RST);
    Status = IoRd32(Ctx->I2cBase, I2C_STATUS);
    IoWr32(Ctx->I2cBase, I2C_STATUS, Status & ~I2C_ST_INT);

    Ctl = IoRd32(Ctx->I2cBase, I2C_CTL);
    Ctl |= I2C_EN | I2C_INT_EN | I2C_TRANS_EN | I2C_NACK_EN;
    IoWr32(Ctx->I2cBase, I2C_CTL, Ctl);

    Gta8BattLog(Ctx, "i2c4: configured ver=0x%08x ctl=0x%08x st=0x%08x dvd0=0x%08x sta0=%u scl=%u sda=%u\r\n",
                IoRd32(Ctx->I2cBase, I2C_VERSION),
                IoRd32(Ctx->I2cBase, I2C_CTL),
                IoRd32(Ctx->I2cBase, I2C_STATUS),
                IoRd32(Ctx->I2cBase, I2C_ADDR_DVD0),
                IoRd32(Ctx->I2cBase, I2C_ADDR_STA0_DVD),
                (IoRd32(Ctx->I2cBase, I2C_STATUS) & I2C_ST_SCL_IN) ? 1U : 0U,
                (IoRd32(Ctx->I2cBase, I2C_STATUS) & I2C_ST_SDA_IN) ? 1U : 0U);
}

/* ------------------------------------------------------------------ */
/* TI BQ25890                                                         */
/* ------------------------------------------------------------------ */

static NTSTATUS BqReadRegOnce(PDEVICE_CONTEXT Ctx, UINT8 Reg, UINT8 *Val)
{
    NTSTATUS Status;
    UINT32 I2cStatus = 0;
    UINT8 Data = 0;

    /* combined write [reg] (not final -> STP_EN) + read 1 (final) */
    Status = I2cHandleMsg(Ctx, BQ_ADDR, FALSE, &Reg, NULL, 1, FALSE, &I2cStatus);
    if (!NT_SUCCESS(Status)) {
        /* I2cHandleMsg logs the bus state (rate limited). */
        return Status;
    }
    Status = I2cHandleMsg(Ctx, BQ_ADDR, TRUE, NULL, &Data, 1, TRUE, &I2cStatus);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    *Val = Data;
    return STATUS_SUCCESS;
}

static NTSTATUS BqReadReg(PDEVICE_CONTEXT Ctx, UINT8 Reg, UINT8 *Val)
{
    NTSTATUS Status = STATUS_IO_DEVICE_ERROR;
    ULONG Attempt;

    for (Attempt = 0; Attempt < 3U; Attempt++) {
        Status = BqReadRegOnce(Ctx, Reg, Val);
        if (NT_SUCCESS(Status)) {
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(200);
    }
    Ctx->BqReadErrors++;
    return Status;
}

static NTSTATUS BqWriteReg(PDEVICE_CONTEXT Ctx, UINT8 Reg, UINT8 Val)
{
    UINT8 Buf[2];
    NTSTATUS Status = STATUS_IO_DEVICE_ERROR;
    UINT32 I2cStatus = 0;
    ULONG Attempt;

    Buf[0] = Reg;
    Buf[1] = Val;
    for (Attempt = 0; Attempt < 3U; Attempt++) {
        Status = I2cHandleMsg(Ctx, BQ_ADDR, FALSE, Buf, NULL, 2, TRUE, &I2cStatus);
        if (NT_SUCCESS(Status)) {
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(200);
    }
    return Status;
}

static NTSTATUS BqFieldWrite(PDEVICE_CONTEXT Ctx, UINT32 Field, UINT8 Val)
{
    UINT8 Reg = (UINT8)BF_REG(Field);
    UINT8 Shift = (UINT8)BF_SHIFT(Field);
    UINT8 Mask = (UINT8)BF_MASK(Field);
    UINT8 Old = 0;
    UINT8 NewValue;
    NTSTATUS Status;

    Status = BqReadReg(Ctx, Reg, &Old);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    NewValue = (UINT8)((Old & (UINT8)~(Mask << Shift)) |
                       ((Val & Mask) << Shift));
    if (NewValue == Old) {
        return STATUS_SUCCESS;
    }
    return BqWriteReg(Ctx, Reg, NewValue);
}

static NTSTATUS BqInit(PDEVICE_CONTEXT Ctx, BOOLEAN LogDetail)
{
    UINT8 Id = 0;
    UINT8 Pn, Rev;
    UINT8 Reg = 0;
    BOOLEAN ResetDone = FALSE;
    ULONG i;
    NTSTATUS Status;

    Status = BqReadReg(Ctx, BQ_REG_ID, &Id);
    if (!NT_SUCCESS(Status)) {
        Ctx->BqPresent = FALSE;
        if (LogDetail) {
            Gta8BattLog(Ctx, "bq: probe at 0x%02x failed, reg14 read error 0x%08x\r\n",
                        BQ_ADDR, Status);
        }
        return Status;
    }
    Pn = (Id >> 3) & 0x07U;
    Rev = Id & 0x03U;
    if (LogDetail || Pn != BQ_CHIP_ID) {
        Gta8BattLog(Ctx, "bq: reg14=0x%02x pn=%u rev=%u\r\n", Id, Pn, Rev);
    }
    if (Pn != BQ_CHIP_ID && Pn != 0U && Pn != 7U) {
        Gta8BattLog(Ctx, "bq: unexpected chip id pn=%u (expected %u)\r\n",
                    Pn, BQ_CHIP_ID);
        Ctx->BqPresent = FALSE;
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    if (Pn != BQ_CHIP_ID) {
        Gta8BattLog(Ctx, "bq: warning: pn=%u is not BQ25890 (3), continuing\r\n",
                    Pn);
    }

    /* chip reset: write REG_RST=1, poll until cleared */
    Status = BqFieldWrite(Ctx, F_REG_RST, 1);
    if (!NT_SUCCESS(Status)) {
        Gta8BattLog(Ctx, "bq: reset write failed: 0x%08x\r\n", Status);
        Ctx->BqPresent = FALSE;
        return Status;
    }
    for (i = 0; i < 10U; i++) {
        KeStallExecutionProcessor(1000);
        if (NT_SUCCESS(BqReadReg(Ctx, BQ_REG_ID, &Id)) && (Id & 0x80U) == 0U) {
            ResetDone = TRUE;
            break;
        }
    }
    if (!ResetDone) {
        Gta8BattLog(Ctx, "bq: reset timeout, reg14=0x%02x\r\n", Id);
        Ctx->BqPresent = FALSE;
        return STATUS_TIMEOUT;
    }

    /* make sure charging is enabled (CHG_CFG=1) */
    if (NT_SUCCESS(BqReadReg(Ctx, BQ_REG_CHG_CFG, &Reg)) && (Reg & 0x10U) == 0U) {
        (VOID)BqFieldWrite(Ctx, F_CHG_CFG, 1);
        Gta8BattLog(Ctx, "bq: CHG_CFG was 0, forced to 1 (reg03=0x%02x)\r\n", Reg);
    }

    /* disable watchdog */
    Status = BqFieldWrite(Ctx, F_WD, 0);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    /* init data, same order/values as Linux bq25890_rw_init_data() */
    if (!NT_SUCCESS(BqFieldWrite(Ctx, F_IINLIM, BQ_INIT_IINLIM)) ||
        !NT_SUCCESS(BqFieldWrite(Ctx, F_ICHG, BQ_INIT_ICHG)) ||
        !NT_SUCCESS(BqFieldWrite(Ctx, F_VREG, BQ_INIT_VREG)) ||
        !NT_SUCCESS(BqFieldWrite(Ctx, F_ITERM, BQ_INIT_ITERM)) ||
        !NT_SUCCESS(BqFieldWrite(Ctx, F_IPRECHG, BQ_INIT_IPRECHG)) ||
        !NT_SUCCESS(BqFieldWrite(Ctx, F_SYSVMIN, BQ_INIT_SYSVMIN)) ||
        !NT_SUCCESS(BqFieldWrite(Ctx, F_BOOSTV, BQ_INIT_BOOSTV)) ||
        !NT_SUCCESS(BqFieldWrite(Ctx, F_BOOSTI, BQ_INIT_BOOSTI)) ||
        !NT_SUCCESS(BqFieldWrite(Ctx, F_BOOSTF, 0)) ||
        !NT_SUCCESS(BqFieldWrite(Ctx, F_ICO_EN, 0)) ||
        !NT_SUCCESS(BqFieldWrite(Ctx, F_AUTO_DPDM_EN, 0)) ||
        !NT_SUCCESS(BqFieldWrite(Ctx, F_EN_ILIM, 0)) ||
        !NT_SUCCESS(BqFieldWrite(Ctx, F_TREG, BQ_INIT_TREG)) ||
        !NT_SUCCESS(BqFieldWrite(Ctx, F_BATCMP, 0)) ||
        !NT_SUCCESS(BqFieldWrite(Ctx, F_VCLAMP, 0))) {
        Gta8BattLog(Ctx, "bq: init field write failed\r\n");
        Ctx->BqPresent = FALSE;
        return STATUS_IO_DEVICE_ERROR;
    }

    /* ADC continuous conversions while online and not HiZ */
    if (NT_SUCCESS(BqReadReg(Ctx, BQ_REG_EN_HIZ, &Reg))) {
        UINT8 St = 0;
        UINT8 St2 = 0;
        if (NT_SUCCESS(BqReadReg(Ctx, BQ_REG_STATUS, &St)) &&
            NT_SUCCESS(BqReadReg(Ctx, BQ_REG_FAULT, &St2))) {
            BOOLEAN Pg = (St & 0x04U) != 0U;
            BOOLEAN Hz = (Reg & 0x80U) != 0U;
            (VOID)BqFieldWrite(Ctx, F_CONV_RATE, (UINT8)(Pg && !Hz));
        }
    }

    Ctx->BqPresent = TRUE;
    Ctx->BqFailStreak = 0;
    Gta8BattLog(Ctx, "bq: BQ25890 ready (reg14=0x%02x pn=%u rev=%u)\r\n", Id, Pn, Rev);
    if (LogDetail) {
        UINT8 BqRegs[BQ_NUM_REGS];
        for (i = 0; i < BQ_NUM_REGS; i++) {
            if (!NT_SUCCESS(BqReadReg(Ctx, (UINT8)i, &BqRegs[i]))) {
                BqRegs[i] = 0xFF;
            }
        }
        Gta8BattLog(Ctx, "bq: regs 00-0a: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\r\n",
                    BqRegs[0], BqRegs[1], BqRegs[2],
                    BqRegs[3], BqRegs[4], BqRegs[5],
                    BqRegs[6], BqRegs[7], BqRegs[8],
                    BqRegs[9], BqRegs[10]);
        Gta8BattLog(Ctx, "bq: regs 0b-14: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\r\n",
                    BqRegs[11], BqRegs[12], BqRegs[13],
                    BqRegs[14], BqRegs[15], BqRegs[16],
                    BqRegs[17], BqRegs[18], BqRegs[19],
                    BqRegs[20]);
    }
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Sampling / state update                                            */
/* ------------------------------------------------------------------ */

static VOID Gta8BattUpdate(PDEVICE_CONTEXT Ctx, BOOLEAN ForceLog)
{
    UINT16 VolRaw = 0, CurRaw = 0, VolBuf = 0, CurBuf = 0;
    UINT16 OcvRaw = 0, PocvRaw = 0, UserArea = 0;
    UINT16 Vall = 0, Valh = 0;
    UINT16 PmicStatus = 0;
    BOOLEAN FguOk = FALSE;
    BOOLEAN BqOk = FALSE;
    BOOLEAN PmicOk = FALSE;
    UINT8 Regs[BQ_NUM_REGS];
    ULONG i;
    int VoltMv = 0, CurMa = 0;
    BOOLEAN VoltValid = FALSE;
    int Cap = -1;
    int Pct;
    ULONG PowerState;
    ULONG Voltage;
    LONG Rate;
    LONG TempK10;
    int ChgStat = 0;
    BOOLEAN PgStat = FALSE, Hiz = FALSE, VbusPmic = FALSE;
    BOOLEAN Online;
    BOOLEAN Charging;
    BOOLEAN Changed = FALSE;
    ULONG OldPowerState, OldCapacity, CapacityMwh;
    BOOLEAN SaveCap = FALSE;
    int OcvCap = 0;
    INT64 OcvUv = 0;

    RtlZeroMemory(Regs, sizeof(Regs));

    /* ---- FGU ---- */
    if (Ctx->FguReady &&
        NT_SUCCESS(FguRead(Ctx, FGU_VOLTAGE, &VolRaw)) &&
        NT_SUCCESS(FguRead(Ctx, FGU_CURRENT, &CurRaw)) &&
        NT_SUCCESS(FguRead(Ctx, FGU_VOLTAGE_BUF, &VolBuf)) &&
        NT_SUCCESS(FguRead(Ctx, FGU_CURRENT_BUF, &CurBuf)) &&
        NT_SUCCESS(FguRead(Ctx, FGU_OCV, &OcvRaw)) &&
        NT_SUCCESS(FguRead(Ctx, FGU_POCV, &PocvRaw)) &&
        NT_SUCCESS(FguRead(Ctx, FGU_USER_AREA_STATUS, &UserArea)) &&
        NT_SUCCESS(FguRead(Ctx, FGU_CLBCNT_VALL, &Vall)) &&
        NT_SUCCESS(FguRead(Ctx, FGU_CLBCNT_VALH, &Valh))) {
        FguOk = TRUE;
        if (VolRaw != 0U && VolRaw != 0xFFFFU) {
            VoltMv = (int)Gta8RoundDiv64((INT64)VolRaw * 1000, FGU_VOL_1000MV_ADC);
            VoltValid = TRUE;
        }
        CurMa = (int)Gta8RoundDiv64(((INT64)CurRaw - FGU_CUR_BASIC_ADC) * 1000,
                                    FGU_CUR_1000MA_ADC);
        Cap = FguGetCapacity(Ctx);
        /* OCV = V - I * R for logging / fallback */
        OcvUv = (INT64)VoltMv * 1000 - (INT64)CurMa * FGU_INTERNAL_RESIST_MOHM;
        OcvCap = Gta8OcvToCap(OcvUv);
    } else {
        Ctx->FguErrors++;
        if (Ctx->FguErrors <= 5U || (Ctx->FguErrors % 100U) == 0U) {
            Gta8BattLog(Ctx, "fgu: read failed (err#%u)\r\n", Ctx->FguErrors);
        }
    }

    /* ---- PMIC VBUS ---- */
    if (NT_SUCCESS(PmicRead(Ctx, SC2730_CHARGER_STATUS, &PmicStatus))) {
        PmicOk = TRUE;
        VbusPmic = (PmicStatus & SC2730_VBUS_MASK) != 0U;
        if (!Ctx->LastVbusValid || PmicStatus != Ctx->LastVbusStatus) {
            Gta8BattLog(Ctx, "pmic: charger_status=0x%04x vbus=%u\r\n",
                        PmicStatus, VbusPmic ? 1U : 0U);
            Ctx->LastVbusStatus = PmicStatus;
            Ctx->LastVbusValid = TRUE;
        }
    }

    /* ---- BQ25890 ---- */
    if (Ctx->BqPresent) {
        BOOLEAN RdOk = TRUE;
        for (i = 0; i < BQ_NUM_REGS; i++) {
            if (!NT_SUCCESS(BqReadReg(Ctx, (UINT8)i, &Regs[i]))) {
                RdOk = FALSE;
                break;
            }
        }
        if (RdOk) {
            BqOk = TRUE;
            Ctx->BqFailStreak = 0;
        } else {
            Ctx->BqFailStreak++;
            if (Ctx->BqFailStreak >= 3U) {
                Gta8BattLog(Ctx, "bq: lost after %u failed polls, will retry probe\r\n",
                            Ctx->BqFailStreak);
                Ctx->BqPresent = FALSE;
                Ctx->BqFailStreak = 0;
            }
        }
    }

    if (BqOk) {
        ChgStat = (Regs[BQ_REG_STATUS] >> 3) & 0x03;
        PgStat = (Regs[BQ_REG_STATUS] & 0x04U) != 0U;
        Hiz = (Regs[BQ_REG_EN_HIZ] & 0x80U) != 0U;
        Online = PgStat && !Hiz;
        if (Online) {
            BOOLEAN Rewrote = FALSE;
            UINT8 Iinlim = Regs[BQ_REG_EN_HIZ] & 0x3FU;
            if (Iinlim != BQ_ONLINE_IINLIM) {
                NTSTATUS WrSt = BqFieldWrite(Ctx, F_IINLIM, BQ_ONLINE_IINLIM);
                UINT8 ReadBack = 0;
                if (NT_SUCCESS(WrSt) &&
                    NT_SUCCESS(BqReadReg(Ctx, BQ_REG_EN_HIZ, &ReadBack))) {
                    Gta8BattLog(Ctx, "bq: IINLIM %u -> %u (%u mA) while online, readback=%u\r\n",
                                Iinlim, BQ_ONLINE_IINLIM,
                                100U + 50U * BQ_ONLINE_IINLIM, ReadBack & 0x3FU);
                    Regs[BQ_REG_EN_HIZ] = ReadBack;
                    Rewrote = TRUE;
                }
            }
            /* Bypass the chip's own D+/D- detection (D+/D- are handled by the
               SC2730): with AUTO_DPDM_EN=1 the BQ25890 detects an "Unknown
               Adapter" on VBUS plug-in, sets IINLIM=500 mA and enters IINDPM;
               keep auto detection off, ICO off and continuous ADC on. */
            if ((Regs[BQ_REG_ADC_CFG] & 0x51U) != 0x40U) {
                NTSTATUS WrSt;
                UINT8 ReadBack = 0;
                WrSt = BqFieldWrite(Ctx, F_AUTO_DPDM_EN, 0);
                if (NT_SUCCESS(WrSt)) {
                    WrSt = BqFieldWrite(Ctx, F_ICO_EN, 0);
                }
                if (NT_SUCCESS(WrSt)) {
                    WrSt = BqFieldWrite(Ctx, F_CONV_RATE, 1);
                }
                if (NT_SUCCESS(WrSt) &&
                    NT_SUCCESS(BqReadReg(Ctx, BQ_REG_ADC_CFG, &ReadBack))) {
                    Gta8BattLog(Ctx, "bq: reg02 %02x -> %02x (AUTO_DPDM=%u ICO=%u CONV=%u)\r\n",
                                Regs[BQ_REG_ADC_CFG], ReadBack,
                                ReadBack & 0x01U, (ReadBack >> 4) & 1U,
                                (ReadBack >> 6) & 1U);
                    Regs[BQ_REG_ADC_CFG] = ReadBack;
                    Rewrote = TRUE;
                }
            }
            if (Rewrote) {
                (VOID)BqReadReg(Ctx, BQ_REG_STATUS, &Regs[BQ_REG_STATUS]);
                (VOID)BqReadReg(Ctx, BQ_REG_IDPM, &Regs[BQ_REG_IDPM]);
            }
        }
        Charging = Online && (ChgStat == 1 || ChgStat == 2);
    } else {
        Online = VbusPmic;
        Charging = Online && FguOk && CurMa > 30;
        ChgStat = Charging ? 2 : 0;
    }

    if (Online) {
        PowerState = Charging ? (BATTERY_CHARGING | BATTERY_POWER_ON_LINE)
                              : BATTERY_POWER_ON_LINE;
    } else {
        PowerState = BATTERY_DISCHARGING;
    }

    /* ---- Capacity ---- */
    if (Cap < 0) {
        if (FguOk && (UserArea & FGU_CAP_AREA_MASK) != FGU_DEFAULT_CAP) {
            Cap = (int)(UserArea & FGU_CAP_INTEGER_MASK);
        } else if (FguOk && VoltValid) {
            Cap = OcvCap;
        } else {
            WdfWaitLockAcquire(Ctx->StateLock, NULL);
            Cap = (int)(((UINT64)Ctx->BatteryStatus.Capacity * 100U +
                         GTA8_BAT_DESIGN_CAP_MWH / 2U) /
                        GTA8_BAT_DESIGN_CAP_MWH);
            WdfWaitLockRelease(Ctx->StateLock);
        }
    }
    if (Cap < 0) {
        Cap = 0;
    } else if (Cap > 100) {
        Cap = 100;
    }
    Pct = Cap;
    if (Pct <= 3 && !Online) {
        PowerState |= BATTERY_CRITICAL;
    }

    /* ---- Voltage ---- */
    if (FguOk && VoltValid) {
        Voltage = (ULONG)VoltMv;
    } else if (BqOk) {
        Voltage = 2304U + (ULONG)(Regs[BQ_REG_BATV] & 0x7FU) * 20U;
    } else {
        Voltage = BATTERY_UNKNOWN_VOLTAGE;
    }

    /* ---- Rate (mW, positive while charging) ---- */
    if (FguOk && VoltValid) {
        Rate = (LONG)(((INT64)CurMa * (INT64)VoltMv) / 1000);
    } else if (BqOk && Charging) {
        int IchgrMa = (int)(Regs[BQ_REG_ICHGR] & 0x7FU) * 50;
        int BatMv = 2304 + (int)(Regs[BQ_REG_BATV] & 0x7FU) * 20;
        Rate = (LONG)(((INT64)IchgrMa * (INT64)BatMv) / 1000);
    } else {
        Rate = BATTERY_UNKNOWN_RATE;
    }

    /* ---- Temperature (tenths of Kelvin) ---- */
    if (BqOk) {
        int Tspct = (int)(Regs[BQ_REG_TSPCT] & 0x7FU);
        int T10C = (int)g_BqTspctTbl[Tspct];
        LONG Temp = (LONG)T10C + 2732;
        if (Temp < 0) {
            Temp = 0;
        }
        TempK10 = Temp;
    } else {
        TempK10 = (LONG)GTA8_BAT_TEMP_ROOM_K10;
    }

    /* ---- Update shared state ---- */
    /* BATTERY_STATUS.Capacity is in mWh unless BATTERY_CAPACITY_RELATIVE is
       set in BATTERY_INFORMATION.Capabilities.  Win32_Battery derives
       EstimatedChargeRemaining/EstimatedRunTime from it and FullChargedCapacity. */
    CapacityMwh = (ULONG)(((INT64)Pct * (INT64)GTA8_BAT_DESIGN_CAP_MWH + 50) / 100);
    WdfWaitLockAcquire(Ctx->StateLock, NULL);
    OldPowerState = Ctx->BatteryStatus.PowerState;
    OldCapacity = Ctx->BatteryStatus.Capacity;
    Ctx->BatteryStatus.PowerState = PowerState;
    Ctx->BatteryStatus.Capacity = CapacityMwh;
    Ctx->BatteryStatus.Voltage = Voltage;
    Ctx->BatteryStatus.Rate = Rate;
    Ctx->Temperature = (ULONG)TempK10;
    if (OldPowerState != PowerState || OldCapacity != CapacityMwh) {
        Changed = TRUE;
    }
    if (Ctx->LastSavedCap != (LONG)Pct) {
        SaveCap = TRUE;
        Ctx->LastSavedCap = (LONG)Pct;
    }
    WdfWaitLockRelease(Ctx->StateLock);

    if (SaveCap && Ctx->FguReady) {
        FguSaveLastCap(Ctx, Pct);
    }

    Ctx->Polls++;

    /* ---- Logging ---- */
    if (Changed || ForceLog || Ctx->FirstSample) {
        {
            int TempC10 = (int)TempK10 - 2732;
            int TempC = TempC10 >= 0 ? TempC10 / 10 : -((-TempC10) / 10);
            int TempF = TempC10 >= 0 ? (TempC10 % 10) : ((-TempC10) % 10);
            Gta8BattLog(Ctx, "batt: ps=0x%x cap=%d%% (%u mWh) v=%u mV rate=%d mW temp=%d.%dC (K10=%d) chg=%d pg=%d hiz=%d online=%d fgu=%d bq=%d\r\n",
                        PowerState, Pct, CapacityMwh, Voltage, Rate,
                        TempC, TempF, (int)TempK10,
                        ChgStat, PgStat ? 1 : 0, Hiz ? 1 : 0, Online ? 1 : 0,
                        FguOk ? 1 : 0, BqOk ? 1 : 0);
        }
        if (FguOk || BqOk) {
            Gta8BattLog(Ctx, "raw: fgu vol=0x%04x cur=0x%04x vbuf=0x%04x cbuf=0x%04x ocv=0x%04x pocv=0x%04x ua=0x%04x vall=0x%04x valh=0x%04x ocv=%d uV ocv_cap=%d%%\r\n",
                        VolRaw, CurRaw, VolBuf, CurBuf, OcvRaw, PocvRaw,
                        UserArea, Vall, Valh, (int)OcvUv, OcvCap);
        }
        if (BqOk) {
            Gta8BattLog(Ctx, "bq: regs 00-0a: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\r\n",
                        Regs[0], Regs[1], Regs[2], Regs[3], Regs[4], Regs[5],
                        Regs[6], Regs[7], Regs[8], Regs[9], Regs[10]);
            Gta8BattLog(Ctx, "bq: regs 0b-14: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x  (vbus=%d mV ichgr=%d mA)\r\n",
                        Regs[11], Regs[12], Regs[13], Regs[14], Regs[15],
                        Regs[16], Regs[17], Regs[18], Regs[19], Regs[20],
                        2600 + (int)(Regs[BQ_REG_VBUSV] & 0x7FU) * 100,
                        (int)(Regs[BQ_REG_ICHGR] & 0x7FU) * 50);
        }
        if (Changed || Ctx->FirstSample) {
            Gta8BattFlushLog(Ctx);
        }
    } else if ((Ctx->Tick % GTA8BATT_LOG_PERIOD_TICKS) == 0U) {
        Gta8BattLog(Ctx, "poll#%u cap=%d%% ps=0x%x v=%u rate=%d tempK10=%d fgu=%d bq=%d i2c_err=%u bq_err=%u fgu_err=%u notif=%u chg=%u\r\n",
                    Ctx->Polls, Pct, PowerState, Voltage, (int)Rate, (int)TempK10,
                    FguOk ? 1 : 0, BqOk ? 1 : 0,
                    Ctx->I2cErrors, Ctx->BqReadErrors, Ctx->FguErrors,
                    Ctx->Notifies, Ctx->Changes);
    }
    if (Online) {
        Ctx->OnlineTicks++;
        if (BqOk && (Ctx->OnlineTicks % 5U) == 1U) {
            int IdpmLim = (int)(Regs[BQ_REG_IDPM] & 0x3FU);
            int IchgrMa = (int)(Regs[BQ_REG_ICHGR] & 0x7FU) * 50;
            int VbusMv = 2600 + (int)(Regs[BQ_REG_VBUSV] & 0x7FU) * 100;
            Gta8BattLog(Ctx,
                        "bqmon: on#%u r00=%02x r02=%02x r04=%02x r06=%02x r07=%02x r0b=%02x r0c=%02x r0d=%02x r11=%02x r12=%02x r13=%02x | vbus=%d ichg=%d idpm_lim=%d(%d mA) idpm=%u vdpm=%u fgu_ma=%d rate=%d\r\n",
                        Ctx->OnlineTicks, Regs[0], Regs[2], Regs[4], Regs[6], Regs[7],
                        Regs[11], Regs[12], Regs[13], Regs[17], Regs[18], Regs[19],
                        VbusMv, IchgrMa, IdpmLim, 100 + 50 * IdpmLim,
                        (Regs[19] >> 6) & 1U, (Regs[19] >> 7) & 1U,
                        CurMa, (int)Rate);
            Gta8BattFlushLog(Ctx);
        }
    } else {
        Ctx->OnlineTicks = 0;
    }
    Ctx->FirstSample = FALSE;

    if (Changed) {
        PVOID Handle = NULL;
        Ctx->Changes++;
        WdfWaitLockAcquire(Ctx->ClassInitLock, NULL);
        Handle = Ctx->ClassHandle;
        WdfWaitLockRelease(Ctx->ClassInitLock);
        if (Handle != NULL) {
            BatteryClassStatusNotify(Handle);
            Ctx->Notifies++;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Hardware init / teardown                                           */
/* ------------------------------------------------------------------ */

static NTSTATUS Gta8BattMapResources(PDEVICE_CONTEXT Ctx)
{
    PHYSICAL_ADDRESS pa;

    pa.QuadPart = GTA8_I2C4_BASE;
    Ctx->I2cBase = (PUCHAR)MmMapIoSpaceEx(pa, 0x1000U, PAGE_READWRITE | PAGE_NOCACHE);
    if (Ctx->I2cBase == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    pa.QuadPart = GTA8_AP_CLK_BASE;
    Ctx->ApClkBase = (PUCHAR)MmMapIoSpaceEx(pa, 0x1000U, PAGE_READWRITE | PAGE_NOCACHE);
    if (Ctx->ApClkBase == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    pa.QuadPart = GTA8_AP_APB_BASE;
    Ctx->ApApbBase = (PUCHAR)MmMapIoSpaceEx(pa, GTA8_AP_APB_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (Ctx->ApApbBase == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    pa.QuadPart = GTA8_ADI_BASE;
    Ctx->AdiBase = (PUCHAR)MmMapIoSpaceEx(pa, GTA8_ADI_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (Ctx->AdiBase == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Ctx->Mapped = TRUE;
    return STATUS_SUCCESS;
}

static VOID Gta8BattUnmapResources(PDEVICE_CONTEXT Ctx)
{
    if (Ctx->I2cBase != NULL) {
        MmUnmapIoSpace(Ctx->I2cBase, 0x1000U);
        Ctx->I2cBase = NULL;
    }
    if (Ctx->ApClkBase != NULL) {
        MmUnmapIoSpace(Ctx->ApClkBase, 0x1000U);
        Ctx->ApClkBase = NULL;
    }
    if (Ctx->ApApbBase != NULL) {
        MmUnmapIoSpace(Ctx->ApApbBase, GTA8_AP_APB_SIZE);
        Ctx->ApApbBase = NULL;
    }
    if (Ctx->AdiBase != NULL) {
        MmUnmapIoSpace(Ctx->AdiBase, GTA8_ADI_SIZE);
        Ctx->AdiBase = NULL;
    }
    Ctx->Mapped = FALSE;
}

static VOID Gta8BattStopThread(PDEVICE_CONTEXT Ctx)
{
    if (!Ctx->ThreadStarted && Ctx->ThreadObj == NULL) {
        return;
    }
    InterlockedExchange(&Ctx->StopRequest, 1);
    KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
    if (Ctx->ThreadObj != NULL) {
        KeWaitForSingleObject(Ctx->ThreadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(Ctx->ThreadObj);
        Ctx->ThreadObj = NULL;
    }
    Ctx->ThreadStarted = FALSE;
}

static VOID Gta8BattPollThread(PVOID Context)
{
    PDEVICE_CONTEXT ctx = (PDEVICE_CONTEXT)Context;
    LARGE_INTEGER timeout;

    timeout.QuadPart = -10000LL * (LONGLONG)GTA8BATT_POLL_PERIOD_MS;

    Gta8BattLog(ctx, "poll thread started (build %s)\r\n", GTA8BATT_BUILD_ID);
    Gta8BattFlushLog(ctx);

    for (;;) {
        if (InterlockedCompareExchange(&ctx->StopRequest, 0, 0) != 0) {
            break;
        }

        if (!ctx->BqPresent && (ctx->Tick % 5U) == 0U) {
            BOOLEAN detail = (ctx->Tick < 60U);
            (void)BqInit(ctx, detail);
        }

        Gta8BattUpdate(ctx, FALSE);

        if (ctx->LogDirty && ((ctx->Tick % GTA8BATT_LOG_PERIOD_TICKS) == 0U)) {
            Gta8BattFlushLog(ctx);
        }
        ctx->Tick++;

        if (InterlockedCompareExchange(&ctx->StopRequest, 0, 0) != 0) {
            break;
        }
        KeWaitForSingleObject(&ctx->StopEvent, Executive, KernelMode, FALSE, &timeout);
    }

    Gta8BattLog(ctx, "poll thread exit (polls=%u changes=%u notifies=%u i2c_err=%u bq_err=%u fgu_err=%u)\r\n",
                ctx->Polls, ctx->Changes, ctx->Notifies,
                ctx->I2cErrors, ctx->BqReadErrors, ctx->FguErrors);
    Gta8BattFlushLog(ctx);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID Gta8BattInitStatic(PDEVICE_CONTEXT Ctx)
{
    RtlZeroMemory(&Ctx->BatteryInfo, sizeof(Ctx->BatteryInfo));
    Ctx->BatteryInfo.Capabilities = BATTERY_SYSTEM_BATTERY;
    Ctx->BatteryInfo.Technology = 1;
    Ctx->BatteryInfo.Chemistry[0] = 'L';
    Ctx->BatteryInfo.Chemistry[1] = 'I';
    Ctx->BatteryInfo.Chemistry[2] = 'O';
    Ctx->BatteryInfo.Chemistry[3] = 'N';
    Ctx->BatteryInfo.DesignedCapacity = GTA8_BAT_DESIGN_CAP_MWH;
    Ctx->BatteryInfo.FullChargedCapacity = GTA8_BAT_DESIGN_CAP_MWH;
    Ctx->BatteryInfo.DefaultAlert1 = GTA8_BAT_ALERT1_MWH;
    Ctx->BatteryInfo.DefaultAlert2 = GTA8_BAT_ALERT2_MWH;
    Ctx->BatteryInfo.CriticalBias = 0;
    Ctx->BatteryInfo.CycleCount = 0;

    Ctx->MaxCurrentDraw = UNKNOWN_CURRENT;
    Ctx->GranularityCount = 0;
    Ctx->Temperature = GTA8_BAT_TEMP_ROOM_K10;

    RtlStringCchCopyW(Ctx->DeviceName, MAX_BATTERY_STRING_SIZE, L"GTA8 Battery");
    RtlStringCchCopyW(Ctx->ManufacturerName, MAX_BATTERY_STRING_SIZE, L"Samsung");
    RtlStringCchCopyW(Ctx->SerialNumber, MAX_BATTERY_STRING_SIZE, L"GTA8-WIOL-6301AA");
    RtlStringCchCopyW(Ctx->UniqueId, MAX_BATTERY_STRING_SIZE, L"GTA8-BATTERY-WIOL-6301AA");

    Ctx->BatteryStatus.PowerState = BATTERY_POWER_ON_LINE;
    Ctx->BatteryStatus.Capacity = GTA8_BAT_DESIGN_CAP_MWH / 2;
    Ctx->BatteryStatus.Voltage = BATTERY_UNKNOWN_VOLTAGE;
    Ctx->BatteryStatus.Rate = BATTERY_UNKNOWN_RATE;
    Ctx->LastSavedCap = -1;
    Ctx->FirstSample = TRUE;
}

static VOID Gta8BattUpdateTag(PDEVICE_CONTEXT Ctx)
{
    Ctx->BatteryTag += 1;
    if (Ctx->BatteryTag == BATTERY_TAG_INVALID) {
        Ctx->BatteryTag += 1;
    }
}

static NTSTATUS Gta8BattPrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesRaw,
                                        WDFCMRESLIST ResourcesTranslated)
{
    PDEVICE_CONTEXT ctx = Gta8BattGetContext(Device);
    NTSTATUS status;
    ULONG clkBefore, clkAfter, apApbBase, apApbEb;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    Gta8BattLog(ctx, "prepare hardware (build %s)\r\n", GTA8BATT_BUILD_ID);

    status = Gta8BattMapResources(ctx);
    if (!NT_SUCCESS(status)) {
        Gta8BattLog(ctx, "map resources failed: 0x%08x\r\n", status);
        Gta8BattUnmapResources(ctx);
        return status;
    }

    /* Ungate I2C4 on AP_APB (write-only set alias), select 26 MHz ext clock. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(ctx->ApApbBase + GTA8_AP_APB_GATE_SET),
                         GTA8_I2C4_GATE_BIT);
    clkBefore = IoRd32(ctx->ApClkBase, GTA8_AP_I2C4_CLK_REG);
    IoWr32(ctx->ApClkBase, GTA8_AP_I2C4_CLK_REG,
           clkBefore & ~(GTA8_AP_CLK_MUX_MASK | GTA8_AP_CLK_DIV_MASK));
    clkAfter = IoRd32(ctx->ApClkBase, GTA8_AP_I2C4_CLK_REG);
    apApbBase = IoRd32(ctx->ApApbBase, 0);
    apApbEb = IoRd32(ctx->ApApbBase, GTA8_AP_APB_GATE_SET);
    Gta8BattLog(ctx, "clk: ap_i2c4_clk before=0x%08x after=0x%08x ap_apb_base=0x%08x ap_apb_set=0x%08x\r\n",
                clkBefore, clkAfter, apApbBase, apApbEb);

    Gta8BattI2cInit(ctx);

    Gta8BattInitStatic(ctx);
    WdfWaitLockAcquire(ctx->StateLock, NULL);
    Gta8BattUpdateTag(ctx);
    WdfWaitLockRelease(ctx->StateLock);

    /* Fuel gauge via SC2730 ADI. */
    if (!NT_SUCCESS(Gta8BattFguInit(ctx))) {
        Gta8BattLog(ctx, "fgu init failed\r\n");
    }

    /* BQ25890 charger on AP I2C4. */
    (void)BqInit(ctx, TRUE);

    /* First sample. */
    Gta8BattUpdate(ctx, TRUE);
    Gta8BattLog(ctx, "prepare hardware done (bq=%u fgu=%u tag=%u)\r\n",
                ctx->BqPresent ? 1U : 0U, ctx->FguReady ? 1U : 0U,
                ctx->BatteryTag);
    Gta8BattFlushLog(ctx);
    return STATUS_SUCCESS;
}

static NTSTATUS Gta8BattReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    PDEVICE_CONTEXT ctx = Gta8BattGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    Gta8BattStopThread(ctx);
    Gta8BattLog(ctx, "release hardware (polls=%u changes=%u notifies=%u)\r\n",
                ctx->Polls, ctx->Changes, ctx->Notifies);
    Gta8BattFlushLog(ctx);
    Gta8BattUnmapResources(ctx);
    return STATUS_SUCCESS;
}

static VOID Gta8BattDeviceCleanup(WDFOBJECT Device)
{
    PDEVICE_CONTEXT ctx = Gta8BattGetContext((WDFDEVICE)Device);

    Gta8BattStopThread(ctx);
    if (ctx->LogBuf != NULL) {
        ExFreePoolWithTag(ctx->LogBuf, 'gBtG');
        ctx->LogBuf = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Battery miniclass callbacks                                        */
/* ------------------------------------------------------------------ */

static NTSTATUS Gta8BattQueryTag(PVOID Context, PULONG BatteryTag)
{
    PDEVICE_CONTEXT DevExt = (PDEVICE_CONTEXT)Context;
    NTSTATUS Status;

    WdfWaitLockAcquire(DevExt->StateLock, NULL);
    *BatteryTag = DevExt->BatteryTag;
    WdfWaitLockRelease(DevExt->StateLock);
    if (*BatteryTag == BATTERY_TAG_INVALID) {
        Status = STATUS_NO_SUCH_DEVICE;
    } else {
        Status = STATUS_SUCCESS;
    }
    return Status;
}

static NTSTATUS Gta8BattQueryInformation(PVOID Context, ULONG BatteryTag,
                                         BATTERY_QUERY_INFORMATION_LEVEL Level,
                                         LONG AtRate, PVOID Buffer, ULONG BufferLength,
                                         PULONG ReturnedLength)
{
    PDEVICE_CONTEXT DevExt = (PDEVICE_CONTEXT)Context;
    ULONG ResultValue;
    PVOID ReturnBuffer = NULL;
    size_t ReturnBufferLength = 0;
    NTSTATUS Status;

    WdfWaitLockAcquire(DevExt->StateLock, NULL);
    if (BatteryTag != DevExt->BatteryTag) {
        Status = STATUS_NO_SUCH_DEVICE;
        goto End;
    }

    Status = STATUS_INVALID_DEVICE_REQUEST;
    switch (Level) {
    case BatteryInformation:
        ReturnBuffer = &DevExt->BatteryInfo;
        ReturnBufferLength = sizeof(BATTERY_INFORMATION);
        Status = STATUS_SUCCESS;
        break;

    case BatteryEstimatedTime:
        if (AtRate == 0) {
            AtRate = DevExt->BatteryStatus.Rate;
        }
        if (AtRate < 0) {
            ResultValue = (3600U * DevExt->BatteryStatus.Capacity) /
                          (ULONG)(-AtRate);
        } else {
            ResultValue = BATTERY_UNKNOWN_TIME;
        }
        ReturnBuffer = &ResultValue;
        ReturnBufferLength = sizeof(ResultValue);
        Status = STATUS_SUCCESS;
        break;

    case BatteryUniqueID:
        ReturnBuffer = DevExt->UniqueId;
        Status = RtlStringCbLengthW(DevExt->UniqueId, sizeof(DevExt->UniqueId),
                                    &ReturnBufferLength);
        ReturnBufferLength += sizeof(WCHAR);
        break;

    case BatteryManufactureName:
        ReturnBuffer = DevExt->ManufacturerName;
        Status = RtlStringCbLengthW(DevExt->ManufacturerName,
                                    sizeof(DevExt->ManufacturerName),
                                    &ReturnBufferLength);
        ReturnBufferLength += sizeof(WCHAR);
        break;

    case BatteryDeviceName:
        ReturnBuffer = DevExt->DeviceName;
        Status = RtlStringCbLengthW(DevExt->DeviceName, sizeof(DevExt->DeviceName),
                                    &ReturnBufferLength);
        ReturnBufferLength += sizeof(WCHAR);
        break;

    case BatterySerialNumber:
        ReturnBuffer = DevExt->SerialNumber;
        Status = RtlStringCbLengthW(DevExt->SerialNumber, sizeof(DevExt->SerialNumber),
                                    &ReturnBufferLength);
        ReturnBufferLength += sizeof(WCHAR);
        break;

    case BatteryManufactureDate:
        /* Manufacture date is unknown (Day == 0). */
        Status = STATUS_INVALID_DEVICE_REQUEST;
        break;

    case BatteryGranularityInformation:
        if (DevExt->GranularityCount > 0) {
            ReturnBuffer = DevExt->GranularityScale;
            ReturnBufferLength = DevExt->GranularityCount * sizeof(BATTERY_REPORTING_SCALE);
            Status = STATUS_SUCCESS;
        }
        break;

    case BatteryTemperature:
        ReturnBuffer = &DevExt->Temperature;
        ReturnBufferLength = sizeof(ULONG);
        Status = STATUS_SUCCESS;
        break;

    default:
        Status = STATUS_INVALID_PARAMETER;
        break;
    }

    if (NT_SUCCESS(Status)) {
        *ReturnedLength = (ULONG)ReturnBufferLength;
        if (ReturnBuffer != NULL) {
            if ((Buffer == NULL) || (BufferLength < ReturnBufferLength)) {
                Status = STATUS_BUFFER_TOO_SMALL;
            } else {
                RtlCopyMemory(Buffer, ReturnBuffer, ReturnBufferLength);
            }
        }
    } else {
        *ReturnedLength = 0;
    }

End:
    WdfWaitLockRelease(DevExt->StateLock);
    return Status;
}

static NTSTATUS Gta8BattQueryStatus(PVOID Context, ULONG BatteryTag,
                                    PBATTERY_STATUS BatteryStatus)
{
    PDEVICE_CONTEXT DevExt = (PDEVICE_CONTEXT)Context;
    NTSTATUS Status;

    WdfWaitLockAcquire(DevExt->StateLock, NULL);
    if (BatteryTag != DevExt->BatteryTag) {
        Status = STATUS_NO_SUCH_DEVICE;
    } else {
        RtlCopyMemory(BatteryStatus, &DevExt->BatteryStatus, sizeof(BATTERY_STATUS));
        Status = STATUS_SUCCESS;
    }
    WdfWaitLockRelease(DevExt->StateLock);
    return Status;
}

static NTSTATUS Gta8BattSetStatusNotify(PVOID Context, ULONG BatteryTag,
                                        PBATTERY_NOTIFY BatteryNotify)
{
    PDEVICE_CONTEXT DevExt = (PDEVICE_CONTEXT)Context;
    NTSTATUS Status;

    WdfWaitLockAcquire(DevExt->StateLock, NULL);
    if (BatteryTag != DevExt->BatteryTag) {
        Status = STATUS_NO_SUCH_DEVICE;
    } else {
        RtlCopyMemory(&DevExt->StatusNotify, BatteryNotify, sizeof(BATTERY_NOTIFY));
        Status = STATUS_SUCCESS;
    }
    WdfWaitLockRelease(DevExt->StateLock);
    return Status;
}

static NTSTATUS Gta8BattDisableStatusNotify(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    return STATUS_SUCCESS;
}

static NTSTATUS Gta8BattSetInformation(PVOID Context, ULONG BatteryTag,
                                       BATTERY_SET_INFORMATION_LEVEL Level,
                                       PVOID Buffer)
{
    PDEVICE_CONTEXT DevExt = (PDEVICE_CONTEXT)Context;
    NTSTATUS Status;

    WdfWaitLockAcquire(DevExt->StateLock, NULL);
    if (BatteryTag != DevExt->BatteryTag) {
        Status = STATUS_NO_SUCH_DEVICE;
        goto End;
    }
    if (Buffer == NULL) {
        Status = STATUS_INVALID_PARAMETER_4;
    } else if (Level == BatteryChargingSource) {
        PBATTERY_CHARGING_SOURCE ChargingSource = (PBATTERY_CHARGING_SOURCE)Buffer;
        DevExt->MaxCurrentDraw = ChargingSource->MaxCurrent;
        Status = STATUS_SUCCESS;
    } else {
        Status = STATUS_NOT_SUPPORTED;
    }
End:
    WdfWaitLockRelease(DevExt->StateLock);
    return Status;
}

/* ------------------------------------------------------------------ */
/* WDF glue                                                           */
/* ------------------------------------------------------------------ */

static VOID Gta8BattIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                                    size_t OutputBufferLength,
                                    size_t InputBufferLength,
                                    ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    UNREFERENCED_PARAMETER(IoControlCode);
    WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
}

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD Gta8BattEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE Gta8BattPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE Gta8BattReleaseHardware;
EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT Gta8BattSelfManagedIoInit;
EVT_WDF_DEVICE_SELF_MANAGED_IO_CLEANUP Gta8BattSelfManagedIoCleanup;
EVT_WDF_DEVICE_QUERY_STOP Gta8BattQueryStop;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS Gta8BattWdmIrpPreprocessDeviceControl;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS Gta8BattWdmIrpPreprocessSystemControl;
WMI_QUERY_REGINFO_CALLBACK Gta8BattQueryWmiRegInfo;
WMI_QUERY_DATABLOCK_CALLBACK Gta8BattQueryWmiDataBlock;

static NTSTATUS Gta8BattSelfManagedIoInit(WDFDEVICE Device)
{
    BATTERY_MINIPORT_INFO_V1_1 BattInit;
    PDEVICE_CONTEXT DevExt = Gta8BattGetContext(Device);
    PDEVICE_OBJECT DeviceObject;
    NTSTATUS Status;
    HANDLE ThreadHandle = NULL;

    /* Attach to the battery class driver. */
    RtlZeroMemory(&BattInit, sizeof(BattInit));
    BattInit.MajorVersion = BATTERY_CLASS_MAJOR_VERSION;
    BattInit.MinorVersion = BATTERY_CLASS_MINOR_VERSION_1;
    BattInit.Context = DevExt;
    BattInit.QueryTag = Gta8BattQueryTag;
    BattInit.QueryInformation = Gta8BattQueryInformation;
    BattInit.SetInformation = Gta8BattSetInformation;
    BattInit.QueryStatus = Gta8BattQueryStatus;
    BattInit.SetStatusNotify = Gta8BattSetStatusNotify;
    BattInit.DisableStatusNotify = Gta8BattDisableStatusNotify;
    BattInit.Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
    BattInit.DeviceName = NULL;
    BattInit.Fdo = WdfDeviceWdmGetDeviceObject(Device);

    WdfWaitLockAcquire(DevExt->ClassInitLock, NULL);
    Status = BatteryClassInitializeDevice((PBATTERY_MINIPORT_INFO)&BattInit,
                                          &DevExt->ClassHandle);
    WdfWaitLockRelease(DevExt->ClassInitLock);
    if (!NT_SUCCESS(Status)) {
        Gta8BattLog(DevExt, "BatteryClassInitializeDevice failed: 0x%08x\r\n", Status);
        Gta8BattFlushLog(DevExt);
        return Status;
    }

    /* Register as WMI data provider (battery class completes the IRPs). */
    DevExt->WmiLibContext.GuidCount = 0;
    DevExt->WmiLibContext.GuidList = NULL;
    DevExt->WmiLibContext.QueryWmiRegInfo = Gta8BattQueryWmiRegInfo;
    DevExt->WmiLibContext.QueryWmiDataBlock = Gta8BattQueryWmiDataBlock;
    DevExt->WmiLibContext.SetWmiDataBlock = NULL;
    DevExt->WmiLibContext.SetWmiDataItem = NULL;
    DevExt->WmiLibContext.ExecuteWmiMethod = NULL;
    DevExt->WmiLibContext.WmiFunctionControl = NULL;
    DeviceObject = WdfDeviceWdmGetDeviceObject(Device);
    Status = IoWMIRegistrationControl(DeviceObject, WMIREG_ACTION_REGISTER);
    if (!NT_SUCCESS(Status)) {
        Gta8BattLog(DevExt, "IoWMIRegistrationControl failed: 0x%08x (nonfatal)\r\n", Status);
        Status = STATUS_SUCCESS;
    }

    Gta8BattLog(DevExt, "battery class initialized, starting poll thread\r\n");
    KeInitializeEvent(&DevExt->StopEvent, NotificationEvent, FALSE);
    InterlockedExchange(&DevExt->StopRequest, 0);
    DevExt->Tick = 0;
    DevExt->Polls = 0;

    Status = PsCreateSystemThread(&ThreadHandle,
                                  THREAD_ALL_ACCESS,
                                  NULL, NULL, NULL,
                                  Gta8BattPollThread,
                                  DevExt);
    if (!NT_SUCCESS(Status)) {
        Gta8BattLog(DevExt, "PsCreateSystemThread failed: 0x%08x\r\n", Status);
        Gta8BattFlushLog(DevExt);
        return STATUS_SUCCESS;
    }
    Status = ObReferenceObjectByHandle(ThreadHandle, THREAD_ALL_ACCESS,
                                       *PsThreadType, KernelMode,
                                       (PVOID *)&DevExt->ThreadObj, NULL);
    ZwClose(ThreadHandle);
    if (!NT_SUCCESS(Status)) {
        Gta8BattLog(DevExt, "ObReferenceObjectByHandle failed: 0x%08x\r\n", Status);
        DevExt->ThreadObj = NULL;
        InterlockedExchange(&DevExt->StopRequest, 1);
        KeSetEvent(&DevExt->StopEvent, IO_NO_INCREMENT, FALSE);
        Gta8BattFlushLog(DevExt);
        return STATUS_SUCCESS;
    }
    DevExt->ThreadStarted = TRUE;
    Gta8BattFlushLog(DevExt);
    return STATUS_SUCCESS;
}

static VOID Gta8BattSelfManagedIoCleanup(WDFDEVICE Device)
{
    PDEVICE_CONTEXT DevExt = Gta8BattGetContext(Device);
    PDEVICE_OBJECT DeviceObject = WdfDeviceWdmGetDeviceObject(Device);
    NTSTATUS Status;

    Status = IoWMIRegistrationControl(DeviceObject, WMIREG_ACTION_DEREGISTER);
    if (!NT_SUCCESS(Status)) {
        Status = STATUS_SUCCESS;
    }

    Gta8BattStopThread(DevExt);

    WdfWaitLockAcquire(DevExt->ClassInitLock, NULL);
    if (DevExt->ClassHandle != NULL) {
        Status = BatteryClassUnload(DevExt->ClassHandle);
        DevExt->ClassHandle = NULL;
    }
    WdfWaitLockRelease(DevExt->ClassInitLock);

    Gta8BattLog(DevExt, "self-managed io cleanup (polls=%u changes=%u notifies=%u)\r\n",
                DevExt->Polls, DevExt->Changes, DevExt->Notifies);
    Gta8BattFlushLog(DevExt);
}

static NTSTATUS Gta8BattQueryStop(WDFDEVICE Device)
{
    UNREFERENCED_PARAMETER(Device);
    return STATUS_UNSUCCESSFUL;
}

static NTSTATUS Gta8BattWdmIrpPreprocessDeviceControl(WDFDEVICE Device, PIRP Irp)
{
    PDEVICE_CONTEXT DevExt = Gta8BattGetContext(Device);
    NTSTATUS Status = STATUS_NOT_SUPPORTED;

    WdfWaitLockAcquire(DevExt->ClassInitLock, NULL);
    if (DevExt->ClassHandle != NULL) {
        Status = BatteryClassIoctl(DevExt->ClassHandle, Irp);
    }
    WdfWaitLockRelease(DevExt->ClassInitLock);

    if (Status == STATUS_NOT_SUPPORTED) {
        IoSkipCurrentIrpStackLocation(Irp);
        Status = WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
    }
    return Status;
}

static NTSTATUS Gta8BattWdmIrpPreprocessSystemControl(WDFDEVICE Device, PIRP Irp)
{
    PDEVICE_CONTEXT DevExt = Gta8BattGetContext(Device);
    PDEVICE_OBJECT DeviceObject;
    SYSCTL_IRP_DISPOSITION Disposition = IrpForward;
    NTSTATUS Status = STATUS_NOT_IMPLEMENTED;

    WdfWaitLockAcquire(DevExt->ClassInitLock, NULL);
    if (DevExt->ClassHandle != NULL) {
        DeviceObject = WdfDeviceWdmGetDeviceObject(Device);
        Status = BatteryClassSystemControl(DevExt->ClassHandle,
                                           &DevExt->WmiLibContext,
                                           DeviceObject,
                                           Irp,
                                           &Disposition);
    }
    WdfWaitLockRelease(DevExt->ClassInitLock);

    switch (Disposition) {
    case IrpProcessed:
        break;
    case IrpNotCompleted:
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        break;
    case IrpForward:
    case IrpNotWmi:
    default:
        IoSkipCurrentIrpStackLocation(Irp);
        Status = WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
        break;
    }
    return Status;
}

static NTSTATUS Gta8BattQueryWmiRegInfo(PDEVICE_OBJECT DeviceObject, PULONG RegFlags,
                                        PUNICODE_STRING InstanceName,
                                        PUNICODE_STRING *RegistryPath,
                                        PUNICODE_STRING MofResourceName,
                                        PDEVICE_OBJECT *Pdo)
{
    WDFDEVICE Device;
    PGTA8BATT_GLOBAL_DATA GlobalData;

    UNREFERENCED_PARAMETER(MofResourceName);
    UNREFERENCED_PARAMETER(InstanceName);

    Device = WdfWdmDeviceGetWdfDeviceHandle(DeviceObject);
    GlobalData = Gta8BattGetGlobalData(WdfGetDriver());
    *RegFlags = WMIREG_FLAG_INSTANCE_PDO;
    *RegistryPath = &GlobalData->RegistryPath;
    *Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
    return STATUS_SUCCESS;
}

static NTSTATUS Gta8BattQueryWmiDataBlock(PDEVICE_OBJECT DeviceObject, PIRP Irp,
                                          ULONG GuidIndex, ULONG InstanceIndex,
                                          ULONG InstanceCount,
                                          PULONG InstanceLengthArray,
                                          ULONG BufferAvail, PUCHAR Buffer)
{
    PDEVICE_CONTEXT DevExt;
    WDFDEVICE Device;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(InstanceIndex);
    UNREFERENCED_PARAMETER(InstanceCount);

    if (InstanceLengthArray == NULL) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    Device = WdfWdmDeviceGetWdfDeviceHandle(DeviceObject);
    DevExt = Gta8BattGetContext(Device);

    Status = BatteryClassQueryWmiDataBlock(DevExt->ClassHandle,
                                           DeviceObject,
                                           Irp,
                                           GuidIndex,
                                           InstanceLengthArray,
                                           BufferAvail,
                                           Buffer);
    if (Status == STATUS_WMI_GUID_NOT_FOUND) {
        Status = WmiCompleteRequest(DeviceObject,
                                    Irp,
                                    STATUS_WMI_GUID_NOT_FOUND,
                                    0,
                                    IO_NO_INCREMENT);
    }
    return Status;
}

static NTSTATUS Gta8BattEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_OBJECT_ATTRIBUTES DeviceAttributes;
    WDF_OBJECT_ATTRIBUTES LockAttributes;
    WDF_PNPPOWER_EVENT_CALLBACKS PnpPowerCallbacks;
    WDF_IO_QUEUE_CONFIG QueueConfig;
    WDFDEVICE DeviceHandle;
    WDFQUEUE Queue;
    PDEVICE_CONTEXT DevExt;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&PnpPowerCallbacks);
    PnpPowerCallbacks.EvtDevicePrepareHardware = Gta8BattPrepareHardware;
    PnpPowerCallbacks.EvtDeviceReleaseHardware = Gta8BattReleaseHardware;
    PnpPowerCallbacks.EvtDeviceSelfManagedIoInit = Gta8BattSelfManagedIoInit;
    PnpPowerCallbacks.EvtDeviceSelfManagedIoCleanup = Gta8BattSelfManagedIoCleanup;
    PnpPowerCallbacks.EvtDeviceQueryStop = Gta8BattQueryStop;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &PnpPowerCallbacks);

    Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(
                 DeviceInit,
                 Gta8BattWdmIrpPreprocessDeviceControl,
                 IRP_MJ_DEVICE_CONTROL,
                 NULL,
                 0);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(
                 DeviceInit,
                 Gta8BattWdmIrpPreprocessSystemControl,
                 IRP_MJ_SYSTEM_CONTROL,
                 NULL,
                 0);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&DeviceAttributes, DEVICE_CONTEXT);
    DeviceAttributes.EvtCleanupCallback = Gta8BattDeviceCleanup;

    Status = WdfDeviceCreate(&DeviceInit, &DeviceAttributes, &DeviceHandle);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    DevExt = Gta8BattGetContext(DeviceHandle);
    RtlZeroMemory(DevExt, sizeof(*DevExt));
    DevExt->Device = DeviceHandle;
    DevExt->BatteryTag = BATTERY_TAG_INVALID;
    DevExt->ClassHandle = NULL;
    DevExt->FguReady = FALSE;
    DevExt->BqPresent = FALSE;
    DevExt->LastSavedCap = -1;
    DevExt->FirstSample = TRUE;

    WDF_OBJECT_ATTRIBUTES_INIT(&LockAttributes);
    LockAttributes.ParentObject = DeviceHandle;
    Status = WdfWaitLockCreate(&LockAttributes, &DevExt->ClassInitLock);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&LockAttributes);
    LockAttributes.ParentObject = DeviceHandle;
    Status = WdfWaitLockCreate(&LockAttributes, &DevExt->StateLock);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&QueueConfig, WdfIoQueueDispatchSequential);
    QueueConfig.EvtIoDeviceControl = Gta8BattIoDeviceControl;
    Status = WdfIoQueueCreate(DeviceHandle,
                              &QueueConfig,
                              WDF_NO_OBJECT_ATTRIBUTES,
                              &Queue);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    DevExt->LogBuf = (char *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             GTA8BATT_LOG_BUF_SIZE, 'gBtG');
    KeInitializeEvent(&DevExt->StopEvent, NotificationEvent, FALSE);
    if (DevExt->LogBuf != NULL) {
        Gta8BattLog(DevExt, "GTA8 battery/charger driver %s loaded\r\n", GTA8BATT_BUILD_ID);
        Gta8BattFlushLog(DevExt);
    }
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_OBJECT_ATTRIBUTES DriverAttributes;
    WDF_DRIVER_CONFIG DriverConfig;
    PGTA8BATT_GLOBAL_DATA GlobalData;
    NTSTATUS Status;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    WDF_DRIVER_CONFIG_INIT(&DriverConfig, Gta8BattEvtDeviceAdd);
    WDF_OBJECT_ATTRIBUTES_INIT(&DriverAttributes);
    WDF_OBJECT_ATTRIBUTES_SET_CONTEXT_TYPE(&DriverAttributes, GTA8BATT_GLOBAL_DATA);
    DriverAttributes.ExecutionLevel = WdfExecutionLevelPassive;

    Status = WdfDriverCreate(DriverObject, RegistryPath, &DriverAttributes,
                             &DriverConfig, WDF_NO_HANDLE);
    if (!NT_SUCCESS(Status)) {
        DbgPrint("gta8batt: WdfDriverCreate failed 0x%08x\n", Status);
        return Status;
    }

    GlobalData = Gta8BattGetGlobalData(WdfGetDriver());
    GlobalData->RegistryPath.MaximumLength = RegistryPath->Length + sizeof(UNICODE_NULL);
    GlobalData->RegistryPath.Length = RegistryPath->Length;
    GlobalData->RegistryPath.Buffer = WdfDriverGetRegistryPath(WdfGetDriver());
    return STATUS_SUCCESS;
}
