/*
 * wpa.h - WPA2-PSK crypto primitives for the GTA8 (SM-X200) UWE5622 driver.
 *
 * SHA1 / HMAC-SHA1 / PBKDF2-HMAC-SHA1 (PMK), 802.11i PRF-512 (PTK),
 * EAPOL-Key MIC (HMAC-SHA1 truncated to 16 bytes) and AES-128 key unwrap
 * (RFC 3394) for the GTK KDE delivered in message 3 of the 4-way handshake.
 * Only the SDIO bring-up driver needs this, all at PASSIVE_LEVEL.
 */

#pragma once

#ifdef GTA8_WPA_HOST_TEST
#include <stdint.h>
typedef uint8_t UCHAR;
typedef uint16_t USHORT;
typedef uint32_t ULONG;
typedef uint64_t ULONGLONG;
typedef int BOOLEAN;
typedef void VOID;
typedef ULONG *PULONG;
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#define _In_
#define _In_reads_(x)
#define _In_reads_bytes_(x)
#define _Out_writes_(x)
#define _Out_writes_bytes_to_(x, y)
#define _Inout_
#define _Out_
#endif

VOID Gta8Sha1(_In_reads_bytes_(Len) const UCHAR *Data, _In_ ULONG Len,
              _Out_writes_(20) UCHAR Out[20]);
VOID Gta8HmacSha1(_In_reads_bytes_(KeyLen) const UCHAR *Key, _In_ ULONG KeyLen,
                  _In_reads_bytes_(DataLen) const UCHAR *Data, _In_ ULONG DataLen,
                  _Out_writes_(20) UCHAR Out[20]);
VOID Gta8WpaPmk(_In_reads_bytes_(PassLen) const UCHAR *Pass, _In_ ULONG PassLen,
                _In_reads_bytes_(SsidLen) const UCHAR *Ssid, _In_ ULONG SsidLen,
                _Out_writes_(32) UCHAR Pmk[32]);
VOID Gta8WpaPrf512(_In_reads_(32) const UCHAR Pmk[32],
                   _In_reads_bytes_(LabelLen) const UCHAR *Label, _In_ ULONG LabelLen,
                   _In_reads_bytes_(DataLen) const UCHAR *Data, _In_ ULONG DataLen,
                   _Out_writes_(64) UCHAR Out[64]);
VOID Gta8WpaPtk(_In_reads_(32) const UCHAR Pmk[32],
                _In_reads_(6) const UCHAR Ap[6], _In_reads_(6) const UCHAR Sta[6],
                _In_reads_(32) const UCHAR ANonce[32],
                _In_reads_(32) const UCHAR SNonce[32],
                _Out_writes_(64) UCHAR Ptk[64]);
VOID Gta8WpaMic(_In_reads_(16) const UCHAR Kck[16],
                _In_reads_bytes_(Len) const UCHAR *Data, _In_ ULONG Len,
                _Out_writes_(16) UCHAR Mic[16]);
BOOLEAN Gta8AesUnwrap(_In_reads_(16) const UCHAR Kek[16],
                      _In_reads_bytes_(InLen) const UCHAR *In, _In_ ULONG InLen,
                      _Out_writes_bytes_to_(*OutLen, *OutLen) UCHAR *Out,
                      _Inout_ PULONG OutLen);
VOID Gta8Aes128Decrypt(_In_reads_(16) const UCHAR Key[16],
                       _In_reads_(16) const UCHAR In[16], _Out_writes_(16) UCHAR Out[16]);
