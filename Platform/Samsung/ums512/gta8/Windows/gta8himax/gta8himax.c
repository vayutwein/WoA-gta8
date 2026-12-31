/*
 * gta8himax.c - Windows ARM64 kernel driver for the Himax HX83102E SPI
 * touchscreen on the Samsung Galaxy Tab A8 10.5 (gta8 / SM-X200 / UMS512).
 *
 * The driver is the ACPI function driver for ACPI\GTA8001 (DSDT device HXTS).
 * It directly drives the UMS512 SPI2 controller in 4-wire PIO mode, resets the
 * touch IC through AP GPIO145, downloads the 128 KiB SRAM firmware image that
 * is embedded in this driver, polls the HX83102E event stack every 10 ms and
 * feeds a virtual HID multi-touch screen (VHF, hidclass.sys / mshidkmdf.sys).
 *
 * Ported from Platform/Samsung/ums512/gta8/Drivers/SprdHimaxTouchDxe and the
 * mainline Linux drivers himax_hx83102e_spi.c / spi-sprd.c (GPL-2.0-only).
 *
 * Copyright (c) 2026, Project Silicium contributors. All rights reserved.
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <ntddk.h>
#include <wdf.h>
#include <vhf.h>
#include <ntstrsafe.h>

#define HIMAX_BUILD_ID "HX83102E-WIN-r5-20261231"

/* ------------------------------------------------------------------ */
/* Platform resources                                                 */
/* ------------------------------------------------------------------ */

#define HIMAX_SPI2_BASE         0x70A00000U
#define HIMAX_AP_APB_BASE       0x71000000U
#define HIMAX_AP_APB_SIZE       0x3000U
#define HIMAX_AP_APB_GATE_SET   0x1000U
#define HIMAX_SPI2_GATE_BIT     (1U << 7)
#define HIMAX_AP_CLK_BASE       0x20200000U
#define HIMAX_AP_SPI2_CLK_REG   0x50U
#define HIMAX_AP_CLK_MUX_MASK   0x00000003U
#define HIMAX_AP_CLK_DIV_MASK   0x00000700U
#define HIMAX_AP_CLK_DIV_SHIFT  8U
#define HIMAX_AP_GPIO_BASE      0x32070000U
#define HIMAX_RESET_GPIO        145U
#define HIMAX_GPIO_GROUP_OFFSET 0x80U
#define HIMAX_GPIO_DATA         0x00U
#define HIMAX_GPIO_DMSK         0x04U
#define HIMAX_GPIO_DIR          0x08U
#define HIMAX_GPIO_INEN         0x28U

#define HIMAX_PANEL_MAX_X       1200U
#define HIMAX_PANEL_MAX_Y       1920U

/* ------------------------------------------------------------------ */
/* SPRD SPI controller registers (sc9860-spi)                         */
/* ------------------------------------------------------------------ */

#define SPRD_SPI_TXD            0x00U
#define SPRD_SPI_CLKD           0x04U
#define SPRD_SPI_CTL0           0x08U
#define SPRD_SPI_CTL1           0x0CU
#define SPRD_SPI_CTL3           0x14U
#define SPRD_SPI_CTL5           0x1CU
#define SPRD_SPI_INT_CLR        0x24U
#define SPRD_SPI_INT_RAW_STS    0x28U
#define SPRD_SPI_STS2           0x34U
#define SPRD_SPI_CTL6           0x40U
#define SPRD_SPI_FIFO_RST       0x48U
#define SPRD_SPI_CTL7           0x4CU
#define SPRD_SPI_CTL8           0x54U
#define SPRD_SPI_CTL9           0x58U
#define SPRD_SPI_CTL10          0x5CU
#define SPRD_SPI_CTL11          0x60U

#define SPRD_SPI_SCK_REV        (1U << 13)
#define SPRD_SPI_NG_TX          (1U << 1)
#define SPRD_SPI_NG_RX          (1U << 0)
#define SPRD_SPI_CHNL_LEN_MASK  (0x1FU << 2)
#define SPRD_SPI_CSN_MASK       (0xFU << 8)
#define SPRD_SPI_CS0_VALID      (1U << 8)
#define SPRD_SPI_RX_MODE        (1U << 12)
#define SPRD_SPI_TX_MODE        (1U << 13)
#define SPRD_SPI_RTX_MD_MASK    (SPRD_SPI_RX_MODE | SPRD_SPI_TX_MODE)
#define SPRD_SPI_RX_END_IRQ     (1U << 9)
#define SPRD_SPI_TX_END_CLR     (1U << 8)
#define SPRD_SPI_RX_END_CLR     (1U << 9)
#define SPRD_SPI_ALL_INT_CLR    0x33FU
#define SPRD_SPI_FIFO_RX_EMPTY  2U
#define SPRD_SPI_FIFO_RX_FULL   8U
#define SPRD_SPI_RXF_THLD_OFF   8U
#define SPRD_SPI_FIFO_TX_EMPTY  2U
#define SPRD_SPI_FIFO_TX_FULL   8U
#define SPRD_SPI_TXF_THLD_OFF   8U
#define SPRD_SPI_MODE_MASK      (0x7U << 3)
#define SPRD_SPI_DATA_LINE2_EN  (1U << 15)
#define SPRD_SPI_ITVL_NUM       0x09U
#define SPRD_SPI_FIFO_SIZE      32U
#define SPRD_SPI_MAX_SPEED_HZ   9600000U
#define SPRD_SPI_SOURCE_HZ      (26000000U / 2U)

/* ------------------------------------------------------------------ */
/* Himax HX83102E protocol                                            */
/* ------------------------------------------------------------------ */

#define HX_MAX_POINTS           10U
#define HX_MAX_WRITE_SZ         4096U
#define HX_MAX_READ_SZ          256U
#define HX_BUS_RETRY_TIMES      3U
#define HX_REG_RETRY_TIMES      10U
#define HX_DSRAM_MAX_SZ         32768U
#define HX_FW_MAX_PARTITIONS    16U

#define HX_SPI_CMD_WRITE        0xF2U
#define HX_SPI_CMD_READ         0xF3U

#define HX_AHB_ADDR_BYTE_0          0x00U
#define HX_AHB_ADDR_RDATA_BYTE_0    0x08U
#define HX_AHB_ADDR_ACCESS_DIR      0x0CU
#define HX_AHB_ADDR_INCR4           0x0DU
#define HX_AHB_ADDR_CONTI           0x13U
#define HX_AHB_ADDR_EVENT_STACK     0x30U
#define HX_AHB_ADDR_PSW_LB          0x31U
#define HX_AHB_ADDR_PSW_UB          0x32U

#define HX_AHB_CMD_ACCESS_DIR_READ  0x00U
#define HX_AHB_CMD_INCR4_OFF        0x10U
#define HX_AHB_CMD_INCR4_ON         0x11U
#define HX_AHB_CMD_CONTI            0x31U
#define HX_AHB_CMD_PSW_LB           0x27U
#define HX_AHB_CMD_PSW_UB           0x95U

#define HX_REG_SYSTEM_RESET         0x90000018U
#define HX_REG_RELOAD_TO_ACTIVE     0x90000048U
#define HX_REG_CTRL_FW_ISR          0x9000005CU
#define HX_REG_CS_CENTRAL_STATE     0x900000A8U
#define HX_REG_ICID                 0x900000D0U

#define HX_REG_TCON_ON_RST          0x80020020U
#define HX_REG_RELOAD_STATUS        0x80050000U
#define HX_REG_RELOAD_CRC32         0x80050018U
#define HX_REG_RELOAD_ADDR_FROM     0x80050020U
#define HX_REG_RELOAD_CMD_BEAT      0x80050028U

#define HX_REG_FW_VENDOR            0x10007000U
#define HX_REG_FW_VER               0x10007004U
#define HX_REG_FW_CFG               0x10007084U
#define HX_REG_SET_FRAME            0x10007294U
#define HX_REG_2ND_FLASH_RELOAD     0x100072C0U
#define HX_REG_RAW_OUT_SEL          0x100072ECU
#define HX_REG_FLASH_RELOAD         0x10007F00U
#define HX_REG_SORTING_MODE         0x10007F04U
#define HX_REG_HAND_BLADE           0x10007F28U

#define HX_VAL_SYSTEM_RESET         0x00000055U
#define HX_VAL_FW_STOP              0x000000A5U
#define HX_VAL_DIS_FLASH_RELOAD     0x00009AA9U
#define HX_VAL_RELOAD_DONE          0x000072C0U
#define HX_VAL_HAND_BLADE_EN        0xA55AA55AU
#define HX_VAL_RELOAD_ACTIVE        0x000000ECU

#define HX_BIN_DESC_PAGE_SZ         1024U
#define HX_BIN_DESC_ENTRY_SZ        16U
#define HX_BIN_DESC_TP_CONFIG_TABLE 0x00000A00U
#define HX_FW_DEFAULT_TABLE_ADDR    0x10000U

#define HX_EVENT_BASE_LEN           56U
#define HX_EVENT_SEC_INFO_LEN       24U
#define HX_EVENT_READ_LEN           (HX_EVENT_BASE_LEN + HX_EVENT_SEC_INFO_LEN)
#define HX_EVENT_DRAIN_LEN          128U
#define HX_EVENT_POINT_CNT_OFF      52U
#define HX_INVALID_COORD            0xFFFFU

#define HIMAX_POLL_PERIOD_MS        10U
#define HIMAX_FINGER_TIP_CONFIDENCE 0x03U
#define HIMAX_LOG_BUF_SIZE          262144U

/* ------------------------------------------------------------------ */
/* HID report layout                                                  */
/* ------------------------------------------------------------------ */

#define HIMAX_MAX_CONTACTS          10U
#define REPORT_ID_TOUCH             0x01U
#define REPORT_ID_MAX_CONTACTS      0x02U

#pragma pack(push, 1)
typedef struct _HIMAX_FINGER_REPORT {
    UCHAR  TipSwitch;   /* bit0: tip switch, bits1..7: padding */
    UCHAR  ContactId;
    USHORT X;
    USHORT Y;
} HIMAX_FINGER_REPORT, *PHIMAX_FINGER_REPORT;

typedef struct _HIMAX_TOUCH_REPORT {
    UCHAR  ReportId;
    HIMAX_FINGER_REPORT Fingers[HIMAX_MAX_CONTACTS];
    USHORT ScanTime;
    UCHAR  ContactCount;
} HIMAX_TOUCH_REPORT, *PHIMAX_TOUCH_REPORT;
#pragma pack(pop)

C_ASSERT(sizeof(HIMAX_FINGER_REPORT) == 6);
C_ASSERT(sizeof(HIMAX_TOUCH_REPORT) == 64);

