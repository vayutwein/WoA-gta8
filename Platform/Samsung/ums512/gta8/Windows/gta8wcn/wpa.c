/*
 * wpa.c - self-contained WPA2-PSK crypto for the GTA8 UWE5622 driver.
 * No external crypto library is linked into the kernel driver.
 */

#ifndef GTA8_WPA_HOST_TEST
#include "gta8wcn.h"
#endif
#include "wpa.h"

/* ------------------------------------------------------------------ SHA1 */

typedef struct {
    ULONG H[5];
    ULONGLONG Bits;
    UCHAR Buf[64];
    ULONG BufLen;
} GTA8_SHA1_CTX;

static ULONG
Gta8Rol32(_In_ ULONG V, _In_ ULONG N)
{
    return (V << N) | (V >> (32 - N));
}

static VOID
Gta8Sha1Block(_Inout_ GTA8_SHA1_CTX *C, _In_reads_(64) const UCHAR *P)
{
    ULONG W[80];
    ULONG A, B, Cc, D, E, T;
    ULONG I;

    for (I = 0; I < 16; I++) {
        W[I] = ((ULONG)P[I * 4] << 24) | ((ULONG)P[I * 4 + 1] << 16) |
               ((ULONG)P[I * 4 + 2] << 8) | (ULONG)P[I * 4 + 3];
    }
    for (I = 16; I < 80; I++) {
        W[I] = Gta8Rol32(W[I - 3] ^ W[I - 8] ^ W[I - 14] ^ W[I - 16], 1);
    }
    A = C->H[0];
    B = C->H[1];
    Cc = C->H[2];
    D = C->H[3];
    E = C->H[4];
    for (I = 0; I < 80; I++) {
        if (I < 20) {
            T = ((B & Cc) | ((~B) & D)) + 0x5A827999UL;
        } else if (I < 40) {
            T = (B ^ Cc ^ D) + 0x6ED9EBA1UL;
        } else if (I < 60) {
            T = ((B & Cc) | (B & D) | (Cc & D)) + 0x8F1BBCDCUL;
        } else {
            T = (B ^ Cc ^ D) + 0xCA62C1D6UL;
        }
        T += Gta8Rol32(A, 5) + E + W[I];
        E = D;
        D = Cc;
        Cc = Gta8Rol32(B, 30);
        B = A;
        A = T;
    }
    C->H[0] += A;
    C->H[1] += B;
    C->H[2] += Cc;
    C->H[3] += D;
    C->H[4] += E;
}

static VOID
Gta8Sha1Init(_Out_ GTA8_SHA1_CTX *C)
{
    C->H[0] = 0x67452301UL;
    C->H[1] = 0xEFCDAB89UL;
    C->H[2] = 0x98BADCFEUL;
    C->H[3] = 0x10325476UL;
    C->H[4] = 0xC3D2E1F0UL;
    C->Bits = 0;
    C->BufLen = 0;
}

static VOID
Gta8Sha1Update(_Inout_ GTA8_SHA1_CTX *C, _In_reads_bytes_(Len) const UCHAR *Data, _In_ ULONG Len)
{
    ULONG I = 0;

    C->Bits += (ULONGLONG)Len * 8ULL;
    while (I < Len) {
        ULONG Need = 64 - C->BufLen;

        if (Need > Len - I) {
            Need = Len - I;
        }
        {
            ULONG K;

            for (K = 0; K < Need; K++) {
                C->Buf[C->BufLen + K] = Data[I + K];
            }
        }
        C->BufLen += Need;
        I += Need;
        if (C->BufLen == 64) {
            Gta8Sha1Block(C, C->Buf);
            C->BufLen = 0;
        }
    }
}

