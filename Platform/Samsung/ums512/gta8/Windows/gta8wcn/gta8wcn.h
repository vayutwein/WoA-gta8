/*
 * gta8wcn.h - Unisoc UWE5622 (SC2355 Marlin3-Lite) SDIO bring-up driver
 * for the Galaxy Tab A8 (SM-X200, Unisoc UMS512/T618).
 *
 * Function driver (KMDF 1.33, Class System) on the SDIO card PDO that
 * sdbus.sys enumerates under the gta8sdio SDIO1 miniport; a WDM lower
 * filter (gta8wcnflt.sys) sits between it and the PDO to refuse the two
 * sdport interfaces whose dereference frees the wrong pool address.
 */

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <ntddsd.h>

#define GTA8_POOL_TAG 'w8tG'

#define GTA8_LOG(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "gta8wcn: " fmt "\n", __VA_ARGS__)

#define GTA8_BLOCK_SIZE        840u
#define GTA8_FW_MAX            (10u * 1024u * 1024u)
#define GTA8_FW_LIMIT          0x000E73B0u
#define GTA8_FW_ADDR           0x40500000u
#define GTA8_SYNC_ADDR         0x405E73B0u

#define GTA8_IOBUF_SIZE        (112u * 1024u)
#define GTA8_IOBUF_ALIGN       512u
#define GTA8_RX_MAX            (GTA8_BLOCK_SIZE * 128u)     /* 107520 */

#define GTA8_DEFAULT_FW_DIR    L"\\SystemRoot\\System32\\drivers\\gcn"
#define GTA8_DEFAULT_FW_FILE   L"wcnmodem.bin"

#define GTA8_DEFAULT_SDIOCFG   0x00080811u

/* MEM_PD (stock Samsung wcnmodem.bin): fn0 AON registers and CP2 memory map. */
#define GTA8_FN0_AP_INT_CP0    0x1B0u
#define GTA8_FN0_PUB_INT_EN0   0x1C0u
#define GTA8_FN0_PUB_INT_CLR0  0x1D0u
#define GTA8_FN0_PUB_INT_STS0  0x1F0u
#define GTA8_CP_BASE           0x40400000u
#define GTA8_SPINLOCK_ADDR     0x40850800u
#define GTA8_SPINLOCK_TOKEN    0x55AA10C5u
#define GTA8_CGG1_ADDR         0x4083C10Cu
#define GTA8_CGG2_ADDR         0x4083C110u
#define GTA8_WIFI_IRAM_MASK    0x0000FC00u
#define GTA8_WIFI_DRAM_MASK    0x00000080u
#define GTA8_BT_DRAM_MASK      0x00000C00u
#define GTA8_MEM_MAX_SIZE      0x00400000u