/*
 * Multi-touch Windows Touchscreen TLC (Digitizers / Touch Screen), report ID 1:
 *   - 10 parallel finger collections: Tip Switch, Contact ID, X (0..1199),
 *     Y (0..1919)
 *   - Report level: Scan Time (100 us units), Contact Count
 *   - Feature report ID 2: Contact Count Maximum (10)
 */
static const UCHAR g_HimaxTouchReportDescriptor[] = {
    0x05, 0x0D, 0x09, 0x04, 0xA1, 0x01, 0x85, 0x01, 0x05, 0x0D, 0x09, 0x22,
    0xA1, 0x02, 0x09, 0x42, 0x09, 0x47, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01,
    0x95, 0x02, 0x81, 0x02, 0x95, 0x06, 0x81, 0x03, 0x75, 0x08, 0x09, 0x51,
    0x25, 0x7F, 0x95, 0x01, 0x81, 0x02, 0x05, 0x01, 0x26, 0xAF, 0x04, 0x75,
    0x10, 0x09, 0x30, 0x81, 0x02, 0x26, 0x7F, 0x07, 0x09, 0x31, 0x81, 0x02,
    0xC0, 0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02, 0x09, 0x42, 0x09, 0x47, 0x15,
    0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02, 0x95, 0x06, 0x81,
    0x03, 0x75, 0x08, 0x09, 0x51, 0x25, 0x7F, 0x95, 0x01, 0x81, 0x02, 0x05,
    0x01, 0x26, 0xAF, 0x04, 0x75, 0x10, 0x09, 0x30, 0x81, 0x02, 0x26, 0x7F,
    0x07, 0x09, 0x31, 0x81, 0x02, 0xC0, 0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02,
    0x09, 0x42, 0x09, 0x47, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02,
    0x81, 0x02, 0x95, 0x06, 0x81, 0x03, 0x75, 0x08, 0x09, 0x51, 0x25, 0x7F,
    0x95, 0x01, 0x81, 0x02, 0x05, 0x01, 0x26, 0xAF, 0x04, 0x75, 0x10, 0x09,
    0x30, 0x81, 0x02, 0x26, 0x7F, 0x07, 0x09, 0x31, 0x81, 0x02, 0xC0, 0x05,
    0x0D, 0x09, 0x22, 0xA1, 0x02, 0x09, 0x42, 0x09, 0x47, 0x15, 0x00, 0x25,
    0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02, 0x95, 0x06, 0x81, 0x03, 0x75,
    0x08, 0x09, 0x51, 0x25, 0x7F, 0x95, 0x01, 0x81, 0x02, 0x05, 0x01, 0x26,
    0xAF, 0x04, 0x75, 0x10, 0x09, 0x30, 0x81, 0x02, 0x26, 0x7F, 0x07, 0x09,
    0x31, 0x81, 0x02, 0xC0, 0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02, 0x09, 0x42,
    0x09, 0x47, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02,
    0x95, 0x06, 0x81, 0x03, 0x75, 0x08, 0x09, 0x51, 0x25, 0x7F, 0x95, 0x01,
    0x81, 0x02, 0x05, 0x01, 0x26, 0xAF, 0x04, 0x75, 0x10, 0x09, 0x30, 0x81,
    0x02, 0x26, 0x7F, 0x07, 0x09, 0x31, 0x81, 0x02, 0xC0, 0x05, 0x0D, 0x09,
    0x22, 0xA1, 0x02, 0x09, 0x42, 0x09, 0x47, 0x15, 0x00, 0x25, 0x01, 0x75,
    0x01, 0x95, 0x02, 0x81, 0x02, 0x95, 0x06, 0x81, 0x03, 0x75, 0x08, 0x09,
    0x51, 0x25, 0x7F, 0x95, 0x01, 0x81, 0x02, 0x05, 0x01, 0x26, 0xAF, 0x04,
    0x75, 0x10, 0x09, 0x30, 0x81, 0x02, 0x26, 0x7F, 0x07, 0x09, 0x31, 0x81,
    0x02, 0xC0, 0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02, 0x09, 0x42, 0x09, 0x47,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02, 0x95, 0x06,
    0x81, 0x03, 0x75, 0x08, 0x09, 0x51, 0x25, 0x7F, 0x95, 0x01, 0x81, 0x02,
    0x05, 0x01, 0x26, 0xAF, 0x04, 0x75, 0x10, 0x09, 0x30, 0x81, 0x02, 0x26,
    0x7F, 0x07, 0x09, 0x31, 0x81, 0x02, 0xC0, 0x05, 0x0D, 0x09, 0x22, 0xA1,
    0x02, 0x09, 0x42, 0x09, 0x47, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95,
    0x02, 0x81, 0x02, 0x95, 0x06, 0x81, 0x03, 0x75, 0x08, 0x09, 0x51, 0x25,
    0x7F, 0x95, 0x01, 0x81, 0x02, 0x05, 0x01, 0x26, 0xAF, 0x04, 0x75, 0x10,
    0x09, 0x30, 0x81, 0x02, 0x26, 0x7F, 0x07, 0x09, 0x31, 0x81, 0x02, 0xC0,
    0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02, 0x09, 0x42, 0x09, 0x47, 0x15, 0x00,
    0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02, 0x95, 0x06, 0x81, 0x03,
    0x75, 0x08, 0x09, 0x51, 0x25, 0x7F, 0x95, 0x01, 0x81, 0x02, 0x05, 0x01,
    0x26, 0xAF, 0x04, 0x75, 0x10, 0x09, 0x30, 0x81, 0x02, 0x26, 0x7F, 0x07,
    0x09, 0x31, 0x81, 0x02, 0xC0, 0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02, 0x09,
    0x42, 0x09, 0x47, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81,
    0x02, 0x95, 0x06, 0x81, 0x03, 0x75, 0x08, 0x09, 0x51, 0x25, 0x7F, 0x95,
    0x01, 0x81, 0x02, 0x05, 0x01, 0x26, 0xAF, 0x04, 0x75, 0x10, 0x09, 0x30,
    0x81, 0x02, 0x26, 0x7F, 0x07, 0x09, 0x31, 0x81, 0x02, 0xC0, 0x05, 0x0D,
    0x55, 0x0C, 0x66, 0x01, 0x10, 0x27, 0xFF, 0xFF, 0x00, 0x00, 0x75, 0x10,
    0x95, 0x01, 0x09, 0x56, 0x81, 0x02, 0x09, 0x54, 0x25, 0x7F, 0x95, 0x01,
    0x75, 0x08, 0x81, 0x02, 0x85, 0x02, 0x09, 0x55, 0x25, 0x0A, 0x95, 0x01,
    0x75, 0x08, 0xB1, 0x02, 0xC0,
};

static const GUID g_HimaxContainerId = {
    0x8E6A1F3A, 0x5B2C, 0x4E97, { 0x9A, 0x43, 0x6C, 0x1D, 0x2B, 0x58, 0x7F, 0x01 }
};

/* Embedded HX83102E SRAM firmware image (131072 bytes), generated by build. */
extern const UINT8 g_HimaxFwImage[];
extern const SIZE_T g_HimaxFwImageSize;

typedef struct {
    ULONG SrAmAddr;
    ULONG WriteSize;
    ULONG FwAddr;
} HIMAX_FW_PART;

typedef struct _DEVICE_CONTEXT {
    WDFDEVICE Device;
    VHFHANDLE VhfHandle;

    char *LogBuf;
    SIZE_T LogLen;
    BOOLEAN LogDirty;

    PUCHAR SpiBase;
    PUCHAR ApApbBase;
    PUCHAR ApClkBase;
    PUCHAR GpioBase;
    BOOLEAN Mapped;

    UINT8 *CfgBuf;
    UINT32 CfgCapacity;

    UINT8 TxBuf[HX_MAX_WRITE_SZ + 8U];
    UINT8 RxBuf[HX_MAX_READ_SZ + 8U];

    const UINT8 *FwData;
    SIZE_T FwSize;

    BOOLEAN Ready;
    UINT32 BringupAttempts;
    UINT32 SpiTimeouts;
    UINT32 Tick;

    BOOLEAN CurActive[HIMAX_MAX_CONTACTS];
    USHORT CurX[HIMAX_MAX_CONTACTS];
    USHORT CurY[HIMAX_MAX_CONTACTS];
    USHORT ScanTime;

    /* thread */
    KEVENT StopEvent;
    PETHREAD ThreadObj;
    BOOLEAN ThreadStarted;
    volatile LONG StopRequest;

    /* stats */
    volatile LONG GetFeatureCount;
    volatile LONG SetFeatureCount;
    volatile LONG SetFeatureLastId;
    volatile LONG SetFeatureLastLen;
    volatile LONG VhfCleanupCount;
    UINT32 SubmitOk;
    UINT32 SubmitFail;
    UINT32 EventErrors;
    UINT32 TouchReports;
    UINT32 TouchLogCount;
    UINT32 RawLogCount;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, Gta8HimaxGetContext)

/* ------------------------------------------------------------------ */
/* Small helpers                                                      */
/* ------------------------------------------------------------------ */

static UINT32 HimaxLe32(const UINT8 *P)
{
    return (UINT32)P[0] | ((UINT32)P[1] << 8) | ((UINT32)P[2] << 16) | ((UINT32)P[3] << 24);
}

static VOID HimaxPutLe32(UINT8 *P, UINT32 V)
{
    P[0] = (UINT8)(V & 0xFFU);
    P[1] = (UINT8)((V >> 8) & 0xFFU);
    P[2] = (UINT8)((V >> 16) & 0xFFU);
    P[3] = (UINT8)((V >> 24) & 0xFFU);
}

static UINT16 HimaxBe16(const UINT8 *P)
{
    return (UINT16)(((UINT16)P[0] << 8) | (UINT16)P[1]);
}

static BOOLEAN HimaxBufAllEq(const UINT8 *Buf, SIZE_T Len, UINT8 Val)
{
    SIZE_T Index;
    for (Index = 0; Index < Len; Index++) {
        if (Buf[Index] != Val) {
            return FALSE;
        }
    }
    return TRUE;
}

