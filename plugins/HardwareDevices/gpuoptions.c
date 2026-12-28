/*
 * Copyright (c) 2022 Winsider Seminars & Solutions, Inc.  All rights reserved.
 *
 * This file is part of System Informer.
 *
 * Authors:
 *
 *     dmex    2021-2026
 *
 */

#include "devices.h"
#include <devguid.h>
#include <cfgmgr32.h>
#include <ntddvdeo.h>

typedef struct _GPU_ENUM_ENTRY
{
    ULONG PhysicalAdapterIndex;
    ULONG DeviceIndex;

    union
    {
        BOOLEAN Flags;
        struct
        {
            BOOLEAN DevicePresent : 1;
            BOOLEAN SoftwareDevice : 1;
            BOOLEAN NpuDevice : 1;
            BOOLEAN Spare : 5;
        };
    };

    PPH_STRING DevicePath;
    PPH_STRING DeviceName;
    LUID AdapterLuid;
} GPU_ENUM_ENTRY, *PGPU_ENUM_ENTRY;

static int __cdecl GraphicsDeviceEntryCompareFunction(
    _In_ const void *elem1,
    _In_ const void *elem2
    )
{
    PGPU_ENUM_ENTRY entry1 = *(PGPU_ENUM_ENTRY*)elem1;
    PGPU_ENUM_ENTRY entry2 = *(PGPU_ENUM_ENTRY*)elem2;

    if (entry1->PhysicalAdapterIndex != entry2->PhysicalAdapterIndex)
        return uint64cmp(entry1->PhysicalAdapterIndex, entry2->PhysicalAdapterIndex);

    return uint64cmp(entry1->DeviceIndex, entry2->DeviceIndex);
}

VOID GraphicsDevicesSaveList(
    VOID
    )
{
    PH_STRING_BUILDER stringBuilder;
    PPH_STRING settingsString;

    PhInitializeStringBuilder(&stringBuilder, 260);

    PhAcquireQueuedLockShared(&GraphicsDevicesListLock);

    for (ULONG i = 0; i < GraphicsDevicesList->Count; i++)
    {
        PDV_GPU_ENTRY entry = PhReferenceObjectUnsafe(GraphicsDevicesList->Items[i]);

        if (!entry)
            continue;

        if (entry->UserReference)
        {
            // %s,
            PhAppendStringBuilder(&stringBuilder, &entry->Id.DevicePath->sr);
            PhAppendCharStringBuilder(&stringBuilder, L',');
        }

        PhDereferenceObjectDeferDelete(entry);
    }

    PhReleaseQueuedLockShared(&GraphicsDevicesListLock);

    if (stringBuilder.String->Length != 0)
        PhRemoveEndStringBuilder(&stringBuilder, 1);

    settingsString = PhFinalStringBuilderString(&stringBuilder);
    PhSetStringSetting2(SETTING_NAME_GRAPHICS_LIST, &settingsString->sr);
    PhDereferenceObject(settingsString);

    // 手動で全項目を外した場合も、次回起動時に自動登録しない。
    PhSetIntegerSetting(SETTING_NAME_GRAPHICS_LIST_INITIALIZED, 1);
}

BOOLEAN FindGraphicsDeviceEntry(
    _In_ PDV_GPU_ID Id,
    _In_ BOOLEAN RemoveUserReference
    )
{
    BOOLEAN found = FALSE;

    PhAcquireQueuedLockShared(&GraphicsDevicesListLock);

    for (ULONG i = 0; i < GraphicsDevicesList->Count; i++)
    {
        PDV_GPU_ENTRY currentEntry = PhReferenceObjectUnsafe(GraphicsDevicesList->Items[i]);

        if (!currentEntry)
            continue;

        found = EquivalentGraphicsDeviceId(&currentEntry->Id, Id);

        if (found)
        {
            if (RemoveUserReference)
            {
                if (currentEntry->UserReference)
                {
                    PhDereferenceObjectDeferDelete(currentEntry);
                    currentEntry->UserReference = FALSE;
                }
            }

            PhDereferenceObjectDeferDelete(currentEntry);

            break;
        }
        else
        {
            PhDereferenceObjectDeferDelete(currentEntry);
        }
    }

    PhReleaseQueuedLockShared(&GraphicsDevicesListLock);

    return found;
}

