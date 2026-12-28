#include "exttools.h"
#include "etwmon.h"
#include <toolstatusintf.h>

typedef struct _ET_HISTORY_USAGE
{
    ULONG64 CpuTime;
    ULONG64 Network;
    ULONG64 DiskRead;
    ULONG64 DiskWrite;
} ET_HISTORY_USAGE, *PET_HISTORY_USAGE;

typedef struct _ET_HISTORY_IO
{
    HANDLE ProcessId;
    LARGE_INTEGER FirstSeen;
    ET_HISTORY_USAGE Usage;
} ET_HISTORY_IO, *PET_HISTORY_IO;

typedef struct _ET_HISTORY_APP
{
    PPH_STRING Key;
    PPH_STRING Name;
    PPH_STRING Path;
    ET_HISTORY_USAGE Total;
    ET_HISTORY_USAGE Saved;
    LONG ImageIndex;
    BOOLEAN StoreApp;
    BOOLEAN Changed;
} ET_HISTORY_APP, *PET_HISTORY_APP;

static PH_QUEUED_LOCK EtpHistoryIoLock = PH_QUEUED_LOCK_INIT;
static PPH_HASHTABLE EtpPendingIo;
static PPH_HASHTABLE EtpSpareIo;

// ここから下の状態はメインスレッドだけで更新する。
static PPH_HASHTABLE EtpHistoryApps;
static PPH_STRING EtpHistorySince;
static PPH_STRING EtpHistoryDirectory;
static PPH_STRING EtpBaseFile;
static PPH_STRING EtpDeltaFile;
static PPH_STRING EtpMarkerFile;
static PPH_STRING EtpTemporaryFile;
static ULONG64 EtpHistoryLastSave;
static ULONG64 EtpHistorySequence;
static BOOLEAN EtpHistoryDirty;
static BOOLEAN EtpHistoryNeedsCompaction;
static BOOLEAN EtpHistoryDeltaExists;
static BOOLEAN EtpHistoryPendingCleanup;
static BOOLEAN EtpHistoryReadError;
static BOOLEAN EtpHistorySaveError;
static BOOLEAN EtpHistorySelected;
static HWND EtpHistoryWindow;
static HWND EtpHistoryList;

static VOID EtpRefreshHistory(_In_ BOOLEAN Rebuild);

static BOOLEAN NTAPI EtpHistoryIoEqual(
    _In_ PVOID Entry1,
    _In_ PVOID Entry2
    )
{
    return ((PET_HISTORY_IO)Entry1)->ProcessId == ((PET_HISTORY_IO)Entry2)->ProcessId;
}

static ULONG NTAPI EtpHistoryIoHash(
    _In_ PVOID Entry
    )
{
    return PhHashInt32(HandleToUlong(((PET_HISTORY_IO)Entry)->ProcessId));
}

static VOID EtpRecordHistoryIo(
    _In_opt_ HANDLE ProcessId,
    _In_ ULONG Type,
    _In_ ULONG Size
    )
{
    ET_HISTORY_IO key = { 0 };

    if (!Size)
        return;

    key.ProcessId = ProcessId;
    PhAcquireQueuedLockExclusive(&EtpHistoryIoLock);

    if (EtpPendingIo)
    {
        BOOLEAN added;
        PET_HISTORY_IO io = PhAddEntryHashtableEx(EtpPendingIo, &key, &added);

        // 共有メモリの時刻を PID ごとに一度だけ読み、集計までの PID 再利用を検出する。
        if (added)
            PhQuerySystemTime(&io->FirstSeen);

        switch (Type)
        {
        case EtEtwDiskReadType:
            io->Usage.DiskRead += Size;
            break;
        case EtEtwDiskWriteType:
            io->Usage.DiskWrite += Size;
            break;
        case EtEtwNetworkReceiveType:
        case EtEtwNetworkSendType:
            io->Usage.Network += Size;
            break;
        }
    }

    PhReleaseQueuedLockExclusive(&EtpHistoryIoLock);
}

VOID EtAppHistoryProcessDiskEvent(
    _In_ PET_ETW_DISK_EVENT Event
    )
{
    EtpRecordHistoryIo(Event->ClientId.UniqueProcess, Event->Type, Event->TransferSize);
}

VOID EtAppHistoryProcessNetworkEvent(
    _In_ PET_ETW_NETWORK_EVENT Event
    )
{
    EtpRecordHistoryIo(Event->ClientId.UniqueProcess, Event->Type, Event->TransferSize);
}

static PPH_HASHTABLE EtpSwapHistoryIo(
    _In_ BOOLEAN Closing
    )
{
    PPH_HASHTABLE batch;

    PhAcquireQueuedLockExclusive(&EtpHistoryIoLock);
    batch = EtpPendingIo;
    EtpPendingIo = Closing ? NULL : EtpSpareIo;
    PhReleaseQueuedLockExclusive(&EtpHistoryIoLock);

    return batch;
}

static BOOLEAN NTAPI EtpHistoryAppEqual(
    _In_ PVOID Entry1,
    _In_ PVOID Entry2
    )
{
    return PhEqualString((*(PET_HISTORY_APP*)Entry1)->Key, (*(PET_HISTORY_APP*)Entry2)->Key, TRUE);
}

static ULONG NTAPI EtpHistoryAppHash(
    _In_ PVOID Entry
    )
{
    return PhHashStringRef(&(*(PET_HISTORY_APP*)Entry)->Key->sr, TRUE);
}

static PET_HISTORY_APP EtpGetHistoryApp(
    _In_opt_ PPH_STRING FileName
    )
{
    ET_HISTORY_APP lookup = { 0 };
    PET_HISTORY_APP app = &lookup;
    PET_HISTORY_APP *entry;

    // 空のキーをカーネル専用とし、表示用のパス変換はタブの選択時まで遅らせる。
    lookup.Key = FileName ? PhReferenceObject(FileName) : PhReferenceEmptyString();
    entry = PhFindEntryHashtable(EtpHistoryApps, &app);
    if (entry)
    {
        PhDereferenceObject(lookup.Key);
        return *entry;
    }

    // ハッシュテーブルが拡張されてもプロセスと一覧が参照するアドレスを変えない。
    app = PhAllocateZero(sizeof(ET_HISTORY_APP));
    app->Key = lookup.Key;
    // カーネルのキーは空のままにし、英語名も検索用に残す。
    app->Name = app->Key->Length ? PhGetBaseName(app->Key) : PhCreateString(L"System (Kernel)");
    app->ImageIndex = -1;
    PhAddEntryHashtable(EtpHistoryApps, &app);
    return app;
}