static VOID
Gta8Sha1Final(_Inout_ GTA8_SHA1_CTX *C, _Out_writes_(20) UCHAR Out[20])
{
    ULONG I;
    ULONGLONG Bits = C->Bits;

    C->Buf[C->BufLen++] = 0x80;
    if (C->BufLen > 56) {
        while (C->BufLen < 64) {
            C->Buf[C->BufLen++] = 0;
        }
        Gta8Sha1Block(C, C->Buf);
        C->BufLen = 0;
    }
    while (C->BufLen < 56) {
        C->Buf[C->BufLen++] = 0;
    }
    for (I = 0; I < 8; I++) {
        C->Buf[56 + I] = (UCHAR)(Bits >> (56 - 8 * I));
    }
    Gta8Sha1Block(C, C->Buf);
    for (I = 0; I < 5; I++) {
        Out[I * 4] = (UCHAR)(C->H[I] >> 24);
        Out[I * 4 + 1] = (UCHAR)(C->H[I] >> 16);
        Out[I * 4 + 2] = (UCHAR)(C->H[I] >> 8);
        Out[I * 4 + 3] = (UCHAR)(C->H[I]);
    }
}

VOID
Gta8Sha1(_In_reads_bytes_(Len) const UCHAR *Data, _In_ ULONG Len,
         _Out_writes_(20) UCHAR Out[20])
{
    GTA8_SHA1_CTX C;

    Gta8Sha1Init(&C);
    Gta8Sha1Update(&C, Data, Len);
    Gta8Sha1Final(&C, Out);
}

/* ------------------------------------------------------------- HMAC-SHA1 */

VOID
Gta8HmacSha1(_In_reads_bytes_(KeyLen) const UCHAR *Key, _In_ ULONG KeyLen,
             _In_reads_bytes_(DataLen) const UCHAR *Data, _In_ ULONG DataLen,
             _Out_writes_(20) UCHAR Out[20])
{
    UCHAR K[64];
    UCHAR Pad[64];
    UCHAR Inner[20];
    GTA8_SHA1_CTX C;
    ULONG I;

    for (I = 0; I < 64; I++) {
        K[I] = 0;
    }
    if (KeyLen > 64) {
        Gta8Sha1(Key, KeyLen, K);
    } else {
        for (I = 0; I < KeyLen; I++) {
            K[I] = Key[I];
        }
    }
    for (I = 0; I < 64; I++) {
        Pad[I] = (UCHAR)(K[I] ^ 0x36);
    }
    Gta8Sha1Init(&C);
    Gta8Sha1Update(&C, Pad, 64);
    Gta8Sha1Update(&C, Data, DataLen);
    Gta8Sha1Final(&C, Inner);
    for (I = 0; I < 64; I++) {
        Pad[I] = (UCHAR)(K[I] ^ 0x5C);
    }
    Gta8Sha1Init(&C);
    Gta8Sha1Update(&C, Pad, 64);
    Gta8Sha1Update(&C, Inner, 20);
    Gta8Sha1Final(&C, Out);
}

/* --------------------------------------------------------------- PBKDF2 */

/* WPA2 PMK = PBKDF2-HMAC-SHA1(passphrase, ssid, 4096, 32). A 64-character
 * hex string is the raw PMK in hex form (IEEE 802.11i). */
VOID
Gta8WpaPmk(_In_reads_bytes_(PassLen) const UCHAR *Pass, _In_ ULONG PassLen,
           _In_reads_bytes_(SsidLen) const UCHAR *Ssid, _In_ ULONG SsidLen,
           _Out_writes_(32) UCHAR Pmk[32])
{
    ULONG Block, J, I;
    UCHAR U[20], T[20], Msg[64 + 4];
    UCHAR Hex[32];

    if (PassLen == 64) {
        BOOLEAN ok = TRUE;

        for (I = 0; I < 64; I++) {
            UCHAR Ch = Pass[I];
            UCHAR Nib;

            if (Ch >= '0' && Ch <= '9') {
                Nib = (UCHAR)(Ch - '0');
            } else if (Ch >= 'a' && Ch <= 'f') {
                Nib = (UCHAR)(Ch - 'a' + 10);
            } else if (Ch >= 'A' && Ch <= 'F') {
                Nib = (UCHAR)(Ch - 'A' + 10);
            } else {
                ok = FALSE;
                break;
            }
            if ((I & 1) == 0) {
                Hex[I / 2] = (UCHAR)(Nib << 4);
            } else {
                Hex[I / 2] |= Nib;
            }
        }
        if (ok) {
            for (I = 0; I < 32; I++) {
                Pmk[I] = Hex[I];
            }
            return;
        }
    }

    for (I = 0; I < sizeof(Msg); I++) {
        Msg[I] = 0;
    }
    if (SsidLen > 64) {
        SsidLen = 64;
    }
    for (I = 0; I < SsidLen; I++) {
        Msg[I] = Ssid[I];
    }
    for (Block = 1; Block <= 2; Block++) {
        ULONG Pos = SsidLen;

        Msg[Pos++] = (UCHAR)(Block >> 24);
        Msg[Pos++] = (UCHAR)(Block >> 16);
        Msg[Pos++] = (UCHAR)(Block >> 8);
        Msg[Pos++] = (UCHAR)Block;
        Gta8HmacSha1(Pass, PassLen, Msg, Pos, U);
        for (I = 0; I < 20; I++) {
            T[I] = U[I];
        }
        for (J = 2; J <= 4096; J++) {
            Gta8HmacSha1(Pass, PassLen, U, 20, U);
            for (I = 0; I < 20; I++) {
                T[I] ^= U[I];
            }
        }
        for (I = 0; I < 20 && (Block - 1) * 20 + I < 32; I++) {
            Pmk[(Block - 1) * 20 + I] = T[I];
        }
    }
}

