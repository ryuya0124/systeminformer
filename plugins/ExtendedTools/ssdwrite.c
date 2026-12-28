#include "exttools.h"
#include "etwmon.h"
#include <toolstatusintf.h>
#include <nvme.h>

#define ET_TICKS_PER_SECOND 10000000ULL
#define ET_TICKS_PER_DAY (86400 * ET_TICKS_PER_SECOND)
#define ET_SAVE_INTERVAL_MS (30ULL * 60ULL * 1000ULL)
#define ET_DISK_LIMIT 32
#define ET_NVME_UNIT_BYTES 512000ULL
#define ET_NVME_MAX_DELTA_BYTES (100ULL * 1000 * 1000 * 1000 * 1000)
#define ET_ALL_DISKS ULONG_MAX
#define ET_TODAY 0
#define ET_WEEK 7
#define ET_MONTH 30
#define ET_ALL_TIME ULONG_MAX

typedef struct _ET_WRITE_DELTA
{
    ULONG DiskNumber;
    HANDLE ProcessId;
    ULONG64 Second;
    ULONG64 Bytes;
    ULONG64 Writes;
} ET_WRITE_DELTA, *PET_WRITE_DELTA;

typedef struct _ET_WRITE_APP
{
    PPH_STRING Key;
    PPH_STRING Name;
    PPH_STRING Path;
    ULONG64 Bytes;
    ULONG64 Writes;
    ULONG64 SavedBytes;
    ULONG64 SavedWrites;
} ET_WRITE_APP, *PET_WRITE_APP;

typedef struct _ET_WRITE_DISK
{
    ULONG Number;
    PPH_STRING Label;
    PPH_HASHTABLE Apps;
    PET_WRITE_APP TopApp;
    BOOLEAN ViewChanged;
    ULONG64 Bytes;
    ULONG64 Writes;
} ET_WRITE_DISK, *PET_WRITE_DISK;

typedef struct _ET_WRITE_DAY
{
    ULONG Date;
    PPH_STRING Text;
    PPH_LIST Disks;
    BOOLEAN Dirty;
    BOOLEAN HasDelta;
    BOOLEAN ReadError;
    BOOLEAN NeedsLineBreak;
    ULONG64 DeltaCharacters;
    PPH_STRING PendingCleanup;
} ET_WRITE_DAY, *PET_WRITE_DAY;

typedef union _ET_DISK_DESCRIPTOR
{
    STORAGE_DEVICE_DESCRIPTOR Device;
    BYTE Buffer[4096];
} ET_DISK_DESCRIPTOR, *PET_DISK_DESCRIPTOR;

typedef struct _ET_NVME_COUNTER
{
    PPH_STRING Key;
    ULONG64 Units;
    ULONG64 SavedUnits;
    BOOLEAN Matched;
    BOOLEAN Ambiguous;
} ET_NVME_COUNTER, *PET_NVME_COUNTER;

static PH_QUEUED_LOCK EtpWriteLock = PH_QUEUED_LOCK_INIT;
static PPH_HASHTABLE EtpPendingWrites;
static PPH_HASHTABLE EtpSpareWrites;

// 履歴、デバイス情報、画面はメインスレッドだけが操作する。
static PPH_LIST EtpWriteDays;
static PPH_STRING EtpWriteDirectory;
static PPH_STRING EtpDiskLabels[ET_DISK_LIMIT];
static BOOLEAN EtpNvmeDisks[ET_DISK_LIMIT];
static UINT_PTR EtpWriteTimer;
static ULONG64 EtpLastSave;
static ULONG EtpToday;
static BOOLEAN EtpHistoryError;
static BOOLEAN EtpSaveError;
static BOOLEAN EtpFiltersChanged;
static BOOLEAN EtpWriteSelected;
static BOOLEAN EtpWriteSearchPending;
static BOOLEAN EtpUpdatingWrites;
static HWND EtpWriteWindow;
static HWND EtpDayList;
static HWND EtpAppList;
static PH_LAYOUT_MANAGER EtpWriteLayout;
static PTOOLSTATUS_INTERFACE EtpWriteToolStatus;
static PH_CALLBACK_REGISTRATION EtpWriteSearchRegistration;
static const WCHAR EtpWriteHeader[] = L"DiskNumber\tDiskLabel\tAppKey\tAppName\tAppPath\tBytesWritten\tWriteCount";
static const WCHAR EtpNvmeHeader[] = L"DiskKey\tDataUnitsWritten";
static const WCHAR EtpOfflineKey[] = L"__smart_offline__";

static VOID EtpRefreshWrites(VOID);
static VOID EtpWriteStatus(VOID);

static BOOLEAN NTAPI EtpDeltaEqual(
    _In_ PVOID Entry1,
    _In_ PVOID Entry2
    )
{
    PET_WRITE_DELTA a = Entry1;
    PET_WRITE_DELTA b = Entry2;

    return a->DiskNumber == b->DiskNumber && a->ProcessId == b->ProcessId && a->Second == b->Second;
}

static ULONG NTAPI EtpDeltaHash(
    _In_ PVOID Entry
    )
{
    PET_WRITE_DELTA delta = Entry;

    return PhHashInt32(HandleToUlong(delta->ProcessId) ^ (delta->DiskNumber << 16) ^ (ULONG)delta->Second);
}

VOID EtSsdWriteProcessDiskEvent(
    _In_ PET_ETW_DISK_EVENT Event
    )
{
    ET_WRITE_DELTA key = { 0 };
    FILETIME time;
    ULARGE_INTEGER ticks;

    // 共有時刻の読み取りだけを行い、ローカル日付への変換は集計時にまとめる。
    GetSystemTimeAsFileTime(&time);
    ticks.LowPart = time.dwLowDateTime;
    ticks.HighPart = time.dwHighDateTime;
    key.Second = ticks.QuadPart / ET_TICKS_PER_SECOND;
    key.DiskNumber = Event->DiskNumber;
    key.ProcessId = Event->ClientId.UniqueProcess;

    PhAcquireQueuedLockExclusive(&EtpWriteLock);

    if (EtpPendingWrites)
    {
        PET_WRITE_DELTA delta = PhAddEntryHashtableEx(EtpPendingWrites, &key, NULL);

        delta->Bytes += Event->TransferSize;
        delta->Writes++;
    }

    PhReleaseQueuedLockExclusive(&EtpWriteLock);
}

// 現地の暦日を通算日数に変換する。夏時間の切り替わりでも期間は暦日単位になる。
static ULONG EtpLocalDate(
    _In_ PSYSTEMTIME Time
    )
{
    FILETIME fileTime;
    ULARGE_INTEGER ticks;

    if (!SystemTimeToFileTime(Time, &fileTime))
        return 0;

    ticks.LowPart = fileTime.dwLowDateTime;
    ticks.HighPart = fileTime.dwHighDateTime;
    return (ULONG)(ticks.QuadPart / ET_TICKS_PER_DAY);
}

static ULONG EtpCurrentDate(VOID)
{
    SYSTEMTIME time;

    GetLocalTime(&time);
    return EtpLocalDate(&time);
}

static PPH_STRING EtpDateText(
    _In_ ULONG Date
    )
{
    ULARGE_INTEGER ticks;
    FILETIME fileTime;
    SYSTEMTIME time;

    ticks.QuadPart = Date * ET_TICKS_PER_DAY;
    fileTime.dwLowDateTime = ticks.LowPart;
    fileTime.dwHighDateTime = ticks.HighPart;
    FileTimeToSystemTime(&fileTime, &time);
    return PhFormatString(L"%04u-%02u-%02u", time.wYear, time.wMonth, time.wDay);
}

static PET_WRITE_DAY EtpGetWriteDay(
    _In_ ULONG Date
    )
{
    PET_WRITE_DAY day;
    ULONG i;

    for (i = 0; i < EtpWriteDays->Count; i++)
    {
        day = EtpWriteDays->Items[i];
        if (day->Date == Date)
            return day;
        if (day->Date < Date)
            break;
    }

    day = PhAllocateZero(sizeof(ET_WRITE_DAY));
    day->Date = Date;
    day->Text = EtpDateText(Date);
    day->Disks = PhCreateList(2);
    PhInsertItemList(EtpWriteDays, i, day);
    EtpFiltersChanged = TRUE;
    return day;
}

static BOOLEAN NTAPI EtpAppEqual(
    _In_ PVOID Entry1,
    _In_ PVOID Entry2
    )
{
    return PhEqualString((*(PET_WRITE_APP*)Entry1)->Key, (*(PET_WRITE_APP*)Entry2)->Key, TRUE);
}

static ULONG NTAPI EtpAppHash(
    _In_ PVOID Entry
    )
{
    return PhHashStringRef(&(*(PET_WRITE_APP*)Entry)->Key->sr, TRUE);
}

static PET_WRITE_DISK EtpGetWriteDisk(
    _In_ PET_WRITE_DAY Day,
    _In_ ULONG Number,
    _In_opt_ PPH_STRING SavedLabel
    )
{
    PET_WRITE_DISK disk;
    ULONG i;

    for (i = 0; i < Day->Disks->Count; i++)
    {
        disk = Day->Disks->Items[i];
        if (disk->Number == Number)
            return disk;
        if (disk->Number > Number)
            break;
    }

    disk = PhAllocateZero(sizeof(ET_WRITE_DISK));
    disk->Number = Number;
    if (!PhIsNullOrEmptyString(SavedLabel))
        disk->Label = PhReferenceObject(SavedLabel);
    else if (Number < ET_DISK_LIMIT && EtpDiskLabels[Number])
        disk->Label = PhReferenceObject(EtpDiskLabels[Number]);
    else
        disk->Label = PhFormatString(L"Disk %lu", Number);

    disk->Apps = PhCreateHashtable(sizeof(PET_WRITE_APP), EtpAppEqual, EtpAppHash, 16);
    PhInsertItemList(Day->Disks, i, disk);
    EtpFiltersChanged = TRUE;
    return disk;
}