static BOOLEAN EtpAddHistoryUsage(
    _Inout_ PET_HISTORY_APP App,
    _In_ PET_HISTORY_USAGE Usage,
    _In_ BOOLEAN StoreApp
    )
{
    if (Usage->CpuTime > ULONG64_MAX - App->Total.CpuTime ||
        Usage->Network > ULONG64_MAX - App->Total.Network ||
        Usage->DiskRead > ULONG64_MAX - App->Total.DiskRead ||
        Usage->DiskWrite > ULONG64_MAX - App->Total.DiskWrite)
        return FALSE;

    App->Total.CpuTime += Usage->CpuTime;
    App->Total.Network += Usage->Network;
    App->Total.DiskRead += Usage->DiskRead;
    App->Total.DiskWrite += Usage->DiskWrite;
    App->StoreApp |= StoreApp;
    App->Changed = TRUE;
    EtpHistoryDirty = TRUE;
    return TRUE;
}

static VOID EtpCollectHistory(
    _In_ BOOLEAN Closing,
    _In_ BOOLEAN SampleCpu
    )
{
    PPH_HASHTABLE batch = EtpSwapHistoryIo(Closing);
    PLIST_ENTRY link;
    PET_HISTORY_IO io;
    ULONG enumeration = 0;

    // ETW のロックを解放してから、既存のプロセス一覧を一度だけ走査する。
    PhAcquireQueuedLockShared(&EtProcessBlockListLock);

    for (link = EtProcessBlockListHead.Flink; link != &EtProcessBlockListHead; link = link->Flink)
    {
        PET_PROCESS_BLOCK block = CONTAINING_RECORD(link, ET_PROCESS_BLOCK, ListEntry);
        PPH_PROCESS_ITEM process = block->ProcessItem;
        ET_HISTORY_IO key = { 0 };
        ET_HISTORY_USAGE usage = { 0 };

        if (!process->Record || (process->State & PH_PROCESS_ITEM_REMOVED) ||
            (process->ProcessId != SYSTEM_PROCESS_ID && PhIsNullOrEmptyString(process->FileName)))
            continue;

        if (SampleCpu)
        {
            ULONG sequence = process->TimeSequenceNumber;
            PH_UINT64_DELTA kernel = process->CpuKernelDelta;
            PH_UINT64_DELTA user = process->CpuUserDelta;

            // 新規プロセスの初回差分は起動以来の累計。通知が重複した場合も再加算しない。
            if (ProcessesUpdatedCount > 1 && block->HaveHistorySample && block->HistorySequence != sequence &&
                kernel.Delta <= kernel.Value && user.Delta <= user.Value && kernel.Delta <= ULONG64_MAX - user.Delta)
                usage.CpuTime = kernel.Delta + user.Delta;

            block->HaveHistorySample = TRUE;
            block->HistorySequence = sequence;
        }

        key.ProcessId = process->ProcessId;
        io = batch->Count ? PhFindEntryHashtable(batch, &key) : NULL;
        if (io && process->CreateTime.QuadPart <= io->FirstSeen.QuadPart)
        {
            usage.Network = io->Usage.Network;
            usage.DiskRead = io->Usage.DiskRead;
            usage.DiskWrite = io->Usage.DiskWrite;
            PhRemoveEntryHashtable(batch, &key);
        }

        if (!usage.CpuTime && !usage.Network && !usage.DiskRead && !usage.DiskWrite)
            continue;

        if (!block->HistoryApp)
            block->HistoryApp = EtpGetHistoryApp(process->ProcessId == SYSTEM_PROCESS_ID ? NULL : process->FileName);

        EtpAddHistoryUsage(block->HistoryApp, &usage, !!process->IsPackagedProcess);
    }

    PhReleaseQueuedLockShared(&EtProcessBlockListLock);

    // 既に終了した PID や所属不明の通信・ディスク操作は既存の統計と同様にカーネルへ集約する。
    while (PhEnumHashtable(batch, (PVOID*)&io, &enumeration))
        EtpAddHistoryUsage(EtpGetHistoryApp(NULL), &io->Usage, FALSE);

    if (Closing)
        PhDereferenceObject(batch);
    else
    {
        PhClearHashtable(batch);
        EtpSpareIo = batch;
    }
}

static VOID EtpClearHistoryApps(VOID)
{
    PLIST_ENTRY link;
    PET_HISTORY_APP *entry;
    ULONG enumeration = 0;

    PhAcquireQueuedLockShared(&EtProcessBlockListLock);
    for (link = EtProcessBlockListHead.Flink; link != &EtProcessBlockListHead; link = link->Flink)
    {
        PET_PROCESS_BLOCK block = CONTAINING_RECORD(link, ET_PROCESS_BLOCK, ListEntry);

        block->HistoryApp = NULL;
        block->HaveHistorySample = FALSE;
    }
    PhReleaseQueuedLockShared(&EtProcessBlockListLock);

    while (PhEnumHashtable(EtpHistoryApps, (PVOID*)&entry, &enumeration))
    {
        PET_HISTORY_APP app = *entry;

        PhDereferenceObject(app->Key);
        PhDereferenceObject(app->Name);
        PhClearReference((PVOID*)&app->Path);
        PhFree(app);
    }
    PhClearHashtable(EtpHistoryApps);
}

static PPH_STRING EtpHistoryToday(VOID)
{
    SYSTEMTIME time;

    GetLocalTime(&time);
    return PhFormatString(L"%04u-%02u-%02u", time.wYear, time.wMonth, time.wDay);
}

static PPH_STRING EtpHistoryCpuText(
    _In_ ULONG64 Ticks
    )
{
    ULONG64 seconds = Ticks / 10000000ULL;

    return PhFormatString(L"%I64u:%02u:%02u", seconds / 3600, (UINT)(seconds / 60 % 60), (UINT)(seconds % 60));
}

static BOOLEAN EtpHistoryMatchesFilter(
    _In_ PET_HISTORY_APP App,
    _In_ BOOLEAN StoreOnly
    )
{
    return !StoreOnly || App->StoreApp;
}

// 各追記は開始日と連番で始まり、End 行で確定する。パスは最後の列に置く。
static VOID EtpAppendHistoryPath(
    _Inout_ PPH_STRING_BUILDER Builder,
    _In_ PCWSTR Path
    )
{
    for (; *Path; Path++)
    {
        switch (*Path)
        {
        case L'%': PhAppendStringBuilder2(Builder, L"%25"); break;
        case L'\t': PhAppendStringBuilder2(Builder, L"%09"); break;
        case L'\r': PhAppendStringBuilder2(Builder, L"%0D"); break;
        case L'\n': PhAppendStringBuilder2(Builder, L"%0A"); break;
        default: PhAppendCharStringBuilder(Builder, *Path); break;
        }
    }
}

static BOOLEAN EtpReadHistoryNumber(
    _Inout_ PWSTR *Cursor,
    _In_ WCHAR Separator,
    _Out_ PULONG64 Value
    )
{
    PWSTR p = *Cursor;
    ULONG64 result = 0;

    while (*p >= L'0' && *p <= L'9')
    {
        ULONG digit = (ULONG)(*p++ - L'0');

        if (result > (ULONG64_MAX - digit) / 10)
            return FALSE;
        result = result * 10 + digit;
    }

    if (p == *Cursor || *p != Separator)
        return FALSE;

    *Value = result;
    *Cursor = p + 1;
    return TRUE;
}

