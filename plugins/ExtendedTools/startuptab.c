#include "exttools.h"
#include <toolstatusintf.h>
#include <json.h>
#include <appmodel.h>
#include <shellapi.h>
#include <shlobj.h>

EXTERN_C const GUID FOLDERID_Startup;
EXTERN_C const GUID FOLDERID_CommonStartup;

#define ET_APPROVED_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\"
#define ET_APP_DATA_KEY L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel\\SystemAppData"

typedef struct _ET_STARTUP_ITEM
{
    PPH_STRING Name;
    PPH_STRING Publisher;
    PPH_STRING Command;
    PPH_STRING Path;
    PCWSTR Type;
    HKEY Root;
    PPH_STRING StateKey;
    PPH_STRING ValueName;
    BOOLEAN Enabled;
    BOOLEAN StoreApp;
    LONG ImageIndex;
} ET_STARTUP_ITEM, *PET_STARTUP_ITEM;

static HWND EtpStartupWindow;
static HWND EtpStartupList;
static PPH_LIST EtpStartupItems;
static PH_LAYOUT_MANAGER EtpStartupLayout;
static PH_CALLBACK_REGISTRATION EtpStartupSearchRegistration;
static PTOOLSTATUS_INTERFACE EtpStartupToolStatus;
static PPH_MESSAGE_LOOP_FILTER_ENTRY EtpStartupFilter;
static BOOLEAN EtpStartupSelected;
static BOOLEAN EtpStartupUpdating;

static VOID EtpClearStartupItems(VOID)
{
    ULONG i;

    for (i = 0; i < EtpStartupItems->Count; i++)
    {
        PET_STARTUP_ITEM item = EtpStartupItems->Items[i];

        PhDereferenceObject(item->Name);
        PhDereferenceObject(item->Publisher);
        PhDereferenceObject(item->Command);
        PhDereferenceObject(item->Path);
        PhDereferenceObject(item->StateKey);
        PhDereferenceObject(item->ValueName);
        PhFree(item);
    }

    PhClearList(EtpStartupItems);
}

static BOOLEAN EtpReadApproved(
    _In_ HKEY Root,
    _In_ PCWSTR StateKey,
    _In_ PCWSTR ValueName
    )
{
    BYTE data[12];
    ULONG length = sizeof(data);

    // Run32 の承認情報もネイティブ側にある。承認値が未作成の項目は有効。
    if (RegGetValueW(Root, StateKey, ValueName, RRF_RT_REG_BINARY | RRF_SUBKEY_WOW6464KEY,
        NULL, data, &length) != ERROR_SUCCESS || !length)
        return TRUE;

    return data[0] != 0x03 && data[0] != 0x07;
}

static VOID EtpAddStartupItem(
    _In_ PCWSTR Name,
    _In_ PCWSTR Command,
    _In_opt_ PPH_STRING Path,
    _In_ PCWSTR Type,
    _In_ HKEY Root,
    _In_ PCWSTR StateKey,
    _In_ PCWSTR ValueName,
    _In_ ULONG StoreState
    )
{
    PET_STARTUP_ITEM item = PhAllocateZero(sizeof(ET_STARTUP_ITEM));
    PH_IMAGE_VERSION_INFO version = { 0 };

    item->Name = PhCreateString(Name);
    item->Command = PhCreateString(Command);
    item->Path = Path ? PhReferenceObject(Path) : PhReferenceEmptyString();
    item->Type = Type;
    item->Root = Root;
    item->StateKey = PhCreateString(StateKey);
    item->ValueName = PhCreateString(ValueName);
    item->StoreApp = StoreState != 0;
    item->Enabled = item->StoreApp ? (StoreState == 2 || StoreState == 4) : EtpReadApproved(Root, StateKey, ValueName);
    item->ImageIndex = -1;

    if (item->Path->Length && NT_SUCCESS(PhInitializeImageVersionInfo(&version, item->Path->Buffer)))
    {
        if (version.CompanyName)
            item->Publisher = PhReferenceObject(version.CompanyName);
        if (item->StoreApp && !PhIsNullOrEmptyString(version.FileDescription))
            PhSwapReference((PVOID*)&item->Name, version.FileDescription);
        PhDeleteImageVersionInfo(&version);
    }
    if (!item->Publisher)
        item->Publisher = PhReferenceEmptyString();

    PhAddItemList(EtpStartupItems, item);
}

