/* ta.c: SpesAudio (\\.\SpesAudio) client, PASSIVE_LEVEL only */
#pragma once

BOOLEAN  TaAdspReady(VOID);
VOID     TaClose(VOID);
VOID     TaDown(VOID);
NTSTATUS TaWr(ULONGLONG Pa, ULONG Value);
ULONG    TaRd(ULONGLONG Pa);
NTSTATUS TaI2cWrite(UCHAR Addr, UCHAR Reg, UCHAR Value);
VOID     TaSleep(ULONG Ms);
NTSTATUS TaI2cList(UCHAR Addr, const UCHAR (*Pairs)[2], ULONG N, ULONG *Done);
NTSTATUS TaApr(UCHAR Svc, USHORT SrcPort, USHORT DstPort, ULONG Opcode, const ULONG *Dw, ULONG N,
               ULONG *RspOpcode, ULONG *Rsp, ULONG MaxWords, ULONG TimeoutMs);