static size_t HimaxStrLenA(const char *S)
{
    size_t n = 0;
    while (S[n] != '\0') {
        n++;
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* Log file (\SystemRoot\gta8_touch.log)                              */
/* ------------------------------------------------------------------ */

static VOID HimaxLog(PDEVICE_CONTEXT Ctx, const char *Format, ...)
{
    va_list args;
    NTSTATUS status;
    size_t printed = 0;

    if (Ctx == NULL || Ctx->LogBuf == NULL || Format == NULL) {
        return;
    }
    if (Ctx->LogLen + 1U >= HIMAX_LOG_BUF_SIZE) {
        return;
    }

    va_start(args, Format);
    status = RtlStringCbVPrintfA(Ctx->LogBuf + Ctx->LogLen,
                                 HIMAX_LOG_BUF_SIZE - Ctx->LogLen,
                                 Format, args);
    va_end(args);
    if (NT_SUCCESS(status) || status == STATUS_BUFFER_OVERFLOW) {
        (VOID)RtlStringCbLengthA(Ctx->LogBuf + Ctx->LogLen,
                                 HIMAX_LOG_BUF_SIZE - Ctx->LogLen, &printed);
        Ctx->LogLen += printed;
    }
    Ctx->LogDirty = TRUE;
}

static VOID HimaxFlushLog(PDEVICE_CONTEXT Ctx)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE handle = NULL;
    NTSTATUS status;
    static const WCHAR logPath[] = L"\\??\\C:\\gta8_touch.log";

    if (Ctx == NULL || Ctx->LogBuf == NULL || Ctx->LogLen == 0U) {
        return;
    }
    RtlInitUnicodeString(&us, logPath);
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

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

static ULONG SpiRd32(PDEVICE_CONTEXT Ctx, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Ctx->SpiBase + Off));
}

static VOID SpiWr32(PDEVICE_CONTEXT Ctx, ULONG Off, ULONG Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->SpiBase + Off), Val);
}

static UCHAR SpiRd8(PDEVICE_CONTEXT Ctx, ULONG Off)
{
    return READ_REGISTER_UCHAR((volatile UCHAR *)(Ctx->SpiBase + Off));
}

static VOID SpiWr8(PDEVICE_CONTEXT Ctx, ULONG Off, UCHAR Val)
{
    WRITE_REGISTER_UCHAR((volatile UCHAR *)(Ctx->SpiBase + Off), Val);
}

static VOID SpiOr32(PDEVICE_CONTEXT Ctx, ULONG Off, ULONG Bits)
{
    SpiWr32(Ctx, Off, SpiRd32(Ctx, Off) | Bits);
}

static VOID SpiAnd32(PDEVICE_CONTEXT Ctx, ULONG Off, ULONG Bits)
{
    SpiWr32(Ctx, Off, SpiRd32(Ctx, Off) & Bits);
}

static ULONG GpioRegRd(PDEVICE_CONTEXT Ctx, SIZE_T Group, ULONG Reg)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Ctx->GpioBase + Group * HIMAX_GPIO_GROUP_OFFSET + Reg));
}

static VOID GpioRegWr(PDEVICE_CONTEXT Ctx, SIZE_T Group, ULONG Reg, ULONG Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->GpioBase + Group * HIMAX_GPIO_GROUP_OFFSET + Reg), Val);
}

static VOID HimaxGpioSetLevel(PDEVICE_CONTEXT Ctx, BOOLEAN High)
{
    SIZE_T group = HIMAX_RESET_GPIO / 16U;
    ULONG bit = 1UL << (HIMAX_RESET_GPIO % 16U);
    ULONG val;

    if (Ctx->GpioBase == NULL) {
        return;
    }
    /* unmask the GPIO pad first */
    GpioRegWr(Ctx, group, HIMAX_GPIO_DMSK, GpioRegRd(Ctx, group, HIMAX_GPIO_DMSK) | bit);
    val = GpioRegRd(Ctx, group, HIMAX_GPIO_DATA);
    if (High) {
        val |= bit;
    } else {
        val &= ~bit;
    }
    GpioRegWr(Ctx, group, HIMAX_GPIO_DATA, val);
}

static VOID HimaxGpioDirectionOutput(PDEVICE_CONTEXT Ctx, BOOLEAN High)
{
    SIZE_T group = HIMAX_RESET_GPIO / 16U;
    ULONG bit = 1UL << (HIMAX_RESET_GPIO % 16U);

    if (Ctx->GpioBase == NULL) {
        return;
    }
    HimaxGpioSetLevel(Ctx, High);
    /* disable input, enable output */
    GpioRegWr(Ctx, group, HIMAX_GPIO_INEN, GpioRegRd(Ctx, group, HIMAX_GPIO_INEN) & ~bit);
    GpioRegWr(Ctx, group, HIMAX_GPIO_DIR, GpioRegRd(Ctx, group, HIMAX_GPIO_DIR) | bit);
}

static VOID HimaxPinReset(PDEVICE_CONTEXT Ctx)
{
    /* reset-gpios is GPIO_ACTIVE_LOW: logical 0 -> physical low */
    HimaxGpioSetLevel(Ctx, FALSE);
    KeStallExecutionProcessor(3000U);
    HimaxGpioSetLevel(Ctx, TRUE);
    KeStallExecutionProcessor(2000U);
}

/* ------------------------------------------------------------------ */
/* SPRD SPI2 PIO driver                                               */
/* ------------------------------------------------------------------ */

static VOID HimaxSpiSetFormat(PDEVICE_CONTEXT Ctx)
{
    ULONG val;

    /* 8 bit words, mode 3 (CPOL=1 -> SCK_REV, CPHA=1 -> NG_RX) */
    val = SpiRd32(Ctx, SPRD_SPI_CTL0);
    val &= ~(SPRD_SPI_SCK_REV | SPRD_SPI_NG_TX | SPRD_SPI_NG_RX | SPRD_SPI_CHNL_LEN_MASK);
    val |= SPRD_SPI_SCK_REV | SPRD_SPI_NG_RX | (8U << 2);
    SpiWr32(Ctx, SPRD_SPI_CTL0, val);
}

static VOID HimaxSpiInitHw(PDEVICE_CONTEXT Ctx)
{
    ULONG val;
    ULONG clkDiv;

    HimaxSpiSetFormat(Ctx);

    /* default chip-select state: all CS lines masked (idle, deasserted) */
    SpiOr32(Ctx, SPRD_SPI_CTL0, SPRD_SPI_CSN_MASK);

    /* prescale = ceil(source / (2 * speed)) - 1, source = 13 MHz */
    clkDiv = (SPRD_SPI_SOURCE_HZ + (2U * SPRD_SPI_MAX_SPEED_HZ) - 1U) /
             (2U * SPRD_SPI_MAX_SPEED_HZ);
    if (clkDiv > 0U) {
        clkDiv -= 1U;
    }

    SpiWr32(Ctx, SPRD_SPI_CLKD, clkDiv);
    SpiWr32(Ctx, SPRD_SPI_CTL5, SPRD_SPI_ITVL_NUM);

    SpiWr32(Ctx, SPRD_SPI_FIFO_RST, 1U);
    SpiWr32(Ctx, SPRD_SPI_FIFO_RST, 0U);

    /* 4-wire mode, single data line */
    val = SpiRd32(Ctx, SPRD_SPI_CTL7);
    val &= ~(SPRD_SPI_MODE_MASK | SPRD_SPI_DATA_LINE2_EN);
    SpiWr32(Ctx, SPRD_SPI_CTL7, val);

    SpiWr32(Ctx, SPRD_SPI_INT_CLR, SPRD_SPI_ALL_INT_CLR);
    SpiWr32(Ctx, SPRD_SPI_CTL6,
            (SPRD_SPI_FIFO_TX_EMPTY << SPRD_SPI_TXF_THLD_OFF) | SPRD_SPI_FIFO_TX_FULL);
    SpiWr32(Ctx, SPRD_SPI_CTL3,
            (SPRD_SPI_FIFO_RX_EMPTY << SPRD_SPI_RXF_THLD_OFF) | SPRD_SPI_FIFO_RX_FULL);

    val = SpiRd32(Ctx, SPRD_SPI_CTL1);
    val &= ~SPRD_SPI_RTX_MD_MASK;
    SpiWr32(Ctx, SPRD_SPI_CTL1, val);
}

static VOID HimaxSpiSetLengths(PDEVICE_CONTEXT Ctx, ULONG Len)
{
    ULONG val;

    val = SpiRd32(Ctx, SPRD_SPI_CTL8);
    val &= ~(0xFU << 16);
    val |= ((Len >> 16) & 0xFU);
    SpiWr32(Ctx, SPRD_SPI_CTL8, val);
    SpiWr32(Ctx, SPRD_SPI_CTL9, Len & 0xFFFFU);

    val = SpiRd32(Ctx, SPRD_SPI_CTL10);
    val &= ~(0xFU << 16);
    val |= ((Len >> 16) & 0xFU);
    SpiWr32(Ctx, SPRD_SPI_CTL10, val);
    SpiWr32(Ctx, SPRD_SPI_CTL11, Len & 0xFFFFU);
}