static PPH_STRING EtpResolveStartupCommand(
    _In_ PCWSTR Command
    )
{
    PH_STRINGREF command;
    PH_STRINGREF name;
    PH_STRINGREF arguments;
    PPH_STRING expanded;
    PPH_STRING path = NULL;

    PhInitializeStringRef(&command, Command);
    expanded = PhExpandEnvironmentStrings(&command);
    if (expanded)
        command = expanded->sr;

    if (PhParseCommandLineFuzzy(&command, &name, &arguments, &path) && !path && name.Length)
        path = PhCreateString2(&name);

    PhClearReference((PVOID*)&expanded);
    return path;
}

static VOID EtpEnumRunKey(
    _In_ HKEY Root,
    _In_ PCWSTR SubKey,
    _In_ PCWSTR StateKey,
    _In_ PCWSTR Type
    )
{
    HKEY key;
    ULONG maxName;
    ULONG maxData;
    PWSTR name;
    PWSTR command;
    ULONG i;

    if (RegOpenKeyExW(Root, SubKey, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS)
        return;

    if (RegQueryInfoKeyW(key, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &maxName, &maxData, NULL, NULL) != ERROR_SUCCESS)
    {
        RegCloseKey(key);
        return;
    }

    name = PhAllocate(((SIZE_T)maxName + 1) * sizeof(WCHAR));
    command = PhAllocate((SIZE_T)maxData + sizeof(WCHAR));
    for (i = 0; ; i++)
    {
        ULONG nameLength = maxName + 1;
        ULONG dataLength = maxData;
        ULONG type;
        LSTATUS status;
        PPH_STRING path;

        status = RegEnumValueW(key, i, name, &nameLength, NULL, &type, (PBYTE)command, &dataLength);
        if (status == ERROR_MORE_DATA)
            continue;
        if (status != ERROR_SUCCESS)
            break;
        if ((type != REG_SZ && type != REG_EXPAND_SZ) || !dataLength || !nameLength)
            continue;

        command[dataLength / sizeof(WCHAR)] = UNICODE_NULL;
        if (!*command)
            continue;

        path = EtpResolveStartupCommand(command);
        EtpAddStartupItem(name, command, path, Type, Root, StateKey, name, 0);
        PhClearReference((PVOID*)&path);
    }
    PhFree(command);
    PhFree(name);
    RegCloseKey(key);
}

static PPH_STRING EtpStartupLinkTarget(
    _In_ PPH_STRING FileName,
    _Out_ PPH_STRING *Arguments
    )
{
    IShellLinkW *link;
    IPersistFile *persist;
    PPH_STRING target = NULL;

    *Arguments = NULL;
    // Resolve はリンク先検索やダイアログを起動し得るため、保存済みのパスだけを読む。
    if (SUCCEEDED(PhGetClassObject(L"shell32.dll", &CLSID_ShellLink, &IID_IShellLinkW, (PVOID*)&link)))
    {
        if (SUCCEEDED(IShellLinkW_QueryInterface(link, &IID_IPersistFile, (PVOID*)&persist)))
        {
            WCHAR path[MAX_PATH] = { 0 };

            if (SUCCEEDED(IPersistFile_Load(persist, FileName->Buffer, STGM_READ)) &&
                IShellLinkW_GetPath(link, path, RTL_NUMBER_OF(path), NULL, 0) == S_OK && path[0])
            {
                WCHAR arguments[2048] = { 0 };

                target = PhCreateString(path);
                if (IShellLinkW_GetArguments(link, arguments, RTL_NUMBER_OF(arguments)) == S_OK && arguments[0])
                    *Arguments = PhCreateString(arguments);
            }

            IPersistFile_Release(persist);
        }
        IShellLinkW_Release(link);
    }

    return target;
}

static VOID EtpEnumStartupFolder(
    _In_ PCGUID Folder,
    _In_ HKEY Root
    )
{
    PPH_STRING directory = PhGetKnownFolderPath(Folder, NULL);
    PPH_STRING pattern;
    WIN32_FIND_DATAW data;
    HANDLE find;

    if (!directory)
        return;

    pattern = PhConcatStrings2(directory->Buffer, L"\\*");
    find = FindFirstFileW(pattern->Buffer, &data);
    PhDereferenceObject(pattern);

    if (find != INVALID_HANDLE_VALUE)
    {
        do
        {
            PPH_STRING file;
            PPH_STRING target = NULL;
            PPH_STRING arguments = NULL;
            PPH_STRING command;

            if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || _wcsicmp(data.cFileName, L"desktop.ini") == 0)
                continue;

            file = PhFormatString(L"%s\\%s", directory->Buffer, data.cFileName);
            if (PhEndsWithString2(file, L".lnk", TRUE))
                target = EtpStartupLinkTarget(file, &arguments);

            command = arguments ? PhFormatString(L"\"%s\" %s", target->Buffer, arguments->Buffer) :
                PhReferenceObject(target ? target : file);

            EtpAddStartupItem(
                data.cFileName,
                command->Buffer,
                target ? target : file,
                PhTranslate(L"Startup Folder"),
                Root,
                ET_APPROVED_KEY L"StartupFolder",
                data.cFileName,
                0
                );

            PhDereferenceObject(command);
            PhClearReference((PVOID*)&arguments);
            PhClearReference((PVOID*)&target);
            PhDereferenceObject(file);
        } while (FindNextFileW(find, &data));

        FindClose(find);
    }

    PhDereferenceObject(directory);
}