typedef struct _GTA8_DEVICE_CONTEXT {
    WDFDEVICE Device;
    WDFWORKITEM BringUp;

    SDBUS_INTERFACE_STANDARD Sd;
    BOOLEAN SdOpen;
    UCHAR Function;                     /* SDP_FUNCTION_NUMBER, 0xFF if unknown */
    volatile LONG Gone;                 /* surprise removed */
    volatile LONG Stopping;

    ULONG Stage;
    ULONG ClockKhz;                     /* 0 = leave the bus clock alone */
    ULONG WordWidth;                    /* 0 = leave the data bus width alone */
    ULONG SdioConfig;                   /* config word written to sync+0x1C */
    ULONG FwLimit;                      /* bytes of the firmware file to write */
    ULONG Verify;                       /* 0/1 sampled firmware read-back */
    ULONG BlockSize;                    /* F1 block size (840) */

    PUCHAR IoBuf;                       /* non-paged, 512-byte aligned */
    PUCHAR IoBufRaw;                    /* allocation to free */
    SIZE_T IoBufSize;

    ULONG Cmd52;
    ULONG Cmd53;
    ULONG Cmd52Errors;
    ULONG Cmd53Errors;
    NTSTATUS LastSdStatus;
    ULONG LastSdArg;
    ULONG LastR5Flags;
    LONG StepSeq;
    PKTHREAD FlushThread;               /* work item thread; flushes breadcrumbs */

    NTSTATUS SdOpenStatus;
    NTSTATUS FunctionStatus;
    ULONG FunctionType;
    ULONG MediaState;
    USHORT BusDriverVersion;
    UCHAR BusWidth;
    ULONG BusClock;
    NTSTATUS BusClockStatus;
    ULONG BusClockAfter;
    USHORT HostBlockLength;
    USHORT FunctionBlockLength;
    NTSTATUS SetBlockLengthStatus;
    USHORT FunctionBlockLengthAfter;
    USHORT Fn0BlockLength;
    USHORT F1BlockRegAfter;
    ULONG DtReadFallbacks;

    ULONG ChipId;
    ULONG ChipIdReg;
    ULONG ChipIdM3e;
    ULONG ChipIdM3l;
    ULONG ChipIdFound;
    UCHAR Cccr[0x20];
    UCHAR F1Ready;
    ULONG F1BlockReg;

    NTSTATUS FileStatus;
    ULONG FileSize;
    ULONG FwLimitUsed;
    ULONG FwFileMagic;
    ULONG FwChunks;
    ULONG FwUploaded;
    ULONG FwWriteErrors;
    ULONG FwVerifyChecks;
    ULONG FwVerifyErrors;
    ULONG FwVerifyAddr;
    ULONG CpResetBefore;
    ULONG CpResetAfter;

    ULONG ConfigWritten;
    ULONG Sync0First;
    ULONG Sync0Last;
    ULONG Sync0Tries;
    ULONG Sync2Tries;
    ULONG SyncStateLast;
    ULONG SyncBlockReads;
    ULONG BindCount;
    ULONG SyncFinalWord;
    UCHAR SyncFinal[80];

    /* MEM_PD save stage (stock firmware raises PUB_INT_STS0.mem_save_bin) */
    ULONG MemPd;
    ULONG PubIntEnBefore;
    ULONG PubIntEnAfter;
    ULONG PubIntEnStatus;
    ULONG MemPdWaitTries;
    ULONG MemPdSts0;
    ULONG MemPdPresent;
    ULONG MemPdClrStatus;
    ULONG MemPdFallback;
    ULONG MemPdBtStart;
    ULONG MemPdBtEnd;
    ULONG MemPdWifiStart;
    ULONG MemPdWifiEnd;
    ULONG MemPdBtSize;
    ULONG MemPdWifiSize;
    ULONG MemPdWifiReadStatus;
    ULONG MemPdBtReadStatus;
    ULONG MemPdWifiReadBytes;
    ULONG MemPdBtReadBytes;
    ULONG MemPdWifiSum;
    ULONG MemPdBtSum;
    ULONG MemPdAllocStatus;
    ULONG MemPdSpinBefore;
    ULONG MemPdSpinTries;
    ULONG MemPdSpinHeld;
    ULONG MemPdSpinUnlock;
    ULONG MemPdCgg1Before;
    ULONG MemPdCgg1After;
    ULONG MemPdCgg2Before;
    ULONG MemPdCgg2After;
    ULONG MemPdSaveIntStatus;
    PUCHAR WifiMem;
    PUCHAR BtMem;
    ULONG WifiMemSize;
    ULONG BtMemSize;
    UCHAR WifiHead[32];
    UCHAR BtHead[32];

    /* MEM_PD restore of the Wi-Fi RAM image (before starting the Wi-Fi CPU). */
    ULONG RestoreWifi;
    ULONG RestoreStatus;
    ULONG RestoreSts0;
    ULONG RestoreWaitTries;
    ULONG RestoreWriteBytes;
    ULONG RestoreWriteStatus;
    ULONG RestoreSpinBefore;
    ULONG RestoreSpinTries;
    ULONG RestoreCgg1Before;
    ULONG RestoreCgg1After;
    ULONG RestoreCgg2Before;
    ULONG RestoreCgg2After;
    ULONG RestoreSpinUnlock;
    ULONG RestoreIntStatus;
    ULONG RestoreClrStatus;

    ULONG TxCount;
    ULONG TxErrors;
    ULONG RxReads;
    ULONG RxPackets;
    ULONG RxLogPkts;
    ULONG RxAtPkts;
    ULONG RxOtherPkts;
    ULONG RxCorrupt;
    ULONG RxReadErrors;
    ULONG RxValidLast;
    ULONG RxNextLast;
    ULONG RxLastChan;
    ULONG RxLastLen;
    ULONG RxEmpty;
    ULONG RxNonZero;
    ULONG RxBadTrailer;
    ULONG RxReadLenLast;
    ULONG RxSampleRead;
    ULONG RxSampleLen;
    ULONG RxSampleA5;
    ULONG RxFillerHits;
    UCHAR RxSample[128];
    UCHAR RxTail[16];
    NTSTATUS RxLastErrorStatus;

    ULONG WakeCount;
    ULONG WakeTries;
    ULONG WakeStatus;
    ULONG WakeFail;
    ULONG SlpCtlBefore;
    ULONG SlpCtlAfterWake;
    ULONG SlpStsBefore;
    ULONG SlpStsAfterWake;
    ULONG ApIntBefore;
    ULONG ApIntAfter;
    ULONG StbbaBeforeTx;
    ULONG StbbaAfterTx;
    ULONG CpResetAfterTx;
    ULONG SyncAfterTx;

    ULONG Cccr04Before;
    ULONG Cccr04After;
    ULONG Cccr04WriteStatus;
    ULONG Cccr05Reads;
    ULONG Cccr05First;
    ULONG Cccr05Max;
    ULONG Cccr05PendSeen;

    ULONG At1Status;
    ULONG At1Len;
    CHAR At1Reply[256];
    ULONG At2Status;
    ULONG At2Len;
    CHAR At2Reply[256];
    ULONG At3Status;
    ULONG At3Len;
    CHAR At3Reply[256];
    ULONG LoopStatus;
    ULONG LoopLen;
    CHAR LoopReply[256];

    /* Stage 4: Wi-Fi CPU command channel probe (WIFI_CMD_SYNC_VERSION). */
    ULONG WifiSyncStatus;
    ULONG WifiSyncLen;
    ULONG WifiSyncCmd;
    ULONG WifiSyncMstime;
    ULONG WifiSyncPlen;
    ULONG WifiSyncHdrCmd;
    ULONG WifiSyncHdrMstime;
    ULONG WifiSyncHdrStatus;
    ULONG WifiSyncHdrType;
    ULONG WifiSyncHdrRsp;
    ULONG WifiSyncHdrCtx;
    ULONG WifiSyncMainFw;
    ULONG WifiSyncApiCount;
    ULONG WifiSyncApiSum;
    UCHAR WifiSyncRaw[64];

    /* Stage 5: Wi-Fi config download (WIFI_CMD_DOWNLOAD_INI) + GET_INFO. */
    ULONG IniVariant;
    ULONG WifiMstime;
    ULONG IniRfLen;
    ULONG IniCrc1;
    ULONG IniCrc2;
    ULONG IniCrc3;
    ULONG Ini1Status;
    ULONG Ini1Len;
    ULONG Ini1Plen;
    ULONG Ini1HdrStatus;
    ULONG Ini1HdrCmd;
    ULONG Ini1HdrMstime;
    ULONG Ini1Mstime;
    ULONG Ini2Status;
    ULONG Ini2Len;
    ULONG Ini2Plen;
    ULONG Ini2HdrStatus;
    ULONG Ini2HdrCmd;
    ULONG Ini2HdrMstime;
    ULONG Ini2Mstime;
    ULONG Ini3Status;
    ULONG Ini3Len;
    ULONG Ini3Plen;
    ULONG Ini3HdrStatus;
    ULONG Ini3HdrCmd;
    ULONG Ini3HdrMstime;
    ULONG Ini3Mstime;
    ULONG InfoStatus;
    ULONG InfoLen;
    ULONG InfoPlen;
    ULONG InfoHdrCmd;
    ULONG InfoHdrMstime;
    ULONG InfoHdrStatus;
    ULONG InfoMstime;
    ULONG InfoChipModel;
    ULONG InfoChipVer;
    ULONG InfoFwVer;
    ULONG InfoFwStd;
    ULONG InfoFwCapa;
    ULONG InfoMaxSta;
    ULONG InfoMaxAcl;
    ULONG InfoMaxMc;
    ULONG InfoCredit;
    UCHAR InfoMac[6];
    UCHAR InfoRaw[80];

    /* Stage 6: WIFI_CMD_OPEN (station interface, ctx 0). */
    ULONG OpenStatus;
    ULONG OpenLen;
    ULONG OpenPlen;
    ULONG OpenHdrStatus;
    ULONG OpenHdrCmd;
    ULONG OpenHdrMstime;
    ULONG OpenMstime;
    ULONG OpenCommon;
    ULONG OpenCtx;
    ULONG OpenPay0;
    UCHAR OpenMac[6];

    /* Unsolicited events seen on the command RX channel while waiting. */
    ULONG WifiEvents;
    ULONG WifiEvtCommon;
    ULONG WifiEvtCmd;
    ULONG WifiEvtPlen;
    ULONG WifiEvtMstime;
    ULONG WifiEvtStatus;
    ULONG WifiEvtLen;
    UCHAR WifiEvtRaw[24];

    /* Stage 7: WIFI_CMD_SCAN (2.4 GHz wildcard scan) and RX event pump. */
    ULONG ScanStatus;
    ULONG ScanLen;
    ULONG ScanPlen;
    ULONG ScanHdrStatus;
    ULONG ScanHdrCmd;
    ULONG ScanHdrMstime;
    ULONG ScanMstime;
    ULONG ScanState;
    UCHAR ScanReplyRaw[24];
    ULONG ScanEvents;
    ULONG ScanMgmt;
    ULONG ScanMgmtScan;
    ULONG ScanMgmtOther;
    ULONG ScanDoneSeen;
    ULONG ScanDoneType;
    ULONG ScanEvtOther;
    ULONG ScanEvtCmd;
    ULONG ScanEvtPlen;
    ULONG ScanEvtLen;
    UCHAR ScanEvtRaw[48];
    ULONG ScanFirstType;
    ULONG ScanFirstChan;
    ULONG ScanFirstSig;
    UCHAR ScanFirstBssid[6];
    ULONG ScanFirstFrameLen;
    ULONG ScanFirstSsidLen;
    CHAR ScanFirstSsid[33];
    UCHAR ScanFirstFrame[64];

    /* Stage 8: WIFI_CMD_CONNECT. Target credentials come from registry. */
    CHAR Ssid[33];
    ULONG SsidLen;
    CHAR Psk[65];
    ULONG PskLen;
    ULONG SecMode;
    ULONG MatchFound;
    UCHAR MatchBssid[6];
    ULONG MatchChan;
    ULONG MatchSig;
    ULONG MatchFrameLen;
    ULONG ConnStatus;
    ULONG ConnLen;
    ULONG ConnPlen;
    ULONG ConnHdrStatus;
    ULONG ConnHdrCmd;
    ULONG ConnHdrMstime;
    ULONG ConnMstime;
    ULONG ConnCommon;
    UCHAR ConnReplyRaw[24];
    ULONG ConnSecUsed;
    ULONG ConnWpaVer;
    ULONG ConnPairCipher;
    ULONG ConnGroupCipher;
    ULONG ConnAkm;
    UCHAR ConnBssid[6];
    ULONG ConnChannel;
    ULONG ConnDoneSeen;
    ULONG ConnEvtStatus;
    ULONG ConnEvtFailCode;
    UCHAR ConnEvtBssid[6];
    ULONG ConnEvtChan;
    ULONG ConnEvtSig;
    ULONG ConnEvtReqLen;
    ULONG ConnEvtRespLen;
    ULONG ConnEvtBeaLen;
    ULONG ConnEvtLen;
    UCHAR ConnEvtRaw[64];
    ULONG ConnReqRawLen;
    ULONG ConnRespRawLen;
    ULONG ConnBeaRawLen;
    UCHAR ConnReqRaw[192];
    UCHAR ConnRespRaw[224];
    UCHAR ConnBeaRaw[224];

    /* WIFI_CMD_SET_IE (25): RSN IE for the (Re)Association Request. */
    ULONG SetIeStatus;
    ULONG SetIeLen;
    ULONG SetIePlen;
    ULONG SetIeHdrStatus;
    ULONG SetIeHdrCmd;
    ULONG SetIeHdrMstime;
    ULONG SetIeMstime;
    ULONG SetIeDataLen;
    UCHAR SetIeReplyRaw[24];

    /* Stage 9: STA LUT index event (0xf5) and data path (TX chan 10, RX chan 24). */
    ULONG LutEvents;
    ULONG LutAction;
    ULONG LutIndex;
    ULONG LutCtx;
    ULONG LutHt;
    ULONG LutVht;
    ULONG LutValid;
    UCHAR LutRa[6];
    ULONG FlowEvents;
    ULONG Flow0;
    ULONG Flow1;
    ULONG Flow2;
    ULONG Flow3;
    ULONG DataTxCnt;
    ULONG DataTxOk;
    ULONG DataTxErr;
    ULONG DataTxStatus;
    ULONG DataTxLen;
    ULONG DataTxLut;
    ULONG DataRxPkts;
    ULONG DataRxBad;
    ULONG DataRxFirstWord;
    ULONG DataRxCtx;
    ULONG DataRxOff;
    ULONG DataRxLen;
    ULONG DataRxProto;
    ULONG DataRxDone;
    UCHAR DataRxDst[6];
    UCHAR DataRxSrc[6];
    UCHAR DataRxRaw[64];
    UCHAR DataRxFrame[64];
    ULONG ArpReplySeen;
    ULONG ArpReplyIp;

    /* Stage 9 host-side WPA2-PSK 4-way handshake (ConnPsk=0 path: the
     * passphrase is never sent to CONNECT; PMK/PTK, EAPOL msg2/msg4 and
     * WIFI_CMD_KEY are produced in the driver, like wpa_supplicant). */
    ULONG WpaState;             /* 0 idle, 1 wait msg1, 2 wait msg3, 3 done, 4 fail */
    ULONG WpaActive;            /* handshake in progress: process EAPOL queue */
    ULONG WpaBusy;              /* queue processor running (reentrancy guard) */
    ULONG WpaResult;            /* 0 ok, else failing step */
    ULONG WpaStartMs;
    ULONG WpaMsg3Version;
    ULONG WpaEncrypted;
    ULONG WpaPmkKind;           /* 0 passphrase PBKDF2, 1 raw 64-hex PMK */
    ULONG WpaPmkOk;
    ULONG WpaMsg1Seen;
    ULONG WpaMsg1Count;
    ULONG WpaMsg1KeyInfo;
    ULONG WpaMsg1KeyLen;
    ULONG WpaMsg1KdLen;
    ULONG WpaMsg1Len;
    ULONG WpaMsg1ReplayLo;
    ULONG WpaMsg1ReplayHi;
    UCHAR WpaAnonce[32];
    UCHAR WpaSNonce[32];
    ULONG WpaPtkOk;
    ULONG WpaMsg2Count;
    ULONG WpaMsg2Len;
    ULONG WpaMsg2TxStatus;
    UCHAR WpaMsg2Mic[16];
    ULONG WpaMsg3Seen;
    ULONG WpaMsg3Count;
    ULONG WpaMsg3KeyInfo;
    ULONG WpaMsg3KeyLen;
    ULONG WpaMsg3KdLen;
    ULONG WpaMsg3Len;
    ULONG WpaMsg3ReplayLo;
    ULONG WpaMsg3ReplayHi;
    ULONG WpaMsg3MicOk;
    UCHAR WpaMsg3MicRecv[16];
    UCHAR WpaMsg3MicCalc[16];
    ULONG WpaUnwrapStatus;
    ULONG WpaUnwrapLen;
    ULONG WpaKdeCount;
    ULONG WpaKdeType;
    ULONG WpaGtkKeyId;
    ULONG WpaGtkLen;
    ULONG WpaGtkKdeLen;
    UCHAR WpaKdeHead[16];
    ULONG WpaKeyPtStatus;
    ULONG WpaKeyGtStatus;
    ULONG WpaKeyDefStatus;
    ULONG WpaMsg4Count;
    ULONG WpaMsg4Len;
    UCHAR WpaMsg4Mic[16];
    ULONG WpaMsg4TxStatus;
    ULONG WpaHandshakeMs;
    ULONG WpaLut;
    ULONG WpaQueueDrop;
    ULONG WpaBadFrames;
    ULONG WpaEapolRx;
    /* Handshake secrets and RX queue (never logged). */
    UCHAR WpaPmk[32];
    UCHAR WpaPtk[64];
    UCHAR WpaKck[16];
    UCHAR WpaKek[16];
    UCHAR WpaTk[16];
    UCHAR WpaGtk[16];
    UCHAR WpaReplay[8];
    UCHAR WpaSta[6];
    UCHAR WpaAp[6];
    ULONG WpaQueueHead;
    ULONG WpaQueueTail;
    UCHAR WpaQueue[8][240];
    UCHAR WpaQueueLen[8];

    /* Persistent channel-24 diagnostics (never cleared between stages) and
     * the CONNECT psk switch (ConnPsk=0 selects the Linux host-handshake
     * path where wpa_supplicant does not pass the passphrase to CONNECT). */
    ULONG ConnPsk;
    ULONG ConnPskUsed;
    ULONG Rx24Pkts;
    ULONG Rx24Special;
    ULONG Rx24Bad;
    ULONG Rx24Eapol;
    ULONG Rx24Arp;
    ULONG Rx24AtConnectDone;
    ULONG Rx24AtStage9;
    ULONG Rx24EapolAtStage9;
    ULONG Rx24FirstWord;
    ULONG Rx24LastWord;
    ULONG Rx24FirstLen;
    ULONG Rx24LastLen;
    ULONG Rx24FirstOff;
    ULONG Rx24LastOff;
    ULONG Rx24FirstProto;
    ULONG Rx24EapolLen;
    ULONG Rx24PuhIdx;
    UCHAR Rx24FirstRaw[64];
    UCHAR Rx24LastRaw[64];
    UCHAR Rx24EapolFrame[240];
    UCHAR Rx24EapolLast[240];
    UCHAR Rx24PuhRaw[32];

    /* host_type=3 (DATA_SPECIAL) is the real SDIO RX data path: the Linux
     * reference feeds it to mm_mh_data_process -> sprdwl_rx_skb_process.
     * Keep the descriptor words and the raw EAPOL/data frames so the first
     * EAPOL-Key message (msg1) can be verified from the logs. */
    ULONG Rx24Type2;
    ULONG Rx24SpecPkts;
    ULONG Rx24SpecBad;
    ULONG Rx24SpecWord;
    ULONG Rx24SpecOff;
    ULONG Rx24SpecLen;
    ULONG Rx24SpecShort;
    ULONG Rx24SpecFlags;
    ULONG Rx24SpecW8;
    ULONG Rx24SpecW9;
    ULONG Rx24SpecW10;
    ULONG Rx24SpecW11;
    ULONG Rx24SpecW12;
    ULONG Rx24SpecW13;
    ULONG Rx24SpecEapol;
    ULONG Rx24SpecEapolLen;
    ULONG Rx24SpecArp;
    ULONG Rx24SpecLastWord;
    ULONG Rx24SpecLastOff;
    ULONG Rx24SpecLastLen;
    ULONG Rx24SpecLastShort;
    ULONG Rx24SpecAtConnectDone;
    ULONG Rx24SpecAtStage9;
    ULONG FlowRsvdEvents;
    ULONG FlowRsvd0;
    ULONG FlowRsvd1;
    ULONG FlowRsvd2;
    ULONG FlowRsvd3;
    UCHAR Rx24SpecFirstRaw[192];
    UCHAR Rx24SpecLastRaw[192];
    UCHAR Rx24SpecFirstFrame[192];
    UCHAR Rx24SpecLastFrame[192];
    UCHAR Rx24SpecEapolFrame[240];
    UCHAR Rx24SpecEapolLast[240];
} GTA8_DEVICE_CONTEXT, *PGTA8_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(GTA8_DEVICE_CONTEXT, Gta8GetContext)