VOID AddGraphicsDeviceToListView(
    _In_ PDV_GPU_OPTIONS_CONTEXT Context,
    _In_ BOOLEAN DevicePresent,
    _In_ PPH_STRING DevicePath,
    _In_ PPH_STRING DeviceName
    )
{
    DV_GPU_ID deviceId;
    LONG lvItemIndex;
    BOOLEAN found = FALSE;
    PDV_GPU_ID newId = NULL;

    InitializeGraphicsDeviceId(&deviceId, DevicePath);

    for (ULONG i = 0; i < GraphicsDevicesList->Count; i++)
    {
        PDV_GPU_ENTRY entry = PhReferenceObjectUnsafe(GraphicsDevicesList->Items[i]);

        if (!entry)
            continue;

        if (EquivalentGraphicsDeviceId(&entry->Id, &deviceId))
        {
            newId = PhAllocate(sizeof(DV_GPU_ID));
            CopyGraphicsDeviceId(newId, &entry->Id);

            if (entry->UserReference)
                found = TRUE;
        }

        PhDereferenceObjectDeferDelete(entry);

        if (newId)
            break;
    }

    if (!newId)
    {
        newId = PhAllocate(sizeof(DV_GPU_ID));
        CopyGraphicsDeviceId(newId, &deviceId);
    }

    lvItemIndex = PhAddListViewGroupItem(
        Context->ListViewHandle,
        DevicePresent ? 0 : 1,
        MAXINT,
        PhGetString(DeviceName),
        newId
        );

    if (lvItemIndex == INT_ERROR)
    {
        DeleteGraphicsDeviceId(newId);
        PhFree(newId);
    }
    else if (found)
        ListView_SetCheckState(Context->ListViewHandle, lvItemIndex, TRUE);

    DeleteGraphicsDeviceId(&deviceId);
}

VOID FreeListViewGraphicsDeviceEntries(
    _In_ PDV_GPU_OPTIONS_CONTEXT Context
    )
{
    LONG index = INT_ERROR;

    while ((index = PhFindListViewItemByFlags(
        Context->ListViewHandle,
        index,
        LVNI_ALL
        )) != INT_ERROR)
    {
        PDV_GPU_ID param;

        if (PhGetListViewItemParam(Context->ListViewHandle, index, &param))
        {
            DeleteGraphicsDeviceId(param);
            PhFree(param);
        }
    }
}

BOOLEAN GraphicsDeviceIsSoftwareDevice(
    _In_ D3DKMT_HANDLE AdapterHandle
    )
{
    D3DKMT_ADAPTERTYPE adapterType;

    memset(&adapterType, 0, sizeof(D3DKMT_ADAPTERTYPE));

    if (NT_SUCCESS(GraphicsQueryAdapterInformation(
        AdapterHandle,
        KMTQAITYPE_ADAPTERTYPE,
        &adapterType,
        sizeof(D3DKMT_ADAPTERTYPE)
        )))
    {
        if (adapterType.SoftwareDevice) // adapterType.HybridIntegrated
        {
            return TRUE;
        }
    }

    return FALSE;
}

PPH_STRING GraphicsDeviceQueryInterfaceName(
    _In_ PWSTR DeviceInterface
    )
{
    PPH_STRING deviceName;

    if (deviceName = GraphicsQueryAdapterName(DeviceInterface))
        return deviceName;

    return PhCreateString(L"Unknown device");
}

static VOID GraphicsFreeDeviceList(
    _In_ PPH_LIST DeviceList
    )
{
    for (ULONG i = 0; i < DeviceList->Count; i++)
    {
        PGPU_ENUM_ENTRY entry = DeviceList->Items[i];

        PhClearReference(&entry->DeviceName);
        PhDereferenceObject(entry->DevicePath);
        PhFree(entry);
    }

    PhDereferenceObject(DeviceList);
}