static VOID EtpAddWrite(
    _Inout_ PET_WRITE_DISK Disk,
    _In_ PPH_STRING Key,
    _In_ PPH_STRING Name,
    _In_ PPH_STRING Path,
    _In_ ULONG64 Bytes,
    _In_ ULONG64 Writes
    )
{
    ET_WRITE_APP lookup = { 0 };
    PET_WRITE_APP app = &lookup;
    PET_WRITE_APP *entry;

    lookup.Key = Key;
    entry = PhFindEntryHashtable(Disk->Apps, &app);

    if (entry)
    {
        app = *entry;
    }
    else
    {
        // ハッシュテーブルの拡張後もリストの行と首位のポインターを有効に保つ。
        app = PhAllocateZero(sizeof(ET_WRITE_APP));
        app->Key = PhReferenceObject(Key);
        app->Name = PhReferenceObject(Name);
        app->Path = PhReferenceObject(Path);
        PhAddEntryHashtable(Disk->Apps, &app);
    }

    app->Bytes += Bytes;
    app->Writes += Writes;
    Disk->ViewChanged = TRUE;
    Disk->Bytes += Bytes;
    Disk->Writes += Writes;

    if (!Disk->TopApp || app->Bytes > Disk->TopApp->Bytes)
        Disk->TopApp = app;
}

static BOOLEAN EtpDrainWrites(
    _In_ BOOLEAN Closing
    )
{
    PPH_HASHTABLE batch;
    PET_WRITE_DELTA delta;
    ULONG enumeration = 0;
    BOOLEAN changed;

    PhAcquireQueuedLockExclusive(&EtpWriteLock);
    batch = EtpPendingWrites;
    EtpPendingWrites = Closing ? NULL : EtpSpareWrites;
    PhReleaseQueuedLockExclusive(&EtpWriteLock);

    changed = batch->Count != 0;

    while (PhEnumHashtable(batch, (PVOID*)&delta, &enumeration))
    {
        PET_WRITE_DAY day;
        PET_WRITE_DISK disk;
        PPH_PROCESS_ITEM process = NULL;
        ULARGE_INTEGER ticks;
        FILETIME fileTime;
        SYSTEMTIME utc;
        SYSTEMTIME local;

        ticks.QuadPart = delta->Second * ET_TICKS_PER_SECOND;
        fileTime.dwLowDateTime = ticks.LowPart;
        fileTime.dwHighDateTime = ticks.HighPart;
        FileTimeToSystemTime(&fileTime, &utc);
        if (!SystemTimeToTzSpecificLocalTime(NULL, &utc, &local))
            GetLocalTime(&local);

        day = EtpGetWriteDay(EtpLocalDate(&local));
        disk = EtpGetWriteDisk(day, delta->DiskNumber, NULL);

        if (delta->ProcessId && delta->ProcessId != SYSTEM_PROCESS_ID)
            process = PhReferenceProcessItem(delta->ProcessId);

        // 終了済み、識別不能、または PID が再利用された場合もバイト数を捨てない。
        if (process && !PhIsNullOrEmptyString(process->FileName) &&
            (ULONG64)process->CreateTime.QuadPart / ET_TICKS_PER_SECOND <= delta->Second)
        {
            PPH_STRING path = PhGetFileName(process->FileName);
            PPH_STRING name = PhGetBaseName(path);

            EtpAddWrite(disk, path, name, path, delta->Bytes, delta->Writes);
            PhDereferenceObject(name);
            PhDereferenceObject(path);
        }
        else
        {
            PPH_STRING name = PhCreateString(L"System (Kernel)");
            PPH_STRING path = PhReferenceEmptyString();

            EtpAddWrite(disk, name, name, path, delta->Bytes, delta->Writes);
            PhDereferenceObject(path);
            PhDereferenceObject(name);
        }

        if (process)
            PhDereferenceObject(process);

        day->Dirty = TRUE;
    }

    if (Closing)
        PhDereferenceObject(batch);
    else
    {
        PhClearHashtable(batch);
        EtpSpareWrites = batch;
    }

    return changed;
}