static BOOLEAN EtpLoadHistoryRow(
    _Inout_ PWSTR Row
    )
{
    ET_HISTORY_USAGE usage;
    ULONG64 store;
    PWSTR path;
    PWSTR out;
    PPH_STRING key;
    PET_HISTORY_APP app;

    if (!EtpReadHistoryNumber(&Row, L'\t', &usage.CpuTime) ||
        !EtpReadHistoryNumber(&Row, L'\t', &usage.Network) ||
        !EtpReadHistoryNumber(&Row, L'\t', &usage.DiskRead) ||
        !EtpReadHistoryNumber(&Row, L'\t', &usage.DiskWrite) ||
        !EtpReadHistoryNumber(&Row, L'\t', &store) || store > 1)
        return FALSE;

    path = out = Row;
    while (*Row)
    {
        if (*Row == L'%')
        {
            if (wcsncmp(Row, L"%25", 3) == 0) *out++ = L'%';
            else if (wcsncmp(Row, L"%09", 3) == 0) *out++ = L'\t';
            else if (wcsncmp(Row, L"%0D", 3) == 0) *out++ = L'\r';
            else if (wcsncmp(Row, L"%0A", 3) == 0) *out++ = L'\n';
            else return FALSE;
            Row += 3;
        }
        else
        {
            if (*Row == L'\t' || *Row == L'\n' || *Row == L'\r')
                return FALSE;
            *out++ = *Row++;
        }
    }
    *out = UNICODE_NULL;

    key = PhCreateString(path);
    app = EtpGetHistoryApp(key);
    PhDereferenceObject(key);
    return EtpAddHistoryUsage(app, &usage, (BOOLEAN)store);
}

static BOOLEAN EtpValidHistoryDate(
    _In_ PCWSTR Date
    )
{
    ULONG value = 0;
    SYSTEMTIME time = { 0 };
    FILETIME fileTime;

    for (ULONG i = 0; i < 10; i++)
    {
        if (i == 4 || i == 7)
        {
            if (Date[i] != L'-')
                return FALSE;
        }
        else
        {
            if (Date[i] < L'0' || Date[i] > L'9')
                return FALSE;
            value = value * 10 + (ULONG)(Date[i] - L'0');
        }
    }

    time.wYear = (USHORT)(value / 10000);
    time.wMonth = (USHORT)(value / 100 % 100);
    time.wDay = (USHORT)(value % 100);
    return !!SystemTimeToFileTime(&time, &fileTime);
}

static BOOLEAN EtpLoadHistoryBatch(
    _Inout_ PWSTR Text,
    _In_ BOOLEAN Delta,
    _In_ ULONG64 CompactedSequence
    )
{
    PWSTR date;
    PWSTR row;
    ULONG64 sequence;

    if (wcsncmp(Text, L"Since: ", 7) != 0)
        return FALSE;
    date = Text + 7;
    if (!EtpValidHistoryDate(date) || date[10] != L'\t')
        return FALSE;
    date[10] = UNICODE_NULL;
    row = date + 11;

    if (!EtpReadHistoryNumber(&row, L'\r', &sequence) || *row++ != L'\n')
        return FALSE;

    if (EtpHistorySince)
    {
        if (wcscmp(EtpHistorySince->Buffer, date) != 0)
            return FALSE;
    }
    else
    {
        EtpHistorySince = PhCreateString(date);
    }

    // 置換後、差分削除前に終了した場合も、新たに追記した分だけを反映する。
    if (Delta && EtpHistoryPendingCleanup && sequence <= CompactedSequence)
        return TRUE;
    if (Delta && sequence <= EtpHistorySequence)
        return FALSE;

    while (*row)
    {
        PWSTR end = wcsstr(row, L"\r\n");

        if (!end)
            return FALSE;
        *end = UNICODE_NULL;
        if (!EtpLoadHistoryRow(row))
            return FALSE;
        row = end + 2;
    }

    EtpHistorySequence = sequence;
    if (Delta)
        EtpHistoryNeedsCompaction = TRUE;
    return TRUE;
}

static BOOLEAN EtpLoadHistoryFile(
    _In_ PPH_STRING FileName,
    _In_ BOOLEAN Delta
    )
{
    NTSTATUS status;
    PPH_BYTES contents = NULL;
    ULONG64 compactedSequence = EtpHistorySequence;
    PCSTR batch;
    BOOLEAN success = TRUE;

    // UTF-8 の多バイト文字の途中で追記が途切れても、確定済みの区間は復元できるようにする。
    status = PhFileReadAllTextWin32((PVOID*)&contents, FileName->Buffer, FALSE);
    if (!NT_SUCCESS(status) || !contents)
        return status == STATUS_OBJECT_NAME_NOT_FOUND || status == STATUS_OBJECT_PATH_NOT_FOUND;

    if (Delta)
        EtpHistoryDeltaExists = TRUE;
    batch = contents->Buffer;
    if (strlen(batch) != contents->Length || (!Delta && !*batch))
        success = FALSE;

    while (success && *batch)
    {
        PCSTR next = Delta ? strstr(batch, "\r\nSince: ") : NULL;
        PCSTR limit = next ? next : contents->Buffer + contents->Length;
        PCSTR end = strstr(batch, "\r\nEnd\r\n");

        if (end && end + 7 <= limit)
        {
            PPH_STRING text = PhConvertUtf8ToUtf16Ex(batch, (SIZE_T)(end + 2 - batch));

            if (!text)
            {
                success = FALSE;
                break;
            }
            success = EtpLoadHistoryBatch(text->Buffer, Delta, compactedSequence);
            PhDereferenceObject(text);

            // 本体は常に一つの区間。差分末尾には次のヘッダの断片が残ることがある。
            if (!Delta && end + 7 != limit)
                success = FALSE;
        }
        else if (!Delta || strncmp(batch, "Since: ", min((SIZE_T)(limit - batch), 7)) != 0)
        {
            success = FALSE;
        }

        if (!next)
            break;
        batch = next + 2;
    }

    PhDereferenceObject(contents);
    return success;
}

static VOID EtpMarkHistorySaved(VOID)
{
    PET_HISTORY_APP *entry;
    ULONG enumeration = 0;

    while (PhEnumHashtable(EtpHistoryApps, (PVOID*)&entry, &enumeration))
        (*entry)->Saved = (*entry)->Total;

    EtpHistoryDirty = FALSE;
}

