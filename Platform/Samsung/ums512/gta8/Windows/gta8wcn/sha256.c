/*
 * sha256.c - standalone SHA-256 and the UWE5622 bind-verify response
 * (protocol section 3.4.1), used when the firmware answers the boot
 * handshake with state 0xF0F0F0F6.
 */

#include <ntddk.h>
#include "gta8wcn.h"

typedef struct _GTA8_SHA256_CTX {
    ULONG State[8];
    ULONGLONG Bytes;
    UCHAR Block[64];
    ULONG Used;
} GTA8_SHA256_CTX;

static const ULONG Gta8ShaK[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

static ULONG
Ror32(_In_ ULONG X, _In_ ULONG N)
{
    return (X >> N) | (X << (32 - N));
}

static VOID
Gta8ShaTransform(_Inout_ GTA8_SHA256_CTX *C, _In_reads_(64) const UCHAR *P)
{
    ULONG W[64];
    ULONG A, B, Cc, D, E, F, G, H, T1, T2;
    ULONG I;

    for (I = 0; I < 16; I++) {
        W[I] = ((ULONG)P[4 * I] << 24) | ((ULONG)P[4 * I + 1] << 16) |
               ((ULONG)P[4 * I + 2] << 8) | (ULONG)P[4 * I + 3];
    }
    for (I = 16; I < 64; I++) {
        ULONG S0 = Ror32(W[I - 15], 7) ^ Ror32(W[I - 15], 18) ^ (W[I - 15] >> 3);
        ULONG S1 = Ror32(W[I - 2], 17) ^ Ror32(W[I - 2], 19) ^ (W[I - 2] >> 10);
        W[I] = W[I - 16] + S0 + W[I - 7] + S1;
    }

    A = C->State[0];
    B = C->State[1];
    Cc = C->State[2];
    D = C->State[3];
    E = C->State[4];
    F = C->State[5];
    G = C->State[6];
    H = C->State[7];

    for (I = 0; I < 64; I++) {
        ULONG S1 = Ror32(E, 6) ^ Ror32(E, 11) ^ Ror32(E, 25);
        ULONG Ch = (E & F) ^ ((~E) & G);
        ULONG S0 = Ror32(A, 2) ^ Ror32(A, 13) ^ Ror32(A, 22);
        ULONG Maj = (A & B) ^ (A & Cc) ^ (B & Cc);

        T1 = H + S1 + Ch + Gta8ShaK[I] + W[I];
        T2 = S0 + Maj;

        H = G;
        G = F;
        F = E;
        E = D + T1;
        D = Cc;
        Cc = B;
        B = A;
        A = T1 + T2;
    }

    C->State[0] += A;
    C->State[1] += B;
    C->State[2] += Cc;
    C->State[3] += D;
    C->State[4] += E;
    C->State[5] += F;
    C->State[6] += G;
    C->State[7] += H;
}

VOID
Gta8Sha256(_In_reads_bytes_(Len) const UCHAR *Data, _In_ ULONG Len, _Out_writes_(32) UCHAR Out[32])
{
    GTA8_SHA256_CTX C;
    ULONG I, Off;
    ULONGLONG Bits;

    C.State[0] = 0x6a09e667;
    C.State[1] = 0xbb67ae85;
    C.State[2] = 0x3c6ef372;
    C.State[3] = 0xa54ff53a;
    C.State[4] = 0x510e527f;
    C.State[5] = 0x9b05688c;
    C.State[6] = 0x1f83d9ab;
    C.State[7] = 0x5be0cd19;
    C.Used = 0;
    C.Bytes = 0;

    for (Off = 0; Off < Len; Off++) {
        C.Block[C.Used++] = Data[Off];
        if (C.Used == 64) {
            Gta8ShaTransform(&C, C.Block);
            C.Bytes += 64;
            C.Used = 0;
        }
    }
    C.Bytes += C.Used;

    C.Block[C.Used++] = 0x80;
    if (C.Used > 56) {
        while (C.Used < 64) {
            C.Block[C.Used++] = 0;
        }
        Gta8ShaTransform(&C, C.Block);
        C.Used = 0;
    }
    while (C.Used < 56) {
        C.Block[C.Used++] = 0;
    }
    Bits = C.Bytes * 8;
    for (I = 0; I < 8; I++) {
        C.Block[56 + I] = (UCHAR)(Bits >> (56 - 8 * I));
    }
    Gta8ShaTransform(&C, C.Block);

    for (I = 0; I < 8; I++) {
        Out[4 * I] = (UCHAR)(C.State[I] >> 24);
        Out[4 * I + 1] = (UCHAR)(C.State[I] >> 16);
        Out[4 * I + 2] = (UCHAR)(C.State[I] >> 8);
        Out[4 * I + 3] = (UCHAR)C.State[I];
    }
}

static UCHAR
Gta8Maj(_In_ UCHAR A, _In_ UCHAR B, _In_ UCHAR C)
{
    return (UCHAR)((A & B) ^ (A & C) ^ (B & C));
}

static UCHAR
Gta8Ch(_In_ UCHAR A, _In_ UCHAR B, _In_ UCHAR C)
{
    return (UCHAR)((A & B) ^ ((UCHAR)(~A) & C));
}

static VOID
Gta8Expand(_In_reads_(4) const UCHAR S[4], _Out_writes_(36) UCHAR E[36])
{
    UCHAR D[32];
    ULONG J;

    Gta8Sha256(S, 4, D);
    for (J = 0; J < 4; J++) {
        RtlCopyMemory(E + 9 * J, D + 8 * J, 8);
        E[9 * J + 8] = S[J];
    }
}

VOID
Gta8BindVerify(_In_reads_(16) const UCHAR Challenge[16], _Out_writes_(16) UCHAR Response[16])
{
    UCHAR S1[4], E1[36], T[12], S2[4], E2[36];
    ULONG I, J;

    for (J = 0; J < 4; J++) {
        S1[J] = (UCHAR)(Gta8Maj(Challenge[3 * J], Challenge[3 * J + 1], Challenge[3 * J + 2]) ^
                        Challenge[12 + J]);
    }
    Gta8Expand(S1, E1);
    for (I = 0; I < 12; I++) {
        T[I] = Gta8Maj(E1[3 * I], E1[3 * I + 1], E1[3 * I + 2]);
    }
    for (J = 0; J < 4; J++) {
        S2[J] = Gta8Ch(T[3 * J], T[3 * J + 1], T[3 * J + 2]);
    }
    Gta8Expand(S2, E2);
    for (I = 0; I < 12; I++) {
        Response[I] = Gta8Ch(E2[3 * I], E2[3 * I + 1], E2[3 * I + 2]);
    }
    for (J = 0; J < 4; J++) {
        Response[12 + J] = (UCHAR)(Gta8Maj(Response[3 * J], Response[3 * J + 1], Response[3 * J + 2]) ^
                                   S2[J]);
    }
}