static HANDLE EtpOpenDisk(
    _In_ PCWSTR Name
    )
{
    return CreateFileW(Name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

static BOOLEAN EtpQueryDiskDescriptor(
    _In_ HANDLE Handle,
    _Out_ PET_DISK_DESCRIPTOR Descriptor
    )
{
    STORAGE_PROPERTY_QUERY query = { StorageDeviceProperty, PropertyStandardQuery };
    ULONG length;

    return DeviceIoControl(Handle, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
        Descriptor, sizeof(*Descriptor), &length, NULL) &&
        length <= sizeof(*Descriptor) &&
        length >= (ULONG)FIELD_OFFSET(STORAGE_DEVICE_DESCRIPTOR, RawDeviceProperties) &&
        Descriptor->Device.Size <= length &&
        Descriptor->Device.Size >= (ULONG)FIELD_OFFSET(STORAGE_DEVICE_DESCRIPTOR, RawDeviceProperties);
}

static PPH_STRING EtpDiskString(
    _In_ PET_DISK_DESCRIPTOR Descriptor,
    _In_ ULONG Offset
    )
{
    PPH_STRING text;
    ULONG end;
    PWSTR src;
    PWSTR dest;

    if (Offset < (ULONG)FIELD_OFFSET(STORAGE_DEVICE_DESCRIPTOR, RawDeviceProperties) || Offset >= Descriptor->Device.Size)
        return NULL;

    for (end = Offset; end < Descriptor->Device.Size && Descriptor->Buffer[end]; end++)
        NOTHING;
    if (end == Offset || end == Descriptor->Device.Size)
        return NULL;

    text = PhConvertUtf8ToUtf16Ex((PCCH)&Descriptor->Buffer[Offset], end - Offset);
    if (!text)
        return NULL;

    // 制御文字と前後の空白を除き、機種名やシリアル番号の途中の空白は残す。
    dest = text->Buffer;
    for (src = text->Buffer; *src; src++)
    {
        if (*src < L' ' || (*src >= 0x7f && *src <= 0x9f) || (*src == L' ' && dest == text->Buffer))
            continue;
        *dest++ = *src;
    }
    while (dest > text->Buffer && dest[-1] == L' ')
        dest--;
    *dest = UNICODE_NULL;
    PhTrimToNullTerminatorString(text);
    if (!text->Length)
        PhClearReference((PVOID*)&text);
    return text;
}

static PPH_STRING EtpNvmeDiskKey(
    _In_ PET_DISK_DESCRIPTOR Descriptor,
    _In_ ULONG Number
    )
{
    PPH_STRING value;
    PPH_STRING key;

    value = EtpDiskString(Descriptor, Descriptor->Device.SerialNumberOffset);
    if (value)
    {
        key = PhFormatString(L"S:%s", value->Buffer);
    }
    else
    {
        value = EtpDiskString(Descriptor, Descriptor->Device.ProductIdOffset);
        if (!value)
            return NULL;
        key = PhFormatString(L"M:%lu:%s", Number, value->Buffer);
    }

    PhDereferenceObject(value);
    return key;
}

static BOOLEAN EtpParseNvmeUnits(
    _In_reads_(16) const BYTE *Data,
    _Out_ PULONG64 Units
    )
{
    ULONG64 value = 0;
    ULONG i;

    // 128 ビットのリトルエンディアン値を、アラインメントに依存せずに読む。
    for (i = 0; i < 8; i++)
    {
        if (Data[i + 8])
            return FALSE;
        value |= (ULONG64)Data[i] << (8 * i);
    }

    if (value > ULONG64_MAX / ET_NVME_UNIT_BYTES)
        return FALSE;

    *Units = value;
    return TRUE;
}

static BOOLEAN EtpQueryNvmeUnits(
    _In_ HANDLE Handle,
    _Out_ PULONG64 Units
    )
{
    struct
    {
        STORAGE_PROTOCOL_DATA_DESCRIPTOR Descriptor;
        NVME_HEALTH_INFO_LOG Health;
    } data = { 0 };
    PSTORAGE_PROPERTY_QUERY query = (PSTORAGE_PROPERTY_QUERY)&data;
    PSTORAGE_PROTOCOL_SPECIFIC_DATA protocol = &data.Descriptor.ProtocolSpecificData;
    ULONG length;

    // 入力の AdditionalParameters と出力の ProtocolSpecificData は同じ位置にある。
    query->PropertyId = StorageDeviceProtocolSpecificProperty;
    query->QueryType = PropertyStandardQuery;
    protocol->ProtocolType = ProtocolTypeNvme;
    protocol->DataType = NVMeDataTypeLogPage;
    protocol->ProtocolDataRequestValue = NVME_LOG_PAGE_HEALTH_INFO;
    protocol->ProtocolDataOffset = sizeof(*protocol);
    protocol->ProtocolDataLength = sizeof(data.Health);

    // 固定長バッファ内にログ全体が収まり、先頭位置も一致する場合だけ採用する。
    if (!DeviceIoControl(Handle, IOCTL_STORAGE_QUERY_PROPERTY, &data, sizeof(data), &data, sizeof(data), &length, NULL) ||
        length != sizeof(data) || data.Descriptor.Version != sizeof(data.Descriptor) ||
        data.Descriptor.Size != sizeof(data.Descriptor) || protocol->ProtocolType != ProtocolTypeNvme ||
        protocol->DataType != NVMeDataTypeLogPage || protocol->ProtocolDataOffset != sizeof(*protocol) ||
        protocol->ProtocolDataLength != sizeof(data.Health))
        return FALSE;

    return EtpParseNvmeUnits(data.Health.DataUnitWritten, Units);
}

static VOID EtpReadNvmeCounter(
    _In_ ULONG Number,
    _Inout_ PET_NVME_COUNTER Counter
    )
{
    PPH_STRING path = PhFormatString(L"\\\\.\\PhysicalDrive%lu", Number);
    HANDLE handle = EtpOpenDisk(path->Buffer);
    ET_DISK_DESCRIPTOR descriptor;

    PhDereferenceObject(path);
    if (handle == INVALID_HANDLE_VALUE)
        return;

    // 再接続でディスク番号が再利用されても、同じハンドルで NVMe と確認できた場合だけ問い合わせる。
    if (EtpQueryDiskDescriptor(handle, &descriptor) && descriptor.Device.BusType == BusTypeNvme)
    {
        Counter->Key = EtpNvmeDiskKey(&descriptor, Number);
        if (Counter->Key && !EtpQueryNvmeUnits(handle, &Counter->Units))
            PhClearReference((PVOID*)&Counter->Key);
    }

    CloseHandle(handle);
}

static VOID EtpCacheDisks(VOID)
{
    ULONG letters[ET_DISK_LIMIT] = { 0 };
    ULONG drives = GetLogicalDrives();
    WCHAR volume[] = L"\\\\.\\A:";
    ULONG i;
    ULONG j;

    for (i = 0; i < 26; i++)
    {
        HANDLE handle;
        STORAGE_DEVICE_NUMBER number;
        ULONG length;

        if (!(drives & (1UL << i)))
            continue;

        volume[4] = (WCHAR)(L'A' + i);
        handle = EtpOpenDisk(volume);
        if (handle == INVALID_HANDLE_VALUE)
            continue;

        if (DeviceIoControl(handle, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &number, sizeof(number), &length, NULL) &&
            length >= sizeof(number) && number.DeviceType == FILE_DEVICE_DISK && number.DeviceNumber < ET_DISK_LIMIT)
            letters[number.DeviceNumber] |= 1UL << i;

        CloseHandle(handle);
    }

    for (i = 0; i < ET_DISK_LIMIT; i++)
    {
        PPH_STRING path = PhFormatString(L"\\\\.\\PhysicalDrive%lu", i);
        HANDLE handle = EtpOpenDisk(path->Buffer);
        PPH_STRING model = NULL;
        PH_STRING_BUILDER label;
        BOOLEAN first = TRUE;

        PhDereferenceObject(path);
        PhClearReference((PVOID*)&EtpDiskLabels[i]);
        EtpNvmeDisks[i] = FALSE;
        if (handle != INVALID_HANDLE_VALUE)
        {
            ET_DISK_DESCRIPTOR descriptor;

            if (EtpQueryDiskDescriptor(handle, &descriptor))
            {
                EtpNvmeDisks[i] = descriptor.Device.BusType == BusTypeNvme;
                model = EtpDiskString(&descriptor, descriptor.Device.ProductIdOffset);
            }
            CloseHandle(handle);
        }
        else if (!letters[i])
            continue;

        PhInitializeStringBuilder(&label, 100);
        PhAppendFormatStringBuilder(&label, L"Disk %lu", i);
        for (j = 0; j < 26; j++)
        {
            if (letters[i] & (1UL << j))
            {
                PhAppendFormatStringBuilder(&label, L"%s%c:", first ? L" (" : L", ", L'A' + j);
                first = FALSE;
            }
        }
        if (!first)
            PhAppendCharStringBuilder(&label, L')');
        if (model)
        {
            PhAppendFormatStringBuilder(&label, L" - %s", model->Buffer);
            PhDereferenceObject(model);
        }
        EtpDiskLabels[i] = PhFinalStringBuilderString(&label);
    }

    // 過去のラベルは記録時のまま残す。再接続されたドライブの情報は当日分だけ更新する。
    for (i = 0; i < EtpWriteDays->Count; i++)
    {
        PET_WRITE_DAY day = EtpWriteDays->Items[i];

        if (day->Date != EtpToday)
            continue;

        for (j = 0; j < day->Disks->Count; j++)
        {
            PET_WRITE_DISK disk = day->Disks->Items[j];

            if (disk->Number < ET_DISK_LIMIT && EtpDiskLabels[disk->Number])
            {
                PhSwapReference((PVOID*)&disk->Label, EtpDiskLabels[disk->Number]);
                disk->ViewChanged = TRUE;
            }
        }
    }
    EtpFiltersChanged = TRUE;
}

// TSV では区切り文字と逆斜線を対にして保存する。CSV は引用符を二重化する。
static VOID EtpAppendField(
    _Inout_ PPH_STRING_BUILDER Builder,
    _In_ PCWSTR Text,
    _In_ BOOLEAN Csv
    )
{
    if (Csv)
    {
        PhAppendCharStringBuilder(Builder, L',');
        PhAppendCharStringBuilder(Builder, L'"');
        for (; *Text; Text++)
        {
            if (*Text == L'"')
                PhAppendCharStringBuilder(Builder, L'"');
            PhAppendCharStringBuilder(Builder, *Text);
        }
        PhAppendCharStringBuilder(Builder, L'"');
        return;
    }

    PhAppendCharStringBuilder(Builder, L'\t');

    for (; *Text; Text++)
    {
        switch (*Text)
        {
        case L'\\': PhAppendStringBuilder2(Builder, L"\\\\"); break;
        case L'\t': PhAppendStringBuilder2(Builder, L"\\t"); break;
        case L'\r': PhAppendStringBuilder2(Builder, L"\\r"); break;
        case L'\n': PhAppendStringBuilder2(Builder, L"\\n"); break;
        default: PhAppendCharStringBuilder(Builder, *Text); break;
        }
    }
}

static PPH_STRING EtpDecodeField(
    _In_ PCWSTR Text
    )
{
    PH_STRING_BUILDER builder;

    PhInitializeStringBuilder(&builder, 64);

    for (; *Text; Text++)
    {
        if (*Text == L'\\')
        {
            switch (Text[1])
            {
            case L'\\': PhAppendCharStringBuilder(&builder, L'\\'); Text++; continue;
            case L't': PhAppendCharStringBuilder(&builder, L'\t'); Text++; continue;
            case L'r': PhAppendCharStringBuilder(&builder, L'\r'); Text++; continue;
            case L'n': PhAppendCharStringBuilder(&builder, L'\n'); Text++; continue;
            }
        }
        PhAppendCharStringBuilder(&builder, *Text);
    }

    return PhFinalStringBuilderString(&builder);
}

static BOOLEAN EtpReadNumber(
    _In_ PCWSTR Text,
    _Out_ PULONG64 Value
    )
{
    ULONG64 result = 0;

    if (!*Text)
        return FALSE;

    for (; *Text; Text++)
    {
        ULONG digit = *Text - L'0';

        if (digit > 9 || result > (ULONG64_MAX - digit) / 10)
            return FALSE;
        result = result * 10 + digit;
    }

    *Value = result;
    return TRUE;
}

static PCWSTR EtpOfflineName(VOID)
{
    return PhTranslate(L"While app was closed (NVMe SMART)");
}

static BOOLEAN EtpLoadWriteRow(
    _Inout_ PET_WRITE_DAY Day,
    _Inout_ PWSTR Line
    )
{
    PWSTR fields[7] = { Line };
    ULONG count = 1;
    ULONG64 number;
    ULONG64 bytes;
    ULONG64 writes;
    PPH_STRING label;
    PPH_STRING key;
    PPH_STRING name;
    PPH_STRING path;

    if (!*Line || wcscmp(Line, EtpWriteHeader) == 0)
        return TRUE;

    for (; *Line; Line++)
    {
        if (*Line == L'\t')
        {
            if (count == RTL_NUMBER_OF(fields))
                return FALSE;
            *Line = UNICODE_NULL;
            fields[count++] = Line + 1;
        }
    }

    if (count != RTL_NUMBER_OF(fields) || !fields[2][0] || !fields[3][0] ||
        !EtpReadNumber(fields[0], &number) || number >= ULONG_MAX ||
        !EtpReadNumber(fields[5], &bytes) || !EtpReadNumber(fields[6], &writes))
        return FALSE;

    label = EtpDecodeField(fields[1]);
    key = EtpDecodeField(fields[2]);
    name = PhEqualString2(key, EtpOfflineKey, FALSE) ? PhCreateString(EtpOfflineName()) : EtpDecodeField(fields[3]);
    path = EtpDecodeField(fields[4]);
    EtpAddWrite(EtpGetWriteDisk(Day, (ULONG)number, label), key, name, path, bytes, writes);
    PhDereferenceObject(path);
    PhDereferenceObject(name);
    PhDereferenceObject(key);
    PhDereferenceObject(label);
    return TRUE;
}

static ULONG EtpParseDate(
    _In_ PCWSTR Name,
    _In_ PCWSTR Suffix
    )
{
    SYSTEMTIME time = { 0 };
    ULONG i;
    ULONG value = 0;

    if (PhCountStringZ(Name) < 10 || Name[4] != L'-' || Name[7] != L'-' || _wcsicmp(Name + 10, Suffix) != 0)
        return 0;

    for (i = 0; i < 10; i++)
    {
        if (i == 4 || i == 7)
            continue;
        if (Name[i] < L'0' || Name[i] > L'9')
            return 0;
        value = value * 10 + Name[i] - L'0';
    }

    time.wYear = (USHORT)(value / 10000);
    time.wMonth = (USHORT)(value / 100 % 100);
    time.wDay = (USHORT)(value % 100);
    return EtpLocalDate(&time);
}

static VOID EtpMarkWritesSaved(
    _Inout_ PET_WRITE_DAY Day
    )
{
    ULONG i;

    for (i = 0; i < Day->Disks->Count; i++)
    {
        PET_WRITE_DISK disk = Day->Disks->Items[i];
        PET_WRITE_APP *entry;
        ULONG enumeration = 0;

        while (PhEnumHashtable(disk->Apps, (PVOID*)&entry, &enumeration))
        {
            PET_WRITE_APP app = *entry;

            app->SavedBytes = app->Bytes;
            app->SavedWrites = app->Writes;
        }
    }

    Day->Dirty = FALSE;
}

static BOOLEAN EtpHistoryFileIndex(
    _In_ PCWSTR FileName,
    _Out_ PULONG64 Index
    )
{
    HANDLE file;
    BY_HANDLE_FILE_INFORMATION info;
    BOOLEAN success;

    file = CreateFileW(FileName, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return FALSE;

    success = !!GetFileInformationByHandle(file, &info);
    if (success)
        *Index = ((ULONG64)info.nFileIndexHigh << 32) | info.nFileIndexLow;
    CloseHandle(file);
    return success;
}

// 置換と削除の間で終了しても差分を二重計上しないよう、両方のファイル ID と
// 集約済みの文字数を空ファイルの名前に残す。置換前の本体や新しい差分には適用しない。
static PPH_STRING EtpCleanupPrefix(
    _In_ PCWSTR BaseFile,
    _In_ PCWSTR DeltaFile
    )
{
    ULONG64 baseIndex;
    ULONG64 deltaIndex;

    if (!EtpHistoryFileIndex(BaseFile, &baseIndex) || !EtpHistoryFileIndex(DeltaFile, &deltaIndex))
        return NULL;

    return PhFormatString(L"%s.pending.%I64u.%I64u.", DeltaFile, baseIndex, deltaIndex);
}

static BOOLEAN EtpGetDeltaStart(
    _Inout_ PET_WRITE_DAY Day,
    _In_ PCWSTR DeltaFile,
    _Inout_ PWSTR *Start
    )
{
    PPH_STRING base;
    PPH_STRING prefix;
    PPH_STRING pattern;
    WIN32_FIND_DATAW data;
    HANDLE find;
    ULONG64 skipped;
    PWSTR lastDot;

    if (!Day->Disks->Count)
        return TRUE;

    base = PhFormatString(L"%s\\%s.tsv", EtpWriteDirectory->Buffer, Day->Text->Buffer);
    prefix = EtpCleanupPrefix(base->Buffer, DeltaFile);
    PhDereferenceObject(base);
    if (!prefix)
        return FALSE;

    pattern = PhConcatStrings2(prefix->Buffer, L"*");
    PhDereferenceObject(prefix);
    find = FindFirstFileW(pattern->Buffer, &data);
    if (find == INVALID_HANDLE_VALUE)
    {
        ULONG error = GetLastError();

        PhDereferenceObject(pattern);
        return error == ERROR_FILE_NOT_FOUND;
    }
    FindClose(find);
    PhDereferenceObject(pattern);

    lastDot = wcsrchr(data.cFileName, L'.');
    if (!lastDot || !EtpReadNumber(lastDot + 1, &skipped) || skipped > Day->DeltaCharacters ||
        (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        return FALSE;

    Day->PendingCleanup = PhFormatString(L"%s\\%s", EtpWriteDirectory->Buffer, data.cFileName);
    *Start += (SIZE_T)skipped;
    return TRUE;
}

static BOOLEAN EtpLoadHistoryFiles(
    _In_ BOOLEAN Delta
    )
{
    PCWSTR suffix = Delta ? L".delta.tsv" : L".tsv";
    PPH_STRING pattern;
    WIN32_FIND_DATAW data;
    HANDLE find;
    ULONG error;

    pattern = PhFormatString(L"%s\\*%s", EtpWriteDirectory->Buffer, suffix);
    find = FindFirstFileW(pattern->Buffer, &data);
    if (find == INVALID_HANDLE_VALUE)
    {
        error = GetLastError();
        PhDereferenceObject(pattern);
        return error == ERROR_FILE_NOT_FOUND;
    }
    PhDereferenceObject(pattern);

    do
    {
        ULONG date = EtpParseDate(data.cFileName, suffix);
        PET_WRITE_DAY day;
        PPH_STRING file;
        PPH_STRING contents = NULL;

        if (!date)
            continue;

        day = EtpGetWriteDay(date);
        if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        {
            day->ReadError = TRUE;
            EtpHistoryError = TRUE;
            continue;
        }

        if (Delta)
            day->HasDelta = TRUE;

        file = PhFormatString(L"%s\\%s", EtpWriteDirectory->Buffer, data.cFileName);
        if (NT_SUCCESS(PhFileReadAllTextWin32((PVOID*)&contents, file->Buffer, TRUE)) && contents)
        {
            PWSTR p = contents->Buffer;

            if (Delta)
            {
                SIZE_T length = contents->Length / sizeof(WCHAR);

                day->DeltaCharacters = length;
                if (length && p[length - 1] != L'\r' && p[length - 1] != L'\n')
                    day->NeedsLineBreak = TRUE;
                if (!EtpGetDeltaStart(day, file->Buffer, &p))
                {
                    day->ReadError = TRUE;
                    p += length;
                }
            }

            if (*p == 0xfeff)
                p++;

            while (*p)
            {
                PWSTR line = p;

                while (*p && *p != L'\r' && *p != L'\n')
                    p++;
                if (*p)
                    *p++ = UNICODE_NULL;

                if (!EtpLoadWriteRow(day, line))
                    day->ReadError = TRUE;
            }
            PhDereferenceObject(contents);
        }
        else
        {
            day->ReadError = TRUE;
        }

        // 読み込めなかった履歴を不完全な集計で上書きしない。
        if (day->ReadError)
            EtpHistoryError = TRUE;
        PhDereferenceObject(file);
    } while (FindNextFileW(find, &data));

    error = GetLastError();
    FindClose(find);
    return error == ERROR_NO_MORE_FILES;
}

static VOID EtpLoadHistory(VOID)
{
    ULONG i;

    EtpWriteDirectory = PhGetKnownFolderPathZ(&FOLDERID_RoamingAppData, L"\\SystemInformer\\ssd_writes");

    // 本体がない日も復元できるよう、差分は本体の読み込み後に独立して列挙する。
    if (!EtpWriteDirectory || !NT_SUCCESS(PhCreateDirectoryWin32(&EtpWriteDirectory->sr)) ||
        !EtpLoadHistoryFiles(FALSE) || !EtpLoadHistoryFiles(TRUE))
    {
        // 列挙が途中で失敗した場合は未読の履歴を保護する。
        EtpHistoryError = TRUE;
        PhClearReference((PVOID*)&EtpWriteDirectory);
    }

    for (i = 0; i < EtpWriteDays->Count; i++)
        EtpMarkWritesSaved(EtpWriteDays->Items[i]);
}

static VOID EtpAppendDiskRows(
    _Inout_ PPH_STRING_BUILDER Builder,
    _In_ PET_WRITE_DISK Disk,
    _In_opt_ PCWSTR CsvDate,
    _In_ BOOLEAN Delta
    )
{
    BOOLEAN csv = CsvDate != NULL;
    WCHAR separator = csv ? L',' : L'\t';
    PET_WRITE_APP *entry;
    ULONG enumeration = 0;

    while (PhEnumHashtable(Disk->Apps, (PVOID*)&entry, &enumeration))
    {
        PET_WRITE_APP app = *entry;
        ULONG64 bytes = app->Bytes;
        ULONG64 writes = app->Writes;

        if (Delta)
        {
            bytes = app->Bytes > app->SavedBytes ? app->Bytes - app->SavedBytes : 0;
            writes = app->Writes > app->SavedWrites ? app->Writes - app->SavedWrites : 0;
            if (!bytes && !writes)
                continue;
        }

        if (csv)
            PhAppendFormatStringBuilder(Builder, L"%s,", CsvDate);

        PhAppendFormatStringBuilder(Builder, L"%lu", Disk->Number);
        EtpAppendField(Builder, Disk->Label->Buffer, csv);
        EtpAppendField(Builder, app->Key->Buffer, csv);
        EtpAppendField(Builder, app->Name->Buffer, csv);
        EtpAppendField(Builder, app->Path->Buffer, csv);
        PhAppendFormatStringBuilder(Builder, L"%c%I64u%c%I64u\r\n", separator, bytes, separator, writes);
    }
}

static ULONG EtpCreateCleanupMarker(
    _In_ PCWSTR Temporary,
    _In_ PCWSTR DeltaFile,
    _In_ ULONG64 DeltaCharacters,
    _Outptr_result_maybenull_ PPH_STRING *Marker
    )
{
    PPH_STRING prefix;
    HANDLE file;
    ULONG error;

    *Marker = NULL;
    prefix = EtpCleanupPrefix(Temporary, DeltaFile);
    if (!prefix)
        return ERROR_READ_FAULT;

    *Marker = PhFormatString(L"%s%I64u", prefix->Buffer, DeltaCharacters);
    PhDereferenceObject(prefix);
    file = CreateFileW((*Marker)->Buffer, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        error = GetLastError();
        PhClearReference((PVOID*)Marker);
        return error;
    }

    CloseHandle(file);
    return ERROR_SUCCESS;
}

static ULONG EtpWriteTextFile(
    _In_ PCWSTR FileName,
    _In_ PPH_STRING Text,
    _In_opt_ PCWSTR DeltaFile,
    _Inout_opt_ PET_WRITE_DAY Day
    )
{
    PPH_BYTES bytes;
    PPH_STRING temporary;
    PPH_STRING pending = NULL;
    HANDLE file;
    ULONG written;
    ULONG error = ERROR_SUCCESS;

    bytes = PhConvertStringToUtf8(Text);
    if (!bytes)
        return ERROR_NO_UNICODE_TRANSLATION;

    temporary = PhFormatString(L"%s.%lu.%I64u.tmp", FileName, GetCurrentProcessId(), NtGetTickCount64());
    file = CreateFileW(temporary->Buffer, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        error = GetLastError();
    }
    else
    {
        if (bytes->Length > ULONG_MAX)
            error = ERROR_FILE_TOO_LARGE;
        else if (!WriteFile(file, bytes->Buffer, (ULONG)bytes->Length, &written, NULL))
            error = GetLastError();
        else if (written != bytes->Length)
            error = ERROR_WRITE_FAULT;

        CloseHandle(file);
        if (!error && DeltaFile && Day && Day->HasDelta)
            error = EtpCreateCleanupMarker(temporary->Buffer, DeltaFile, Day->DeltaCharacters, &pending);
        if (!error && !MoveFileExW(temporary->Buffer, FileName, MOVEFILE_REPLACE_EXISTING))
            error = GetLastError();
        if (error)
        {
            if (pending)
            {
                DeleteFileW(pending->Buffer);
                PhDereferenceObject(pending);
            }
            DeleteFileW(temporary->Buffer);
        }
        else if (pending && Day)
        {
            if (Day->PendingCleanup)
            {
                DeleteFileW(Day->PendingCleanup->Buffer);
                PhDereferenceObject(Day->PendingCleanup);
            }
            Day->PendingCleanup = pending;
        }
    }

    PhDereferenceObject(temporary);
    PhDereferenceObject(bytes);
    return error;
}

// 行順やディスク番号が変わっても、キーと値がすべて同じなら保存し直さない。
static BOOLEAN EtpMatchNvmeCounters(
    _Inout_ PWSTR Text,
    _Inout_updates_(ET_DISK_LIMIT) PET_NVME_COUNTER Counters
    )
{
    BOOLEAN unchanged = TRUE;
    ULONG i;

    if (*Text == 0xfeff)
        Text++;

    while (*Text)
    {
        PWSTR line = Text;
        PWSTR tab;
        ULONG64 units;
        PET_NVME_COUNTER counter;

        while (*Text && *Text != L'\r' && *Text != L'\n')
            Text++;
        if (*Text)
            *Text++ = UNICODE_NULL;
        if (!*line || wcscmp(line, EtpNvmeHeader) == 0)
            continue;

        tab = wcschr(line, L'\t');
        if (!tab || !EtpReadNumber(tab + 1, &units) || units > ULONG64_MAX / ET_NVME_UNIT_BYTES)
        {
            unchanged = FALSE;
            continue;
        }
        *tab = UNICODE_NULL;

        for (i = 0; i < ET_DISK_LIMIT; i++)
        {
            if (Counters[i].Key && !Counters[i].Ambiguous && PhEqualString2(Counters[i].Key, line, FALSE))
                break;
        }
        if (i == ET_DISK_LIMIT)
        {
            unchanged = FALSE;
            continue;
        }

        counter = &Counters[i];
        if (counter->Matched || counter->Units != units)
            unchanged = FALSE;
        // 保存ファイルに同じキーが複数ある場合は差分を採用しない。
        counter->SavedUnits = counter->Matched ? counter->Units : units;
        counter->Matched = TRUE;
    }

    for (i = 0; i < ET_DISK_LIMIT; i++)
    {
        if (Counters[i].Key && !Counters[i].Ambiguous && !Counters[i].Matched)
            return FALSE;
    }
    return unchanged;
}

static VOID EtpAddOfflineWrites(
    _In_ ULONG Number,
    _In_ PET_NVME_COUNTER Counter
    )
{
    ULONG64 bytes;
    PET_WRITE_DAY day;
    PPH_STRING key;
    PPH_STRING name;
    PPH_STRING path;

    if (!Counter->Matched || Counter->Units <= Counter->SavedUnits)
        return;

    bytes = (Counter->Units - Counter->SavedUnits) * ET_NVME_UNIT_BYTES;
    if (bytes > ET_NVME_MAX_DELTA_BYTES)
        return;

    day = EtpGetWriteDay(EtpToday);
    key = PhCreateString(EtpOfflineKey);
    name = PhCreateString(EtpOfflineName());
    path = PhReferenceEmptyString();
    EtpAddWrite(EtpGetWriteDisk(day, Number, NULL), key, name, path, bytes, 0);
    day->Dirty = TRUE;
    PhDereferenceObject(path);
    PhDereferenceObject(name);
    PhDereferenceObject(key);
}

static VOID EtpReconcileNvmeCounters(
    _In_ BOOLEAN Startup
    )
{
    ET_NVME_COUNTER counters[ET_DISK_LIMIT] = { 0 };
    PPH_STRING file;
    PPH_STRING contents = NULL;
    PH_STRING_BUILDER builder;
    NTSTATUS status;
    ULONG i;
    ULONG j;

    if (!EtpWriteDirectory)
        return;

    for (i = 0; i < ET_DISK_LIMIT; i++)
    {
        if (!EtpNvmeDisks[i])
            continue;

        EtpReadNvmeCounter(i, &counters[i]);
        if (!counters[i].Key)
            continue;

        // 同じシリアル番号を返す複数のディスクには差分を割り当てられない。
        for (j = 0; j < i; j++)
        {
            if (counters[j].Key && PhEqualString(counters[j].Key, counters[i].Key, FALSE))
            {
                counters[j].Ambiguous = TRUE;
                counters[i].Ambiguous = TRUE;
            }
        }
    }

    file = PhConcatStrings2(EtpWriteDirectory->Buffer, L"\\nvme_counters.tsv");
    status = PhFileReadAllTextWin32((PVOID*)&contents, file->Buffer, TRUE);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND)
        contents = PhReferenceEmptyString();
    else if (!NT_SUCCESS(status) || !contents)
    {
        EtpSaveError = TRUE;
        goto Cleanup;
    }

    if (EtpMatchNvmeCounters(contents->Buffer, counters))
        goto Cleanup;

    // 取得できなくなったドライブの古い値を残すと、次回起動時に稼働中の分まで加算してしまう。
    PhInitializeStringBuilder(&builder, 256);
    PhAppendStringBuilder2(&builder, EtpNvmeHeader);
    PhAppendStringBuilder2(&builder, L"\r\n");
    for (i = 0; i < ET_DISK_LIMIT; i++)
    {
        if (counters[i].Key && !counters[i].Ambiguous)
            PhAppendFormatStringBuilder(&builder, L"%s\t%I64u\r\n", counters[i].Key->Buffer, counters[i].Units);
    }

    // 置換失敗時に同じ差分が次回も計上されないよう、基準値の保存に成功してから履歴に反映する。
    if (EtpWriteTextFile(file->Buffer, builder.String, NULL, NULL) != ERROR_SUCCESS)
    {
        EtpSaveError = TRUE;
    }
    else if (Startup)
    {
        for (i = 0; i < ET_DISK_LIMIT; i++)
        {
            if (counters[i].Key && !counters[i].Ambiguous)
                EtpAddOfflineWrites(i, &counters[i]);
        }
    }
    PhDeleteStringBuilder(&builder);

Cleanup:
    PhClearReference((PVOID*)&contents);
    PhDereferenceObject(file);
    for (i = 0; i < ET_DISK_LIMIT; i++)
        PhClearReference((PVOID*)&counters[i].Key);
}

static BOOLEAN EtpAppendHistoryDelta(
    _Inout_ PET_WRITE_DAY Day,
    _In_ PCWSTR FileName,
    _In_ PPH_STRING Text
    )
{
    PPH_BYTES bytes;
    HANDLE file;
    LARGE_INTEGER zero = { 0 };
    LARGE_INTEGER end;
    ULONG written = 0;
    BOOLEAN success = FALSE;

    bytes = PhConvertStringToUtf8(Text);
    if (!bytes)
        return FALSE;

    if (bytes->Length > ULONG_MAX)
    {
        PhDereferenceObject(bytes);
        return FALSE;
    }

    file = CreateFileW(FileName, GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE)
    {
        if (SetFilePointerEx(file, zero, &end, FILE_END))
        {
            if (WriteFile(file, bytes->Buffer, (ULONG)bytes->Length, &written, NULL) && written == bytes->Length)
            {
                success = TRUE;
            }
            else if (written)
            {
                // 部分書き込みを残すと再試行で二重計上するため、今回の追記分だけを取り消す。
                if (!SetFilePointerEx(file, end, NULL, FILE_BEGIN) || !SetEndOfFile(file))
                {
                    Day->ReadError = TRUE;
                    EtpHistoryError = TRUE;
                }
            }
        }
        CloseHandle(file);

        // 初回の書き込みに失敗しても OPEN_ALWAYS で作成した空ファイルは集約時に回収する。
        Day->HasDelta = TRUE;
    }

    PhDereferenceObject(bytes);
    return success;
}

static VOID EtpSaveHistory(
    _In_ BOOLEAN Compact
    )
{
    ULONG i;
    ULONG j;

    if (!EtpWriteDirectory)
        return;

    EtpSaveError = FALSE;
    for (i = 0; i < EtpWriteDays->Count; i++)
    {
        PET_WRITE_DAY day = EtpWriteDays->Items[i];
        PH_STRING_BUILDER builder;
        PPH_STRING deltaFile;
        BOOLEAN success;

        if (day->ReadError || (!day->Dirty && !(Compact && day->HasDelta)))
            continue;

        PhInitializeStringBuilder(&builder, 4096);
        if (Compact)
        {
            PhAppendStringBuilder2(&builder, EtpWriteHeader);
            PhAppendStringBuilder2(&builder, L"\r\n");
        }

        for (j = 0; j < day->Disks->Count; j++)
            EtpAppendDiskRows(&builder, day->Disks->Items[j], NULL, !Compact);

        if (!builder.String->Length)
        {
            day->Dirty = FALSE;
            PhDeleteStringBuilder(&builder);
            continue;
        }

        deltaFile = PhFormatString(L"%s\\%s.delta.tsv", EtpWriteDirectory->Buffer, day->Text->Buffer);
        if (Compact)
        {
            PPH_STRING file = PhFormatString(L"%s\\%s.tsv", EtpWriteDirectory->Buffer, day->Text->Buffer);

            success = EtpWriteTextFile(file->Buffer, builder.String, deltaFile->Buffer, day) == ERROR_SUCCESS;
            PhDereferenceObject(file);
        }
        else
        {
            if (day->NeedsLineBreak)
                PhInsertStringBuilder2(&builder, 0, L"\r\n");
            success = EtpAppendHistoryDelta(day, deltaFile->Buffer, builder.String);
        }

        if (success)
        {
            EtpMarkWritesSaved(day);
            if (!Compact)
            {
                day->DeltaCharacters += builder.String->Length / sizeof(WCHAR);
                day->NeedsLineBreak = FALSE;
            }
            else if (day->HasDelta)
            {
                if (DeleteFileW(deltaFile->Buffer) || GetLastError() == ERROR_FILE_NOT_FOUND)
                {
                    DeleteFileW(day->PendingCleanup->Buffer);
                    PhClearReference((PVOID*)&day->PendingCleanup);
                    day->HasDelta = FALSE;
                    day->NeedsLineBreak = FALSE;
                    day->DeltaCharacters = 0;
                }
                else
                {
                    // 置換は完了しているので、次の追記には集約済みの値を含めない。
                    EtpSaveError = TRUE;
                }
            }
        }
        else
        {
            EtpSaveError = TRUE;
        }

        PhDeleteStringBuilder(&builder);
        PhDereferenceObject(deltaFile);
    }
}

static VOID EtpTickWrites(VOID)
{
    ULONG today;
    ULONG64 now;
    BOOLEAN changed;
    static LONG lastActive;
    static BOOLEAN lastError;

    if (!EtpWriteDays || EtpUpdatingWrites)
        return;

    today = EtpCurrentDate();
    now = NtGetTickCount64();
    changed = EtpDrainWrites(FALSE);

    // 日付切替と定期保存が重なった場合も、集約だけを一度行う。
    if (today != EtpToday || now - EtpLastSave >= ET_SAVE_INTERVAL_MS)
    {
        EtpSaveHistory(today != EtpToday);
        EtpReconcileNvmeCounters(FALSE);
        EtpLastSave = now;
        if (today != EtpToday)
        {
            EtpToday = today;
            EtpFiltersChanged = TRUE;
        }
    }

    if (lastActive != EtEtwActive || lastError != (EtpHistoryError || EtpSaveError))
    {
        lastActive = EtEtwActive;
        lastError = EtpHistoryError || EtpSaveError;
        changed = TRUE;
    }

    if (EtpWriteWindow && EtpWriteSelected && (changed || EtpFiltersChanged || EtpWriteSearchPending))
        EtpRefreshWrites();
}

static VOID CALLBACK EtpWriteTimerProc(
    _In_ HWND WindowHandle,
    _In_ UINT Message,
    _In_ UINT_PTR TimerId,
    _In_ DWORD Time
    )
{
    if (EtpWriteTimer && TimerId == EtpWriteTimer)
        EtpTickWrites();
}

VOID EtSsdWriteProcessesUpdated(VOID)
{
    // タイマーを確保できなかった場合だけ、既存のメインスレッド通知で集計を続ける。
    if (!EtpWriteTimer)
        EtpTickWrites();
}

VOID EtSsdWriteInitialization(VOID)
{
    EtpUpdatingWrites = FALSE;
    EtpWriteDays = PhCreateList(32);
    EtpToday = EtpCurrentDate();
    EtpLoadHistory();
    EtpCacheDisks();
    EtpReconcileNvmeCounters(TRUE);
    EtpSpareWrites = PhCreateHashtable(sizeof(ET_WRITE_DELTA), EtpDeltaEqual, EtpDeltaHash, 128);
    EtpPendingWrites = PhCreateHashtable(sizeof(ET_WRITE_DELTA), EtpDeltaEqual, EtpDeltaHash, 128);
    EtpLastSave = NtGetTickCount64();
    EtpWriteTimer = SetTimer(NULL, 0, 1000, EtpWriteTimerProc);
}

VOID EtSsdWriteUninitialization(VOID)
{
    ULONG i;
    ULONG j;

    if (!EtpWriteDays)
        return;

    if (EtpWriteTimer)
    {
        KillTimer(NULL, EtpWriteTimer);
        EtpWriteTimer = 0;
    }

    // 終了中の ETW スレッドが再度呼び出されても、解放済みの領域を参照させない。
    EtpWriteSelected = FALSE;
    EtpUpdatingWrites = TRUE;
    if (EtpWriteWindow)
    {
        ListView_DeleteAllItems(EtpDayList);
        ListView_DeleteAllItems(EtpAppList);
    }
    EtpDrainWrites(TRUE);
    PhClearReference((PVOID*)&EtpSpareWrites);
    EtpSaveHistory(TRUE);
    EtpReconcileNvmeCounters(FALSE);
    PhClearReference((PVOID*)&EtpWriteDirectory);

    for (i = 0; i < EtpWriteDays->Count; i++)
    {
        PET_WRITE_DAY day = EtpWriteDays->Items[i];

        for (j = 0; j < day->Disks->Count; j++)
        {
            PET_WRITE_DISK disk = day->Disks->Items[j];
            PET_WRITE_APP *entry;
            ULONG enumeration = 0;

            while (PhEnumHashtable(disk->Apps, (PVOID*)&entry, &enumeration))
            {
                PET_WRITE_APP app = *entry;

                PhDereferenceObject(app->Key);
                PhDereferenceObject(app->Path);
                PhDereferenceObject(app->Name);
                PhFree(app);
            }
            PhDereferenceObject(disk->Apps);
            PhDereferenceObject(disk->Label);
            PhFree(disk);
        }
        PhClearReference((PVOID*)&day->PendingCleanup);
        PhDereferenceObject(day->Text);
        PhDereferenceObject(day->Disks);
        PhFree(day);
    }

    PhClearReference((PVOID*)&EtpWriteDays);
    for (i = 0; i < ET_DISK_LIMIT; i++)
        PhClearReference((PVOID*)&EtpDiskLabels[i]);
}

static ULONG EtpComboValue(
    _In_ HWND Combo,
    _In_ ULONG DefaultValue
    )
{
    LONG index = ComboBox_GetCurSel(Combo);

    return index == CB_ERR ? DefaultValue : (ULONG)ComboBox_GetItemData(Combo, index);
}

static VOID EtpAddFilter(
    _In_ HWND Combo,
    _In_ PCWSTR Text,
    _In_ ULONG Value,
    _In_ ULONG Selected
    )
{
    LONG index = ComboBox_AddString(Combo, Text);

    if (index >= 0)
    {
        ComboBox_SetItemData(Combo, index, Value);
        if (Value == Selected)
            ComboBox_SetCurSel(Combo, index);
    }
}

static PCWSTR EtpWriteDiskLabel(
    _In_ PPH_STRING Label
    )
{
    static const WCHAR prefix[] = L"Disk ";

    // 保存済みのラベルは変更せず、ディスク番号とドライブ文字、機種名をそのまま表示する。
    if (PhStartsWithString2(Label, prefix, FALSE))
    {
        PCWSTR suffix = &Label->Buffer[RTL_NUMBER_OF(prefix) - 1];

        return PhGetStringOrDefault(PhaFormatString(PhTranslate(L"Disk %s"), suffix), Label->Buffer);
    }

    return Label->Buffer;
}

static VOID EtpPopulateFilters(VOID)
{
    HWND disks = GetDlgItem(EtpWriteWindow, IDC_SSD_DISK);
    HWND periods = GetDlgItem(EtpWriteWindow, IDC_SSD_PERIOD);
    ULONG selectedDisk = EtpComboValue(disks, ET_ALL_DISKS);
    ULONG selectedDate = EtpComboValue(periods, ET_TODAY);
    PPH_STRING date = EtpDateText(EtpToday);
    PPH_STRING today = PhFormatString(PhTranslate(L"Today (%s)"), date->Buffer);
    ULONG i;
    ULONG j;

    ComboBox_ResetContent(disks);
    ComboBox_ResetContent(periods);
    EtpAddFilter(disks, PhTranslate(L"All SSDs / Disks"), ET_ALL_DISKS, selectedDisk);
    for (i = 0; i < ET_DISK_LIMIT; i++)
    {
        if (EtpDiskLabels[i])
            EtpAddFilter(disks, EtpWriteDiskLabel(EtpDiskLabels[i]), i, selectedDisk);
    }

    EtpAddFilter(periods, today->Buffer, ET_TODAY, selectedDate);
    EtpAddFilter(periods, PhTranslate(L"Last 7 days"), ET_WEEK, selectedDate);
    EtpAddFilter(periods, PhTranslate(L"Last 30 days"), ET_MONTH, selectedDate);
    EtpAddFilter(periods, PhTranslate(L"All time"), ET_ALL_TIME, selectedDate);
    PhDereferenceObject(today);
    PhDereferenceObject(date);

    for (i = 0; i < EtpWriteDays->Count; i++)
    {
        PET_WRITE_DAY day = EtpWriteDays->Items[i];

        if (day->Date != EtpToday && day->Disks->Count)
            EtpAddFilter(periods, day->Text->Buffer, day->Date, selectedDate);

        for (j = 0; j < day->Disks->Count; j++)
        {
            PET_WRITE_DISK disk = day->Disks->Items[j];
            LONG index;

            if (disk->Number < ET_DISK_LIMIT && EtpDiskLabels[disk->Number])
                continue;

            for (index = ComboBox_GetCount(disks) - 1; index >= 0; index--)
            {
                if ((ULONG)ComboBox_GetItemData(disks, index) == disk->Number)
                    break;
            }
            if (index < 0)
                EtpAddFilter(disks, EtpWriteDiskLabel(disk->Label), disk->Number, selectedDisk);
        }
    }

    if (ComboBox_GetCurSel(disks) == CB_ERR)
        ComboBox_SetCurSel(disks, 0);
    if (ComboBox_GetCurSel(periods) == CB_ERR)
        ComboBox_SetCurSel(periods, 0);

    EtpFiltersChanged = FALSE;
}

static BOOLEAN EtpDateMatches(
    _In_ ULONG Date,
    _In_ ULONG Period
    )
{
    switch (Period)
    {
    case ET_TODAY:
        return Date == EtpToday;
    case ET_WEEK:
    case ET_MONTH:
        return Date <= EtpToday && EtpToday - Date < Period;
    case ET_ALL_TIME:
        return TRUE;
    default:
        return Date == Period;
    }
}

static int __cdecl EtpCompareWriteApps(
    _In_ const void *Value1,
    _In_ const void *Value2
    )
{
    PET_WRITE_APP a = *(PET_WRITE_APP const*)Value1;
    PET_WRITE_APP b = *(PET_WRITE_APP const*)Value2;

    if (a->Bytes != b->Bytes)
        return a->Bytes > b->Bytes ? -1 : 1;
    return PhCompareString(a->Key, b->Key, TRUE);
}

static PCWSTR EtpWriteAppName(
    _In_ PET_WRITE_APP App
    )
{
    if (PhEqualString2(App->Key, EtpOfflineKey, FALSE))
        return EtpOfflineName();

    if (!App->Path->Length && PhEqualString2(App->Key, L"System (Kernel)", FALSE))
        return PhTranslate(L"System (Kernel)");

    return App->Name->Buffer;
}

static VOID EtpUpdateAppList(VOID)
{
    PET_WRITE_DISK disk = PhGetSelectedListViewItemParam(EtpDayList);
    PET_WRITE_APP selected = PhGetSelectedListViewItemParam(EtpAppList);
    PPH_LIST apps = PhCreateList(16);
    LONG count = ListView_GetItemCount(EtpAppList);
    LONG i;
    LONG selectedIndex = -1;

    if (disk)
    {
        PET_WRITE_APP *entry;
        ULONG enumeration = 0;
        BOOLEAN search = EtpWriteToolStatus && EtpWriteToolStatus->GetSearchMatchHandle();

        while (PhEnumHashtable(disk->Apps, (PVOID*)&entry, &enumeration))
        {
            PET_WRITE_APP app = *entry;
            PH_STRINGREF name;

            PhInitializeStringRef(&name, EtpWriteAppName(app));
            if (search && !EtpWriteToolStatus->WordMatch(&name) &&
                !EtpWriteToolStatus->WordMatch(&app->Name->sr) &&
                !EtpWriteToolStatus->WordMatch(&app->Path->sr))
                continue;

            PhAddItemList(apps, app);
        }
        qsort(apps->Items, apps->Count, sizeof(PVOID), EtpCompareWriteApps);
    }

    ExtendedListView_SetRedraw(EtpAppList, FALSE);
    for (i = 0; i < (LONG)apps->Count; i++)
    {
        PET_WRITE_APP app = apps->Items[i];
        PET_WRITE_APP old = NULL;
        PPH_STRING written = PhFormatSize(app->Bytes, ULONG_MAX);
        PPH_STRING share = PhFormatString(L"%.2f%%", disk->Bytes ? 100.0 * app->Bytes / disk->Bytes : 0.0);
        PPH_STRING writes = PhFormatUInt64(app->Writes, TRUE);

        if (app == selected)
            selectedIndex = i;

        if (i < count)
            PhGetListViewItemParam(EtpAppList, i, (PVOID*)&old);
        if (old != app)
        {
            if (i >= count)
                PhAddListViewItem(EtpAppList, i, EtpWriteAppName(app), app);
            else
            {
                PhSetListViewItemParam(EtpAppList, i, app);
                PhSetListViewSubItem(EtpAppList, i, 0, EtpWriteAppName(app));
            }
            PhSetListViewItemImageIndex(EtpAppList, i, EtGetApplicationImageIndex(EtpAppList, app->Path));
            PhSetListViewSubItem(EtpAppList, i, 4, app->Path->Buffer);
        }
        PhSetListViewSubItem(EtpAppList, i, 1, written->Buffer);
        PhSetListViewSubItem(EtpAppList, i, 2, share->Buffer);
        PhSetListViewSubItem(EtpAppList, i, 3, writes->Buffer);
        PhDereferenceObject(writes);
        PhDereferenceObject(share);
        PhDereferenceObject(written);
    }

    while (count > (LONG)apps->Count)
        ListView_DeleteItem(EtpAppList, --count);

    if (selectedIndex >= 0)
    {
        ListView_SetItemState(EtpAppList, selectedIndex, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
    else
    {
        ListView_SetItemState(EtpAppList, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    }
    ExtendedListView_SetRedraw(EtpAppList, TRUE);
    PhDereferenceObject(apps);
}

static VOID EtpRefreshWrites(VOID)
{
    PET_WRITE_DISK selected = PhGetSelectedListViewItemParam(EtpDayList);
    ULONG number;
    ULONG period;
    ULONG i;
    ULONG j;
    ULONG64 total = 0;
    ULONG64 writes = 0;
    LONG count = ListView_GetItemCount(EtpDayList);
    LONG index = 0;
    LONG selectedIndex = 0;
    BOOLEAN updateApps = EtpWriteSearchPending;
    PPH_STRING text;
    PPH_STRING size;
    PPH_STRING amount;

    EtpUpdatingWrites = TRUE;
    EtpWriteStatus();
    if (EtpFiltersChanged)
        EtpPopulateFilters();

    number = EtpComboValue(GetDlgItem(EtpWriteWindow, IDC_SSD_DISK), ET_ALL_DISKS);
    period = EtpComboValue(GetDlgItem(EtpWriteWindow, IDC_SSD_PERIOD), ET_TODAY);
    ExtendedListView_SetRedraw(EtpDayList, FALSE);
    for (i = 0; i < EtpWriteDays->Count; i++)
    {
        PET_WRITE_DAY day = EtpWriteDays->Items[i];

        if (!EtpDateMatches(day->Date, period))
            continue;

        for (j = 0; j < day->Disks->Count; j++)
        {
            PET_WRITE_DISK disk = day->Disks->Items[j];

            if (number != ET_ALL_DISKS && disk->Number != number)
                continue;

            if (disk == selected)
            {
                selectedIndex = index;
                if (disk->ViewChanged)
                    updateApps = TRUE;
            }
            total += disk->Bytes;
            writes += disk->Writes;

            if (index >= count)
                PhAddListViewItem(EtpDayList, index, day->Text->Buffer, disk);
            else
            {
                PET_WRITE_DISK old = NULL;

                // 過去の行は並びや値が変わらなければ再描画しない。
                if (!disk->ViewChanged && PhGetListViewItemParam(EtpDayList, index, (PVOID*)&old) && old == disk)
                {
                    index++;
                    continue;
                }

                PhSetListViewItemParam(EtpDayList, index, disk);
                PhSetListViewSubItem(EtpDayList, index, 0, day->Text->Buffer);
            }
            size = PhFormatString(L"%.2f", (DOUBLE)disk->Bytes / 1073741824.0);
            amount = PhFormatUInt64(disk->Writes, TRUE);
            PhSetListViewSubItem(EtpDayList, index, 1, EtpWriteDiskLabel(disk->Label));
            PhSetListViewSubItem(EtpDayList, index, 2, size->Buffer);
            PhSetListViewSubItem(EtpDayList, index, 3, amount->Buffer);
            PhSetListViewSubItem(EtpDayList, index, 4, EtpWriteAppName(disk->TopApp));
            PhDereferenceObject(amount);
            PhDereferenceObject(size);
            disk->ViewChanged = FALSE;
            index++;
        }
    }

    while (count > index)
        ListView_DeleteItem(EtpDayList, --count);
    if (index)
    {
        ListView_SetItemState(EtpDayList, selectedIndex, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
    ExtendedListView_SetRedraw(EtpDayList, TRUE);

    size = PhFormatSize(total, ULONG_MAX);
    amount = PhFormatUInt64(writes, TRUE);
    text = PhFormatString(PhTranslate(L"Total written: %s (%s writes)"), size->Buffer, amount->Buffer);
    PhSetWindowText(GetDlgItem(EtpWriteWindow, IDC_SSD_TOTAL), text->Buffer);
    PhDereferenceObject(text);
    PhDereferenceObject(amount);
    PhDereferenceObject(size);
    EnableWindow(GetDlgItem(EtpWriteWindow, IDC_SSD_EXPORT), index != 0);
    if (updateApps || selected != PhGetSelectedListViewItemParam(EtpDayList) || !selected)
    {
        EtpWriteSearchPending = FALSE;
        EtpUpdateAppList();
    }
    EtpUpdatingWrites = FALSE;
}

static VOID EtpExportWrites(VOID)
{
    PH_FILETYPE_FILTER filters[] = { { (PWSTR)PhTranslate(L"CSV (*.csv)"), L"*.csv" } };
    PVOID dialog = PhCreateSaveFileDialog();

    if (!dialog)
    {
        PhShowError(EtpWriteWindow, L"%s", PhTranslate(L"Unable to export CSV."));
        return;
    }

    PhSetFileDialogFilter(dialog, filters, RTL_NUMBER_OF(filters));
    PhSetFileDialogFileName(dialog, PhaConcatStrings2(PhTranslate(L"SSD Writes"), L".csv")->Buffer);
    if (PhShowFileDialog(EtpWriteWindow, dialog))
    {
        PPH_STRING file = PhGetFileDialogFileName(dialog);
        PH_STRING_BUILDER builder;
        ULONG number = EtpComboValue(GetDlgItem(EtpWriteWindow, IDC_SSD_DISK), ET_ALL_DISKS);
        ULONG period = EtpComboValue(GetDlgItem(EtpWriteWindow, IDC_SSD_PERIOD), ET_TODAY);
        ULONG error;
        ULONG i;
        ULONG j;

        PhInitializeStringBuilder(&builder, 4096);
        PhAppendStringBuilder2(&builder, L"\xfeff" L"Date,DiskNumber,DiskLabel,AppKey,AppName,AppPath,BytesWritten,WriteCount\r\n");

        for (i = 0; i < EtpWriteDays->Count; i++)
        {
            PET_WRITE_DAY day = EtpWriteDays->Items[i];

            if (!EtpDateMatches(day->Date, period))
                continue;

            for (j = 0; j < day->Disks->Count; j++)
            {
                PET_WRITE_DISK disk = day->Disks->Items[j];

                if (number == ET_ALL_DISKS || disk->Number == number)
                    EtpAppendDiskRows(&builder, disk, day->Text->Buffer, FALSE);
            }
        }

        error = file ? EtpWriteTextFile(file->Buffer, builder.String, NULL, NULL) : ERROR_INVALID_NAME;
        PhDeleteStringBuilder(&builder);
        PhClearReference((PVOID*)&file);
        if (error)
            PhShowStatus(EtpWriteWindow, PhTranslate(L"Unable to export CSV."), 0, error);
    }
    PhFreeFileDialog(dialog);
}

static VOID EtpWriteMenu(
    _In_ LPARAM Position
    )
{
    PET_WRITE_APP app = PhGetSelectedListViewItemParam(EtpAppList);
    POINT point = { GET_X_LPARAM(Position), GET_Y_LPARAM(Position) };
    PPH_EMENU menu;
    PPH_EMENU_ITEM item;

    if (!app)
        return;

    if (point.x == -1 && point.y == -1)
        PhGetListViewContextMenuPoint(EtpAppList, &point);

    menu = PhCreateEMenu();
    PhInsertEMenuItem(menu, PhCreateEMenuItem(app->Path->Length ? 0 : PH_EMENU_DISABLED,
        1, PhTranslate(L"Open file location"), NULL, NULL), ULONG_MAX);
    PhInsertEMenuItem(menu, PhCreateEMenuItem(0, 2, PhTranslate(L"Copy"), NULL, NULL), ULONG_MAX);
    item = PhShowEMenu(menu, EtpWriteWindow, PH_EMENU_SHOW_LEFTRIGHT, PH_ALIGN_LEFT | PH_ALIGN_TOP, point.x, point.y);
    if (item)
    {
        if (item->Id == 1)
            PhShellExploreFile(EtpWriteWindow, app->Path->Buffer);
        else if (item->Id == 2)
            PhCopyListView(EtpAppList);
    }
    PhDestroyEMenu(menu);
}

static VOID NTAPI EtpWriteSearchChanged(
    _In_opt_ PVOID Parameter,
    _In_opt_ PVOID Context
    )
{
    if (EtpWriteSelected && !EtpUpdatingWrites)
        EtpUpdateAppList();
    else
        EtpWriteSearchPending = TRUE;
}

static VOID NTAPI EtpActivateWriteTab(
    _In_ BOOLEAN Select
    )
{
    if (!EtpAppList)
        return;

    SetFocus(EtpAppList);
    if (Select && ListView_GetItemCount(EtpAppList))
    {
        ListView_SetItemState(EtpAppList, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(EtpAppList, 0, FALSE);
    }
}

static VOID EtpLayoutWrites(VOID)
{
    RECT client;
    RECT status;
    LONG margin;
    LONG top;
    LONG width;
    LONG height;
    LONG split;

    if (!EtpWriteLayout.List)
        return;

    PhLayoutManagerLayout(&EtpWriteLayout);
    GetClientRect(EtpWriteWindow, &client);
    GetWindowRect(GetDlgItem(EtpWriteWindow, IDC_SSD_STATUS), &status);
    MapWindowPoints(NULL, EtpWriteWindow, (PPOINT)&status, 2);
    margin = PhScaleToDisplay(5, EtpWriteLayout.WindowDpi);
    top = status.bottom + margin;
    width = client.right - 2 * margin;
    height = client.bottom - top - 2 * margin;
    if (width <= 0 || height <= 0)
        return;

    split = height * 2 / 5;
    MoveWindow(EtpDayList, margin, top, width, split, TRUE);
    MoveWindow(EtpAppList, margin, top + split + margin, width, height - split, TRUE);
}

static VOID EtpWriteStatus(VOID)
{
    PCWSTR status = L"";

    if (!PhGetOwnTokenAttributes().Elevated)
        status = PhTranslate(L"Live recording requires administrator privileges. Saved history is still available.");
    else if (!EtEtwActive)
        status = PhTranslate(L"ETW is not running. Saved history is still available.");
    else if (EtpHistoryError || EtpSaveError)
        status = PhTranslate(L"Unable to read or save some write history.");

    PhSetWindowText(GetDlgItem(EtpWriteWindow, IDC_SSD_STATUS), status);
}

static INT_PTR CALLBACK EtpWriteDialogProc(
    _In_ HWND WindowHandle,
    _In_ UINT Message,
    _In_ WPARAM wParam,
    _In_ LPARAM lParam
    )
{
    switch (Message)
    {
    case WM_INITDIALOG:
        {
            EtpWriteWindow = WindowHandle;
            EtpDayList = GetDlgItem(WindowHandle, IDC_SSD_DAYS);
            EtpAppList = GetDlgItem(WindowHandle, IDC_SSD_APPS);
            PhInitializeLayoutManager(&EtpWriteLayout, WindowHandle);
            PhAddLayoutItem(&EtpWriteLayout, GetDlgItem(WindowHandle, IDC_SSD_DISK), NULL, PH_ANCHOR_LEFT | PH_ANCHOR_TOP | PH_ANCHOR_RIGHT);
            PhAddLayoutItem(&EtpWriteLayout, GetDlgItem(WindowHandle, IDC_SSD_PERIOD), NULL, PH_ANCHOR_TOP | PH_ANCHOR_RIGHT);
            PhAddLayoutItem(&EtpWriteLayout, GetDlgItem(WindowHandle, IDC_SSD_EXPORT), NULL, PH_ANCHOR_TOP | PH_ANCHOR_RIGHT);
            PhAddLayoutItem(&EtpWriteLayout, GetDlgItem(WindowHandle, IDC_SSD_REFRESH), NULL, PH_ANCHOR_TOP | PH_ANCHOR_RIGHT);
            PhAddLayoutItem(&EtpWriteLayout, GetDlgItem(WindowHandle, IDC_SSD_TOTAL), NULL, PH_ANCHOR_TOP | PH_ANCHOR_LEFT | PH_ANCHOR_RIGHT);
            PhAddLayoutItem(&EtpWriteLayout, GetDlgItem(WindowHandle, IDC_SSD_STATUS), NULL, PH_ANCHOR_TOP | PH_ANCHOR_LEFT | PH_ANCHOR_RIGHT);

            PhSetListViewStyle(EtpDayList, TRUE, TRUE);
            PhSetControlTheme(EtpDayList, L"explorer");
            PhAddListViewColumn(EtpDayList, 0, 0, 0, LVCFMT_LEFT, 115, PhTranslate(L"Date"));
            PhAddListViewColumn(EtpDayList, 1, 1, 1, LVCFMT_LEFT, 300, PhTranslate(L"SSD / Disk"));
            PhAddListViewColumn(EtpDayList, 2, 2, 2, LVCFMT_RIGHT, 130, PhTranslate(L"Written (GB)"));
            PhAddListViewColumn(EtpDayList, 3, 3, 3, LVCFMT_RIGHT, 110, PhTranslate(L"Writes"));
            PhAddListViewColumn(EtpDayList, 4, 4, 4, LVCFMT_LEFT, 180, PhTranslate(L"Top App"));

            PhSetExtendedListView(EtpDayList);
            ExtendedListView_SetSort(EtpDayList, 0, NoSortOrder);

            PhSetListViewStyle(EtpAppList, TRUE, TRUE);
            PhSetControlTheme(EtpAppList, L"explorer");
            ListView_SetImageList(EtpAppList, PhGetProcessSmallImageList(), LVSIL_SMALL);
            PhAddListViewColumn(EtpAppList, 0, 0, 0, LVCFMT_LEFT, 210, PhTranslate(L"Application"));
            PhAddListViewColumn(EtpAppList, 1, 1, 1, LVCFMT_RIGHT, 110, PhTranslate(L"Written"));
            PhAddListViewColumn(EtpAppList, 2, 2, 2, LVCFMT_RIGHT, 90, PhTranslate(L"Share (%)"));
            PhAddListViewColumn(EtpAppList, 3, 3, 3, LVCFMT_RIGHT, 110, PhTranslate(L"Writes"));
            PhAddListViewColumn(EtpAppList, 4, 4, 4, LVCFMT_LEFT, 450, PhTranslate(L"Path"));

            PhSetExtendedListView(EtpAppList);
            ExtendedListView_SetSort(EtpAppList, 0, NoSortOrder);

            if (EtpWriteToolStatus)
                PhRegisterCallback(EtpWriteToolStatus->SearchChangedEvent, EtpWriteSearchChanged, NULL, &EtpWriteSearchRegistration);

            PhInitializeWindowTheme(WindowHandle, !!PhGetIntegerSetting(SETTING_ENABLE_THEME_SUPPORT));
            EtpLayoutWrites();
        }
        return TRUE;
    case WM_DESTROY:
        if (EtpWriteToolStatus)
            PhUnregisterCallback(EtpWriteToolStatus->SearchChangedEvent, &EtpWriteSearchRegistration);
        EtpWriteSelected = FALSE;
        PhDeleteLayoutManager(&EtpWriteLayout);
        EtpWriteWindow = NULL;
        EtpDayList = NULL;
        EtpAppList = NULL;
        break;
    case WM_SIZE:
        EtpLayoutWrites();
        break;
    case WM_SETFOCUS:
        SetFocus(EtpDayList);
        break;
    case WM_COMMAND:
        switch (LOWORD(wParam))
        {
        case IDC_SSD_DISK:
        case IDC_SSD_PERIOD:
            if (HIWORD(wParam) == CBN_SELCHANGE && !EtpUpdatingWrites)
                EtpRefreshWrites();
            break;
        case IDC_SSD_REFRESH:
            EtpCacheDisks();
            EtpDrainWrites(FALSE);
            EtpRefreshWrites();
            break;
        case IDC_SSD_EXPORT:
            EtpExportWrites();
            break;
        }
        break;
    case WM_NOTIFY:
        {
            LPNMLISTVIEW change = (LPNMLISTVIEW)lParam;

            if (change->hdr.hwndFrom == EtpDayList && change->hdr.code == LVN_ITEMCHANGED &&
                (change->uChanged & LVIF_STATE) && ((change->uOldState ^ change->uNewState) & LVIS_SELECTED) &&
                !EtpUpdatingWrites)
                EtpUpdateAppList();
            else if (change->hdr.hwndFrom == EtpAppList)
                PhHandleListViewNotifyForCopy(lParam, EtpAppList);
        }
        break;
    case WM_CONTEXTMENU:
        if ((HWND)wParam == EtpAppList)
            EtpWriteMenu(lParam);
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

static BOOLEAN NTAPI EtpWritePageCallback(
    _In_ PPH_MAIN_TAB_PAGE Page,
    _In_ PH_MAIN_TAB_PAGE_MESSAGE Message,
    _In_opt_ PVOID Parameter1,
    _In_opt_ PVOID Parameter2
    )
{
    switch (Message)
    {
    case MainTabPageCreateWindow:
        *(HWND*)Parameter1 = PhCreateDialog(PluginInstance->DllBase, MAKEINTRESOURCE(IDD_SSD_WRITES), Parameter2, EtpWriteDialogProc, NULL);
        return EtpWriteWindow != NULL;
    case MainTabPageSelected:
        EtpWriteSelected = !!Parameter1;
        if (EtpWriteSelected && EtpWriteWindow)
            EtpRefreshWrites();
        break;
    case MainTabPageFontChanged:
        if (EtpWriteWindow)
        {
            SetWindowFont(EtpDayList, (HFONT)Parameter1, TRUE);
            SetWindowFont(EtpAppList, (HFONT)Parameter1, TRUE);
        }
        break;
    case MainTabPageDpiChanged:
        if (EtpWriteWindow)
        {
            PhLayoutManagerUpdate(&EtpWriteLayout, PhGetWindowDpi(EtpWriteWindow));
            ListView_SetImageList(EtpAppList, PhGetProcessSmallImageList(), LVSIL_SMALL);
            ListView_DeleteAllItems(EtpAppList);
            EtpLayoutWrites();
            EtpUpdateAppList();
        }
        break;
    }

    return FALSE;
}

VOID EtInitializeSsdWriteTab(VOID)
{
    static const PH_STRINGREF name = PH_STRINGREF_INIT(PH_UI_TEXT(L"SSD Writes"));
    static const PH_STRINGREF banner = PH_STRINGREF_INIT(PH_UI_TEXT(L"Search SSD Writes"));
    PH_MAIN_TAB_PAGE page = { 0 };
    PPH_MAIN_TAB_PAGE tab;

    page.Name = name;
    page.Callback = EtpWritePageCallback;
    tab = PhPluginCreateTabPage(&page);
    EtpWriteToolStatus = PhGetPluginInterfaceZ(TOOLSTATUS_INTERFACE_NAME, TOOLSTATUS_INTERFACE_VERSION);

    if (tab && EtpWriteToolStatus)
    {
        PTOOLSTATUS_TAB_INFO info = EtpWriteToolStatus->RegisterTabInfo(tab->Index, &banner);

        if (info)
        {
            info->ActivateContent = EtpActivateWriteTab;
            info->GetTreeNewHandle = EtGetListTabTreeNewHandle;
        }
    }
}