static PPH_LIST GraphicsEnumerateDevices(
    _In_ BOOLEAN DefaultsOnly
    )
{
    PPH_LIST deviceList;
    ULONG deviceCount = 0;
    const DEV_OBJECT* deviceObjects = NULL;

    const DEVPROPCOMPKEY deviceProperties[] =
    {
        { DEVPKEY_Device_InstanceId, DEVPROP_STORE_SYSTEM, NULL },
    };
    const DEVPROPCOMPKEY requestedProperties[] =
    {
        { DEVPKEY_Gpu_PhysicalAdapterIndex, DEVPROP_STORE_SYSTEM, NULL },
        { DEVPKEY_NAME, DEVPROP_STORE_SYSTEM, NULL },
    };

    const DEVPROP_FILTER_EXPRESSION deviceFilter[] =
    {
        {DEVPROP_OPERATOR_OR_OPEN, {0}},
        {DEVPROP_OPERATOR_EQUALS,{{DEVPKEY_DeviceInterface_ClassGuid, DEVPROP_STORE_SYSTEM, NULL}, DEVPROP_TYPE_GUID, sizeof(GUID), (PVOID)&GUID_DISPLAY_DEVICE_ARRIVAL}},
        {DEVPROP_OPERATOR_EQUALS,{{DEVPKEY_DeviceInterface_ClassGuid, DEVPROP_STORE_SYSTEM, NULL}, DEVPROP_TYPE_GUID, sizeof(GUID), (PVOID)&GUID_COMPUTE_DEVICE_ARRIVAL}},
        {DEVPROP_OPERATOR_OR_CLOSE, {0}}
    };

    if (HR_FAILED(PhDevGetObjects(
        DevObjectTypeDeviceInterface,
        DevQueryFlagNone,
        RTL_NUMBER_OF(deviceProperties),
        deviceProperties,
        RTL_NUMBER_OF(deviceFilter),
        deviceFilter,
        &deviceCount,
        &deviceObjects
        )) || !deviceObjects)
    {
        return NULL;
    }

    deviceList = PhCreateList(deviceCount);

    for (ULONG i = 0; i < deviceCount; i++)
    {
        const DEV_OBJECT* device = &deviceObjects[i];
        D3DKMT_HANDLE adapterHandle;
        PGPU_ENUM_ENTRY entry;
        ULONG propertyCount;
        const DEVPROPERTY* propertyList;

        if (!device->pszObjectId || !device->pszObjectId[0])
            continue;

        entry = PhAllocateZero(sizeof(GPU_ENUM_ENTRY));
        entry->PhysicalAdapterIndex = ULONG_MAX;
        entry->DeviceIndex = i;

        if (NT_SUCCESS(GraphicsOpenAdapterFromDeviceName(&adapterHandle, &entry->AdapterLuid, device->pszObjectId)))
        {
            GX_ADAPTER_ATTRIBUTES adapterAttributes;

            entry->DevicePresent = TRUE;
            entry->SoftwareDevice = GraphicsDeviceIsSoftwareDevice(adapterHandle);

            if (NT_SUCCESS(GraphicsQueryAdapterAttributes(adapterHandle, &adapterAttributes)))
                entry->NpuDevice = !!adapterAttributes.TypeNpu;

            GraphicsCloseAdapterHandle(adapterHandle);
        }

        if (DefaultsOnly && (!entry->DevicePresent || entry->SoftwareDevice || entry->NpuDevice))
        {
            PhFree(entry);
            continue;
        }

        // 表示用と計算用の両インターフェイスを持つアダプターを、開いた際の LUID でまとめる。
        if (entry->DevicePresent)
        {
            BOOLEAN duplicate = FALSE;

            for (ULONG j = 0; j < deviceList->Count; j++)
            {
                PGPU_ENUM_ENTRY currentEntry = deviceList->Items[j];

                if (currentEntry->DevicePresent && RtlIsEqualLuid(&currentEntry->AdapterLuid, &entry->AdapterLuid))
                {
                    duplicate = TRUE;
                    break;
                }
            }

            if (duplicate)
            {
                PhFree(entry);
                continue;
            }
        }

        entry->DevicePath = PhCreateString(device->pszObjectId);

        // KMTQAITYPE_PHYSICALADAPTERDEVICEIDS の番号は入力値なので、デバイスのプロパティを使う。
        if (device->cPropertyCount && device->pProperties && device->pProperties[0].Type == DEVPROP_TYPE_STRING &&
            device->pProperties[0].Buffer && device->pProperties[0].BufferSize >= sizeof(WCHAR) &&
            HR_SUCCESS(PhDevGetObjectProperties(
                DevObjectTypeDevice,
                device->pProperties[0].Buffer,
                DevQueryFlagNone,
                DefaultsOnly ? 1UL : (ULONG)RTL_NUMBER_OF(requestedProperties),
                requestedProperties,
                &propertyCount,
                &propertyList
                )) && propertyList)
        {
            const DEVPROPERTY* property;

            property = PhDevFindProperty(&DEVPKEY_Gpu_PhysicalAdapterIndex, DEVPROP_STORE_SYSTEM, propertyCount, propertyList);
            if (property && property->Type == DEVPROP_TYPE_UINT32 && property->Buffer && property->BufferSize >= sizeof(ULONG))
                entry->PhysicalAdapterIndex = *(PULONG)property->Buffer;

            if (!DefaultsOnly)
            {
                property = PhDevFindProperty(&DEVPKEY_NAME, DEVPROP_STORE_SYSTEM, propertyCount, propertyList);
                if (property && property->Buffer && property->BufferSize >= sizeof(WCHAR) &&
                    (property->Type == DEVPROP_TYPE_STRING || property->Type == DEVPROP_TYPE_STRING_INDIRECT))
                {
                    PH_STRINGREF string;

                    string.Buffer = property->Buffer;
                    string.Length = property->BufferSize - sizeof(WCHAR);
                    entry->DeviceName = PhLoadIndirectString(&string);
                }
            }

            PhDevFreeObjectProperties(propertyCount, propertyList);
        }

        if (!DefaultsOnly)
        {
            if (PhIsNullOrEmptyString(entry->DeviceName))
                PhSwapReference(&entry->DeviceName, entry->DevicePath);

            if (entry->PhysicalAdapterIndex != ULONG_MAX)
            {
                PhMoveReference(&entry->DeviceName, PhFormatString(
                    L"%s%lu [%s]",
                    entry->NpuDevice ? PhTranslate(L"NPU ") : PhTranslate(L"GPU "),
                    entry->PhysicalAdapterIndex,
                    PhGetString(entry->DeviceName)
                    ));
            }
        }

        PhAddItemList(deviceList, entry);
    }

    PhDevFreeObjects(deviceCount, deviceObjects);
    qsort(deviceList->Items, deviceList->Count, sizeof(PVOID), GraphicsDeviceEntryCompareFunction);
    return deviceList;
}