/* ----------------------------------------------------------- PRF-512/PTK */

VOID
Gta8WpaPrf512(_In_reads_(32) const UCHAR Pmk[32],
              _In_reads_bytes_(LabelLen) const UCHAR *Label, _In_ ULONG LabelLen,
              _In_reads_bytes_(DataLen) const UCHAR *Data, _In_ ULONG DataLen,
              _Out_writes_(64) UCHAR Out[64])
{
    UCHAR Msg[2 + 64 + 1 + 256 + 1];
    UCHAR Digest[20];
    ULONG N = 0, I, K;

    for (I = 0; I < LabelLen && N < 64; I++) {
        Msg[N++] = Label[I];
    }
    Msg[N++] = 0;
    for (I = 0; I < DataLen && N < sizeof(Msg) - 2; I++) {
        Msg[N++] = Data[I];
    }
    for (K = 0; K < 4; K++) {
        Msg[N] = (UCHAR)K;
        Gta8HmacSha1(Pmk, 32, Msg, N + 1, Digest);
        for (I = 0; I < 20 && K * 20 + I < 64; I++) {
            Out[K * 20 + I] = Digest[I];
        }
    }
}

static int
Gta8Cmp6(_In_reads_(6) const UCHAR *A, _In_reads_(6) const UCHAR *B)
{
    ULONG I;

    for (I = 0; I < 6; I++) {
        if (A[I] != B[I]) {
            return A[I] < B[I] ? -1 : 1;
        }
    }
    return 0;
}

static int
Gta8Cmp32(_In_reads_(32) const UCHAR *A, _In_reads_(32) const UCHAR *B)
{
    ULONG I;

    for (I = 0; I < 32; I++) {
        if (A[I] != B[I]) {
            return A[I] < B[I] ? -1 : 1;
        }
    }
    return 0;
}

VOID
Gta8WpaPtk(_In_reads_(32) const UCHAR Pmk[32],
           _In_reads_(6) const UCHAR Ap[6], _In_reads_(6) const UCHAR Sta[6],
           _In_reads_(32) const UCHAR ANonce[32],
           _In_reads_(32) const UCHAR SNonce[32],
           _Out_writes_(64) UCHAR Ptk[64])
{
    static const UCHAR label[] = "Pairwise key expansion";
    UCHAR Data[76];
    ULONG I;

    if (Gta8Cmp6(Ap, Sta) <= 0) {
        for (I = 0; I < 6; I++) {
            Data[I] = Ap[I];
            Data[6 + I] = Sta[I];
        }
    } else {
        for (I = 0; I < 6; I++) {
            Data[I] = Sta[I];
            Data[6 + I] = Ap[I];
        }
    }
    if (Gta8Cmp32(ANonce, SNonce) <= 0) {
        for (I = 0; I < 32; I++) {
            Data[12 + I] = ANonce[I];
            Data[44 + I] = SNonce[I];
        }
    } else {
        for (I = 0; I < 32; I++) {
            Data[12 + I] = SNonce[I];
            Data[44 + I] = ANonce[I];
        }
    }
    Gta8WpaPrf512(Pmk, label, (ULONG)(sizeof(label) - 1), Data, sizeof(Data), Ptk);
}

