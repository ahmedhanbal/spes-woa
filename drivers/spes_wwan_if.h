#pragma once
/*
 * Kernel-mode bridge between SpesWifi (which owns the modem & IPA v4.2 data plane)
 * and SpesWwan (standalone NetAdapterCx 2.2 virtual Ethernet / DHCP / ARP cellular adapter).
 */

#define SPES_WWAN_DEV_NAME     L"\\Device\\SpesWwan"

#define IOCTL_SPES_WWAN_ATTACH CTL_CODE(FILE_DEVICE_NETWORK, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SPES_WWAN_DETACH CTL_CODE(FILE_DEVICE_NETWORK, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _SPES_WWAN_CONFIG {
    BOOLEAN Up;
    UINT32  LocalIp4;   /* host byte order: MSB = first octet (e.g. 0x0A010203 = 10.1.2.3) */
    UINT32  MaskIp4;
    UINT32  GwIp4;
    UINT32  Dns1Ip4;
    UINT32  Dns2Ip4;
    UINT32  Mtu;
} SPES_WWAN_CONFIG;

typedef VOID    (*PFN_SPES_WWAN_RX)(PVOID Ctx, const UCHAR *Ip4Pkt, ULONG Len);
typedef BOOLEAN (*PFN_SPES_WWAN_TX)(const UCHAR *Ip4Pkt, ULONG Len);
typedef VOID    (*PFN_SPES_WWAN_GETCFG)(SPES_WWAN_CONFIG *OutCfg);

/* SpesWifi is going away: called at PASSIVE_LEVEL, returns after the last use of TxFn/GetCfgFn and of the handle */
typedef VOID    (*PFN_SPES_WWAN_GONE)(VOID);

typedef struct _SPES_WWAN_ATTACH_IN {
    PFN_SPES_WWAN_RX   RxFn;
    PVOID              RxCtx;
    PFN_SPES_WWAN_GONE HostGoneFn;
} SPES_WWAN_ATTACH_IN;

typedef struct _SPES_WWAN_ATTACH_OUT {
    PFN_SPES_WWAN_TX     TxFn;
    PFN_SPES_WWAN_GETCFG GetCfgFn;
} SPES_WWAN_ATTACH_OUT;