VOID GraphicsDevicesLoadList(
    VOID
    )
{
    PPH_STRING settingsString;
    PH_STRINGREF remaining;

    settingsString = PhGetStringSetting(SETTING_NAME_GRAPHICS_LIST);

    if (!PhIsNullOrEmptyString(settingsString))
    {
        remaining = PhGetStringRef(settingsString);

        while (remaining.Length != 0)
        {
            PH_STRINGREF part;
            DV_GPU_ID id;
            PDV_GPU_ENTRY entry;

            PhSplitStringRefAtChar(&remaining, L',', &part, &remaining);

            id.DevicePath = PhCreateString2(&part);
            entry = CreateGraphicsDeviceEntry(&id);
            DeleteGraphicsDeviceId(&id);

            entry->UserReference = TRUE;
        }
    }
    else if (PhGetIntegerSetting(SETTING_NAME_GRAPHICS_LIST_INITIALIZED) == 0)
    {
        PPH_LIST deviceList = GraphicsEnumerateDevices(TRUE);

        // 列挙自体に失敗した場合は次回の起動時に再試行する。
        if (deviceList)
        {
            for (ULONG i = 0; i < deviceList->Count; i++)
            {
                PGPU_ENUM_ENTRY device = deviceList->Items[i];
                DV_GPU_ID id = { device->DevicePath };
                PDV_GPU_ENTRY entry = CreateGraphicsDeviceEntry(&id);

                entry->UserReference = TRUE;
                entry->DevicePresent = TRUE;
            }

            GraphicsFreeDeviceList(deviceList);
            GraphicsDevicesSaveList();
        }
    }

    PhClearReference(&settingsString);
}