// 同じパッケージ内に複数のタスクがある場合も、該当する TaskId の実行ファイルを選ぶ。
static PPH_STRING EtpFindTaskExecutable(
    _In_ PCWSTR Directory,
    _In_ PCWSTR Task
    )
{
    PPH_STRING manifest = PhFormatString(L"%s\\AppxManifest.xml", Directory);
    PPH_STRING nativePath = PhDosPathNameToNtPathName(&manifest->sr);
    PPH_STRING path = NULL;
    PVOID root;

    if (nativePath && NT_SUCCESS(PhLoadXmlObjectFromFile(&nativePath->sr, &root)))
    {
        PVOID app = root;

        while (!path && (app = PhFindXmlObject(app, root, "Application", NULL, NULL)))
        {
            PVOID extension = app;

            while ((extension = PhFindXmlObject(extension, app, NULL, "Category", "windows.startupTask")))
            {
                PVOID task = extension;

                while ((task = PhFindXmlObject(task, extension, NULL, "TaskId", NULL)))
                {
                    PPH_STRING id = PhGetXmlNodeAttributeText(task, "TaskId");
                    BOOLEAN match = id && PhEqualString2(id, Task, TRUE);

                    PhClearReference((PVOID*)&id);
                    if (match)
                    {
                        PPH_STRING exe = PhGetXmlNodeAttributeText(extension, "Executable");

                        if (!exe)
                            exe = PhGetXmlNodeAttributeText(app, "Executable");
                        if (exe)
                        {
                            path = PhFormatString(L"%s\\%s", Directory, exe->Buffer);
                            PhDereferenceObject(exe);
                        }
                        break;
                    }
                }
                if (path)
                    break;
            }
        }

        PhFreeXmlObject(root);
    }

    PhClearReference((PVOID*)&nativePath);
    PhDereferenceObject(manifest);
    return path;
}