static BOOLEAN EtpDeleteHistoryFile(
    _In_ PPH_STRING FileName
    )
{
    ULONG error;

    if (DeleteFileW(FileName->Buffer))
        return TRUE;
    error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

static BOOLEAN EtpWriteHistoryFile(
    _In_ PPH_STRING Text,
    _In_ BOOLEAN Compact
    )
{
    PPH_BYTES bytes = PhConvertStringToUtf8(Text);
    HANDLE file;
    LARGE_INTEGER zero = { 0 };
    LARGE_INTEGER end;
    ULONG written = 0;
    BOOLEAN success = FALSE;

    if (!bytes)
        return FALSE;
    if (bytes->Length > ULONG_MAX)
    {
        PhDereferenceObject(bytes);
        return FALSE;
    }

    file = CreateFileW(Compact ? EtpTemporaryFile->Buffer : EtpDeltaFile->Buffer,
        GENERIC_WRITE, FILE_SHARE_READ, NULL, Compact ? CREATE_ALWAYS : OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE)
    {
        if (!Compact)
            EtpHistoryDeltaExists = TRUE;
        if (Compact || SetFilePointerEx(file, zero, &end, FILE_END))
        {
            success = WriteFile(file, bytes->Buffer, (ULONG)bytes->Length, &written, NULL) && written == bytes->Length;
            if (!success && !Compact && written)
            {
                // 短い書き込みは今回の分だけ戻す。復旧できないファイルには再追記しない。
                if (!SetFilePointerEx(file, end, NULL, FILE_BEGIN) || !SetEndOfFile(file))
                    EtpHistoryReadError = TRUE;
            }
        }
        CloseHandle(file);
    }
    PhDereferenceObject(bytes);
    return success;
}

static BOOLEAN EtpReplaceHistory(
    _In_ PPH_STRING Text
    )
{
    if (!EtpWriteHistoryFile(Text, TRUE))
        return FALSE;

    if (EtpHistoryDeltaExists)
    {
        HANDLE marker;

        // 空のマーカーを置いてから本体と集約済み連番を一緒に置換する。
        // 置換前に落ちた場合は旧本体の連番が残るので、未集約の差分を失わない。
        marker = CreateFileW(EtpMarkerFile->Buffer, GENERIC_WRITE, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (marker == INVALID_HANDLE_VALUE)
            return FALSE;
        CloseHandle(marker);
        EtpHistoryPendingCleanup = TRUE;
    }

    return !!MoveFileExW(EtpTemporaryFile->Buffer, EtpBaseFile->Buffer, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

static BOOLEAN EtpSaveHistory(
    _In_ BOOLEAN Compact
    )
{
    PH_STRING_BUILDER builder;
    PET_HISTORY_APP *entry;
    ULONG enumeration = 0;
    ULONG64 sequence = EtpHistorySequence;
    BOOLEAN success;

    if (EtpHistoryReadError)
        return FALSE;

    if (!EtpHistoryDirty && !(Compact && EtpHistoryNeedsCompaction))
    {
        if (Compact && EtpHistoryPendingCleanup)
            return EtpDeleteHistoryFile(EtpDeltaFile) && EtpDeleteHistoryFile(EtpMarkerFile);
        return TRUE;
    }

    if (!Compact)
    {
        if (sequence == ULONG64_MAX)
            return FALSE;
        sequence++;
    }

    PhInitializeStringBuilder(&builder, 4096);

    while (PhEnumHashtable(EtpHistoryApps, (PVOID*)&entry, &enumeration))
    {
        PET_HISTORY_APP app = *entry;
        ET_HISTORY_USAGE usage = app->Total;

        if (!Compact)
        {
            usage.CpuTime -= app->Saved.CpuTime;
            usage.Network -= app->Saved.Network;
            usage.DiskRead -= app->Saved.DiskRead;
            usage.DiskWrite -= app->Saved.DiskWrite;
            if (!usage.CpuTime && !usage.Network && !usage.DiskRead && !usage.DiskWrite)
                continue;
        }

        // 有効な行が決まるまでヘッダを作らず、差分ゼロならファイルも開かない。
        if (!builder.String->Length)
        {
            if (!Compact && EtpHistoryDeltaExists)
                PhAppendStringBuilder2(&builder, L"\r\n");
            PhAppendFormatStringBuilder(&builder, L"Since: %s\t%I64u\r\n", EtpHistorySince->Buffer, sequence);
        }

        PhAppendFormatStringBuilder(&builder, L"%I64u\t%I64u\t%I64u\t%I64u\t%u\t",
            usage.CpuTime, usage.Network, usage.DiskRead, usage.DiskWrite, (UINT)app->StoreApp);
        EtpAppendHistoryPath(&builder, app->Key->Buffer);
        PhAppendStringBuilder2(&builder, L"\r\n");
    }

    if (!builder.String->Length)
    {
        EtpHistoryDirty = FALSE;
        PhDeleteStringBuilder(&builder);
        return TRUE;
    }
    PhAppendStringBuilder2(&builder, L"End\r\n");

    success = NT_SUCCESS(PhCreateDirectoryWin32(&EtpHistoryDirectory->sr)) &&
        (Compact ? EtpReplaceHistory(builder.String) : EtpWriteHistoryFile(builder.String, FALSE));
    PhDeleteStringBuilder(&builder);

    if (!success)
    {
        if (Compact)
            EtpDeleteHistoryFile(EtpTemporaryFile);
        return FALSE;
    }

    EtpMarkHistorySaved();
    EtpHistorySequence = sequence;
    if (!Compact)
    {
        EtpHistoryNeedsCompaction = TRUE;
    }
    else if (EtpHistoryDeltaExists || EtpHistoryPendingCleanup)
    {
        if (!EtpDeleteHistoryFile(EtpDeltaFile) || !EtpDeleteHistoryFile(EtpMarkerFile))
            return FALSE;
        EtpHistoryDeltaExists = FALSE;
        EtpHistoryNeedsCompaction = FALSE;
        EtpHistoryPendingCleanup = FALSE;
    }
    return TRUE;
}

static VOID EtpStartHistory(VOID)
{
    EtpHistorySequence = 0;
    EtpHistoryNeedsCompaction = FALSE;
    EtpHistoryDeltaExists = FALSE;
    EtpHistoryPendingCleanup = FALSE;
    EtpHistoryDirty = FALSE;
    EtpHistoryReadError = FALSE;
    EtpHistorySaveError = FALSE;
    EtpHistoryLastSave = NtGetTickCount64();
}

static BOOLEAN EtpResetHistory(VOID)
{
    PPH_HASHTABLE batch;

    if (!EtpHistoryDirectory || !EtpDeleteHistoryFile(EtpTemporaryFile) ||
        !EtpDeleteHistoryFile(EtpDeltaFile) || !EtpDeleteHistoryFile(EtpBaseFile) ||
        !EtpDeleteHistoryFile(EtpMarkerFile))
    {
        // 一部だけ削除できた場合、次回の追記で旧履歴を復活させない。
        EtpHistoryReadError = TRUE;
        return FALSE;
    }

    batch = EtpSwapHistoryIo(FALSE);
    PhClearHashtable(batch);
    EtpSpareIo = batch;
    if (EtpHistoryList)
        ListView_DeleteAllItems(EtpHistoryList);
    EtpClearHistoryApps();
    PhMoveReference((PVOID*)&EtpHistorySince, EtpHistoryToday());
    EtpStartHistory();
    return TRUE;
}

VOID EtAppHistoryInitialization(VOID)
{
    EtpStartHistory();
    EtpHistoryApps = PhCreateHashtable(sizeof(PET_HISTORY_APP), EtpHistoryAppEqual, EtpHistoryAppHash, 256);
    EtpHistoryDirectory = PhGetKnownFolderPathZ(&FOLDERID_RoamingAppData, L"\\SystemInformer\\app_history");

    // 初回の保存まではディレクトリもファイルも作成しない。
    if (EtpHistoryDirectory)
    {
        ULONG attributes;

        EtpBaseFile = PhConcatStrings2(EtpHistoryDirectory->Buffer, L"\\history.tsv");
        EtpDeltaFile = PhConcatStrings2(EtpHistoryDirectory->Buffer, L"\\history.delta.tsv");
        EtpMarkerFile = PhConcatStrings2(EtpBaseFile->Buffer, L".pending");
        EtpTemporaryFile = PhConcatStrings2(EtpBaseFile->Buffer, L".tmp");

        attributes = GetFileAttributesW(EtpMarkerFile->Buffer);
        if (attributes != INVALID_FILE_ATTRIBUTES)
            EtpHistoryPendingCleanup = TRUE;
        else
        {
            ULONG error = GetLastError();

            EtpHistoryReadError = error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND;
        }

        if (!EtpLoadHistoryFile(EtpBaseFile, FALSE) || !EtpLoadHistoryFile(EtpDeltaFile, TRUE))
            EtpHistoryReadError = TRUE;
        EtpMarkHistorySaved();
    }
    else
    {
        EtpHistoryReadError = TRUE;
    }

    if (!EtpHistorySince)
        EtpHistorySince = EtpHistoryToday();

    EtpSpareIo = PhCreateHashtable(sizeof(ET_HISTORY_IO), EtpHistoryIoEqual, EtpHistoryIoHash, 128);
    EtpPendingIo = PhCreateHashtable(sizeof(ET_HISTORY_IO), EtpHistoryIoEqual, EtpHistoryIoHash, 128);
}

VOID EtAppHistoryProcessesUpdated(VOID)
{
    ULONG64 now;
    BOOLEAN previousError = EtpHistorySaveError;

    if (!EtpHistoryApps)
        return;

    EtpCollectHistory(FALSE, TRUE);
    now = NtGetTickCount64();
    if (now - EtpHistoryLastSave >= ET_APP_HISTORY_SAVE_INTERVAL_MS)
    {
        EtpHistorySaveError = !EtpSaveHistory(FALSE);
        EtpHistoryLastSave = now;
    }

    if (EtpHistorySelected && EtpHistoryList)
        EtpRefreshHistory(previousError != EtpHistorySaveError);
}

VOID EtAppHistoryUninitialization(VOID)
{
    if (!EtpHistoryApps)
        return;

    EtpHistorySelected = FALSE;
    if (EtpHistoryList)
        ListView_DeleteAllItems(EtpHistoryList);

    // 停止中に届くイベントは破棄し、最後の差分を含めて終了時だけ本体を置換する。
    EtpCollectHistory(TRUE, FALSE);
    PhClearReference((PVOID*)&EtpSpareIo);
    EtpSaveHistory(TRUE);
    EtpClearHistoryApps();
    PhClearReference((PVOID*)&EtpHistoryApps);
    PhClearReference((PVOID*)&EtpHistorySince);
    PhClearReference((PVOID*)&EtpTemporaryFile);
    PhClearReference((PVOID*)&EtpMarkerFile);
    PhClearReference((PVOID*)&EtpDeltaFile);
    PhClearReference((PVOID*)&EtpBaseFile);
    PhClearReference((PVOID*)&EtpHistoryDirectory);
}

static PH_LAYOUT_MANAGER EtpHistoryLayout;
static PPH_LAYOUT_ITEM EtpHistoryListLayout;
static PPH_LAYOUT_ITEM EtpHistoryBar[4];
static LONG EtpHistoryWidths[4];
static LONG EtpHistoryBarHeight;
static PTOOLSTATUS_INTERFACE EtpHistoryToolStatus;
static PH_CALLBACK_REGISTRATION EtpHistorySearchRegistration;
static PPH_MESSAGE_LOOP_FILTER_ENTRY EtpHistoryFilter;
static BOOLEAN EtpHistoryUpdating;
static BOOLEAN EtpHistoryImagesChanged;

static PCWSTR EtpHistoryAppName(
    _In_ PET_HISTORY_APP App
    )
{
    if (!App->Key->Length)
        return PhTranslate(L"System (Kernel)");

    return App->Name->Buffer;
}

static PCWSTR EtpHistoryType(
    _In_ PET_HISTORY_APP App
    )
{
    return App->StoreApp ? PhTranslate(L"Store app") : PhTranslate(L"Desktop app");
}

#define ET_HISTORY_COMPARE(Name, Expression) \
    static LONG NTAPI EtpCompareHistory##Name(_In_ PVOID Item1, _In_ PVOID Item2, _In_opt_ PVOID Context) \
    { \
        PET_HISTORY_APP a = Item1; \
        PET_HISTORY_APP b = Item2; \
        UNREFERENCED_PARAMETER(Context); \
        return (Expression); \
    }

ET_HISTORY_COMPARE(Name, _wcsicmp(EtpHistoryAppName(a), EtpHistoryAppName(b)))
ET_HISTORY_COMPARE(Cpu, uint64cmp(a->Total.CpuTime, b->Total.CpuTime))
ET_HISTORY_COMPARE(Network, uint64cmp(a->Total.Network, b->Total.Network))
ET_HISTORY_COMPARE(Read, uint64cmp(a->Total.DiskRead, b->Total.DiskRead))
ET_HISTORY_COMPARE(Write, uint64cmp(a->Total.DiskWrite, b->Total.DiskWrite))
ET_HISTORY_COMPARE(Type, _wcsicmp(EtpHistoryType(a), EtpHistoryType(b)))
ET_HISTORY_COMPARE(Path, PhCompareString(a->Path, b->Path, TRUE))

#undef ET_HISTORY_COMPARE

static VOID EtpHistoryLabel(VOID)
{
    PPH_STRING text;

    text = PhFormatString(PhTranslate(L"Resource usage since %s"), EtpHistorySince->Buffer);
    if (EtpHistoryReadError || EtpHistorySaveError)
    {
        PhMoveReference((PVOID*)&text, PhFormatString(L"%s  (%s)", text->Buffer,
            PhTranslate(L"Unable to read or save app history.")));
    }

    PhSetWindowText(GetDlgItem(EtpHistoryWindow, IDC_HISTORY_SINCE), text->Buffer);
    PhDereferenceObject(text);
}

static LONG EtpHistoryImageIndex(
    _In_ PET_HISTORY_APP App
    )
{
    PPH_IMAGELIST_ITEM icon;
    LONG index = 0;

    // プロセス一覧と同じネイティブパスでキャッシュを引き、ストアアプリのアイコンも再利用する。
    if (App->Key->Length)
    {
        icon = PhImageListExtractIcon(App->Key, TRUE, NULL, NULL, EtpHistoryLayout.WindowDpi);
        if (icon)
        {
            index = (LONG)icon->SmallIconIndex;
            PhDereferenceObject(icon);
        }
    }
    return index;
}

static VOID EtpSetHistoryUsage(
    _In_ LONG Index,
    _In_ PET_HISTORY_APP App
    )
{
    PPH_STRING text;

    text = EtpHistoryCpuText(App->Total.CpuTime);
    PhSetListViewSubItem(EtpHistoryList, Index, 1, text->Buffer);
    PhDereferenceObject(text);
    text = PhFormatSize(App->Total.Network, ULONG_MAX);
    PhSetListViewSubItem(EtpHistoryList, Index, 2, text->Buffer);
    PhDereferenceObject(text);
    text = PhFormatSize(App->Total.DiskRead, ULONG_MAX);
    PhSetListViewSubItem(EtpHistoryList, Index, 3, text->Buffer);
    PhDereferenceObject(text);
    text = PhFormatSize(App->Total.DiskWrite, ULONG_MAX);
    PhSetListViewSubItem(EtpHistoryList, Index, 4, text->Buffer);
    PhDereferenceObject(text);
    PhSetListViewSubItem(EtpHistoryList, Index, 5, EtpHistoryType(App));
}

static VOID EtpRefreshHistory(
    _In_ BOOLEAN Rebuild
    )
{
    PET_HISTORY_APP selected = NULL;
    PET_HISTORY_APP *entry;
    ULONG enumeration = 0;
    BOOLEAN storeOnly;
    BOOLEAN search;
    BOOLEAN redraw = FALSE;

    if (!EtpHistorySelected || !EtpHistoryList || !EtpHistoryApps || EtpHistoryUpdating)
        return;

    EtpHistoryUpdating = TRUE;
    storeOnly = ComboBox_GetCurSel(GetDlgItem(EtpHistoryWindow, IDC_HISTORY_FILTER)) == 1;
    search = EtpHistoryToolStatus && EtpHistoryToolStatus->GetSearchMatchHandle();

    if (Rebuild)
    {
        EtpHistoryLabel();
        selected = PhGetSelectedListViewItemParam(EtpHistoryList);
        ExtendedListView_SetRedraw(EtpHistoryList, FALSE);
        redraw = TRUE;
        ListView_DeleteAllItems(EtpHistoryList);
        if (EtpHistoryImagesChanged)
            ListView_SetImageList(EtpHistoryList, PhGetProcessSmallImageList(), LVSIL_SMALL);
    }

    while (PhEnumHashtable(EtpHistoryApps, (PVOID*)&entry, &enumeration))
    {
        PET_HISTORY_APP app = *entry;
        LONG index;

        // 通常の更新では変更のあった行だけを差し替え、選択とスクロール位置を維持する。
        if (!Rebuild && !app->Changed)
            continue;
        app->Changed = FALSE;
        if (EtpHistoryImagesChanged)
            app->ImageIndex = -1;
        if (!EtpHistoryMatchesFilter(app, storeOnly))
            continue;
        if (!app->Path)
            app->Path = PhGetFileName(app->Key);
        if (search && !EtpHistoryToolStatus->WordMatch(&app->Name->sr) &&
            !EtpHistoryToolStatus->WordMatch(&app->Path->sr))
        {
            PH_STRINGREF name;

            if (app->Key->Length)
                continue;

            PhInitializeStringRef(&name, EtpHistoryAppName(app));
            if (!EtpHistoryToolStatus->WordMatch(&name))
                continue;
        }

        if (!redraw)
        {
            ExtendedListView_SetRedraw(EtpHistoryList, FALSE);
            redraw = TRUE;
        }
        index = Rebuild ? INT_ERROR : PhFindListViewItemByParam(EtpHistoryList, INT_ERROR, app);
        if (index == INT_ERROR)
        {
            index = PhAddListViewItem(EtpHistoryList, MAXINT, EtpHistoryAppName(app), app);
            if (index == INT_ERROR)
            {
                app->Changed = TRUE;
                continue;
            }
            if (app->ImageIndex < 0)
                app->ImageIndex = EtpHistoryImageIndex(app);
            PhSetListViewItemImageIndex(EtpHistoryList, index, app->ImageIndex);
            PhSetListViewSubItem(EtpHistoryList, index, 6, app->Path->Buffer);
        }
        EtpSetHistoryUsage(index, app);
        if (app == selected)
        {
            ListView_SetItemState(EtpHistoryList, index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        }
    }

    if (redraw)
    {
        ExtendedListView_SortItems(EtpHistoryList);
        ExtendedListView_SetRedraw(EtpHistoryList, TRUE);
    }
    EtpHistoryImagesChanged = FALSE;
    EtpHistoryUpdating = FALSE;
}

static VOID EtpHistoryMenu(
    _In_ LPARAM Position
    )
{
    PET_HISTORY_APP app = PhGetSelectedListViewItemParam(EtpHistoryList);
    POINT point = { GET_X_LPARAM(Position), GET_Y_LPARAM(Position) };
    PPH_EMENU menu;
    PPH_EMENU_ITEM item;

    if (!app)
        return;
    if (point.x == -1 && point.y == -1)
        PhGetListViewContextMenuPoint(EtpHistoryList, &point);

    menu = PhCreateEMenu();
    PhInsertEMenuItem(menu, PhCreateEMenuItem(app->Path->Length ? 0 : PH_EMENU_DISABLED,
        1, PhTranslate(L"Open file location"), NULL, NULL), ULONG_MAX);
    PhInsertEMenuItem(menu, PhCreateEMenuItem(0, 2, PhTranslate(L"Copy"), NULL, NULL), ULONG_MAX);
    item = PhShowEMenu(menu, EtpHistoryWindow, PH_EMENU_SHOW_LEFTRIGHT, PH_ALIGN_LEFT | PH_ALIGN_TOP, point.x, point.y);
    if (item)
    {
        if (item->Id == 1)
            PhShellExploreFile(EtpHistoryWindow, app->Path->Buffer);
        else if (item->Id == 2)
            PhCopyListView(EtpHistoryList);
    }
    PhDestroyEMenu(menu);
}

static VOID EtpRefreshHistoryNow(VOID)
{
    if (EtpHistorySelected && EtpHistoryApps && !EtpHistoryUpdating)
    {
        // 手動更新では、新しいプロバイダー通知を待たずに届いた I/O だけを取り込む。
        EtpCollectHistory(FALSE, FALSE);
        EtpRefreshHistory(TRUE);
    }
}

static BOOLEAN NTAPI EtpHistoryMessageFilter(
    _In_ PMSG Message,
    _In_ PVOID Context
    )
{
    if (EtpHistorySelected && Message->message == WM_KEYDOWN && Message->wParam == VK_F5 &&
        (Message->hwnd == (HWND)Context || IsChild((HWND)Context, Message->hwnd)))
    {
        if (!(Message->lParam & (1L << 30)))
            EtpRefreshHistoryNow();
        return TRUE;
    }
    return FALSE;
}

static VOID NTAPI EtpHistorySearchChanged(
    _In_opt_ PVOID Parameter,
    _In_opt_ PVOID Context
    )
{
    UNREFERENCED_PARAMETER(Parameter);
    UNREFERENCED_PARAMETER(Context);

    EtpRefreshHistory(TRUE);
}

static VOID NTAPI EtpActivateHistoryTab(
    _In_ BOOLEAN Select
    )
{
    if (!EtpHistoryList)
        return;

    SetFocus(EtpHistoryList);
    if (Select && ListView_GetItemCount(EtpHistoryList))
    {
        ListView_SetItemState(EtpHistoryList, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(EtpHistoryList, 0, FALSE);
    }
}

// テンプレートで測った論理幅を保持し、狭くなると右端のコントロールから次の行へ送る。
static VOID EtpLayoutHistory(VOID)
{
    RECT client;
    RECT combo;
    LONG gap;
    LONG height;
    LONG x;
    LONG y;
    LONG available;
    LONG buttons = 0;

    if (!EtpHistoryLayout.List || !EtpHistoryListLayout || !PhGetClientRect(EtpHistoryWindow, &client))
        return;

    PhGetSizeDpiValue(&client, EtpHistoryLayout.WindowDpi, FALSE);
    gap = EtpHistoryListLayout->Margin.left;
    available = max(0, client.right - 2 * gap);
    height = EtpHistoryBarHeight;
    if (PhGetWindowRect(GetDlgItem(EtpHistoryWindow, IDC_HISTORY_FILTER), &combo))
    {
        PhGetSizeDpiValue(&combo, EtpHistoryLayout.WindowDpi, FALSE);
        height = max(height, combo.bottom - combo.top);
    }

    for (ULONG i = 1; i < RTL_NUMBER_OF(EtpHistoryBar); i++)
        buttons += gap + EtpHistoryWidths[i];

    x = y = gap;
    for (ULONG i = 0; i < RTL_NUMBER_OF(EtpHistoryBar); i++)
    {
        PPH_LAYOUT_ITEM item = EtpHistoryBar[i];
        LONG width = min(available, EtpHistoryWidths[i]);

        if (!item)
            continue;
        if (i == 0)
            width = available - buttons >= width ? available - buttons : available;

        if (x > gap && x + width > client.right - gap)
        {
            x = gap;
            y += height + gap;
        }

        item->Margin.left = x;
        item->Margin.top = y;
        item->Margin.right = client.right - x - width;
        item->Margin.bottom = client.bottom - y - height;
        x += width + gap;
    }

    EtpHistoryListLayout->Margin.top = y + height + gap;
    PhLayoutManagerLayout(&EtpHistoryLayout);
}

static VOID EtpInitializeHistoryControls(
    _In_ HWND WindowHandle
    )
{
    static const int barIds[] = { IDC_HISTORY_SINCE, IDC_HISTORY_FILTER, IDC_HISTORY_DELETE, IDC_HISTORY_REFRESH };
    HWND combo = GetDlgItem(WindowHandle, IDC_HISTORY_FILTER);

    EtpHistoryWindow = WindowHandle;
    EtpHistoryList = GetDlgItem(WindowHandle, IDC_HISTORY_LIST);
    EtpHistoryImagesChanged = TRUE;
    EtpHistoryBarHeight = 0;
    if (PhInitializeLayoutManager(&EtpHistoryLayout, WindowHandle))
    {
        for (ULONG i = 0; i < RTL_NUMBER_OF(barIds); i++)
        {
            PPH_LAYOUT_ITEM item = PhAddLayoutItem(&EtpHistoryLayout, GetDlgItem(WindowHandle, barIds[i]), NULL, PH_ANCHOR_ALL);

            EtpHistoryBar[i] = item;
            if (item)
            {
                EtpHistoryWidths[i] = item->Rect.right - item->Rect.left;
                EtpHistoryBarHeight = max(EtpHistoryBarHeight, item->Rect.bottom - item->Rect.top);
            }
        }
        EtpHistoryListLayout = PhAddLayoutItem(&EtpHistoryLayout, EtpHistoryList, NULL, PH_ANCHOR_ALL);
    }

    ComboBox_AddString(combo, PhTranslate(L"All apps"));
    ComboBox_AddString(combo, PhTranslate(L"Store apps only"));
    ComboBox_SetCurSel(combo, 0);
    SendMessage(combo, CB_SETMINVISIBLE, 2, 0);
    PhSetWindowText(GetDlgItem(WindowHandle, IDC_HISTORY_DELETE), PhTranslate(L"Delete usage history"));
    PhSetWindowText(GetDlgItem(WindowHandle, IDC_HISTORY_REFRESH), PhTranslate(L"Refresh (F5)"));

    PhSetListViewStyle(EtpHistoryList, TRUE, TRUE);
    PhSetControlTheme(EtpHistoryList, L"explorer");
    PhAddListViewColumn(EtpHistoryList, 0, 0, 0, LVCFMT_LEFT, 205, PhTranslate(L"Name"));
    PhAddListViewColumn(EtpHistoryList, 1, 1, 1, LVCFMT_RIGHT, 110, PhTranslate(L"CPU time"));
    PhAddListViewColumn(EtpHistoryList, 2, 2, 2, LVCFMT_RIGHT, 115, PhTranslate(L"Network"));
    PhAddListViewColumn(EtpHistoryList, 3, 3, 3, LVCFMT_RIGHT, 115, PhTranslate(L"Disk read"));
    PhAddListViewColumn(EtpHistoryList, 4, 4, 4, LVCFMT_RIGHT, 115, PhTranslate(L"Disk write"));
    PhAddListViewColumn(EtpHistoryList, 5, 5, 5, LVCFMT_LEFT, 115, PhTranslate(L"Type"));
    PhAddListViewColumn(EtpHistoryList, 6, 6, 6, LVCFMT_LEFT, 460, PhTranslate(L"Path"));
    PhSetExtendedListView(EtpHistoryList);
    ExtendedListView_SetSortFast(EtpHistoryList, TRUE);
    ExtendedListView_SetCompareFunction(EtpHistoryList, 0, EtpCompareHistoryName);
    ExtendedListView_SetCompareFunction(EtpHistoryList, 1, EtpCompareHistoryCpu);
    ExtendedListView_SetCompareFunction(EtpHistoryList, 2, EtpCompareHistoryNetwork);
    ExtendedListView_SetCompareFunction(EtpHistoryList, 3, EtpCompareHistoryRead);
    ExtendedListView_SetCompareFunction(EtpHistoryList, 4, EtpCompareHistoryWrite);
    ExtendedListView_SetCompareFunction(EtpHistoryList, 5, EtpCompareHistoryType);
    ExtendedListView_SetCompareFunction(EtpHistoryList, 6, EtpCompareHistoryPath);
    ExtendedListView_AddFallbackColumn(EtpHistoryList, 0);
    ExtendedListView_AddFallbackColumn(EtpHistoryList, 6);
    ExtendedListView_SetSort(EtpHistoryList, 1, DescendingSortOrder);

    if (EtpHistoryToolStatus)
        PhRegisterCallback(EtpHistoryToolStatus->SearchChangedEvent, EtpHistorySearchChanged, NULL, &EtpHistorySearchRegistration);

    EtpHistoryFilter = PhRegisterMessageLoopFilter(EtpHistoryMessageFilter, GetParent(WindowHandle));
    PhInitializeWindowTheme(WindowHandle, !!PhGetIntegerSetting(SETTING_ENABLE_THEME_SUPPORT));
    EtpLayoutHistory();
}

static INT_PTR CALLBACK EtpHistoryDialogProc(
    _In_ HWND WindowHandle,
    _In_ UINT Message,
    _In_ WPARAM wParam,
    _In_ LPARAM lParam
    )
{
    switch (Message)
    {
    case WM_INITDIALOG:
        EtpInitializeHistoryControls(WindowHandle);
        return TRUE;
    case WM_DESTROY:
        EtpHistorySelected = FALSE;
        if (EtpHistoryFilter)
            PhUnregisterMessageLoopFilter(EtpHistoryFilter);
        if (EtpHistoryToolStatus)
            PhUnregisterCallback(EtpHistoryToolStatus->SearchChangedEvent, &EtpHistorySearchRegistration);
        PhDeleteLayoutManager(&EtpHistoryLayout);
        EtpHistoryListLayout = NULL;
        EtpHistoryList = NULL;
        EtpHistoryWindow = NULL;
        break;
    case WM_SIZE:
        if (EtpHistorySelected)
            EtpLayoutHistory();
        break;
    case WM_SETFOCUS:
        SetFocus(EtpHistoryList);
        break;
    case WM_COMMAND:
        switch (LOWORD(wParam))
        {
        case IDC_HISTORY_FILTER:
            if (HIWORD(wParam) == CBN_SELCHANGE)
                EtpRefreshHistory(TRUE);
            break;
        case IDC_HISTORY_REFRESH:
            EtpRefreshHistoryNow();
            break;
        case IDC_HISTORY_DELETE:
            if (EtpHistoryApps && PhShowConfirmMessage(WindowHandle, PhTranslate(L"delete"),
                PhTranslate(L"usage history for all apps"),
                PhTranslate(L"This will permanently delete the recorded usage history."), TRUE))
            {
                if (!EtpResetHistory())
                    PhShowError(WindowHandle, L"%s", PhTranslate(L"Unable to delete app history."));
                EtpRefreshHistory(TRUE);
            }
            break;
        }
        break;
    case WM_NOTIFY:
        if (((LPNMHDR)lParam)->hwndFrom == EtpHistoryList)
            PhHandleListViewNotifyForCopy(lParam, EtpHistoryList);
        break;
    case WM_CONTEXTMENU:
        if ((HWND)wParam == EtpHistoryList)
            EtpHistoryMenu(lParam);
        break;
    case WM_CTLCOLORBTN:
        return HANDLE_WM_CTLCOLORBTN(WindowHandle, wParam, lParam, PhWindowThemeControlColor);
    case WM_CTLCOLORDLG:
        return HANDLE_WM_CTLCOLORDLG(WindowHandle, wParam, lParam, PhWindowThemeControlColor);
    case WM_CTLCOLORLISTBOX:
        return HANDLE_WM_CTLCOLORLISTBOX(WindowHandle, wParam, lParam, PhWindowThemeControlColor);
    case WM_CTLCOLORSTATIC:
        return HANDLE_WM_CTLCOLORSTATIC(WindowHandle, wParam, lParam, PhWindowThemeControlColor);
    }
    return FALSE;
}

static BOOLEAN NTAPI EtpHistoryPageCallback(
    _In_ PPH_MAIN_TAB_PAGE Page,
    _In_ PH_MAIN_TAB_PAGE_MESSAGE Message,
    _In_opt_ PVOID Parameter1,
    _In_opt_ PVOID Parameter2
    )
{
    UNREFERENCED_PARAMETER(Page);

    switch (Message)
    {
    case MainTabPageCreateWindow:
        *(HWND*)Parameter1 = PhCreateDialog(PluginInstance->DllBase, MAKEINTRESOURCE(IDD_APP_HISTORY),
            Parameter2, EtpHistoryDialogProc, NULL);
        return EtpHistoryWindow != NULL;
    case MainTabPageSelected:
        EtpHistorySelected = !!Parameter1;
        if (EtpHistorySelected && EtpHistoryWindow)
        {
            EtpLayoutHistory();
            EtpRefreshHistory(TRUE);
        }
        break;
    case MainTabPageFontChanged:
        if (EtpHistoryList)
            SetWindowFont(EtpHistoryList, (HFONT)Parameter1, EtpHistorySelected);
        break;
    case MainTabPageDpiChanged:
        if (EtpHistoryWindow)
        {
            PhLayoutManagerUpdate(&EtpHistoryLayout, PhGetWindowDpi(EtpHistoryWindow));
            EtpHistoryImagesChanged = TRUE;
            if (EtpHistorySelected)
            {
                EtpLayoutHistory();
                EtpRefreshHistory(TRUE);
            }
        }
        break;
    }

    return FALSE;
}

VOID EtInitializeAppHistoryTab(VOID)
{
    static const PH_STRINGREF name = PH_STRINGREF_INIT(PH_UI_TEXT(L"App history"));
    static const PH_STRINGREF banner = PH_STRINGREF_INIT(PH_UI_TEXT(L"Search App history"));
    PH_MAIN_TAB_PAGE page = { 0 };
    PPH_MAIN_TAB_PAGE tab;

    page.Name = name;
    page.Callback = EtpHistoryPageCallback;
    tab = PhPluginCreateTabPage(&page);
    EtpHistoryToolStatus = PhGetPluginInterfaceZ(TOOLSTATUS_INTERFACE_NAME, TOOLSTATUS_INTERFACE_VERSION);

    if (tab && EtpHistoryToolStatus)
    {
        PTOOLSTATUS_TAB_INFO info = EtpHistoryToolStatus->RegisterTabInfo(tab->Index, &banner);

        if (info)
        {
            info->ActivateContent = EtpActivateHistoryTab;
            info->GetTreeNewHandle = EtGetListTabTreeNewHandle;
        }
    }
}