VOID FindGraphicsDevices(
    _In_ PDV_GPU_OPTIONS_CONTEXT Context
    )
{
    PPH_LIST deviceList = GraphicsEnumerateDevices(FALSE);

    if (!deviceList)
        return;

    PhAcquireQueuedLockShared(&GraphicsDevicesListLock);
    for (ULONG i = 0; i < deviceList->Count; i++)
    {
        PGPU_ENUM_ENTRY entry = deviceList->Items[i];

        if (Context->UseAlternateMethod || (entry->DevicePresent && !entry->SoftwareDevice))
        {
            AddGraphicsDeviceToListView(
                Context,
                entry->DevicePresent,
                entry->DevicePath,
                entry->DeviceName
                );
        }
    }
    PhReleaseQueuedLockShared(&GraphicsDevicesListLock);
    GraphicsFreeDeviceList(deviceList);

    // HACK: Show all unknown devices.
    PhAcquireQueuedLockShared(&GraphicsDevicesListLock);
    for (ULONG i = 0; i < GraphicsDevicesList->Count; i++)
    {
        LONG index = INT_ERROR;
        BOOLEAN found = FALSE;
        PDV_GPU_ENTRY entry = PhReferenceObjectUnsafe(GraphicsDevicesList->Items[i]);

        if (!entry)
            continue;

        while ((index = PhFindListViewItemByFlags(
            Context->ListViewHandle,
            index,
            LVNI_ALL
            )) != INT_ERROR)
        {
            PDV_GPU_ID param;

            if (PhGetListViewItemParam(Context->ListViewHandle, index, &param))
            {
                if (EquivalentGraphicsDeviceId(param, &entry->Id))
                {
                    found = TRUE;
                }
            }
        }

        if (!found)
        {
            PPH_STRING description;

            if (description = GraphicsDeviceQueryInterfaceName(PhGetString(entry->Id.DevicePath)))
            {
                AddGraphicsDeviceToListView(
                    Context,
                    FALSE,
                    entry->Id.DevicePath,
                    description
                    );

                PhDereferenceObject(description);
            }
        }

        PhDereferenceObjectDeferDelete(entry);
    }
    PhReleaseQueuedLockShared(&GraphicsDevicesListLock);
}

PPH_STRING FindGraphicsDeviceInstance(
    _In_ PPH_STRING DevicePath
    )
{
    ULONG deviceCount = 0;
    PDEV_OBJECT deviceObjects = NULL;
    PPH_STRING deviceInstanceString = NULL;

    const DEVPROPCOMPKEY deviceProperties[] =
    {
        { DEVPKEY_Device_InstanceId, DEVPROP_STORE_SYSTEM, NULL },
    };

    const DEVPROP_FILTER_EXPRESSION deviceFilter[] =
    {
        {DEVPROP_OPERATOR_OR_OPEN, {0}},
        {DEVPROP_OPERATOR_EQUALS,{{DEVPKEY_DeviceInterface_ClassGuid, DEVPROP_STORE_SYSTEM, NULL}, DEVPROP_TYPE_GUID, sizeof(GUID), (PVOID)&GUID_DISPLAY_DEVICE_ARRIVAL}},
        {DEVPROP_OPERATOR_EQUALS,{{DEVPKEY_DeviceInterface_ClassGuid, DEVPROP_STORE_SYSTEM, NULL}, DEVPROP_TYPE_GUID, sizeof(GUID), (PVOID)&GUID_COMPUTE_DEVICE_ARRIVAL}},
        {DEVPROP_OPERATOR_OR_CLOSE, {0}}
    };

    if (HR_SUCCESS(PhDevGetObjects(
        DevObjectTypeDeviceInterface,
        DevQueryFlagNone,
        RTL_NUMBER_OF(deviceProperties),
        deviceProperties,
        RTL_NUMBER_OF(deviceFilter),
        deviceFilter,
        &deviceCount,
        &deviceObjects
        )))
    {
        for (ULONG i = 0; i < deviceCount; i++)
        {
            PDEV_OBJECT device = &deviceObjects[i];

            if (PhEqualStringZ(device->pszObjectId, PhGetString(DevicePath), TRUE))
            {
                PH_STRINGREF string;

                string.Buffer = device->pProperties[0].Buffer;
                string.Length = device->pProperties[0].BufferSize ? device->pProperties[0].BufferSize - sizeof(UNICODE_NULL) : 0;
                deviceInstanceString = PhCreateString2(&string);
                break;
            }
        }

        PhDevFreeObjects(deviceCount, deviceObjects);
    }
    else
    {
        ULONG deviceCount = 0;
        const DEV_OBJECT* deviceObjects = NULL;
        const DEVPROPCOMPKEY deviceProperties[] =
        {
            { DEVPKEY_Device_InstanceId, DEVPROP_STORE_SYSTEM, NULL },
        };
        const DEVPROP_FILTER_EXPRESSION deviceFilter[] =
        {
            { DEVPROP_OPERATOR_EQUALS, {{ DEVPKEY_DeviceInterface_ClassGuid, DEVPROP_STORE_SYSTEM, NULL }, DEVPROP_TYPE_GUID, sizeof(GUID), (PVOID)&GUID_DISPLAY_DEVICE_ARRIVAL } }
        };

        if (HR_FAILED(PhDevGetObjects(
            DevObjectTypeDeviceInterface,
            DevQueryFlagNone,
            RTL_NUMBER_OF(deviceProperties),
            deviceProperties,
            RTL_NUMBER_OF(deviceFilter),
            deviceFilter,
            &deviceCount,
            &deviceObjects
            )))
        {
            return NULL;
        }

        for (ULONG i = 0; i < deviceCount; i++)
        {
            const DEV_OBJECT* device;

            device = &deviceObjects[i];

            if (PhEqualStringZ(device->pszObjectId, DevicePath->Buffer, TRUE))
            {
                PH_STRINGREF string;

                string.Buffer = device->pProperties[0].Buffer;
                string.Length = device->pProperties[0].BufferSize ? device->pProperties[0].BufferSize - sizeof(UNICODE_NULL) : 0;
                deviceInstanceString = PhCreateString2(&string);
                break;
            }
        }

        PhDevFreeObjects(deviceCount, deviceObjects);
    }

    return deviceInstanceString;
}

