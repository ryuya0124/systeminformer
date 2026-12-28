#ifndef ET_APPHISTORY_H
#define ET_APPHISTORY_H

#define ET_APP_HISTORY_SAVE_INTERVAL_MS (30ULL * 60ULL * 1000ULL)

VOID EtAppHistoryInitialization(VOID);
VOID EtAppHistoryUninitialization(VOID);
VOID EtAppHistoryProcessesUpdated(VOID);
VOID EtInitializeAppHistoryTab(VOID);

#endif
