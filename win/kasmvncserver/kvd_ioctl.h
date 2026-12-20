/* Copied unchanged from the Kasm Virtual Display driver repository
 * (kasmvnc-virtual-display-driver, include/kvd_ioctl.h, commit ae7463c).
 * Keep it in step with the driver: the protocol version is checked at run
 * time. Licensing of this header is pending with Kasm legal (see below).
 */
/*
 * kvd_ioctl.h - control protocol of the Kasm Virtual Display driver.
 *
 * Copyright (c) Kasm Technologies. Licence to be decided by Kasm legal; see NOTICE.md.
 *
 * Shared by the driver (driver/) and its clients (tools/kvdctl, later kasmvncserver). Plain C, no
 * dependencies beyond <windows.h> / <winioctl.h>, so a client can copy it as-is.
 *
 * Model
 * -----
 * The driver exposes one device interface (GUID_DEVINTERFACE_KASM_VIRTUAL_DISPLAY). The device's security
 * descriptor (set by the INF) lets only SYSTEM and Administrators open it. A client opens it with
 * GENERIC_READ | GENERIC_WRITE and sends the IOCTLs below; all are METHOD_BUFFERED and need read+write access.
 *
 * The driver manages up to KVD_MAX_MONITORS virtual monitors, each in a slot named by its monitor id
 * (0..KVD_MAX_MONITORS-1). The id is the client's handle for "screen N" (KasmVNC: one per client screen / browser
 * window); it is stable for the monitor's lifetime, including across SET_MODE. Lifecycle:
 *
 *   SET_RENDER_ADAPTER (optional, best before the first ADD; shared by all monitors)
 *   ADD_MONITOR(id|ANY, w, h, hz, watchdog) -> monitor arrives; reply carries its id, OsAdapterLuid + OsTargetId
 *   PING every < watchdog/2                -> keeps ALL monitors alive (one heartbeat per controller)
 *   SET_MODE(id, w, h, hz)                 -> that monitor departs and re-arrives with a one-mode list; NEW target id
 *   REMOVE_MONITOR(id|ALL)                 -> monitor(s) depart
 *
 * Where each monitor sits on the desktop (position, which one is primary) is not the driver's business: the client
 * sets it with SetDisplayConfig (see `kvdctl layout`). Windows saves it per set of monitors.
 *
 * If no PING (or any other IOCTL) arrives for watchdogTimeoutMs, the driver removes every monitor, so a crashed
 * server cannot leave invisible monitors holding windows.
 *
 * Every input structure starts with a `version` field that must equal KVD_PROTOCOL_VERSION; the driver
 * rejects anything else with ERROR_REVISION_MISMATCH (STATUS_REVISION_MISMATCH).
 * Version history: 1 = one monitor; 2 = monitor ids, up to KVD_MAX_MONITORS.
 */
#pragma once

#include <windows.h>
#include <winioctl.h>

