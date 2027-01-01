#!/usr/bin/env python3
"""Decode a gta8_diag*.log (Windows registry dump) into a concise summary.

Usage: python3 decode_sdio_log.py <path-to-gta8_diagN.log>
Writes <log>_chrono.txt next to the log (all EventRing entries in order)
and prints a compact summary to stdout.
"""
import re
import struct
import sys
import os


def parse_values(text):
    vals = {}
    for line in text.splitlines():
        m = re.match(r'\s+(\w+)\s+REG_(DWORD|QWORD|SZ|EXPAND_SZ|BINARY|MULTI_SZ)\s+(.*)$', line)
        if not m:
            continue
        name, typ, raw = m.group(1), m.group(2), m.group(3).strip()
        if typ in ('DWORD', 'QWORD'):
            try:
                if raw.lower().startswith('0x'):
                    vals[name] = int(raw, 16)
                else:
                    vals[name] = int(raw, 10)
            except ValueError:
                vals[name] = raw
        else:
            vals[name] = raw
    return vals


NAMES = {1: 'IssueReq', 2: 'ISR', 3: 'DPC', 4: 'BusOp', 5: 'BusOpDone', 6: 'IssueRet',
         7: 'ReqErr', 8: 'ReqDone', 9: 'SgFail', 10: 'SgAnom', 11: 'SgSetup'}
KINDS = {1: 'ResetHw', 2: 'ResetHost', 3: 'SetClock', 4: 'SetVoltage', 5: 'SetPower',
         6: 'SetBusWidth', 7: 'SetBusSpeed', 8: 'SetSignaling', 9: 'SetDriveStrength',
         10: 'SetDriverType', 11: 'SetPreset', 12: 'SetBlockGap', 13: 'ExecuteTuning'}
RESP = {0: 'Undef', 1: 'None', 2: 'R1', 3: 'R1b', 4: 'R2', 5: 'R3', 6: 'R4', 7: 'R5', 8: 'R5b', 9: 'R6'}
XTYPE = {0: 'Undef', 1: 'None', 2: 'SingleBlock', 3: 'MultiBlock', 4: 'MultiBlockNoStop'}
METHOD = {0: 'Undef', 1: 'Pio', 2: 'SgDma'}
DIRN = {0: 'Undef', 1: 'Read', 2: 'Write'}
REQTYPE = {0: 'Undef', 1: 'Command', 2: 'CommandWithTransfer', 3: 'StartTransfer'}