VOID LoadGraphicsDeviceImages(
    _In_ PDV_GPU_OPTIONS_CONTEXT Context
    )
{
    HICON largeIcon;
    ULONG deviceInstallerClassPropertyCount = 0;
    const DEVPROPERTY* deviceInstallerClassProperties = NULL;
    const DEVPROPERTY* deviceIconPathProperty;
    PPH_STRING classGuidString;
    PPH_STRING deviceIconPath;
    PH_STRINGREF dllPartSr;
    PH_STRINGREF indexPartSr;
    ULONG64 index;
    LONG dpiValue;
    DEVPROPCOMPKEY requestedProperties[] =
    {
        { DEVPKEY_DeviceClass_IconPath, DEVPROP_STORE_SYSTEM, NULL },
    };

    classGuidString = PhFormatGuid(&GUID_DEVCLASS_PROCESSOR);

    if (!classGuidString)
        return;

    if (HR_FAILED(PhDevGetObjectProperties(
        DevObjectTypeDeviceInstallerClass,
        PhGetString(classGuidString),
        DevQueryFlagNone,
        RTL_NUMBER_OF(requestedProperties),
        requestedProperties,
        &deviceInstallerClassPropertyCount,
        &deviceInstallerClassProperties
        )))
    {
        PhDereferenceObject(classGuidString);
        return;
    }

    PhDereferenceObject(classGuidString);

    deviceIconPathProperty = PhDevFindProperty(
        &DEVPKEY_DeviceClass_IconPath,
        DEVPROP_STORE_SYSTEM,
        deviceInstallerClassPropertyCount,
        deviceInstallerClassProperties
        );

    if (
        !deviceIconPathProperty ||
        (deviceIconPathProperty->Type != DEVPROP_TYPE_STRING && deviceIconPathProperty->Type != DEVPROP_TYPE_STRING_LIST) ||
        !deviceIconPathProperty->Buffer || deviceIconPathProperty->BufferSize < sizeof(UNICODE_NULL)
        )
    {
        PhDevFreeObjectProperties(deviceInstallerClassPropertyCount, deviceInstallerClassProperties);
        return;
    }

    deviceIconPath = PhCreateStringEx((PWSTR)deviceIconPathProperty->Buffer, deviceIconPathProperty->BufferSize);
    PhTrimToNullTerminatorString(deviceIconPath);
    PhDevFreeObjectProperties(deviceInstallerClassPropertyCount, deviceInstallerClassProperties);

    PhSplitStringRefAtChar(&deviceIconPath->sr, L',', &dllPartSr, &indexPartSr);
    PhStringToInteger64(&indexPartSr, 10, &index);
    PhMoveReference(&deviceIconPath, PhExpandEnvironmentStrings(&dllPartSr));

    dpiValue = PhGetWindowDpi(Context->ListViewHandle);

    if (PhExtractIconEx(
        &deviceIconPath->sr,
        FALSE,
        (LONG)index,
        PhGetSystemMetrics(SM_CXICON, dpiValue),
        PhGetSystemMetrics(SM_CYICON, dpiValue),
        0,
        0,
        &largeIcon,
        NULL
        ))
    {
        HIMAGELIST imageList = PhImageListCreate(
            PhScaleToDisplay(24, dpiValue), // PhGetSystemMetrics(SM_CXSMICON, dpiValue)
            PhScaleToDisplay(24, dpiValue), // PhGetSystemMetrics(SM_CYSMICON, dpiValue)
            ILC_MASK | ILC_COLOR32,
            1,
            1
            );

        if (imageList)
        {
            PhImageListAddIcon(imageList, largeIcon);
            ListView_SetImageList(Context->ListViewHandle, imageList, LVSIL_SMALL);
        }

        DestroyIcon(largeIcon);
    }

    PhDereferenceObject(deviceIconPath);
}