VOID
Gta8WpaMic(_In_reads_(16) const UCHAR Kck[16],
           _In_reads_bytes_(Len) const UCHAR *Data, _In_ ULONG Len,
           _Out_writes_(16) UCHAR Mic[16])
{
    UCHAR Digest[20];
    ULONG I;

    Gta8HmacSha1(Kck, 16, Data, Len, Digest);
    for (I = 0; I < 16; I++) {
        Mic[I] = Digest[I];
    }
}

/* ---------------------------------------------------------------- AES-128 */

static const UCHAR g_AesSbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16
};

static UCHAR
Gta8Xt(_In_ UCHAR X)
{
    return (UCHAR)((X << 1) ^ ((X & 0x80) ? 0x1B : 0));
}

static UCHAR
Gta8Gmul(_In_ UCHAR A, _In_ UCHAR B)
{
    UCHAR R = 0;

    while (B != 0) {
        if ((B & 1) != 0) {
            R ^= A;
        }
        A = Gta8Xt(A);
        B >>= 1;
    }
    return R;
}

static VOID
Gta8AesExpandKey(_In_reads_(16) const UCHAR Key[16], _Out_writes_(176) UCHAR Rk[176])
{
    static const UCHAR Rcon[10] = { 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1B, 0x36 };
    ULONG I;

    for (I = 0; I < 16; I++) {
        Rk[I] = Key[I];
    }
    for (I = 4; I < 44; I++) {
        UCHAR T[4];
        UCHAR X = Rk[(I - 1) * 4];
        UCHAR Y = Rk[(I - 1) * 4 + 1];
        UCHAR Z = Rk[(I - 1) * 4 + 2];
        UCHAR W = Rk[(I - 1) * 4 + 3];

        if ((I % 4) == 0) {
            UCHAR G0 = g_AesSbox[Y];
            UCHAR G1 = g_AesSbox[Z];
            UCHAR G2 = g_AesSbox[W];
            UCHAR G3 = g_AesSbox[X];

            X = (UCHAR)(G0 ^ Rcon[I / 4 - 1]);
            Y = G1;
            Z = G2;
            W = G3;
        }
        T[0] = X;
        T[1] = Y;
        T[2] = Z;
        T[3] = W;
        Rk[I * 4] = (UCHAR)(Rk[(I - 4) * 4] ^ T[0]);
        Rk[I * 4 + 1] = (UCHAR)(Rk[(I - 4) * 4 + 1] ^ T[1]);
        Rk[I * 4 + 2] = (UCHAR)(Rk[(I - 4) * 4 + 2] ^ T[2]);
        Rk[I * 4 + 3] = (UCHAR)(Rk[(I - 4) * 4 + 3] ^ T[3]);
    }
}

static VOID
Gta8AesInvMixColumns(_Inout_ UCHAR S[16])
{
    ULONG C;

    for (C = 0; C < 4; C++) {
        UCHAR A0 = S[C * 4];
        UCHAR A1 = S[C * 4 + 1];
        UCHAR A2 = S[C * 4 + 2];
        UCHAR A3 = S[C * 4 + 3];

        S[C * 4] = (UCHAR)(Gta8Gmul(A0, 14) ^ Gta8Gmul(A1, 11) ^
                           Gta8Gmul(A2, 13) ^ Gta8Gmul(A3, 9));
        S[C * 4 + 1] = (UCHAR)(Gta8Gmul(A0, 9) ^ Gta8Gmul(A1, 14) ^
                               Gta8Gmul(A2, 11) ^ Gta8Gmul(A3, 13));
        S[C * 4 + 2] = (UCHAR)(Gta8Gmul(A0, 13) ^ Gta8Gmul(A1, 9) ^
                               Gta8Gmul(A2, 14) ^ Gta8Gmul(A3, 11));
        S[C * 4 + 3] = (UCHAR)(Gta8Gmul(A0, 11) ^ Gta8Gmul(A1, 13) ^
                               Gta8Gmul(A2, 9) ^ Gta8Gmul(A3, 14));
    }
}