/* sdbus.c */
NTSTATUS Gta8SdOpen(_In_ PGTA8_DEVICE_CONTEXT Ctx);
VOID Gta8SdClose(_In_ PGTA8_DEVICE_CONTEXT Ctx);
NTSTATUS Gta8SdGetProperty(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ SDBUS_PROPERTY Property,
                           _Out_writes_bytes_(Length) PVOID Buffer, _In_ ULONG Length);
NTSTATUS Gta8SdSetProperty(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ SDBUS_PROPERTY Property,
                           _In_reads_bytes_(Length) PVOID Buffer, _In_ ULONG Length);
int Gta8Cmd52(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ UCHAR Fn, _In_ ULONG Addr, _In_ BOOLEAN Write, _Inout_ UCHAR *Val);
int Gta8Cmd53(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ UCHAR Fn, _In_ ULONG Addr, _In_ BOOLEAN Incr,
              _In_ BOOLEAN Write, _In_ BOOLEAN Block, _Inout_updates_(Len) PUCHAR Buf, _In_ ULONG Len);

/* files.c */
NTSTATUS Gta8LoadFile(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ PCWSTR Name, _In_ ULONG MaxBytes,
                      _Out_ PUCHAR *Data, _Out_ PULONG Length);

/* sha256.c */
VOID Gta8Sha256(_In_reads_bytes_(Len) const UCHAR *Data, _In_ ULONG Len, _Out_writes_(32) UCHAR Out[32]);
VOID Gta8BindVerify(_In_reads_(16) const UCHAR Challenge[16], _Out_writes_(16) UCHAR Response[16]);

/* gta8wcn.c */
NTSTATUS Gta8OpenDeviceKey(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ACCESS_MASK Access, _Out_ WDFKEY *Key);
VOID Gta8PutULong(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ PCWSTR Name, _In_ ULONG Value);
VOID Gta8PutString(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ PCWSTR Name, _In_ PCSTR Value);
VOID Gta8PutWString(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ PCWSTR Name, _In_ PCWSTR Value);
ULONG Gta8GetULong(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ PCWSTR Name, _In_ ULONG Default);
VOID Gta8Crumb(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ PCSTR Step);
VOID Gta8DelayMs(_In_ ULONG Ms);