def fmt_event(slot, v):
    kind = v[0]
    n = NAMES.get(kind, str(kind))
    if kind == 1:
        d = v[4]
        rt = d & 0xff
        xt = (d >> 8) & 0xff
        meth = (d >> 16) & 0xff
        dr = (d >> 24) & 0xff
        bs = v[5] & 0xffff
        bc = v[5] >> 16
        return (f'slot={slot:4d} {n:10s} reqType={v[1]}({REQTYPE.get(v[1], "?")}) cmd={v[2]} arg={v[3]:08x} '
                f'resp={RESP.get(rt, rt)} xt={XTYPE.get(xt, xt)} method={METHOD.get(meth, meth)} '
                f'dir={DIRN.get(dr, dr)} bs={bs} bc={bc} F={v[6]:08x} pres={v[7]:08x}')
    if kind == 6:
        return (f'slot={slot:4d} {n:10s} reqType={v[1]} cmd={v[2]} status={v[3]:08x} '
                f'reqEvents={v[4]:04x} F={v[5]:08x} G={v[6]:08x} pres={v[7]:08x}')
    if kind == 2:
        return (f'slot={slot:4d} {n:10s} events={v[1]:04x} errors={v[2]:04x} sdio={v[4]:08x} '
                f'tuning={v[5]} pres={v[6]:08x} err={v[7]:04x}')
    if kind == 3:
        return (f'slot={slot:4d} {n:10s} events={v[1]:04x} errors={v[2]:04x} reqEvents={v[3]:04x} '
                f'status={v[4]:08x} cmd={v[5]} method={v[6]}({METHOD.get(v[6], "?")}) pres={v[7]:08x}')
    if kind == 4:
        return f'slot={slot:4d} {n:10s} type={v[1]}({KINDS.get(v[1], "?")}) param={v[2]:08x}'
    if kind == 5:
        return f'slot={slot:4d} {n:10s} type={v[1]}({KINDS.get(v[1], "?")}) status={v[2]:08x}'
    if kind == 7:
        return (f'slot={slot:4d} {n:10s} errors={v[1]:04x} status={v[2]:08x} cmd={v[3]} '
                f'rawresp={v[4]:08x} E={v[5]:08x} F={v[6]:08x} G={v[7]:08x}')
    if kind == 8:
        return (f'slot={slot:4d} {n:10s} status={v[1]:08x} cmd={v[2]} rawresp={v[3]:08x} '
                f'D={v[4]:08x} E={v[5]:08x} F={v[6]:08x} G={v[7]:08x}')
    if kind == 9:
        g = v[7]
        return (f'slot={slot:4d} {n:10s} FAIL len={v[1]} bc={v[2]} bs={v[3]} cmdLen={v[4]} '
                f'dataBuf={v[5]:08x} bounceSize={v[6]:08x} dir={DIRN.get((g >> 8) & 0xff, "?")} cmd={g & 0xff}')
    if kind == 10:
        return f'slot={slot:4d} {n:10s} ANOM elems={v[1]} sgTotal={v[2]} xferLen={v[3]}'
    if kind == 11:
        g = v[7]
        return (f'slot={slot:4d} {n:10s} OK len={v[1]} bc={v[2]} bs={v[3]} cmdLen={v[4]} '
                f'dataBuf={v[5]:08x} bouncePhys={v[6]:08x} dir={DIRN.get((g >> 8) & 0xff, "?")} '
                f'cmd={g & 0xff} wr={(g >> 31) & 1}')
    return f'slot={slot:4d} {n:10s} {v[1:]}'


def hexbytes(s):
    try:
        return bytes.fromhex(s)
    except Exception:
        return b''


def show_eapol(label, s):
    b = hexbytes(s)
    if len(b) < 117:
        return
    if b[12:14] != b'\x88\x8e':
        return
    # 14 eth + 4 802.1X (ver, type, len) + key descriptor at 18
    kd = b[18:]
    if len(kd) < 95:
        return
    key_info = (kd[1] << 8) | kd[2]
    key_len = (kd[3] << 8) | kd[4]
    replay = int.from_bytes(kd[5:13], 'big')
    nonce = kd[13:45].hex()
    mic = kd[77:93].hex()
    kdlen = (kd[93] << 8) | kd[94]
    kdata = kd[95:95 + kdlen]
    off = 95 + kdlen
    tail = kd[off:]
    desc = []
    desc.append(f'{label}: key_info=0x{key_info:04x} key_len={key_len} replay={replay}')
    desc.append(f'  nonce={nonce}')
    desc.append(f'  mic={mic}')
    desc.append(f'  key_data_len={kdlen} key_data={kdata.hex()}')
    # parse KDEs inside key data
    q = 0
    while q + 2 <= len(kdata):
        t = kdata[q]
        l = kdata[q + 1]
        v = kdata[q + 2:q + 2 + l]
        if t == 0xdd and len(v) >= 4:
            oui = v[0:3].hex()
            if oui == '000fac' and v[3] == 1:
                kid = v[4] if len(v) > 4 else 0
                desc.append(f'  KDE GTK: oui={oui} type={v[3]} keyid={kid} reserved={v[5:7].hex() if len(v) >= 7 else ""} gtk={v[8:].hex() if len(v) > 8 else ""}')
            elif oui == '000fac' and v[3] == 4:
                desc.append(f'  KDE IGTK: {v.hex()}')
        elif t == 0x30:
            desc.append(f'  RSN IE: {v.hex()}')
        elif t == 0xdd:
            desc.append(f'  vendor IE: {v.hex()}')
        q += 2 + l
    if b[14:18] != b'\x01\x03\x00\x5f' and len(tail) == 0:
        desc.append(f'  802.1X hdr={b[14:18].hex()}')
    for d in desc:
        print('  ' + d)