#ifdef __cplusplus
extern "C" {
#endif

/* {ba5dcbc6-dae0-46b8-a1fa-f3e5a3cc6390}. selectany: defined in every includer and merged by the linker, so
 * clients need no <initguid.h> include-order tricks. */
DECLSPEC_SELECTANY extern const GUID GUID_DEVINTERFACE_KASM_VIRTUAL_DISPLAY =
    { 0xba5dcbc6, 0xdae0, 0x46b8, { 0xa1, 0xfa, 0xf3, 0xe5, 0xa3, 0xcc, 0x63, 0x90 } };

#define KVD_PROTOCOL_VERSION      2u

/* Hardware ID / software-device names. Must match driver/KasmVirtualDisplay.inf. */
#define KVD_HARDWARE_ID           L"KasmVirtualDisplay"
#define KVD_SWDEVICE_ENUMERATOR   L"KasmVirtualDisplay"
#define KVD_SWDEVICE_INSTANCE     L"KVD0"   /* device instance path: SWD\KasmVirtualDisplay\KVD0 */

/* Limits enforced by the driver. */
#define KVD_MAX_MONITORS          16u
#define KVD_MONITOR_ID_ANY        0xFFFFFFFFu   /* ADD_MONITOR: use the lowest free id */
#define KVD_MONITOR_ID_ALL        0xFFFFFFFFu   /* REMOVE_MONITOR: remove every monitor */
#define KVD_MIN_WIDTH             640u
#define KVD_MIN_HEIGHT            480u
#define KVD_MAX_WIDTH             7680u
#define KVD_MAX_HEIGHT            4320u
#define KVD_MIN_REFRESH_HZ        24u
#define KVD_MAX_REFRESH_HZ        240u
#define KVD_DEFAULT_REFRESH_HZ    60u
#define KVD_MIN_WATCHDOG_MS       1000u
#define KVD_MAX_WATCHDOG_MS       60000u
#define KVD_DEFAULT_WATCHDOG_MS   5000u

/* Vendor device type (0x8000-0xFFFF is reserved for vendors) and function codes (0x800-0xFFF). */
#define KVD_DEVICE_TYPE           0x8B4Du
#define KVD_IOCTL(fn)             CTL_CODE(KVD_DEVICE_TYPE, (fn), METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

/* in: KVD_ADD_MONITOR_IN        out: KVD_MONITOR_INFO
 * Fails with STATUS_OBJECT_NAME_COLLISION (ERROR_ALREADY_EXISTS) if the id is taken, STATUS_NO_MORE_ENTRIES
 * (ERROR_NO_MORE_ITEMS) if every slot is. The watchdog timeout applies to the whole driver: the last ADD that gives one sets it. */
#define IOCTL_KVD_ADD_MONITOR        KVD_IOCTL(0x800)
/* in: KVD_MONITOR_ID_IN         out: none   (STATUS_NOT_FOUND if that id has no monitor) */
#define IOCTL_KVD_REMOVE_MONITOR     KVD_IOCTL(0x801)
/* in: KVD_SET_MODE_IN           out: KVD_MONITOR_INFO  (re-adds the monitor; same id, target id may change) */
#define IOCTL_KVD_SET_MODE           KVD_IOCTL(0x802)
/* in: KVD_SET_RENDER_ADAPTER_IN out: none */
#define IOCTL_KVD_SET_RENDER_ADAPTER KVD_IOCTL(0x803)
/* in: KVD_HEADER                out: none */
#define IOCTL_KVD_PING               KVD_IOCTL(0x804)
/* in: KVD_HEADER                out: KVD_STATUS */
#define IOCTL_KVD_GET_STATUS         KVD_IOCTL(0x805)

#pragma pack(push, 8)

typedef struct KVD_HEADER {
    UINT32 version;                 /* KVD_PROTOCOL_VERSION */
} KVD_HEADER;

typedef struct KVD_ADD_MONITOR_IN {
    UINT32 version;
    UINT32 monitorId;               /* 0..KVD_MAX_MONITORS-1, or KVD_MONITOR_ID_ANY */
    UINT32 width;                   /* KVD_MIN_WIDTH..KVD_MAX_WIDTH */
    UINT32 height;                  /* KVD_MIN_HEIGHT..KVD_MAX_HEIGHT */
    UINT32 refreshHz;               /* 0 = KVD_DEFAULT_REFRESH_HZ */
    UINT32 watchdogTimeoutMs;       /* 0 = keep the current timeout (KVD_DEFAULT_WATCHDOG_MS if no monitor is present);
                                       else KVD_MIN..KVD_MAX_WATCHDOG_MS */
} KVD_ADD_MONITOR_IN;

typedef struct KVD_MONITOR_ID_IN {
    UINT32 version;
    UINT32 monitorId;               /* 0..KVD_MAX_MONITORS-1; REMOVE also accepts KVD_MONITOR_ID_ALL */
} KVD_MONITOR_ID_IN;

typedef struct KVD_SET_MODE_IN {
    UINT32 version;
    UINT32 monitorId;
    UINT32 width;
    UINT32 height;
    UINT32 refreshHz;               /* 0 = keep the current refresh rate */
} KVD_SET_MODE_IN;

typedef struct KVD_SET_RENDER_ADAPTER_IN {
    UINT32 version;
    UINT32 reserved;
    LUID   adapterLuid;             /* DXGI_ADAPTER_DESC1::AdapterLuid; {0,0} = no preference */
} KVD_SET_RENDER_ADAPTER_IN;

/*
 * Where the OS exposed a monitor. Use (osAdapterLuid, osTargetId) to find the monitor's path with
 * QueryDisplayConfig (targetInfo.adapterId / targetInfo.id), then its GDI name (\\.\DISPLAYn) with
 * DisplayConfigGetDeviceInfo(DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME), then the DXGI output whose
 * DXGI_OUTPUT_DESC::DeviceName matches. Never rely on output indexes: they change when monitors come and go.
 */
typedef struct KVD_MONITOR_INFO {
    UINT32 version;
    UINT32 monitorId;
    UINT32 present;                 /* 1 if this slot has an arrived monitor; other fields valid only then */
    UINT32 width;
    UINT32 height;
    UINT32 refreshHz;
    LUID   osAdapterLuid;           /* the indirect display adapter (NOT the render GPU); same for all monitors */
    UINT32 osTargetId;
    UINT32 generation;              /* driver-wide arrival counter at this monitor's arrival; changes on re-add */
} KVD_MONITOR_INFO;

typedef struct KVD_STATUS {
    UINT32 version;
    UINT32 driverVersion;           /* KVD_PROTOCOL_VERSION the driver speaks */
    UINT32 adapterReady;            /* 1 once IddCx finished initialising the adapter */
    UINT32 monitorCount;            /* monitors currently arrived */
    UINT32 maxMonitors;             /* KVD_MAX_MONITORS */
    UINT32 reserved;
    LUID   preferredRenderAdapter;  /* last SET_RENDER_ADAPTER value, {0,0} if none */
    LUID   actualRenderAdapter;     /* LUID IddCx gave in the last AssignSwapChain, {0,0} if none yet */
    UINT32 watchdogTimeoutMs;
    UINT32 msSinceLastPing;
    UINT32 watchdogRemovals;        /* how many times the watchdog has removed the monitors since load */
    UINT32 reserved2;
    KVD_MONITOR_INFO monitors[KVD_MAX_MONITORS];   /* indexed by monitor id */
} KVD_STATUS;

#pragma pack(pop)

#ifdef __cplusplus
}
#endif