INT_PTR CALLBACK GraphicsDeviceOptionsDlgProc(
    _In_ HWND WindowHandle,
    _In_ UINT WindowMessage,
    _In_ WPARAM wParam,
    _In_ LPARAM lParam
    )
{
    PDV_GPU_OPTIONS_CONTEXT context = NULL;

    if (WindowMessage == WM_INITDIALOG)
    {
        context = PhAllocateZero(sizeof(DV_GPU_OPTIONS_CONTEXT));
        PhSetDialogContext(WindowHandle, context);
    }
    else
    {
        context = PhGetDialogContext(WindowHandle);
    }

    if (context == NULL)
        return FALSE;

    switch (WindowMessage)
    {
    case WM_INITDIALOG:
        {
            context->ListViewHandle = GetDlgItem(WindowHandle, IDC_GPUDEVICE_LISTVIEW);

            PhSetListViewStyle(context->ListViewHandle, FALSE, TRUE);
            ListView_SetExtendedListViewStyleEx(context->ListViewHandle, LVS_EX_CHECKBOXES, LVS_EX_CHECKBOXES);
            PhSetControlTheme(context->ListViewHandle, L"explorer");
            context->WindowFont = PhCreateTreeWindowFont(PhGetWindowDpi(WindowHandle));
            SetWindowFont(context->ListViewHandle, context->WindowFont, FALSE);
            PhAddListViewColumn(context->ListViewHandle, 0, 0, 0, LVCFMT_LEFT, 350, L"Graphics Devices");
            PhSetExtendedListView(context->ListViewHandle);
            LoadGraphicsDeviceImages(context);

            ListView_EnableGroupView(context->ListViewHandle, TRUE);
            PhAddListViewGroup(context->ListViewHandle, 0, L"Connected");
            PhAddListViewGroup(context->ListViewHandle, 1, L"Disconnected");

            PhInitializeLayoutManager(&context->LayoutManager, WindowHandle);
            PhAddLayoutItem(&context->LayoutManager, context->ListViewHandle, NULL, PH_ANCHOR_ALL);
            PhAddLayoutItem(&context->LayoutManager, GetDlgItem(WindowHandle, IDC_SHOW_HIDDEN_DEVICES), NULL, PH_ANCHOR_BOTTOM | PH_ANCHOR_LEFT);

            ExtendedListView_SetRedraw(context->ListViewHandle, FALSE);
            FindGraphicsDevices(context);
            ExtendedListView_SetRedraw(context->ListViewHandle, TRUE);

            if (ListView_GetItemCount(context->ListViewHandle) == 0)
            {
                PhSetWindowStyle(context->ListViewHandle, WS_BORDER, WS_BORDER);
                PhSetWindowFrameChanged(context->ListViewHandle);
            }

            context->OptionsChanged = FALSE;
        }
        break;
    case WM_DESTROY:
        {
            PhDeleteLayoutManager(&context->LayoutManager);

            if (context->OptionsChanged)
                GraphicsDevicesSaveList();

            FreeListViewGraphicsDeviceEntries(context);

            if (context->WindowFont)
                DeleteFont(context->WindowFont);

            PhRemoveDialogContext(WindowHandle);
            PhFree(context);
        }
        break;
    case WM_DPICHANGED:
        {
            HFONT windowFont;

            if (windowFont = PhCreateTreeWindowFont(LOWORD(wParam)))
                PhSwapReferenceFont(&context->WindowFont, context->ListViewHandle, windowFont, TRUE);
        }
        break;
    case WM_SIZE:
        {
            PhLayoutManagerLayout(&context->LayoutManager);

            ExtendedListView_SetColumnWidth(context->ListViewHandle, 0, ELVSCW_AUTOSIZE_REMAININGSPACE);
        }
        break;
    case WM_COMMAND:
        {
            switch (GET_WM_COMMAND_ID(wParam, lParam))
            {
            case IDC_SHOW_HIDDEN_DEVICES:
                {
                    context->UseAlternateMethod = !context->UseAlternateMethod;

                    ExtendedListView_SetRedraw(context->ListViewHandle, FALSE);
                    FreeListViewGraphicsDeviceEntries(context);
                    ListView_DeleteAllItems(context->ListViewHandle);
                    FindGraphicsDevices(context);
                    ExtendedListView_SetRedraw(context->ListViewHandle, TRUE);

                    if (ListView_GetItemCount(context->ListViewHandle) == 0)
                        PhSetWindowStyle(context->ListViewHandle, WS_BORDER, WS_BORDER);
                    else
                        PhSetWindowStyle(context->ListViewHandle, WS_BORDER, 0);

                    PhSetWindowFrameChanged(context->ListViewHandle);

                    //ExtendedListView_SetColumnWidth(context->ListViewHandle, 0, ELVSCW_AUTOSIZE_REMAININGSPACE);
                }
                break;
            }
        }
        break;
    case WM_NOTIFY:
        {
            LPNMHDR header = (LPNMHDR)lParam;

            if (header->code == LVN_ITEMCHANGED)
            {
                LPNM_LISTVIEW listView = (LPNM_LISTVIEW)lParam;

                if (!PhTryAcquireReleaseQueuedLockExclusive(&GraphicsDevicesListLock))
                    break;

                if (FlagOn(listView->uChanged, LVIF_STATE))
                {
                    switch (FlagOn(listView->uNewState, LVIS_STATEIMAGEMASK))
                    {
                    case INDEXTOSTATEIMAGEMASK(2): // checked
                        {
                            PDV_GPU_ID param = (PDV_GPU_ID)listView->lParam;

                            if (!FindGraphicsDeviceEntry(param, FALSE))
                            {
                                PDV_GPU_ENTRY entry;

                                entry = CreateGraphicsDeviceEntry(param);
                                entry->UserReference = TRUE;
                            }

                            context->OptionsChanged = TRUE;
                        }
                        break;
                    case INDEXTOSTATEIMAGEMASK(1): // unchecked
                        {
                            PDV_GPU_ID param = (PDV_GPU_ID)listView->lParam;

                            FindGraphicsDeviceEntry(param, TRUE);

                            context->OptionsChanged = TRUE;
                        }
                        break;
                    }
                }
            }
            else if (header->code == NM_RCLICK)
            {
                PDV_GPU_ID param;
                PPH_STRING deviceInstance;

                if (param = PhGetSelectedListViewItemParam(context->ListViewHandle))
                {
                    if (deviceInstance = FindGraphicsDeviceInstance(param->DevicePath))
                    {
                        ShowDeviceMenu(WindowHandle, deviceInstance);
                        PhDereferenceObject(deviceInstance);

                        ExtendedListView_SetRedraw(context->ListViewHandle, FALSE);
                        FreeListViewGraphicsDeviceEntries(context);
                        ListView_DeleteAllItems(context->ListViewHandle);
                        FindGraphicsDevices(context);
                        ExtendedListView_SetRedraw(context->ListViewHandle, TRUE);
                    }
                }
            }
            else if (header->code == NM_DBLCLK)
            {
                PDV_GPU_ID param;
                PPH_STRING deviceInstance;

                if (param = PhGetSelectedListViewItemParam(context->ListViewHandle))
                {
                    if (deviceInstance = FindGraphicsDeviceInstance(param->DevicePath))
                    {
                        HardwareDeviceShowProperties(WindowHandle, deviceInstance);
                        PhDereferenceObject(deviceInstance);
                    }
                }
            }
        }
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
