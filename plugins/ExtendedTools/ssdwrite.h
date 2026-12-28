#ifndef ET_SSDWRITE_H
#define ET_SSDWRITE_H

struct _ET_ETW_DISK_EVENT;

VOID EtSsdWriteInitialization(VOID);
VOID EtSsdWriteUninitialization(VOID);
VOID EtSsdWriteProcessesUpdated(VOID);

VOID EtSsdWriteProcessDiskEvent(
    _In_ struct _ET_ETW_DISK_EVENT *Event
    );

VOID EtInitializeSsdWriteTab(VOID);

#endif