def show(name, vals, keys, always=False):
    out = []
    for k in keys:
        if k not in vals:
            continue
        v = vals[k]
        if isinstance(v, int):
            s = f'0x{v:x} ({v})' if v > 9 else str(v)
        else:
            s = v if len(v) <= 220 else v[:220] + '...'
        if always or s not in ('0', ''):
            out.append(f'  {k:24s} = {s}')
    return out


def main():
    if len(sys.argv) < 2:
        print('usage: decode_sdio_log.py <gta8_diagN.log>')
        return 2
    p = sys.argv[1]
    text = open(p, 'rb').read().decode('utf-8', errors='replace')
    vals = parse_values(text)

    diag_slice = ''
    m = re.search(r'===\s*gta8sdio diag\s*===(.*?)(?:===\s*gta8wcn|$)', text, re.S)
    if m:
        diag_slice = m.group(1)
    diag = parse_values(diag_slice) if diag_slice else {}

    print(f'=== summary: {os.path.basename(p)} ===')
    print('-- gta8wcn bring-up --')
    for line in show('wcn', vals, [
        'FwState', 'LastStep', 'PrevStep', 'StepSeq', 'StageSeen', 'Stage', 'MemPd',
        'PubIntEnBefore', 'PubIntEnAfter', 'PubIntEnStatus',
        'MemPdWaitTries', 'MemPdSts0', 'MemPdPresent', 'MemPdClrStatus', 'MemPdFallback',
        'MemPdBtStart', 'MemPdBtEnd', 'MemPdWifiStart', 'MemPdWifiEnd', 'MemPdBtSize', 'MemPdWifiSize',
        'MemPdWifiReadStatus', 'MemPdBtReadStatus', 'MemPdWifiReadBytes', 'MemPdBtReadBytes',
        'MemPdWifiSum', 'MemPdBtSum', 'MemPdAllocStatus',
        'MemPdSpinBefore', 'MemPdSpinTries', 'MemPdSpinHeld', 'MemPdSpinUnlock',
        'MemPdCgg1Before', 'MemPdCgg1After', 'MemPdCgg2Before', 'MemPdCgg2After',
        'MemPdSaveIntStatus', 'SaveCpMemStatus',
        'RestoreWifi', 'RestoreStatus', 'RestoreSts0', 'RestoreWaitTries',
        'RestoreWriteBytes', 'RestoreWriteStatus', 'RestoreSpinBefore', 'RestoreSpinTries',
        'RestoreCgg1Before', 'RestoreCgg1After', 'RestoreCgg2Before', 'RestoreCgg2After',
        'RestoreSpinUnlock', 'RestoreIntStatus', 'RestoreClrStatus',
        'WifiHead', 'BtHead',
        'FileStatus', 'FwFileMagic', 'FwLimitUsed', 'FwUploaded', 'FwWriteErrors',
        'FwVerifyChecks', 'FwVerifyErrors', 'CpResetBefore', 'CpResetAfter', 'ConfigWritten',
        'Sync0First', 'Sync0Tries', 'Sync2Tries', 'SyncFinalWord', 'SyncFinal',
        'Cccr04Before', 'Cccr04After', 'Cccr04WriteStatus', 'WakeCount', 'WakeStatus',
        'SlpCtlBefore', 'SlpStsBefore', 'SlpStsAfterWake', 'ApIntAfter',
        'TxCount', 'TxErrors', 'Cmd52Count', 'Cmd53Count', 'Cmd52Errors', 'Cmd53Errors',
        'LastSdStatus', 'LastSdArg',
        'RxReads', 'RxPackets', 'RxLogPkts', 'RxAtPkts', 'RxOtherPkts', 'RxCorrupt',
        'RxReadErrors', 'RxEmpty', 'RxNonZero', 'RxBadTrailer', 'RxSampleLen',
        'RxSampleA5', 'RxFillerHits', 'RxSample', 'RxTail',
        'At1Status', 'At1Len', 'At1Reply', 'At2Status', 'At2Len', 'At2Reply',
        'At3Status', 'At3Len', 'At3Reply', 'LoopStatus', 'LoopLen', 'LoopReply',
        'WifiSyncStatus', 'WifiSyncLen', 'WifiSyncCmd', 'WifiSyncMstime',
        'WifiSyncPlen', 'WifiSyncHdrCmd', 'WifiSyncHdrMstime', 'WifiSyncHdrStatus',
        'WifiSyncHdrType', 'WifiSyncHdrRsp', 'WifiSyncHdrCtx',
        'WifiSyncMainFw', 'WifiSyncApiCount', 'WifiSyncApiSum', 'WifiSyncRaw',
        'IniVariant', 'IniRfLen', 'IniCrc1', 'IniCrc2', 'IniCrc3',
        'Ini1Status', 'Ini1Len', 'Ini1Plen', 'Ini1HdrStatus', 'Ini1HdrCmd',
        'Ini1HdrMstime', 'Ini1Mstime',
        'Ini2Status', 'Ini2Len', 'Ini2Plen', 'Ini2HdrStatus', 'Ini2HdrCmd',
        'Ini2HdrMstime', 'Ini2Mstime',
        'Ini3Status', 'Ini3Len', 'Ini3Plen', 'Ini3HdrStatus', 'Ini3HdrCmd',
        'Ini3HdrMstime', 'Ini3Mstime',
        'InfoStatus', 'InfoLen', 'InfoPlen', 'InfoHdrCmd', 'InfoHdrMstime',
        'InfoHdrStatus', 'InfoMstime', 'InfoChipModel', 'InfoChipVer',
        'InfoFwVer', 'InfoFwStd', 'InfoFwCapa', 'InfoMaxSta', 'InfoMaxAcl',
        'InfoMaxMc', 'InfoCredit', 'InfoMac', 'InfoRaw',
        'OpenStatus', 'OpenLen', 'OpenPlen', 'OpenHdrStatus', 'OpenHdrCmd',
        'OpenHdrMstime', 'OpenMstime', 'OpenCommon', 'OpenCtx', 'OpenPay0',
        'OpenMac',
        'WifiEvents', 'WifiEvtCommon', 'WifiEvtCmd', 'WifiEvtPlen',
        'WifiEvtMstime', 'WifiEvtStatus', 'WifiEvtLen', 'WifiEvtRaw',
        'ScanStatus', 'ScanLen', 'ScanPlen', 'ScanHdrStatus', 'ScanHdrCmd',
        'ScanHdrMstime', 'ScanMstime', 'ScanState', 'ScanReplyRaw',
        'ScanEvents', 'ScanMgmt', 'ScanMgmtScan', 'ScanMgmtOther',
        'ScanDoneSeen', 'ScanDoneType', 'ScanEvtOther', 'ScanEvtCmd',
        'ScanEvtPlen', 'ScanEvtLen', 'ScanEvtRaw',
        'ScanFirstType', 'ScanFirstChan', 'ScanFirstSig', 'ScanFirstBssid',
        'ScanFirstFrameLen', 'ScanFirstSsidLen', 'ScanFirstSsid', 'ScanFirstFrame',
        'SsidCfg', 'SsidCfgLen', 'PskCfgLen', 'SecModeCfg',
        'MatchFound', 'MatchBssid', 'MatchChan', 'MatchSig', 'MatchFrameLen',
        'ConnStatus', 'ConnLen', 'ConnPlen', 'ConnHdrStatus', 'ConnHdrCmd',
        'ConnHdrMstime', 'ConnMstime', 'ConnCommon', 'ConnReplyRaw', 'ConnSecUsed',
        'ConnWpaVer', 'ConnPairCipher', 'ConnGroupCipher', 'ConnAkm',
        'ConnBssid', 'ConnChannel', 'ConnDoneSeen', 'ConnEvtStatus', 'ConnEvtFailCode',
        'ConnEvtBssid', 'ConnEvtChan', 'ConnEvtSig', 'ConnEvtReqLen', 'ConnEvtRespLen',
        'ConnEvtBeaLen', 'ConnEvtLen', 'ConnEvtRaw',
        'ConnReqRawLen', 'ConnRespRawLen', 'ConnBeaRawLen',
        'ConnReqRaw', 'ConnRespRaw', 'ConnBeaRaw',
        'SetIeStatus', 'SetIeLen', 'SetIePlen', 'SetIeHdrStatus', 'SetIeHdrCmd',
        'SetIeHdrMstime', 'SetIeMstime', 'SetIeDataLen', 'SetIeReplyRaw',
        'ConnPsk', 'ConnPskUsed',
        'LutEvents', 'LutAction', 'LutIndex', 'LutCtx', 'LutHt', 'LutVht',
        'LutValid', 'LutRa', 'FlowEvents', 'Flow0', 'Flow1', 'Flow2', 'Flow3',
        'FlowRsvdEvents', 'FlowRsvd0', 'FlowRsvd1', 'FlowRsvd2', 'FlowRsvd3',
        'DataTxCnt', 'DataTxOk', 'DataTxErr', 'DataTxStatus', 'DataTxLen', 'DataTxLut',
        'DataRxPkts', 'DataRxBad', 'DataRxFirstWord', 'DataRxCtx', 'DataRxOff',
        'DataRxLen', 'DataRxProto', 'DataRxDone', 'DataRxDst', 'DataRxSrc',
        'DataRxRaw', 'DataRxFrame', 'ArpReplySeen', 'ArpReplyIp',
        'WpaState', 'WpaResult', 'WpaStartMs', 'WpaMsg3Version', 'WpaEncrypted',
        'WpaPmkKind', 'WpaPmkOk', 'WpaMsg1Seen', 'WpaMsg1Count', 'WpaMsg1KeyInfo',
        'WpaMsg1KeyLen', 'WpaMsg1KdLen', 'WpaMsg1Len', 'WpaMsg1ReplayLo',
        'WpaMsg1ReplayHi', 'WpaAnonce', 'WpaSNonce', 'WpaPtkOk', 'WpaMsg2Count',
        'WpaMsg2Len', 'WpaMsg2TxStatus', 'WpaMsg2Mic', 'WpaMsg3Seen',
        'WpaMsg3Count', 'WpaMsg3KeyInfo', 'WpaMsg3KeyLen', 'WpaMsg3KdLen',
        'WpaMsg3Len', 'WpaMsg3ReplayLo', 'WpaMsg3ReplayHi', 'WpaMsg3MicOk',
        'WpaMsg3MicRecv', 'WpaMsg3MicCalc', 'WpaUnwrapStatus', 'WpaUnwrapLen',
        'WpaKdeCount', 'WpaKdeType', 'WpaGtkKeyId', 'WpaGtkLen', 'WpaGtkKdeLen',
        'WpaKdeHead', 'WpaKeyPtStatus', 'WpaKeyGtStatus', 'WpaKeyDefStatus',
        'WpaMsg4Count', 'WpaMsg4Len', 'WpaMsg4Mic', 'WpaMsg4TxStatus',
        'WpaHandshakeMs', 'WpaLut', 'WpaQueueDrop', 'WpaBadFrames', 'WpaEapolRx',
        'Rx24Pkts', 'Rx24Special', 'Rx24Type2', 'Rx24Bad', 'Rx24Eapol', 'Rx24Arp',
        'Rx24AtConnectDone', 'Rx24AtStage9', 'Rx24EapolAtStage9',
        'Rx24FirstWord', 'Rx24LastWord', 'Rx24FirstLen', 'Rx24LastLen',
        'Rx24FirstOff', 'Rx24LastOff', 'Rx24FirstProto', 'Rx24EapolLen',
        'Rx24PuhIdx', 'Rx24PuhRaw',
        'Rx24SpecPkts', 'Rx24SpecBad', 'Rx24SpecWord', 'Rx24SpecOff', 'Rx24SpecLen',
        'Rx24SpecShort', 'Rx24SpecFlags', 'Rx24SpecW8', 'Rx24SpecW9', 'Rx24SpecW10',
        'Rx24SpecW11', 'Rx24SpecW12', 'Rx24SpecW13', 'Rx24SpecEapol',
        'Rx24SpecEapolLen', 'Rx24SpecArp', 'Rx24SpecLastWord', 'Rx24SpecLastOff',
        'Rx24SpecLastLen', 'Rx24SpecLastShort', 'Rx24SpecAtConnectDone',
        'Rx24SpecAtStage9',
        'Rx24FirstRaw', 'Rx24LastRaw', 'Rx24EapolFrame', 'Rx24EapolLast',
        'Rx24SpecFirstRaw', 'Rx24SpecLastRaw', 'Rx24SpecFirstFrame',
        'Rx24SpecLastFrame', 'Rx24SpecEapolFrame', 'Rx24SpecEapolLast',
    ], always=False):
        print(line)
    print('-- full hex dumps --')
    for key in ('Rx24PuhRaw', 'Rx24SpecFirstRaw', 'Rx24SpecLastRaw',
                'Rx24FirstRaw', 'Rx24LastRaw'):
        v = vals.get(key, '')
        if isinstance(v, str) and v.strip(' 0'):
            print(f'  {key}: {v}')
    print('-- WPA handshake --')
    print(f"  state={vals.get('WpaState', 0)} result={vals.get('WpaResult', 0)} "
          f"handshake_ms={vals.get('WpaHandshakeMs', 0)} lut={vals.get('WpaLut', 0)} "
          f"eapol_rx={vals.get('WpaEapolRx', 0)} bad={vals.get('WpaBadFrames', 0)} "
          f"drop={vals.get('WpaQueueDrop', 0)}")
    print(f"  pmk_kind={vals.get('WpaPmkKind', 0)} pmk_ok={vals.get('WpaPmkOk', 0)} "
          f"ptk_ok={vals.get('WpaPtkOk', 0)}")
    print(f"  msg1 seen={vals.get('WpaMsg1Seen', 0)} count={vals.get('WpaMsg1Count', 0)} "
          f"key_info=0x{vals.get('WpaMsg1KeyInfo', 0):x} key_len={vals.get('WpaMsg1KeyLen', 0)} "
          f"kd_len={vals.get('WpaMsg1KdLen', 0)} len={vals.get('WpaMsg1Len', 0)}")
    print(f"  msg2 count={vals.get('WpaMsg2Count', 0)} len={vals.get('WpaMsg2Len', 0)} "
          f"tx_status={vals.get('WpaMsg2TxStatus', 0)} mic={vals.get('WpaMsg2Mic', '')}")
    print(f"  msg3 seen={vals.get('WpaMsg3Seen', 0)} count={vals.get('WpaMsg3Count', 0)} "
          f"key_info=0x{vals.get('WpaMsg3KeyInfo', 0):x} ver={vals.get('WpaMsg3Version', 0)} "
          f"enc={vals.get('WpaEncrypted', 0)} kd_len={vals.get('WpaMsg3KdLen', 0)} "
          f"len={vals.get('WpaMsg3Len', 0)} mic_ok={vals.get('WpaMsg3MicOk', 0)}")
    print(f"  msg3 mic_recv={vals.get('WpaMsg3MicRecv', '')} mic_calc={vals.get('WpaMsg3MicCalc', '')}")
    print(f"  unwrap_status={vals.get('WpaUnwrapStatus', 0)} unwrap_len={vals.get('WpaUnwrapLen', 0)} "
          f"kde_count={vals.get('WpaKdeCount', 0)} kde_type={vals.get('WpaKdeType', 0)} "
          f"gtk_keyid={vals.get('WpaGtkKeyId', 0)} gtk_len={vals.get('WpaGtkLen', 0)} "
          f"gtk_kde_len={vals.get('WpaGtkKdeLen', 0)}")
    print(f"  kde_head={vals.get('WpaKdeHead', '')}")
    print(f"  key_pt={vals.get('WpaKeyPtStatus', 0)} key_gt={vals.get('WpaKeyGtStatus', 0)} "
          f"key_def={vals.get('WpaKeyDefStatus', 0)}")
    print(f"  msg4 count={vals.get('WpaMsg4Count', 0)} len={vals.get('WpaMsg4Len', 0)} "
          f"tx_status={vals.get('WpaMsg4TxStatus', 0)} mic={vals.get('WpaMsg4Mic', '')}")
    print('-- EAPOL frames --')
    for label, key in (('Rx24SpecEapolFrame', 'Rx24SpecEapolFrame'),
                       ('Rx24SpecEapolLast', 'Rx24SpecEapolLast'),
                       ('Rx24EapolFrame', 'Rx24EapolFrame'),
                       ('Rx24EapolLast', 'Rx24EapolLast'),
                       ('ConnReqRaw', 'ConnReqRaw'),
                       ('ConnRespRaw', 'ConnRespRaw')):
        if key in vals and isinstance(vals[key], str):
            show_eapol(label, vals[key])
    # Also dump the RSN IE inside ConnRespRaw/ConnReqRaw when present
    for key in ('ConnReqRaw', 'ConnRespRaw'):
        b = hexbytes(vals.get(key, ''))
        if len(b) >= 36:
            # assoc req/resp body begins after 24-byte mgmt header (IE offset 36)
            q = 36
            while q + 2 <= len(b):
                t = b[q]
                l = b[q + 1]
                q += 2
                if q + l > len(b):
                    break
                if t == 48:
                    print(f'  {key} RSN IE: {b[q:q+l].hex()}')
                q += l

    print('-- gta8sdio diag --')
    for line in show('sdio', diag, [
        'IssueCount', 'CompleteCount', 'ErrCount', 'IsrCount', 'DpcCount', 'BusOpCount',
        'DiagSeq', 'ClockKhz', 'SdmaBounceSize', 'SdmaBouncePhys', 'SdmaBounceFail', 'Hc2Sig',
        'SDHC_DIAG_RING_SIZE',
    ], always=True):
        print(line)

    m = re.search(r'EventRing\s+REG_BINARY\s+([0-9A-Fa-f]+)', text)
    if not m:
        print('-- EventRing: not found --')
        return 0
    data = bytes.fromhex(m.group(1))
    ring_n = len(data) // 32
    mask = ring_n - 1
    seq = vals.get('DiagSeq', 0)
    if isinstance(seq, str):
        try:
            seq = int(seq, 16) if seq.lower().startswith('0x') else int(seq)
        except ValueError:
            seq = 0
    print(f'-- EventRing: {len(data)} bytes, {ring_n} entries, DiagSeq=0x{seq:x} --')
    by_slot = {}
    counts = {}
    for slot in range(ring_n):
        v = struct.unpack('<8I', data[slot * 32:(slot + 1) * 32])
        if v == (0,) * 8:
            continue
        by_slot[slot] = v
        counts[v[0]] = counts.get(v[0], 0) + 1
    cnt = ', '.join(f'{NAMES.get(k, k)}={c}' for k, c in sorted(counts.items()))
    print(f'  events: {cnt}')

    chrono_path = os.path.splitext(p)[0] + '_chrono.txt'
    lines = []
    interesting = []
    for idx in range(seq - ring_n, seq):
        slot = idx & mask
        if slot not in by_slot:
            continue
        v = by_slot[slot]
        line = fmt_event(slot, v)
        lines.append(line)
        k = v[0]
        if k in (4, 5, 6, 7, 8, 9, 10, 11):
            interesting.append(line)
        elif k == 2 and v[2] != 0:
            interesting.append(line)
        elif k == 3 and (v[2] != 0 or v[4] != 0):
            interesting.append(line)
    with open(chrono_path, 'w', encoding='utf-8') as f:
        f.write('\n'.join(lines))
    print(f'  chrono written: {chrono_path}')
    print('  last interesting events:')
    for line in interesting[-70:]:
        print('   ', line)
    return 0


if __name__ == '__main__':
    sys.exit(main())