static NTSTATUS HimaxSpiXfer(PDEVICE_CONTEXT Ctx, const UINT8 *Tx, UINT8 *Rx, SIZE_T Len)
{
    SIZE_T off;
    SIZE_T chunk;
    SIZE_T index;
    SIZE_T poll;
    ULONG val;

    if (Len == 0U) {
        return STATUS_SUCCESS;
    }

    HimaxSpiInitHw(Ctx);

    /* assert CS0 (active low): clear CS0_VALID */
    SpiAnd32(Ctx, SPRD_SPI_CTL0, ~SPRD_SPI_CS0_VALID);

    val = SpiRd32(Ctx, SPRD_SPI_CTL1);
    val &= ~SPRD_SPI_RTX_MD_MASK;
    val |= SPRD_SPI_TX_MODE | SPRD_SPI_RX_MODE;
    SpiWr32(Ctx, SPRD_SPI_CTL1, val);

    off = 0;
    while (off < Len) {
        chunk = Len - off;
        if (chunk > SPRD_SPI_FIFO_SIZE) {
            chunk = SPRD_SPI_FIFO_SIZE;
        }

        HimaxSpiSetLengths(Ctx, (ULONG)chunk);

        for (index = 0; index < chunk; index++) {
            SpiWr8(Ctx, SPRD_SPI_TXD, (Tx != NULL) ? Tx[off + index] : 0U);
        }

        for (poll = 0; poll < 5000U; poll++) {
            if ((SpiRd32(Ctx, SPRD_SPI_INT_RAW_STS) & SPRD_SPI_RX_END_IRQ) != 0U) {
                break;
            }
            KeStallExecutionProcessor(10U);
        }
        if (poll >= 5000U) {
            Ctx->SpiTimeouts++;
            SpiWr32(Ctx, SPRD_SPI_INT_CLR, SPRD_SPI_ALL_INT_CLR);
            val = SpiRd32(Ctx, SPRD_SPI_CTL1);
            val &= ~SPRD_SPI_RTX_MD_MASK;
            SpiWr32(Ctx, SPRD_SPI_CTL1, val);
            SpiOr32(Ctx, SPRD_SPI_CTL0, SPRD_SPI_CSN_MASK);
            return STATUS_IO_TIMEOUT;
        }

        SpiWr32(Ctx, SPRD_SPI_INT_CLR, SPRD_SPI_TX_END_CLR | SPRD_SPI_RX_END_CLR);

        for (index = 0; index < chunk; index++) {
            UCHAR rx = SpiRd8(Ctx, SPRD_SPI_TXD);
            if (Rx != NULL) {
                Rx[off + index] = rx;
            }
        }

        off += chunk;
    }

    val = SpiRd32(Ctx, SPRD_SPI_CTL1);
    val &= ~SPRD_SPI_RTX_MD_MASK;
    SpiWr32(Ctx, SPRD_SPI_CTL1, val);

    /* deassert CS0 */
    SpiOr32(Ctx, SPRD_SPI_CTL0, SPRD_SPI_CSN_MASK);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Himax AHB protocol                                                 */
/* ------------------------------------------------------------------ */

static NTSTATUS HimaxBusWrite(PDEVICE_CONTEXT Ctx, UINT8 Cmd, const VOID *Data, SIZE_T Len)
{
    if (Len > HX_MAX_WRITE_SZ) {
        return STATUS_INVALID_PARAMETER;
    }

    Ctx->TxBuf[0] = HX_SPI_CMD_WRITE;
    Ctx->TxBuf[1] = Cmd;
    if (Len != 0U && Data != NULL) {
        RtlCopyMemory(&Ctx->TxBuf[2], Data, Len);
    }

    return HimaxSpiXfer(Ctx, Ctx->TxBuf, NULL, 2U + Len);
}

static NTSTATUS HimaxBusRead(PDEVICE_CONTEXT Ctx, UINT8 Cmd, VOID *Data, SIZE_T Len)
{
    NTSTATUS status;
    SIZE_T retry;

    if (Len == 0U || Len > HX_MAX_READ_SZ) {
        return STATUS_INVALID_PARAMETER;
    }

    status = STATUS_DEVICE_DATA_ERROR;
    for (retry = 0; retry < HX_BUS_RETRY_TIMES; retry++) {
        RtlZeroMemory(Ctx->TxBuf, 3U + Len);
        Ctx->TxBuf[0] = HX_SPI_CMD_READ;
        Ctx->TxBuf[1] = Cmd;
        Ctx->TxBuf[2] = 0x00;

        status = HimaxSpiXfer(Ctx, Ctx->TxBuf, Ctx->RxBuf, 3U + Len);
        if (NT_SUCCESS(status)) {
            RtlCopyMemory(Data, &Ctx->RxBuf[3], Len);
            return STATUS_SUCCESS;
        }
    }
    return status;
}

static NTSTATUS HimaxBurstEnable(PDEVICE_CONTEXT Ctx, BOOLEAN AutoInc4)
{
    NTSTATUS status;
    UINT8 val;

    val = HX_AHB_CMD_CONTI;
    status = HimaxBusWrite(Ctx, HX_AHB_ADDR_CONTI, &val, 1);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    val = AutoInc4 ? HX_AHB_CMD_INCR4_ON : HX_AHB_CMD_INCR4_OFF;
    return HimaxBusWrite(Ctx, HX_AHB_ADDR_INCR4, &val, 1);
}

static NTSTATUS HimaxRegRead(PDEVICE_CONTEXT Ctx, ULONG Addr, VOID *Buf, SIZE_T Len)
{
    NTSTATUS status;
    UINT8 addrLe[4];
    UINT8 dir;

    if (Len == 0U || Len > HX_MAX_READ_SZ) {
        return STATUS_INVALID_PARAMETER;
    }

    status = HimaxBurstEnable(Ctx, (BOOLEAN)(Len > 4U));
    if (!NT_SUCCESS(status)) {
        return status;
    }

    HimaxPutLe32(addrLe, Addr);
    status = HimaxBusWrite(Ctx, HX_AHB_ADDR_BYTE_0, addrLe, sizeof(addrLe));
    if (NT_SUCCESS(status)) {
        dir = HX_AHB_CMD_ACCESS_DIR_READ;
        status = HimaxBusWrite(Ctx, HX_AHB_ADDR_ACCESS_DIR, &dir, 1);
    }
    if (NT_SUCCESS(status)) {
        status = HimaxBusRead(Ctx, HX_AHB_ADDR_RDATA_BYTE_0, Buf, Len);
    }

    if (Len > 4U) {
        (VOID)HimaxBurstEnable(Ctx, FALSE);
    }
    return status;
}

static NTSTATUS HimaxRegWrite(PDEVICE_CONTEXT Ctx, ULONG Addr, const VOID *Data, SIZE_T Len)
{
    NTSTATUS status;
    const UINT8 *src;
    SIZE_T off;
    SIZE_T chunk;

    if (Len == 0U) {
        return STATUS_INVALID_PARAMETER;
    }

    src = (const UINT8 *)Data;
    status = HimaxBurstEnable(Ctx, (BOOLEAN)(Len > 4U));
    if (!NT_SUCCESS(status)) {
        return status;
    }

    off = 0;
    while (off < Len) {
        chunk = Len - off;
        if (chunk > HX_MAX_WRITE_SZ) {
            chunk = HX_MAX_WRITE_SZ;
        }

        Ctx->TxBuf[0] = HX_SPI_CMD_WRITE;
        Ctx->TxBuf[1] = HX_AHB_ADDR_BYTE_0;
        HimaxPutLe32(&Ctx->TxBuf[2], Addr + (ULONG)off);
        RtlCopyMemory(&Ctx->TxBuf[6], src + off, chunk);

        status = HimaxSpiXfer(Ctx, Ctx->TxBuf, NULL, 6U + chunk);
        if (!NT_SUCCESS(status)) {
            break;
        }

        off += chunk;
        if (off < Len) {
            KeStallExecutionProcessor(100U);
        }
    }

    if (Len > 4U) {
        (VOID)HimaxBurstEnable(Ctx, FALSE);
    }
    return status;
}

static NTSTATUS HimaxRegReadU32(PDEVICE_CONTEXT Ctx, ULONG Addr, ULONG *Value)
{
    NTSTATUS status;
    UINT8 raw[4];

    status = HimaxRegRead(Ctx, Addr, raw, sizeof(raw));
    if (NT_SUCCESS(status)) {
        *Value = HimaxLe32(raw);
    }
    return status;
}

static NTSTATUS HimaxRegWriteU32(PDEVICE_CONTEXT Ctx, ULONG Addr, ULONG Value)
{
    UINT8 raw[4];
    HimaxPutLe32(raw, Value);
    return HimaxRegWrite(Ctx, Addr, raw, sizeof(raw));
}

/* ------------------------------------------------------------------ */
/* Detect / firmware download                                         */
/* ------------------------------------------------------------------ */

static NTSTATUS HimaxSenseOff(PDEVICE_CONTEXT Ctx, BOOLEAN CheckEn)
{
    NTSTATUS status;
    ULONG val;
    UINT8 psw;
    SIZE_T cnt;

    status = HimaxRegWriteU32(Ctx, HX_REG_CTRL_FW_ISR, HX_VAL_FW_STOP);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    KeStallExecutionProcessor(100U);

    if (CheckEn) {
        status = HimaxRegReadU32(Ctx, HX_REG_CS_CENTRAL_STATE, &val);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        if ((val & 0xFFU) == 0x05U) {
            for (cnt = 0; cnt < 35U; cnt++) {
                KeStallExecutionProcessor(10000U);
                status = HimaxRegReadU32(Ctx, HX_REG_CTRL_FW_ISR, &val);
                if (!NT_SUCCESS(status)) {
                    return status;
                }
                if ((val & 0xFFU) == 0x87U) {
                    break;
                }
            }
        }
    }

    val = 0xFFU;
    for (cnt = 0; cnt < 5U; cnt++) {
        psw = HX_AHB_CMD_PSW_LB;
        status = HimaxBusWrite(Ctx, HX_AHB_ADDR_PSW_LB, &psw, 1);
        if (!NT_SUCCESS(status)) {
            return status;
        }

        psw = HX_AHB_CMD_PSW_UB;
        status = HimaxBusWrite(Ctx, HX_AHB_ADDR_PSW_UB, &psw, 1);
        if (!NT_SUCCESS(status)) {
            return status;
        }

        status = HimaxRegReadU32(Ctx, HX_REG_CS_CENTRAL_STATE, &val);
        if (!NT_SUCCESS(status)) {
            return status;
        }

        if ((val & 0xFFU) == 0x0CU) {
            return HimaxRegWriteU32(Ctx, HX_REG_TCON_ON_RST, 0x00000000U);
        }

        KeStallExecutionProcessor(5000U);
        HimaxGpioSetLevel(Ctx, FALSE);
        KeStallExecutionProcessor(10000U);
        HimaxGpioSetLevel(Ctx, TRUE);
        KeStallExecutionProcessor(20000U);
    }

    HimaxLog(Ctx, "sense_off failed (state=0x%08x)\r\n", val);
    return STATUS_DEVICE_DATA_ERROR;
}

static NTSTATUS HimaxDetect(PDEVICE_CONTEXT Ctx, BOOLEAN Verbose)
{
    NTSTATUS status;
    UINT8 dummy;
    UINT8 id[4];
    SIZE_T cnt;

    HimaxPinReset(Ctx);

    status = HimaxBusRead(Ctx, HX_AHB_ADDR_CONTI, &dummy, 1);
    if (!NT_SUCCESS(status)) {
        if (Verbose) {
            HimaxLog(Ctx, "detect: AHB CONTI read failed: 0x%08x\r\n", status);
        }
        return status;
    }

    status = HimaxSenseOff(Ctx, FALSE);
    if (!NT_SUCCESS(status)) {
        if (Verbose) {
            HimaxLog(Ctx, "detect: sense_off failed: 0x%08x\r\n", status);
        }
        return status;
    }

    RtlZeroMemory(id, sizeof(id));
    for (cnt = 0; cnt < 5U; cnt++) {
        status = HimaxRegRead(Ctx, HX_REG_ICID, id, sizeof(id));
        if (!NT_SUCCESS(status)) {
            if (Verbose) {
                HimaxLog(Ctx, "detect: ICID read failed: 0x%08x\r\n", status);
            }
            return status;
        }
        if (id[3] == 0x83U && id[2] == 0x10U && id[1] == 0x2EU) {
            HimaxLog(Ctx, "detected Himax IC %02x%02x%02x (rev %02x)\r\n",
                     id[3], id[2], id[1], id[0]);
            HimaxFlushLog(Ctx);
            return STATUS_SUCCESS;
        }
    }

    HimaxLog(Ctx,
             "unexpected Himax IC ID %02x %02x %02x %02x (CTL0=0x%08x INT_RAW=0x%08x STS2=0x%08x spi_timeouts=%u)\r\n",
             id[3], id[2], id[1], id[0],
             SpiRd32(Ctx, SPRD_SPI_CTL0),
             SpiRd32(Ctx, SPRD_SPI_INT_RAW_STS),
             SpiRd32(Ctx, SPRD_SPI_STS2),
             Ctx->SpiTimeouts);
    return STATUS_DEVICE_DATA_ERROR;
}

static UINT32 HimaxCalcCrc(const UINT8 *Data, SIZE_T Len)
{
    UINT32 crc;
    SIZE_T index;
    SIZE_T bit;

    crc = 0xFFFFFFFFU;
    for (index = 0; index + 4U <= Len; index += 4U) {
        crc ^= HimaxLe32(Data + index);
        for (bit = 0; bit < 32U; bit++) {
            if ((crc & 1U) != 0U) {
                crc = (crc >> 1) ^ 0x82F63B78U;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

static NTSTATUS HimaxHwCrc(PDEVICE_CONTEXT Ctx, ULONG Addr, SIZE_T Len, ULONG *CrcOut)
{
    NTSTATUS status;
    ULONG statusVal;
    SIZE_T cnt;

    status = HimaxRegWriteU32(Ctx, HX_REG_RELOAD_ADDR_FROM, Addr);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = HimaxRegWriteU32(Ctx, HX_REG_RELOAD_CMD_BEAT,
                              0x00990000U | (ULONG)((Len / 4U) & 0xFFFFU));
    if (!NT_SUCCESS(status)) {
        return status;
    }

    for (cnt = 0; cnt < 100U; cnt++) {
        status = HimaxRegReadU32(Ctx, HX_REG_RELOAD_STATUS, &statusVal);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        if ((statusVal & 1U) == 0U) {
            return HimaxRegReadU32(Ctx, HX_REG_RELOAD_CRC32, CrcOut);
        }
        KeStallExecutionProcessor(1000U);
    }

    HimaxLog(Ctx, "HW CRC timeout at 0x%08x\r\n", Addr);
    return STATUS_IO_TIMEOUT;
}

static VOID HimaxParseFwTable(const UINT8 *Data, SIZE_T Size, ULONG *TableAddr)
{
    SIZE_T off;
    SIZE_T j;
    UINT8 sum;
    const UINT8 *entry;
    BOOLEAN allZero;

    *TableAddr = HX_FW_DEFAULT_TABLE_ADDR;
    if (Size < HX_BIN_DESC_PAGE_SZ) {
        return;
    }

    allZero = TRUE;
    for (j = 0; j < 8U; j++) {
        if (Data[j] != 0U) {
            allZero = FALSE;
            break;
        }
    }
    if (!allZero || Data[14] != 0x87U) {
        return;
    }

    for (off = 0; off < HX_BIN_DESC_PAGE_SZ; off += HX_BIN_DESC_ENTRY_SZ) {
        entry = Data + off;

        allZero = TRUE;
        for (j = 0; j < HX_BIN_DESC_ENTRY_SZ; j++) {
            if (entry[j] != 0U) {
                allZero = FALSE;
                break;
            }
        }
        if (allZero) {
            break;
        }

        sum = 0;
        for (j = 0; j < HX_BIN_DESC_ENTRY_SZ; j++) {
            sum = (UINT8)(sum + entry[j]);
        }
        if (sum != 0U) {
            continue;
        }
        if (HimaxLe32(entry) == HX_BIN_DESC_TP_CONFIG_TABLE) {
            *TableAddr = HimaxLe32(entry + 4);
            return;
        }
    }
}

static NTSTATUS HimaxInterfaceOn(PDEVICE_CONTEXT Ctx)
{
    NTSTATUS status;
    UINT8 tmp[4];
    UINT8 val;
    UINT8 conti;
    UINT8 incr4;
    SIZE_T cnt;

    status = HimaxBusRead(Ctx, HX_AHB_ADDR_RDATA_BYTE_0, tmp, sizeof(tmp));
    if (!NT_SUCCESS(status)) {
        return status;
    }

    for (cnt = 0; cnt < 10U; cnt++) {
        val = HX_AHB_CMD_CONTI;
        status = HimaxBusWrite(Ctx, HX_AHB_ADDR_CONTI, &val, 1);
        if (!NT_SUCCESS(status)) {
            return status;
        }

        val = HX_AHB_CMD_INCR4_OFF;
        status = HimaxBusWrite(Ctx, HX_AHB_ADDR_INCR4, &val, 1);
        if (!NT_SUCCESS(status)) {
            return status;
        }

        status = HimaxBusRead(Ctx, HX_AHB_ADDR_CONTI, &conti, 1);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        status = HimaxBusRead(Ctx, HX_AHB_ADDR_INCR4, &incr4, 1);
        if (!NT_SUCCESS(status)) {
            return status;
        }

        if (conti == HX_AHB_CMD_CONTI && incr4 == HX_AHB_CMD_INCR4_OFF) {
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(1000U);
    }

    HimaxLog(Ctx, "interface_on failed\r\n");
    return STATUS_DEVICE_DATA_ERROR;
}

static NTSTATUS HimaxReloadToActive(PDEVICE_CONTEXT Ctx)
{
    NTSTATUS status;
    UINT8 buf[4];
    SIZE_T retry;

    RtlZeroMemory(buf, sizeof(buf));
    for (retry = 0; retry < HX_REG_RETRY_TIMES; retry++) {
        status = HimaxRegWriteU32(Ctx, HX_REG_RELOAD_TO_ACTIVE, HX_VAL_RELOAD_ACTIVE);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        KeStallExecutionProcessor(1000U);

        status = HimaxRegRead(Ctx, HX_REG_RELOAD_TO_ACTIVE, buf, sizeof(buf));
        if (!NT_SUCCESS(status)) {
            return status;
        }
        if (buf[0] == 0xECU && buf[1] == 0x01U) {
            return STATUS_SUCCESS;
        }
    }

    HimaxLog(Ctx, "reload_to_active timeout (reg=0x%02x%02x)\r\n", buf[1], buf[0]);
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS HimaxDownloadFw(PDEVICE_CONTEXT Ctx, const UINT8 *Data, SIZE_T Size, BOOLEAN Verbose)
{
    NTSTATUS status;
    HIMAX_FW_PART parts[HX_FW_MAX_PARTITIONS];
    ULONG tableAddr;
    ULONG dsramBase;
    ULONG dsramEnd;
    ULONG cfgSz;
    ULONG cfgCrcSw;
    ULONG crcHw;
    ULONG val;
    ULONG fwVer;
    ULONG fwCfg;
    ULONG fwVendor;
    UINT8 pnum;
    SIZE_T index;
    SIZE_T retry;
    ULONG alignedSram;
    ULONG dstOff;
    const UINT8 *entry;

    if (Data == NULL || Size == 0U || Ctx->CfgBuf == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    HimaxParseFwTable(Data, Size, &tableAddr);
    if (tableAddr > Size || (Size - tableAddr) < HX_BIN_DESC_ENTRY_SZ) {
        HimaxLog(Ctx, "FW table 0x%08x out of bounds (size=%u)\r\n", tableAddr, (UINT32)Size);
        return STATUS_INVALID_PARAMETER;
    }

    pnum = Data[tableAddr + 12U];
    if (pnum < 2U || pnum > HX_FW_MAX_PARTITIONS ||
        (Size - tableAddr) < (SIZE_T)pnum * HX_BIN_DESC_ENTRY_SZ) {
        HimaxLog(Ctx, "invalid FW partition count %u\r\n", pnum);
        return STATUS_INVALID_PARAMETER;
    }

    dsramBase = 0xFFFFFFFFU;
    dsramEnd = 0U;
    for (index = 0; index < pnum; index++) {
        entry = Data + tableAddr + index * HX_BIN_DESC_ENTRY_SZ;
        parts[index].SrAmAddr = HimaxLe32(entry);
        parts[index].WriteSize = HimaxLe32(entry + 4);
        parts[index].FwAddr = HimaxLe32(entry + 8);

        if (parts[index].WriteSize == 0U ||
            (parts[index].WriteSize % 4U) != 0U ||
            parts[index].FwAddr > Size ||
            (Size - parts[index].FwAddr) < parts[index].WriteSize) {
            HimaxLog(Ctx,
                     "invalid FW partition %u: sram=0x%08x size=%u off=0x%08x\r\n",
                     (UINT32)index, parts[index].SrAmAddr,
                     parts[index].WriteSize, parts[index].FwAddr);
            return STATUS_INVALID_PARAMETER;
        }

        if (index >= 1U) {
            alignedSram = parts[index].SrAmAddr & ~3U;
            if (alignedSram < dsramBase) {
                dsramBase = alignedSram;
            }
            if (alignedSram + parts[index].WriteSize > dsramEnd) {
                dsramEnd = alignedSram + parts[index].WriteSize;
            }
        }
    }

    if (dsramEnd <= dsramBase) {
        return STATUS_INVALID_PARAMETER;
    }

    cfgSz = (dsramEnd - dsramBase + 15U) & ~15U;
    if (cfgSz > HX_DSRAM_MAX_SZ || cfgSz > Ctx->CfgCapacity) {
        HimaxLog(Ctx, "DSRAM config size %u too large\r\n", cfgSz);
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(Ctx->CfgBuf, cfgSz);
    for (index = 1; index < pnum; index++) {
        dstOff = (parts[index].SrAmAddr & ~3U) - dsramBase;
        RtlCopyMemory(Ctx->CfgBuf + dstOff, Data + parts[index].FwAddr, parts[index].WriteSize);
    }

    if (Verbose) {
        HimaxLog(Ctx,
                 "FW parts=%u ISRAM=0x%08x/%u DSRAM=0x%08x/%u table=0x%08x\r\n",
                 pnum, parts[0].SrAmAddr, parts[0].WriteSize,
                 dsramBase, cfgSz, tableAddr);
    }

    status = HimaxRegWriteU32(Ctx, HX_REG_SYSTEM_RESET, HX_VAL_SYSTEM_RESET);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = HimaxSenseOff(Ctx, FALSE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    crcHw = 0xFFFFFFFFU;
    for (retry = 0; retry < 3U; retry++) {
        status = HimaxRegWrite(Ctx, parts[0].SrAmAddr, Data + parts[0].FwAddr,
                               parts[0].WriteSize);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        status = HimaxHwCrc(Ctx, parts[0].SrAmAddr, parts[0].WriteSize, &crcHw);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        if (crcHw == 0U) {
            break;
        }
        if (Verbose) {
            HimaxLog(Ctx, "ISRAM CRC mismatch 0x%08x (retry %u)\r\n", crcHw, (UINT32)(retry + 1U));
        }
    }
    if (crcHw != 0U) {
        HimaxLog(Ctx, "ISRAM CRC failed: 0x%08x\r\n", crcHw);
        return STATUS_DEVICE_DATA_ERROR;
    }

    cfgCrcSw = HimaxCalcCrc(Ctx->CfgBuf, cfgSz);
    crcHw = 0xFFFFFFFFU;
    for (retry = 0; retry < 3U; retry++) {
        status = HimaxRegWrite(Ctx, dsramBase, Ctx->CfgBuf, cfgSz);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        status = HimaxHwCrc(Ctx, dsramBase, cfgSz, &crcHw);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        if (crcHw == cfgCrcSw) {
            break;
        }
        if (Verbose) {
            HimaxLog(Ctx, "DSRAM CRC mismatch hw=0x%08x sw=0x%08x (retry %u)\r\n",
                     crcHw, cfgCrcSw, (UINT32)(retry + 1U));
        }
    }
    if (crcHw != cfgCrcSw) {
        HimaxLog(Ctx, "DSRAM CRC failed hw=0x%08x sw=0x%08x\r\n", crcHw, cfgCrcSw);
        return STATUS_DEVICE_DATA_ERROR;
    }

    if (Verbose) {
        HimaxLog(Ctx, "SRAM CRC ok (cfg sw=0x%08x)\r\n", cfgCrcSw);
    }

    status = HimaxRegWriteU32(Ctx, HX_REG_FLASH_RELOAD, HX_VAL_DIS_FLASH_RELOAD);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = HimaxRegWriteU32(Ctx, HX_REG_RAW_OUT_SEL, 0);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    val = 0xFFFFFFFFU;
    for (retry = 0; retry < HX_REG_RETRY_TIMES; retry++) {
        status = HimaxRegWriteU32(Ctx, HX_REG_SORTING_MODE, 0);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        KeStallExecutionProcessor(1000U);
        status = HimaxRegReadU32(Ctx, HX_REG_SORTING_MODE, &val);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        if ((val & 0xFFFFU) == 0U) {
            break;
        }
    }
    if ((val & 0xFFFFU) != 0U) {
        HimaxLog(Ctx, "failed to clear sorting mode (0x%08x)\r\n", val);
        return STATUS_DEVICE_DATA_ERROR;
    }

    status = HimaxRegWriteU32(Ctx, HX_REG_SET_FRAME, 1);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = HimaxRegWriteU32(Ctx, HX_REG_2ND_FLASH_RELOAD, 0);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = HimaxRegWriteU32(Ctx, HX_REG_HAND_BLADE, HX_VAL_HAND_BLADE_EN);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = HimaxInterfaceOn(Ctx);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = HimaxRegWriteU32(Ctx, HX_REG_CTRL_FW_ISR, 0);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    KeStallExecutionProcessor(100U);

    HimaxPinReset(Ctx);

    status = HimaxReloadToActive(Ctx);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    val = 0;
    for (retry = 0; retry < 30U; retry++) {
        status = HimaxRegReadU32(Ctx, HX_REG_2ND_FLASH_RELOAD, &val);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        if (val == HX_VAL_RELOAD_DONE) {
            break;
        }
        KeStallExecutionProcessor(5000U);
    }
    if (val != HX_VAL_RELOAD_DONE) {
        HimaxLog(Ctx, "FW reload done marker not set (0x%08x)\r\n", val);
    }

    fwVer = 0;
    fwCfg = 0;
    fwVendor = 0;
    (VOID)HimaxRegReadU32(Ctx, HX_REG_FW_VER, &fwVer);
    (VOID)HimaxRegReadU32(Ctx, HX_REG_FW_CFG, &fwCfg);
    (VOID)HimaxRegReadU32(Ctx, HX_REG_FW_VENDOR, &fwVendor);

    HimaxLog(Ctx,
             "FW loaded: ver=0x%08x (panel=0x%02x fw=0x%04x) cfg=0x%08x (0x%04x) vendor=0x%08x (0x%04x)\r\n",
             fwVer,
             fwVer & 0xFFU,
             (((fwVer >> 8) & 0xFFU) << 8) | ((fwVer >> 16) & 0xFFU),
             fwCfg,
             (((fwCfg >> 16) & 0xFFU) << 8) | ((fwCfg >> 24) & 0xFFU),
             fwVendor,
             (((fwVendor >> 16) & 0xFFU) << 8) | ((fwVendor >> 24) & 0xFFU));
    HimaxFlushLog(Ctx);

    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* HID reports and event stack polling                                */
/* ------------------------------------------------------------------ */

static VOID HimaxSubmitReport(PDEVICE_CONTEXT Ctx)
{
    HIMAX_TOUCH_REPORT report;
    HID_XFER_PACKET packet;
    NTSTATUS status;
    SIZE_T index;
    UINT8 count = 0;

    if (Ctx->VhfHandle == NULL) {
        return;
    }

    RtlZeroMemory(&report, sizeof(report));
    report.ReportId = REPORT_ID_TOUCH;
    for (index = 0; index < HIMAX_MAX_CONTACTS; index++) {
        report.Fingers[index].ContactId = (UCHAR)index;
        if (Ctx->CurActive[index]) {
            report.Fingers[index].TipSwitch = HIMAX_FINGER_TIP_CONFIDENCE;
            report.Fingers[index].X = Ctx->CurX[index];
            report.Fingers[index].Y = Ctx->CurY[index];
            count++;
        }
    }
    Ctx->ScanTime = (USHORT)(Ctx->ScanTime + 100U);
    report.ScanTime = Ctx->ScanTime;
    report.ContactCount = count;

    packet.reportBuffer = (PUCHAR)&report;
    packet.reportBufferLen = sizeof(report);
    packet.reportId = REPORT_ID_TOUCH;

    status = VhfReadReportSubmit(Ctx->VhfHandle, &packet);
    if (NT_SUCCESS(status)) {
        Ctx->SubmitOk++;
    } else {
        Ctx->SubmitFail++;
        if ((Ctx->SubmitFail % 100U) == 1U) {
            HimaxLog(Ctx, "VhfReadReportSubmit failed: 0x%08x (count=%u)\r\n",
                     status, Ctx->SubmitFail);
        }
    }
}

static VOID HimaxReleaseAllTouches(PDEVICE_CONTEXT Ctx)
{
    BOOLEAN any = FALSE;
    SIZE_T index;

    for (index = 0; index < HIMAX_MAX_CONTACTS; index++) {
        if (Ctx->CurActive[index]) {
            any = TRUE;
        }
        Ctx->CurActive[index] = FALSE;
        Ctx->CurX[index] = 0;
        Ctx->CurY[index] = 0;
    }
    if (any) {
        HimaxSubmitReport(Ctx);
        Ctx->TouchLogCount++;
        HimaxLog(Ctx, "touch release\r\n");
    }
}

static VOID HimaxPollEvents(PDEVICE_CONTEXT Ctx)
{
    NTSTATUS status;
    UINT8 buf[HX_EVENT_READ_LEN];
    UINT8 drain[HX_EVENT_DRAIN_LEN - HX_EVENT_READ_LEN];
    SIZE_T index;
    SIZE_T sum;
    SIZE_T zeroCount;
    UINT8 rawDataSel;
    UINT8 numPoints;
    BOOLEAN newActive[HIMAX_MAX_CONTACTS];
    USHORT newX[HIMAX_MAX_CONTACTS];
    USHORT newY[HIMAX_MAX_CONTACTS];
    BOOLEAN changed = FALSE;
    BOOLEAN hadActive = FALSE;
    UINT8 count = 0;

    status = HimaxBusRead(Ctx, HX_AHB_ADDR_EVENT_STACK, buf, sizeof(buf));
    if (!NT_SUCCESS(status)) {
        Ctx->EventErrors++;
        if ((Ctx->EventErrors % 100U) == 1U) {
            HimaxLog(Ctx, "event stack read failed: 0x%08x (count=%u)\r\n",
                     status, Ctx->EventErrors);
        }
        return;
    }

    sum = 0;
    zeroCount = 0;
    for (index = 0; index < HX_EVENT_BASE_LEN; index++) {
        sum += buf[index];
        if (buf[index] == 0U) {
            zeroCount++;
        }
    }

    if (((sum & 0xFFU) != 0U) || (zeroCount == HX_EVENT_BASE_LEN)) {
        if (HimaxBufAllEq(buf, HX_EVENT_BASE_LEN, 0xEDU)) {
            HimaxLog(Ctx, "ED event: reload_to_active\r\n");
            (VOID)HimaxReloadToActive(Ctx);
        } else if (HimaxBufAllEq(buf, HX_EVENT_BASE_LEN, 0xEBU) ||
                   HimaxBufAllEq(buf, HX_EVENT_BASE_LEN, 0xECU) ||
                   HimaxBufAllEq(buf, HX_EVENT_BASE_LEN, 0xEEU)) {
            HimaxLog(Ctx, "exception event 0x%02x: re-downloading FW\r\n", buf[0]);
            if (Ctx->FwData != NULL) {
                status = HimaxDownloadFw(Ctx, Ctx->FwData, Ctx->FwSize, FALSE);
                if (!NT_SUCCESS(status)) {
                    HimaxLog(Ctx, "FW redownload failed: 0x%08x\r\n", status);
                    Ctx->Ready = FALSE;
                }
            }
            HimaxReleaseAllTouches(Ctx);
        }
        return;
    }

    rawDataSel = (UINT8)((buf[HX_EVENT_POINT_CNT_OFF] >> 4) & 0x0FU);
    if (rawDataSel != 0x0FU && rawDataSel != 0x00U) {
        (VOID)HimaxBusRead(Ctx, HX_AHB_ADDR_EVENT_STACK, drain, sizeof(drain));
        return;
    }

    numPoints = (buf[HX_EVENT_POINT_CNT_OFF] == 0xFFU) ?
                0U : (UINT8)(buf[HX_EVENT_POINT_CNT_OFF] & 0x0FU);

    RtlZeroMemory(newActive, sizeof(newActive));
    RtlZeroMemory(newX, sizeof(newX));
    RtlZeroMemory(newY, sizeof(newY));

    if (numPoints > 0U) {
        for (index = 0; index < HIMAX_MAX_CONTACTS && count < numPoints; index++) {
            USHORT x = HimaxBe16(&buf[index * 4U]);
            USHORT y = HimaxBe16(&buf[index * 4U + 2U]);
            if (x == HX_INVALID_COORD || y == HX_INVALID_COORD ||
                x >= HIMAX_PANEL_MAX_X || y >= HIMAX_PANEL_MAX_Y) {
                continue;
            }
            newActive[index] = TRUE;
            newX[index] = x;
            newY[index] = y;
            count++;
        }
    }

    for (index = 0; index < HIMAX_MAX_CONTACTS; index++) {
        if (Ctx->CurActive[index]) {
            hadActive = TRUE;
            break;
        }
    }

    /* Start logging raw frames afresh for each new gesture. */
    if (count > 0U && !hadActive) {
        Ctx->RawLogCount = 0U;
        Ctx->TouchLogCount = 0U;
    }

    {
        BOOLEAN touching = (count > 0U) || hadActive;
        if (touching && Ctx->RawLogCount < 350U) {
        char hex[2U * HX_EVENT_BASE_LEN + 1U];
        static const char digits[] = "0123456789abcdef";
        SIZE_T h;
        for (h = 0; h < HX_EVENT_BASE_LEN; h++) {
            hex[h * 2U] = digits[(buf[h] >> 4) & 0x0FU];
            hex[h * 2U + 1U] = digits[buf[h] & 0x0FU];
        }
        hex[HX_EVENT_BASE_LEN * 2U] = '\0';
        Ctx->RawLogCount++;
        HimaxLog(Ctx, "raw np=%u b52=0x%02x sum=0x%02x hex=%s\r\n",
                 (UINT32)numPoints, (UINT32)buf[HX_EVENT_POINT_CNT_OFF],
                 (UINT32)(sum & 0xFFU), hex);
        }
    }

    for (index = 0; index < HIMAX_MAX_CONTACTS; index++) {
        if (newActive[index] != Ctx->CurActive[index] ||
            (newActive[index] &&
             (newX[index] != Ctx->CurX[index] || newY[index] != Ctx->CurY[index]))) {
            changed = TRUE;
            break;
        }
    }
    if (!changed && count == 0U) {
        return;
    }

    for (index = 0; index < HIMAX_MAX_CONTACTS; index++) {
        Ctx->CurActive[index] = newActive[index];
        Ctx->CurX[index] = newX[index];
        Ctx->CurY[index] = newY[index];
    }

    /*
     * Submit a report on every poll while any contact is active, even when
     * nothing changed. Windows touch requires a continuous stationary
     * report stream (and advancing Scan Time) for press-and-hold detection.
     */
    Ctx->TouchReports++;
    HimaxSubmitReport(Ctx);

    if (changed && Ctx->TouchLogCount < 200U) {
        char line[160];
        size_t len = 0;
        int n;

        Ctx->TouchLogCount++;
        n = RtlStringCbPrintfA(line, sizeof(line), "touch n=%u",
                               (UINT32)count);
        if (NT_SUCCESS(n)) {
            len = HimaxStrLenA(line);
        }
        for (index = 0; index < HIMAX_MAX_CONTACTS && len + 16U < sizeof(line); index++) {
            if (newActive[index]) {
                n = RtlStringCbPrintfA(line + len, sizeof(line) - len,
                                       " [%u]=%u,%u", (UINT32)index,
                                       newX[index], newY[index]);
                if (NT_SUCCESS(n)) {
                    len += HimaxStrLenA(line + len);
                } else {
                    break;
                }
            }
        }
        HimaxLog(Ctx, "%s\r\n", line);
    }
}

/* ------------------------------------------------------------------ */
/* VHF callbacks                                                      */
/* ------------------------------------------------------------------ */

static VOID EvtVhfGetFeature(
    _In_ PVOID VhfClientContext,
    _In_ VHFOPERATIONHANDLE VhfOperationHandle,
    _In_opt_ PVOID VhfOperationContext,
    _In_ PHID_XFER_PACKET HidTransferPacket)
{
    PDEVICE_CONTEXT ctx = (PDEVICE_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (ctx == NULL || HidTransferPacket == NULL ||
        HidTransferPacket->reportBuffer == NULL ||
        HidTransferPacket->reportBufferLen == 0) {
        status = STATUS_INVALID_PARAMETER;
        goto Complete;
    }

    InterlockedIncrement(&ctx->GetFeatureCount);

    {
        UCHAR *buffer = HidTransferPacket->reportBuffer;
        ULONG len = HidTransferPacket->reportBufferLen;
        UCHAR id = HidTransferPacket->reportId;

        if (id == 0U) {
            id = buffer[0];
        }
        RtlZeroMemory(buffer, len);
        buffer[0] = id;
        if (id == REPORT_ID_MAX_CONTACTS) {
            if (len >= 2) {
                buffer[1] = (UCHAR)HIMAX_MAX_CONTACTS;
            } else {
                status = STATUS_BUFFER_TOO_SMALL;
            }
        }
    }

Complete:
    if (VhfOperationHandle != NULL) {
        VhfAsyncOperationComplete(VhfOperationHandle, status);
    }
}

static VOID EvtVhfSetFeature(
    _In_ PVOID VhfClientContext,
    _In_ VHFOPERATIONHANDLE VhfOperationHandle,
    _In_opt_ PVOID VhfOperationContext,
    _In_ PHID_XFER_PACKET HidTransferPacket)
{
    PDEVICE_CONTEXT ctx = (PDEVICE_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (ctx == NULL || HidTransferPacket == NULL) {
        status = STATUS_INVALID_PARAMETER;
        goto Complete;
    }

    InterlockedIncrement(&ctx->SetFeatureCount);
    InterlockedExchange(&ctx->SetFeatureLastId, HidTransferPacket->reportId);
    InterlockedExchange(&ctx->SetFeatureLastLen, (LONG)HidTransferPacket->reportBufferLen);

Complete:
    if (VhfOperationHandle != NULL) {
        VhfAsyncOperationComplete(VhfOperationHandle, status);
    }
}

static VOID EvtVhfCleanup(_In_ PVOID VhfClientContext)
{
    PDEVICE_CONTEXT ctx = (PDEVICE_CONTEXT)VhfClientContext;
    if (ctx != NULL) {
        InterlockedIncrement(&ctx->VhfCleanupCount);
    }
}

/* ------------------------------------------------------------------ */
/* Polling thread                                                     */
/* ------------------------------------------------------------------ */

static NTSTATUS HimaxBringup(PDEVICE_CONTEXT Ctx, BOOLEAN Initial, BOOLEAN Verbose)
{
    NTSTATUS status;

    status = HimaxDetect(Ctx, Verbose);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (Ctx->FwData == NULL || Ctx->FwSize == 0U) {
        HimaxLog(Ctx, "no firmware image embedded\r\n");
        return STATUS_NOT_FOUND;
    }

    status = HimaxDownloadFw(Ctx, Ctx->FwData, Ctx->FwSize, Verbose || Initial);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    Ctx->Ready = TRUE;
    HimaxLog(Ctx, "HX83102E firmware ready (attempts=%u) VHF started\r\n",
             Ctx->BringupAttempts);
    return STATUS_SUCCESS;
}

static VOID HimaxPollThread(PVOID Context)
{
    PDEVICE_CONTEXT ctx = (PDEVICE_CONTEXT)Context;
    LARGE_INTEGER timeout;
    NTSTATUS status;

    timeout.QuadPart = -10000LL * (LONGLONG)HIMAX_POLL_PERIOD_MS;

    HimaxLog(ctx, "poll thread started (build %s)\r\n", HIMAX_BUILD_ID);

    for (;;) {
        if (InterlockedCompareExchange(&ctx->StopRequest, 0, 0) != 0) {
            break;
        }

        if (!ctx->Ready) {
            if ((ctx->Tick % 300U) == 0U) {
                BOOLEAN verbose;
                ctx->BringupAttempts++;
                verbose = (ctx->BringupAttempts <= 3U);
                if (verbose || (ctx->BringupAttempts % 10U) == 0U) {
                    HimaxLog(ctx, "bringup attempt %u\r\n", ctx->BringupAttempts);
                }
                status = HimaxBringup(ctx, (BOOLEAN)(ctx->BringupAttempts == 1U), verbose);
                if (!NT_SUCCESS(status)) {
                    if (verbose || (ctx->BringupAttempts % 10U) == 0U) {
                        HimaxLog(ctx, "bringup failed: 0x%08x (spi_timeouts=%u)\r\n",
                                 status, ctx->SpiTimeouts);
                    }
                } else {
                    HimaxFlushLog(ctx);
                }
            }
        } else {
            HimaxPollEvents(ctx);
        }

        if (ctx->LogDirty && (ctx->Tick % 20U) == 0U) {
            HimaxFlushLog(ctx);
        }
        ctx->Tick++;

        if (InterlockedCompareExchange(&ctx->StopRequest, 0, 0) != 0) {
            break;
        }
        KeWaitForSingleObject(&ctx->StopEvent, Executive, KernelMode, FALSE, &timeout);
    }

    HimaxLog(ctx, "poll thread exit (tick=%u submit_ok=%u submit_fail=%u touch=%u)\r\n",
             ctx->Tick, ctx->SubmitOk, ctx->SubmitFail, ctx->TouchReports);
    HimaxFlushLog(ctx);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ------------------------------------------------------------------ */
/* Device lifecycle                                                   */
/* ------------------------------------------------------------------ */

static NTSTATUS HimaxMapResources(PDEVICE_CONTEXT Ctx)
{
    PHYSICAL_ADDRESS pa;

    pa.QuadPart = HIMAX_SPI2_BASE;
    Ctx->SpiBase = (PUCHAR)MmMapIoSpaceEx(pa, 0x1000U, PAGE_READWRITE | PAGE_NOCACHE);
    if (Ctx->SpiBase == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    pa.QuadPart = HIMAX_AP_APB_BASE;
    Ctx->ApApbBase = (PUCHAR)MmMapIoSpaceEx(pa, HIMAX_AP_APB_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (Ctx->ApApbBase == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    pa.QuadPart = HIMAX_AP_CLK_BASE;
    Ctx->ApClkBase = (PUCHAR)MmMapIoSpaceEx(pa, 0x1000U, PAGE_READWRITE | PAGE_NOCACHE);
    if (Ctx->ApClkBase == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    pa.QuadPart = HIMAX_AP_GPIO_BASE;
    Ctx->GpioBase = (PUCHAR)MmMapIoSpaceEx(pa, 0x1000U, PAGE_READWRITE | PAGE_NOCACHE);
    if (Ctx->GpioBase == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Ctx->Mapped = TRUE;
    return STATUS_SUCCESS;
}

static VOID HimaxUnmapResources(PDEVICE_CONTEXT Ctx)
{
    if (Ctx->SpiBase != NULL) {
        MmUnmapIoSpace(Ctx->SpiBase, 0x1000U);
        Ctx->SpiBase = NULL;
    }
    if (Ctx->ApApbBase != NULL) {
        MmUnmapIoSpace(Ctx->ApApbBase, HIMAX_AP_APB_SIZE);
        Ctx->ApApbBase = NULL;
    }
    if (Ctx->ApClkBase != NULL) {
        MmUnmapIoSpace(Ctx->ApClkBase, 0x1000U);
        Ctx->ApClkBase = NULL;
    }
    if (Ctx->GpioBase != NULL) {
        MmUnmapIoSpace(Ctx->GpioBase, 0x1000U);
        Ctx->GpioBase = NULL;
    }
    Ctx->Mapped = FALSE;
}

static NTSTATUS HimaxCreateVhf(PDEVICE_CONTEXT Ctx)
{
    VHF_CONFIG vhfConfig;
    NTSTATUS status;

    VHF_CONFIG_INIT(&vhfConfig,
                    WdfDeviceWdmGetDeviceObject(Ctx->Device),
                    sizeof(g_HimaxTouchReportDescriptor),
                    (PUCHAR)g_HimaxTouchReportDescriptor);
    vhfConfig.VhfClientContext = Ctx;
    vhfConfig.VendorID = 0x1F3A;
    vhfConfig.ProductID = 0x8310;
    vhfConfig.VersionNumber = 0x0100;
    vhfConfig.ContainerID = g_HimaxContainerId;
    vhfConfig.EvtVhfAsyncOperationGetFeature = EvtVhfGetFeature;
    vhfConfig.EvtVhfAsyncOperationSetFeature = EvtVhfSetFeature;
    vhfConfig.EvtVhfCleanup = EvtVhfCleanup;

    status = VhfCreate(&vhfConfig, &Ctx->VhfHandle);
    if (!NT_SUCCESS(status)) {
        HimaxLog(Ctx, "VhfCreate failed: 0x%08x\r\n", status);
        Ctx->VhfHandle = NULL;
        return status;
    }

    status = VhfStart(Ctx->VhfHandle);
    if (!NT_SUCCESS(status)) {
        HimaxLog(Ctx, "VhfStart failed: 0x%08x\r\n", status);
        VhfDelete(Ctx->VhfHandle, TRUE);
        Ctx->VhfHandle = NULL;
        return status;
    }

    HimaxLog(Ctx, "VHF virtual HID device started\r\n");
    return STATUS_SUCCESS;
}

static NTSTATUS HimaxPrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesRaw, WDFCMRESLIST ResourcesTranslated)
{
    PDEVICE_CONTEXT ctx = Gta8HimaxGetContext(Device);
    NTSTATUS status;
    ULONG clkBefore, clkAfter, apApbEb;
    HANDLE threadHandle = NULL;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    HimaxLog(ctx, "prepare hardware\r\n");

    status = HimaxMapResources(ctx);
    if (!NT_SUCCESS(status)) {
        HimaxLog(ctx, "map resources failed: 0x%08x\r\n", status);
        return status;
    }

    /* Ungate SPI2 on AP_APB (write-only set alias), select 13 MHz clock. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(ctx->ApApbBase + HIMAX_AP_APB_GATE_SET),
                         HIMAX_SPI2_GATE_BIT);
    clkBefore = READ_REGISTER_ULONG((volatile ULONG *)(ctx->ApClkBase + HIMAX_AP_SPI2_CLK_REG));
    WRITE_REGISTER_ULONG((volatile ULONG *)(ctx->ApClkBase + HIMAX_AP_SPI2_CLK_REG),
                         (clkBefore & ~(HIMAX_AP_CLK_MUX_MASK | HIMAX_AP_CLK_DIV_MASK)) |
                         (1U << HIMAX_AP_CLK_DIV_SHIFT));
    clkAfter = READ_REGISTER_ULONG((volatile ULONG *)(ctx->ApClkBase + HIMAX_AP_SPI2_CLK_REG));
    apApbEb = READ_REGISTER_ULONG((volatile ULONG *)ctx->ApApbBase);

    HimaxLog(ctx, "ap_spi2_clk before=0x%08x after=0x%08x ap_apb_eb=0x%08x\r\n",
             clkBefore, clkAfter, apApbEb);
    HimaxLog(ctx, "spi2 initial: CTL0=0x%08x CLKD=0x%08x CTL1=0x%08x CTL7=0x%08x\r\n",
             SpiRd32(ctx, SPRD_SPI_CTL0), SpiRd32(ctx, SPRD_SPI_CLKD),
             SpiRd32(ctx, SPRD_SPI_CTL1), SpiRd32(ctx, SPRD_SPI_CTL7));

    /* reset GPIO145 as output, deasserted (physical high) */
    HimaxGpioDirectionOutput(ctx, TRUE);
    HimaxLog(ctx, "reset GPIO145 configured (deasserted)\r\n");

    if (ctx->CfgBuf == NULL) {
        ctx->CfgBuf = (UINT8 *)ExAllocatePool2(POOL_FLAG_NON_PAGED, HX_DSRAM_MAX_SZ, 'xHiG');
        if (ctx->CfgBuf == NULL) {
            HimaxLog(ctx, "CfgBuf allocation failed\r\n");
            HimaxUnmapResources(ctx);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        ctx->CfgCapacity = HX_DSRAM_MAX_SZ;
    }
    ctx->FwData = g_HimaxFwImage;
    ctx->FwSize = g_HimaxFwImageSize;
    HimaxLog(ctx, "embedded firmware: %u bytes\r\n", (UINT32)ctx->FwSize);

    status = HimaxCreateVhf(ctx);
    if (!NT_SUCCESS(status)) {
        HimaxUnmapResources(ctx);
        return status;
    }

    KeInitializeEvent(&ctx->StopEvent, NotificationEvent, FALSE);
    InterlockedExchange(&ctx->StopRequest, 0);
    ctx->Ready = FALSE;
    ctx->Tick = 0;
    ctx->BringupAttempts = 0;

    status = PsCreateSystemThread(&threadHandle,
                                  THREAD_ALL_ACCESS,
                                  NULL, NULL, NULL,
                                  HimaxPollThread,
                                  ctx);
    if (!NT_SUCCESS(status)) {
        HimaxLog(ctx, "PsCreateSystemThread failed: 0x%08x\r\n", status);
        VhfDelete(ctx->VhfHandle, TRUE);
        ctx->VhfHandle = NULL;
        HimaxUnmapResources(ctx);
        return status;
    }

    status = ObReferenceObjectByHandle(threadHandle, THREAD_ALL_ACCESS,
                                       *PsThreadType, KernelMode,
                                       (PVOID *)&ctx->ThreadObj, NULL);
    ZwClose(threadHandle);
    if (!NT_SUCCESS(status)) {
        HimaxLog(ctx, "ObReferenceObjectByHandle failed: 0x%08x\r\n", status);
        ctx->ThreadObj = NULL;
        InterlockedExchange(&ctx->StopRequest, 1);
        KeSetEvent(&ctx->StopEvent, IO_NO_INCREMENT, FALSE);
        VhfDelete(ctx->VhfHandle, TRUE);
        ctx->VhfHandle = NULL;
        HimaxUnmapResources(ctx);
        return status;
    }
    ctx->ThreadStarted = TRUE;

    return STATUS_SUCCESS;
}

static NTSTATUS HimaxReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    PDEVICE_CONTEXT ctx = Gta8HimaxGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    InterlockedExchange(&ctx->StopRequest, 1);
    KeSetEvent(&ctx->StopEvent, IO_NO_INCREMENT, FALSE);

    if (ctx->ThreadObj != NULL) {
        KeWaitForSingleObject(ctx->ThreadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(ctx->ThreadObj);
        ctx->ThreadObj = NULL;
    }
    ctx->ThreadStarted = FALSE;

    if (ctx->VhfHandle != NULL) {
        VhfDelete(ctx->VhfHandle, TRUE);
        ctx->VhfHandle = NULL;
    }

    HimaxLog(ctx, "release hardware (spi_timeouts=%u submit_ok=%u submit_fail=%u touch=%u getfeat=%u setfeat=%u cleanup=%u)\r\n",
             ctx->SpiTimeouts, ctx->SubmitOk, ctx->SubmitFail, ctx->TouchReports,
             (UINT32)ctx->GetFeatureCount, (UINT32)ctx->SetFeatureCount,
             (UINT32)ctx->VhfCleanupCount);
    HimaxFlushLog(ctx);

    HimaxUnmapResources(ctx);
    return STATUS_SUCCESS;
}

static VOID HimaxDeviceCleanup(WDFOBJECT Device)
{
    PDEVICE_CONTEXT ctx = Gta8HimaxGetContext((WDFDEVICE)Device);

    if (ctx->VhfHandle != NULL) {
        VhfDelete(ctx->VhfHandle, TRUE);
        ctx->VhfHandle = NULL;
    }
    if (ctx->CfgBuf != NULL) {
        ExFreePoolWithTag(ctx->CfgBuf, 'xHiG');
        ctx->CfgBuf = NULL;
    }
    if (ctx->LogBuf != NULL) {
        ExFreePoolWithTag(ctx->LogBuf, 'gHiG');
        ctx->LogBuf = NULL;
    }
}

static NTSTATUS HimaxEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_OBJECT_ATTRIBUTES deviceAttributes;
    WDF_PNPPOWER_EVENT_CALLBACKS pnpPowerCallbacks;
    WDFDEVICE device;
    PDEVICE_CONTEXT ctx;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpPowerCallbacks);
    pnpPowerCallbacks.EvtDevicePrepareHardware = HimaxPrepareHardware;
    pnpPowerCallbacks.EvtDeviceReleaseHardware = HimaxReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpPowerCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&deviceAttributes, DEVICE_CONTEXT);
    deviceAttributes.EvtCleanupCallback = HimaxDeviceCleanup;

    status = WdfDeviceCreate(&DeviceInit, &deviceAttributes, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = Gta8HimaxGetContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;
    ctx->LogBuf = (CHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, HIMAX_LOG_BUF_SIZE, 'gHiG');
    KeInitializeEvent(&ctx->StopEvent, NotificationEvent, FALSE);

    if (ctx->LogBuf != NULL) {
        HimaxLog(ctx, "GTA8 Himax HX83102E touch driver %s loaded\r\n", HIMAX_BUILD_ID);
        HimaxFlushLog(ctx);
    }

    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS status;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    WDF_DRIVER_CONFIG_INIT(&config, HimaxEvtDeviceAdd);
    status = WdfDriverCreate(DriverObject, RegistryPath,
                             WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        DbgPrint("gta8himax: WdfDriverCreate failed 0x%08x\n", status);
    }
    return status;
}