static PPH_STRING EtpResolveStoreTask(
    _In_ PCWSTR Family,
    _In_ PCWSTR Task
    )
{
    HMODULE kernel = PhGetDllHandle(L"kernel32.dll");
    typeof(&GetPackagesByPackageFamily) getPackages;
    typeof(&GetPackagePathByFullName) getPath;
    UINT32 count = 0;
    UINT32 length = 0;
    PWSTR *names;
    PWSTR buffer;
    PPH_STRING result = NULL;

    if (!kernel)
        return NULL;

    getPackages = PhGetProcedureAddressT(kernel, GetPackagesByPackageFamily);
    getPath = PhGetProcedureAddressT(kernel, GetPackagePathByFullName);
    if (!getPackages || !getPath ||
        getPackages(Family, &count, NULL, &length, NULL) != ERROR_INSUFFICIENT_BUFFER)
        return NULL;

    names = PhAllocate(count * sizeof(PWSTR));
    buffer = PhAllocate(length * sizeof(WCHAR));

    if (getPackages(Family, &count, names, &length, buffer) == ERROR_SUCCESS)
    {
        UINT32 i;

        for (i = 0; i < count && !result; i++)
        {
            UINT32 size = 0;
            PWSTR directory;

            if (getPath(names[i], &size, NULL) != ERROR_INSUFFICIENT_BUFFER)
                continue;

            directory = PhAllocate(size * sizeof(WCHAR));
            if (getPath(names[i], &size, directory) == ERROR_SUCCESS)
                result = EtpFindTaskExecutable(directory, Task);
            PhFree(directory);
        }
    }

    PhFree(buffer);
    PhFree(names);
    return result;
}

static VOID EtpEnumStoreTasks(VOID)
{
    HKEY root;
    ULONG i;

    if (RegOpenKeyExW(HKEY_CURRENT_USER, ET_APP_DATA_KEY, 0, KEY_ENUMERATE_SUB_KEYS, &root) != ERROR_SUCCESS)
        return;

    for (i = 0; ; i++)
    {
        WCHAR family[256];
        ULONG length = RTL_NUMBER_OF(family);
        HKEY package;
        ULONG j;

        if (RegEnumKeyExW(root, i, family, &length, NULL, NULL, NULL, NULL) != ERROR_SUCCESS)
            break;
        if (RegOpenKeyExW(root, family, 0, KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE, &package) != ERROR_SUCCESS)
            continue;

        for (j = 0; ; j++)
        {
            WCHAR task[256];
            ULONG state;
            ULONG size = sizeof(state);
            PPH_STRING key;
            PPH_STRING path;
            PPH_STRING command;

            length = RTL_NUMBER_OF(task);
            if (RegEnumKeyExW(package, j, task, &length, NULL, NULL, NULL, NULL) != ERROR_SUCCESS)
                break;
            if (RegGetValueW(package, task, L"State", RRF_RT_REG_DWORD, NULL, &state, &size) != ERROR_SUCCESS ||
                state < 1 || state > 4)
                continue;

            key = PhFormatString(ET_APP_DATA_KEY L"\\%s\\%s", family, task);
            path = EtpResolveStoreTask(family, task);
            command = path ? PhReferenceObject(path) : PhFormatString(L"%s\\%s", family, task);
            EtpAddStartupItem(task, command->Buffer, path, PhTranslate(L"Store App"), HKEY_CURRENT_USER, key->Buffer, L"State", state);
            PhDereferenceObject(command);
            PhClearReference((PVOID*)&path);
            PhDereferenceObject(key);
        }

        RegCloseKey(package);
    }
    RegCloseKey(root);
}

static LSTATUS EtpSetStartupEnabled(
    _In_ PET_STARTUP_ITEM Item,
    _In_ BOOLEAN Enabled
    )
{
    HKEY key;
    LSTATUS status;

    if (Item->StoreApp)
    {
        ULONG state = Enabled ? 2 : 1;

        // アンインストールされたパッケージのキーを再作成しない。
        status = RegOpenKeyExW(Item->Root, Item->StateKey->Buffer, 0, KEY_SET_VALUE, &key);
        if (status == ERROR_SUCCESS)
        {
            status = RegSetValueExW(key, L"State", 0, REG_DWORD, (PBYTE)&state, sizeof(state));
            RegCloseKey(key);
        }
    }
    else
    {
        BYTE data[12] = { 0 };

        data[0] = Enabled ? 0x02 : 0x03;
        if (!Enabled)
        {
            FILETIME time;

            GetSystemTimeAsFileTime(&time);
            memcpy(data + 4, &time, sizeof(time));
        }

        status = RegCreateKeyExW(Item->Root, Item->StateKey->Buffer, 0, NULL, 0,
            KEY_SET_VALUE | KEY_WOW64_64KEY, NULL, &key, NULL);
        if (status == ERROR_SUCCESS)
        {
            status = RegSetValueExW(key, Item->ValueName->Buffer, 0, REG_BINARY, data, sizeof(data));
            RegCloseKey(key);
        }
    }

    return status;
}