VOID
Gta8Aes128Decrypt(_In_reads_(16) const UCHAR Key[16],
                  _In_reads_(16) const UCHAR In[16], _Out_writes_(16) UCHAR Out[16])
{
    UCHAR Rk[176];
    UCHAR InvS[256];
    UCHAR S[16];
    ULONG I, Round;

    Gta8AesExpandKey(Key, Rk);
    for (I = 0; I < 256; I++) {
        InvS[g_AesSbox[I]] = (UCHAR)I;
    }
    for (I = 0; I < 16; I++) {
        S[I] = (UCHAR)(In[I] ^ Rk[160 + I]);
    }
    for (Round = 9; Round >= 1; Round--) {
        UCHAR T[16];

        /* InvShiftRows */
        for (I = 0; I < 16; I++) {
            ULONG Row = I & 3;
            ULONG Col = I >> 2;
            ULONG SrcCol = (Col + 4 - Row) & 3;

            T[I] = InvS[S[Row + SrcCol * 4]];
        }
        for (I = 0; I < 16; I++) {
            S[I] = (UCHAR)(T[I] ^ Rk[Round * 16 + I]);
        }
        Gta8AesInvMixColumns(S);
    }
    {
        UCHAR T[16];

        for (I = 0; I < 16; I++) {
            ULONG Row = I & 3;
            ULONG Col = I >> 2;
            ULONG SrcCol = (Col + 4 - Row) & 3;

            T[I] = InvS[S[Row + SrcCol * 4]];
        }
        for (I = 0; I < 16; I++) {
            Out[I] = (UCHAR)(T[I] ^ Rk[I]);
        }
    }
}

/* RFC 3394 AES key unwrap. InLen must be 8*(n+1), n >= 2 (24 bytes for a
 * 16-byte key). Returns FALSE on bad length or integrity check failure. */
BOOLEAN
Gta8AesUnwrap(_In_reads_(16) const UCHAR Kek[16],
              _In_reads_bytes_(InLen) const UCHAR *In, _In_ ULONG InLen,
              _Out_writes_bytes_to_(*OutLen, *OutLen) UCHAR *Out,
              _Inout_ PULONG OutLen)
{
    UCHAR A[8];
    UCHAR R[16 * 8];
    UCHAR B[16];
    ULONG N, I, J, K;

    if (InLen < 24 || (InLen % 8) != 0 || InLen > 16 * 8 + 8) {
        return FALSE;
    }
    N = InLen / 8 - 1;
    if (*OutLen < N * 8) {
        return FALSE;
    }
    for (I = 0; I < 8; I++) {
        A[I] = In[I];
    }
    for (I = 0; I < N; I++) {
        for (K = 0; K < 8; K++) {
            R[I * 8 + K] = In[(I + 1) * 8 + K];
        }
    }
    /* Unwrap is the exact inverse of wrap: j runs 5..0, i runs n..1. */
    for (J = 6; J-- > 0;) {
        for (I = N; I >= 1; I--) {
            ULONGLONG T = (ULONGLONG)N * J + I;
            UCHAR Buf[16];

            for (K = 0; K < 8; K++) {
                Buf[K] = (UCHAR)(A[K] ^ (UCHAR)(T >> (56 - 8 * K)));
            }
            for (K = 0; K < 8; K++) {
                Buf[8 + K] = R[(I - 1) * 8 + K];
            }
            Gta8Aes128Decrypt(Kek, Buf, B);
            for (K = 0; K < 8; K++) {
                A[K] = B[K];
                R[(I - 1) * 8 + K] = B[8 + K];
            }
        }
    }
    for (I = 0; I < 8; I++) {
        if (A[I] != 0xA6) {
            return FALSE;
        }
    }
    for (I = 0; I < N * 8; I++) {
        Out[I] = R[I];
    }
    *OutLen = N * 8;
    return TRUE;
}