static PCWSTR EtpStartupColumnText(
    _In_ PET_STARTUP_ITEM Item,
    _In_ LONG Column
    )
{
    switch (Column)
    {
    case 1: return Item->Publisher->Buffer;
    case 2: return Item->Enabled ? PhTranslate(L"Enabled") : PhTranslate(L"Disabled");
    case 3: return Item->Type;
    case 4: return Item->Command->Buffer;
    default: return Item->Name->Buffer;
    }
}

static VOID EtpStartupButtons(VOID)
{
    PET_STARTUP_ITEM item = PhGetSelectedListViewItemParam(EtpStartupList);
    BOOLEAN hasPath = item && item->Path->Length;

    EnableWindow(GetDlgItem(EtpStartupWindow, IDC_STARTUP_ENABLE), item && !item->Enabled);
    EnableWindow(GetDlgItem(EtpStartupWindow, IDC_STARTUP_DISABLE), item && item->Enabled);
    EnableWindow(GetDlgItem(EtpStartupWindow, IDC_STARTUP_LOCATION), hasPath);
    EnableWindow(GetDlgItem(EtpStartupWindow, IDC_STARTUP_PROPERTIES), hasPath);
}

static VOID EtpDisplayStartupItems(VOID)
{
    PET_STARTUP_ITEM selected = PhGetSelectedListViewItemParam(EtpStartupList);
    BOOLEAN search = EtpStartupToolStatus && EtpStartupToolStatus->GetSearchMatchHandle();
    ULONG i;

    EtpStartupUpdating = TRUE;
    ExtendedListView_SetRedraw(EtpStartupList, FALSE);
    ListView_DeleteAllItems(EtpStartupList);
    for (i = 0; i < EtpStartupItems->Count; i++)
    {
        PET_STARTUP_ITEM item = EtpStartupItems->Items[i];
        LONG index;
        LONG column;

        if (search && !EtpStartupToolStatus->WordMatch(&item->Name->sr) &&
            !EtpStartupToolStatus->WordMatch(&item->Publisher->sr) &&
            !EtpStartupToolStatus->WordMatch(&item->Path->sr) &&
            !EtpStartupToolStatus->WordMatch(&item->Command->sr))
            continue;

        index = PhAddListViewItem(EtpStartupList, MAXINT, item->Name->Buffer, item);
        if (item->ImageIndex < 0)
            item->ImageIndex = EtGetApplicationImageIndex(EtpStartupList, item->Path);
        PhSetListViewItemImageIndex(EtpStartupList, index, item->ImageIndex);
        for (column = 1; column < 5; column++)
            PhSetListViewSubItem(EtpStartupList, index, column, EtpStartupColumnText(item, column));

        if (item == selected)
        {
            ListView_SetItemState(EtpStartupList, index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        }
    }

    ExtendedListView_SortItems(EtpStartupList);
    if (selected)
    {
        LONG index = PhFindListViewItemByFlags(EtpStartupList, INT_ERROR, LVNI_SELECTED);

        if (index != INT_ERROR)
            ListView_EnsureVisible(EtpStartupList, index, FALSE);
    }
    ExtendedListView_SetRedraw(EtpStartupList, TRUE);
    EtpStartupUpdating = FALSE;
    EtpStartupButtons();
}

static VOID EtpRefreshStartup(VOID)
{
    static const WCHAR run[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

    if (EtpStartupUpdating)
        return;

    EtpStartupUpdating = TRUE;
    ListView_DeleteAllItems(EtpStartupList);
    EtpClearStartupItems();

    EtpEnumRunKey(HKEY_CURRENT_USER, run, ET_APPROVED_KEY L"Run", L"HKCU Run");
    EtpEnumRunKey(HKEY_LOCAL_MACHINE, run, ET_APPROVED_KEY L"Run", L"HKLM Run");
    EtpEnumRunKey(HKEY_LOCAL_MACHINE, L"Software\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Run",
        ET_APPROVED_KEY L"Run32", L"HKLM Run32");
    EtpEnumStartupFolder(&FOLDERID_Startup, HKEY_CURRENT_USER);
    EtpEnumStartupFolder(&FOLDERID_CommonStartup, HKEY_LOCAL_MACHINE);
    EtpEnumStoreTasks();
    EtpDisplayStartupItems();
}

static VOID EtpStartupAction(
    _In_ ULONG Command
    )
{
    PET_STARTUP_ITEM item;

    if (EtpStartupUpdating)
        return;
    if (Command == IDC_STARTUP_REFRESH)
    {
        EtpRefreshStartup();
        return;
    }

    if (!(item = PhGetSelectedListViewItemParam(EtpStartupList)))
        return;

    switch (Command)
    {
    case IDC_STARTUP_ENABLE:
    case IDC_STARTUP_DISABLE:
        {
            BOOLEAN enabled = Command == IDC_STARTUP_ENABLE;
            LSTATUS status;

            if (item->Enabled == enabled)
                break;

            status = EtpSetStartupEnabled(item, enabled);
            if (status == ERROR_SUCCESS)
            {
                item->Enabled = enabled;
                EtpDisplayStartupItems();
            }
            else if (status == ERROR_ACCESS_DENIED && item->Root == HKEY_LOCAL_MACHINE)
            {
                PhShowError(EtpStartupWindow, L"%s", PhTranslate(L"Administrator privileges are required."));
            }
            else
            {
                PhShowStatus(EtpStartupWindow, PhTranslate(L"Unable to change startup status."), 0, status);
            }
        }
        break;
    case IDC_STARTUP_LOCATION:
        if (item->Path->Length)
            PhShellExploreFile(EtpStartupWindow, item->Path->Buffer);
        break;
    case IDC_STARTUP_PROPERTIES:
        if (item->Path->Length)
            PhShellProperties(EtpStartupWindow, item->Path->Buffer);
        break;
    }
}

static VOID EtpStartupMenu(
    _In_ LPARAM Position
    )
{
    static const ULONG buttons[] =
    {
        IDC_STARTUP_ENABLE,
        IDC_STARTUP_DISABLE,
        IDC_STARTUP_LOCATION,
        IDC_STARTUP_PROPERTIES,
        IDC_STARTUP_REFRESH
    };
    POINT point = { GET_X_LPARAM(Position), GET_Y_LPARAM(Position) };
    PPH_EMENU menu = PhCreateEMenu();
    PPH_EMENU_ITEM item;
    ULONG i;

    if (point.x == -1 && point.y == -1)
        PhGetListViewContextMenuPoint(EtpStartupList, &point);

    for (i = 0; i < RTL_NUMBER_OF(buttons); i++)
    {
        HWND button = GetDlgItem(EtpStartupWindow, buttons[i]);
        PPH_STRING text = PhGetWindowText(button);
        ULONG flags = IsWindowEnabled(button) ? 0 : PH_EMENU_DISABLED;

        PhInsertEMenuItem(menu, PhCreateEMenuItem(flags | PH_EMENU_TEXT_OWNED, buttons[i],
            PhDuplicateStringZ(text->Buffer), NULL, NULL), ULONG_MAX);
        PhDereferenceObject(text);
    }

    item = PhShowEMenu(menu, EtpStartupWindow, PH_EMENU_SHOW_LEFTRIGHT, PH_ALIGN_LEFT | PH_ALIGN_TOP, point.x, point.y);
    if (item)
        EtpStartupAction(item->Id);
    PhDestroyEMenu(menu);
}

static BOOLEAN NTAPI EtpStartupMessageFilter(
    _In_ PMSG Message,
    _In_ PVOID Context
    )
{
    if (EtpStartupSelected && Message->message == WM_KEYDOWN && Message->wParam == VK_F5 &&
        (Message->hwnd == (HWND)Context || IsChild((HWND)Context, Message->hwnd)))
    {
        if (!(Message->lParam & (1L << 30)))
            EtpRefreshStartup();
        return TRUE;
    }

    return FALSE;
}

static VOID NTAPI EtpStartupSearchChanged(
    _In_opt_ PVOID Parameter,
    _In_opt_ PVOID Context
    )
{
    if (EtpStartupSelected && !EtpStartupUpdating)
        EtpDisplayStartupItems();
}

static VOID NTAPI EtpActivateStartupTab(
    _In_ BOOLEAN Select
    )
{
    if (!EtpStartupList)
        return;

    SetFocus(EtpStartupList);
    if (Select && ListView_GetItemCount(EtpStartupList))
    {
        ListView_SetItemState(EtpStartupList, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(EtpStartupList, 0, FALSE);
    }
}

static INT_PTR CALLBACK EtpStartupDialogProc(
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
            ULONG id;

            EtpStartupWindow = WindowHandle;
            EtpStartupList = GetDlgItem(WindowHandle, IDC_STARTUP_LIST);
            EtpStartupItems = PhCreateList(32);
            PhInitializeLayoutManager(&EtpStartupLayout, WindowHandle);
            PhAddLayoutItem(&EtpStartupLayout, EtpStartupList, NULL, PH_ANCHOR_ALL);

            for (id = IDC_STARTUP_ENABLE; id <= IDC_STARTUP_REFRESH; id++)
                PhAddLayoutItem(&EtpStartupLayout, GetDlgItem(WindowHandle, id), NULL, PH_ANCHOR_LEFT | PH_ANCHOR_TOP);

            PhSetListViewStyle(EtpStartupList, TRUE, TRUE);
            PhSetControlTheme(EtpStartupList, L"explorer");
            ListView_SetImageList(EtpStartupList, PhGetProcessSmallImageList(), LVSIL_SMALL);
            PhAddListViewColumn(EtpStartupList, 0, 0, 0, LVCFMT_LEFT, 205, L"Name");
            PhAddListViewColumn(EtpStartupList, 1, 1, 1, LVCFMT_LEFT, 180, L"Publisher");
            PhAddListViewColumn(EtpStartupList, 2, 2, 2, LVCFMT_LEFT, 95, L"Status");
            PhAddListViewColumn(EtpStartupList, 3, 3, 3, LVCFMT_LEFT, 145, L"Type");
            PhAddListViewColumn(EtpStartupList, 4, 4, 4, LVCFMT_LEFT, 500, L"Command");
            PhSetExtendedListView(EtpStartupList);
            PhInitializeWindowTheme(WindowHandle, !!PhGetIntegerSetting(SETTING_ENABLE_THEME_SUPPORT));

            if (EtpStartupToolStatus)
                PhRegisterCallback(EtpStartupToolStatus->SearchChangedEvent, EtpStartupSearchChanged, NULL, &EtpStartupSearchRegistration);

            // メインウィンドウの F5 アクセラレータより先に処理する。
            EtpStartupFilter = PhRegisterMessageLoopFilter(EtpStartupMessageFilter, GetParent(WindowHandle));
        }
        return TRUE;
    case WM_DESTROY:
        EtpStartupSelected = FALSE;
        if (EtpStartupFilter)
            PhUnregisterMessageLoopFilter(EtpStartupFilter);
        if (EtpStartupToolStatus)
            PhUnregisterCallback(EtpStartupToolStatus->SearchChangedEvent, &EtpStartupSearchRegistration);
        EtpStartupUpdating = TRUE;
        ListView_DeleteAllItems(EtpStartupList);
        EtpClearStartupItems();
        PhClearReference((PVOID*)&EtpStartupItems);
        PhDeleteLayoutManager(&EtpStartupLayout);
        EtpStartupWindow = NULL;
        EtpStartupList = NULL;
        break;
    case WM_SIZE:
        if (EtpStartupLayout.List)
            PhLayoutManagerLayout(&EtpStartupLayout);
        break;
    case WM_SETFOCUS:
        SetFocus(EtpStartupList);
        break;
    case WM_COMMAND:
        EtpStartupAction(LOWORD(wParam));
        break;
    case WM_NOTIFY:
        {
            LPNMLISTVIEW change = (LPNMLISTVIEW)lParam;

            if (change->hdr.hwndFrom != EtpStartupList || EtpStartupUpdating)
                break;

            switch (change->hdr.code)
            {
            case LVN_ITEMCHANGED:
                if (change->uChanged & LVIF_STATE)
                    EtpStartupButtons();
                break;
            case NM_DBLCLK:
                EtpStartupAction(IDC_STARTUP_PROPERTIES);
                break;
            }
        }
        break;
    case WM_CONTEXTMENU:
        if ((HWND)wParam == EtpStartupList)
            EtpStartupMenu(lParam);
        break;
    case WM_CTLCOLORBTN:
        return HANDLE_WM_CTLCOLORBTN(WindowHandle, wParam, lParam, PhWindowThemeControlColor);
    case WM_CTLCOLORDLG:
        return HANDLE_WM_CTLCOLORDLG(WindowHandle, wParam, lParam, PhWindowThemeControlColor);
    case WM_CTLCOLORSTATIC:
        return HANDLE_WM_CTLCOLORSTATIC(WindowHandle, wParam, lParam, PhWindowThemeControlColor);
    }

    return FALSE;
}

static BOOLEAN NTAPI EtpStartupPageCallback(
    _In_ PPH_MAIN_TAB_PAGE Page,
    _In_ PH_MAIN_TAB_PAGE_MESSAGE Message,
    _In_opt_ PVOID Parameter1,
    _In_opt_ PVOID Parameter2
    )
{
    switch (Message)
    {
    case MainTabPageCreateWindow:
        *(HWND*)Parameter1 = PhCreateDialog(PluginInstance->DllBase, MAKEINTRESOURCE(IDD_STARTUP_APPS), Parameter2, EtpStartupDialogProc, NULL);
        return EtpStartupWindow != NULL;
    case MainTabPageSelected:
        EtpStartupSelected = !!Parameter1;
        if (EtpStartupSelected && EtpStartupWindow)
            EtpRefreshStartup();
        break;
    case MainTabPageFontChanged:
        if (EtpStartupWindow)
            SetWindowFont(EtpStartupList, (HFONT)Parameter1, TRUE);
        break;
    case MainTabPageDpiChanged:
        if (EtpStartupWindow)
        {
            ULONG i;

            PhLayoutManagerUpdate(&EtpStartupLayout, PhGetWindowDpi(EtpStartupWindow));
            PhLayoutManagerLayout(&EtpStartupLayout);
            ListView_SetImageList(EtpStartupList, PhGetProcessSmallImageList(), LVSIL_SMALL);
            for (i = 0; i < EtpStartupItems->Count; i++)
                ((PET_STARTUP_ITEM)EtpStartupItems->Items[i])->ImageIndex = -1;
            EtpDisplayStartupItems();
        }
        break;
    }
    return FALSE;
}

VOID EtInitializeStartupTab(VOID)
{
    static const PH_STRINGREF name = PH_STRINGREF_INIT(PH_UI_TEXT(L"Startup"));
    static const PH_STRINGREF banner = PH_STRINGREF_INIT(PH_UI_TEXT(L"Search Startup"));
    PH_MAIN_TAB_PAGE page = { 0 };
    PPH_MAIN_TAB_PAGE tab;

    page.Name = name;
    page.Callback = EtpStartupPageCallback;
    tab = PhPluginCreateTabPage(&page);
    EtpStartupToolStatus = PhGetPluginInterfaceZ(TOOLSTATUS_INTERFACE_NAME, TOOLSTATUS_INTERFACE_VERSION);

    if (tab && EtpStartupToolStatus)
    {
        PTOOLSTATUS_TAB_INFO info = EtpStartupToolStatus->RegisterTabInfo(tab->Index, &banner);

        if (info)
        {
            info->ActivateContent = EtpActivateStartupTab;
            info->GetTreeNewHandle = EtGetListTabTreeNewHandle;
        }
    }
}
