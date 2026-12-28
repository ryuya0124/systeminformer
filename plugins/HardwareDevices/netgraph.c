/*
 * Copyright (c) 2022 Winsider Seminars & Solutions, Inc.  All rights reserved.
 *
 * This file is part of System Informer.
 *
 * Authors:
 *
 *     wj32    2016
 *     dmex    2015-2026
 *
 */

#include "devices.h"
#include "netgraphcolors.h"

_Function_class_(PH_GRAPH_MESSAGE_CALLBACK)
BOOLEAN NetworkDeviceGraphMessageCallback(
    _In_ HWND WindowHandle,
    _In_ ULONG Message,
    _In_ PVOID Parameter1,
    _In_ PVOID Parameter2,
    _In_ PVOID Context
    );

#define WM_DV_NET_LINK_READY (WM_APP + 102)

typedef struct _DV_NET_LINK_RESULT
{
    PDV_NETADAPTER_ENTRY AdapterEntry;
    HWND PanelWindowHandle;
    NDIS_MEDIA_CONNECT_STATE PreviousState;
    BOOLEAN PreviousInitialized;
    NDIS_MEDIA_CONNECT_STATE MediaState;
    ULONG64 LinkSpeed;
    BOOLEAN ConnectionUpdated;
    DV_NETADAPTER_CONNECTION Connection;
} DV_NET_LINK_RESULT, *PDV_NET_LINK_RESULT;

static VOID NetworkDeviceApplyLinkState(
    _In_ PDV_NETADAPTER_SYSINFO_CONTEXT Context
    )
{
    PH_FORMAT format[2];
    WCHAR formatBuffer[256];

    if (Context->CachedMediaState == MediaConnectStateConnected)
    {
        PhSetWindowText(Context->NetAdapterPanelStateLabel, PhTranslate(L"Connected"));

        PhInitFormatSize(&format[0], Context->CachedLinkSpeed / BITS_IN_ONE_BYTE);
        PhInitFormatS(&format[1], L"/s");

        if (PhFormatToBuffer(format, 2, formatBuffer, sizeof(formatBuffer), NULL))
            PhSetWindowText(Context->NetAdapterPanelSpeedLabel, formatBuffer);
        else
        {
            PhSetWindowText(Context->NetAdapterPanelSpeedLabel, PhaConcatStrings2(
                PhaFormatSize(Context->CachedLinkSpeed / BITS_IN_ONE_BYTE, ULONG_MAX)->Buffer,
                L"/s"
                )->Buffer);
        }
    }
    else
    {
        PhSetWindowText(Context->NetAdapterPanelStateLabel, PhTranslate(L"Disconnected"));
        PhSetWindowText(Context->NetAdapterPanelSpeedLabel, PhTranslate(L"N/A"));
    }
}

static NTSTATUS NTAPI NetworkDeviceLinkWorker(
    _In_ PVOID Parameter
    )
{
    PDV_NET_LINK_RESULT result = Parameter;
    PDV_NETADAPTER_ENTRY entry = result->AdapterEntry;
    ULONG64 linkSpeedValue = 0;
    NDIS_MEDIA_CONNECT_STATE mediaState = MediaConnectStateUnknown;
    HANDLE deviceHandle = NULL;

    // NDIS デバイス問い合わせと IP アドレス取得を UI スレッドから完全分離する。
    if (NetAdapterEnableNdis)
    {
        if (NT_SUCCESS(PhCreateFile(
            &deviceHandle,
            &entry->AdapterId.InterfacePath->sr,
            FILE_GENERIC_READ,
            FILE_ATTRIBUTE_NORMAL,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            FILE_OPEN,
            FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT
            )))
        {
            if (!entry->CheckedDeviceSupport)
            {
                if (NetworkAdapterQuerySupported(deviceHandle))
                {
                    entry->DeviceSupported = TRUE;
                }

                entry->CheckedDeviceSupport = TRUE;
            }

            if (!entry->DeviceSupported)
            {
                NtClose(deviceHandle);
                deviceHandle = NULL;
            }
        }
    }

    if (deviceHandle)
    {
        NDIS_LINK_STATE interfaceState;

        if (NT_SUCCESS(NetworkAdapterQueryLinkState(deviceHandle, &interfaceState)))
        {
            mediaState = interfaceState.MediaConnectState;
            linkSpeedValue = interfaceState.XmitLinkSpeed;
        }
        else
        {
            NetworkAdapterQueryLinkSpeed(deviceHandle, &linkSpeedValue);
        }

        NtClose(deviceHandle);
    }
    else
    {
        MIB_IF_ROW2 interfaceRow;

        if (NT_SUCCESS(NetworkAdapterQueryInterfaceRow(&entry->AdapterId, MibIfEntryNormal, &interfaceRow)))
        {
            mediaState = interfaceRow.MediaConnectState;
            linkSpeedValue = interfaceRow.TransmitLinkSpeed;
        }
    }

    result->MediaState = mediaState;
    result->LinkSpeed = linkSpeedValue;

    if (!result->PreviousInitialized || result->PreviousState != mediaState)
    {
        NetworkAdapterQueryConnection(&entry->AdapterId, mediaState, &result->Connection);
        result->ConnectionUpdated = TRUE;
    }

    PhDereferenceObject(entry);
    result->AdapterEntry = NULL;

    if (!IsWindow(result->PanelWindowHandle) || !PostMessage(result->PanelWindowHandle, WM_DV_NET_LINK_READY, 0, (LPARAM)result))
    {
        PhClearReference(&result->Connection.Type);
        PhFree(result);
    }

    return STATUS_SUCCESS;
}

static VOID NetworkDeviceQueueLinkQuery(
    _Inout_ PDV_NETADAPTER_SYSINFO_CONTEXT Context
    )
{
    PDV_NET_LINK_RESULT result;

    if (!Context->PanelWindowHandle)
        return;

    if (InterlockedCompareExchange(&Context->LinkQueryInFlight, 1, 0) != 0)
        return;

    result = PhAllocateZero(sizeof(DV_NET_LINK_RESULT));
    PhReferenceObject(Context->AdapterEntry);
    result->AdapterEntry = Context->AdapterEntry;
    result->PanelWindowHandle = Context->PanelWindowHandle;
    result->PreviousState = Context->ConnectionState;
    result->PreviousInitialized = Context->ConnectionInitialized;

    PhQueueItemWorkQueue(PhGetGlobalWorkQueue(), NetworkDeviceLinkWorker, result);
}

VOID NetworkDeviceUpdatePanel(
    _Inout_ PDV_NETADAPTER_SYSINFO_CONTEXT Context
    )
{
    PH_FORMAT format[2];
    WCHAR formatBuffer[256];

    if (!Context->PanelWindowHandle)
        return;

    // UI スレッドではキャッシュ済みカウンタのみ整形し、NDIS/IP 問い合わせは非同期投入する。
    NetworkDeviceQueueLinkQuery(Context);

    PhInitFormatSize(&format[0], Context->AdapterEntry->NetworkSendDelta.Value);

    if (PhFormatToBuffer(format, 1, formatBuffer, sizeof(formatBuffer), NULL))
        PhSetWindowText(Context->NetAdapterPanelSentLabel, formatBuffer);
    else
        PhSetWindowText(Context->NetAdapterPanelSentLabel, PhaFormatSize(Context->AdapterEntry->NetworkSendDelta.Value, ULONG_MAX)->Buffer);

    PhInitFormatSize(&format[0], Context->AdapterEntry->NetworkReceiveDelta.Value);

    if (PhFormatToBuffer(format, 1, formatBuffer, sizeof(formatBuffer), NULL))
        PhSetWindowText(Context->NetAdapterPanelReceivedLabel, formatBuffer);
    else
        PhSetWindowText(Context->NetAdapterPanelReceivedLabel, PhaFormatSize(Context->AdapterEntry->NetworkReceiveDelta.Value, ULONG_MAX)->Buffer);

    PhInitFormatSize(&format[0], Context->AdapterEntry->NetworkReceiveDelta.Value + Context->AdapterEntry->NetworkSendDelta.Value);

    if (PhFormatToBuffer(format, 1, formatBuffer, sizeof(formatBuffer), NULL))
        PhSetWindowText(Context->NetAdapterPanelTotalLabel, formatBuffer);
    else
        PhSetWindowText(Context->NetAdapterPanelTotalLabel, PhaFormatSize(Context->AdapterEntry->NetworkReceiveDelta.Value + Context->AdapterEntry->NetworkSendDelta.Value, ULONG_MAX)->Buffer);

    if (Context->CachedLinkValid)
    {
        NetworkDeviceApplyLinkState(Context);
    }

    PhInitFormatSize(&format[0], Context->AdapterEntry->CurrentNetworkReceive + Context->AdapterEntry->CurrentNetworkSend);
    PhInitFormatS(&format[1], L"/s");

    if (PhFormatToBuffer(format, 2, formatBuffer, sizeof(formatBuffer), NULL))
        PhSetWindowText(Context->NetAdapterPanelBytesLabel, formatBuffer);
    else
    {
        PhSetWindowText(Context->NetAdapterPanelBytesLabel, PhaFormatString(
            L"%s/s",
            PhaFormatSize(Context->AdapterEntry->CurrentNetworkReceive + Context->AdapterEntry->CurrentNetworkSend, ULONG_MAX)->Buffer)->Buffer
            );
    }
}

INT_PTR CALLBACK NetworkDevicePanelDialogProc(
    _In_ HWND WindowHandle,
    _In_ UINT WindowMessage,
    _In_ WPARAM wParam,
    _In_ LPARAM lParam
    )
{
    PDV_NETADAPTER_SYSINFO_CONTEXT context = NULL;

    if (WindowMessage == WM_INITDIALOG)
    {
        context = (PDV_NETADAPTER_SYSINFO_CONTEXT)lParam;

        PhSetWindowContext(WindowHandle, PH_WINDOW_CONTEXT_DEFAULT, context);
    }
    else
    {
        context = PhGetWindowContext(WindowHandle, PH_WINDOW_CONTEXT_DEFAULT);
    }

    if (context == NULL)
        return FALSE;

    switch (WindowMessage)
    {
    case WM_INITDIALOG:
        {
            PhInitializeWindowTheme(WindowHandle, !!PhGetIntegerSetting(SETTING_ENABLE_THEME_SUPPORT));
            PhInitializeThemeWindowGroupBoxes(WindowHandle);

            context->NetAdapterPanelSentLabel = GetDlgItem(WindowHandle, IDC_STAT_BSENT);
            context->NetAdapterPanelReceivedLabel = GetDlgItem(WindowHandle, IDC_STAT_BRECEIVED);
            context->NetAdapterPanelTotalLabel = GetDlgItem(WindowHandle, IDC_STAT_BTOTAL);
            context->NetAdapterPanelStateLabel = GetDlgItem(WindowHandle, IDC_LINK_STATE);
            context->NetAdapterPanelSpeedLabel = GetDlgItem(WindowHandle, IDC_LINK_SPEED);
            context->NetAdapterPanelBytesLabel = GetDlgItem(WindowHandle, IDC_STAT_BYTESDELTA);
            context->ConnectionInitialized = FALSE;
            context->LinkQueryInFlight = 0;
            context->CachedLinkValid = FALSE;
        }
        break;
    case WM_DV_NET_LINK_READY:
        {
            PDV_NET_LINK_RESULT result = (PDV_NET_LINK_RESULT)lParam;

            InterlockedExchange(&context->LinkQueryInFlight, 0);

            if (result)
            {
                context->CachedMediaState = result->MediaState;
                context->CachedLinkSpeed = result->LinkSpeed;
                context->CachedLinkValid = TRUE;
                NetworkDeviceApplyLinkState(context);

                if (result->ConnectionUpdated)
                {
                    PCWSTR unavailable = PhTranslate(L"N/A");

                    context->ConnectionState = result->MediaState;
                    context->ConnectionInitialized = TRUE;
                    PhSetDialogItemText(WindowHandle, IDC_NET_TYPE, PhGetStringOrDefault(result->Connection.Type, unavailable));
                    PhSetDialogItemText(WindowHandle, IDC_NET_IPV4, result->Connection.Ipv4Address[0] ? result->Connection.Ipv4Address : unavailable);
                    PhSetDialogItemText(WindowHandle, IDC_NET_IPV6, result->Connection.Ipv6Address[0] ? result->Connection.Ipv6Address : unavailable);
                }

                PhClearReference(&result->Connection.Type);
                PhFree(result);
            }
        }
        return TRUE;
    case WM_NCDESTROY:
        {
            PhRemoveWindowContext(WindowHandle, PH_WINDOW_CONTEXT_DEFAULT);
        }
        break;
    case WM_COMMAND:
        {
            switch (GET_WM_COMMAND_ID(wParam, lParam))
            {
            case IDC_DETAILS:
                ShowNetAdapterDetailsDialog(context);
                break;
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

VOID NetworkDeviceInitializeDialogDpi(
    _In_ PDV_NETADAPTER_SYSINFO_CONTEXT Context
    )
{
    PPH_SYSINFO_PARAMETERS parameters = Context->SysinfoSection->Parameters;

    Context->GraphPadding = PhScaleToDisplay(RAPL_GRAPH_PADDING, parameters->WindowDpi);
    SetWindowFont(Context->LabelSendHandle, parameters->Font, FALSE);
    SetWindowFont(Context->LabelReceiveHandle, parameters->Font, FALSE);
}

VOID NetworkDeviceGetGraphRects(
    _In_ PDV_NETADAPTER_SYSINFO_CONTEXT Context,
    _Out_writes_(2) RECT LabelRects[2],
    _Out_writes_(2) RECT GraphRects[2]
    )
{
    RECT clientRect;
    RECT marginRect;
    LONG labelHeight = Context->SysinfoSection->Parameters->FontHeight;
    LONG graphWidth;
    LONG graphHeight;
    LONG graphPadding;
    LONG y;

    marginRect = Context->GraphMarginScaled;
    graphPadding = Context->GraphPadding;

    PhGetClientRect(Context->WindowHandle, &clientRect);
    graphWidth = max(0, clientRect.right - marginRect.left - marginRect.right);
    graphHeight = max(0, clientRect.bottom - marginRect.top - marginRect.bottom - labelHeight * 2 - graphPadding * 3) / 2;
    y = marginRect.top;

    for (ULONG i = 0; i < 2; i++)
    {
        LabelRects[i].left = marginRect.left;
        LabelRects[i].top = y;
        LabelRects[i].right = marginRect.left + graphWidth;
        LabelRects[i].bottom = y + labelHeight;
        y += labelHeight + graphPadding;

        GraphRects[i].left = marginRect.left;
        GraphRects[i].top = y;
        GraphRects[i].right = marginRect.left + graphWidth;
        GraphRects[i].bottom = y + graphHeight;
        y += graphHeight + graphPadding;
    }
}

VOID NetworkDeviceCreateGraphs(
    _Inout_ PDV_NETADAPTER_SYSINFO_CONTEXT Context
    )
{
    PH_GRAPH_CREATEPARAMS graphCreateParams;
    RECT labelRects[2];
    RECT graphRects[2];

    NetworkDeviceGetGraphRects(Context, labelRects, graphRects);

    PhInitializeGraphState(&Context->GraphSendState);
    PhInitializeGraphState(&Context->GraphReceiveState);

    memset(&graphCreateParams, 0, sizeof(PH_GRAPH_CREATEPARAMS));
    graphCreateParams.Size = sizeof(PH_GRAPH_CREATEPARAMS);
    graphCreateParams.Callback = NetworkDeviceGraphMessageCallback;
    graphCreateParams.Context = Context;
    Context->GraphSendHandle = PhCreateWindow(
        PH_GRAPH_CLASSNAME,
        NULL,
        WS_VISIBLE | WS_CHILD | WS_BORDER | WS_CLIPSIBLINGS,
        graphRects[0].left,
        graphRects[0].top,
        graphRects[0].right - graphRects[0].left,
        graphRects[0].bottom - graphRects[0].top,
        Context->WindowHandle,
        NULL,
        NULL,
        &graphCreateParams
        );
    Graph_SetTooltip(Context->GraphSendHandle, TRUE);

    Context->GraphReceiveHandle = PhCreateWindow(
        PH_GRAPH_CLASSNAME,
        NULL,
        WS_VISIBLE | WS_CHILD | WS_BORDER | WS_CLIPSIBLINGS,
        graphRects[1].left,
        graphRects[1].top,
        graphRects[1].right - graphRects[1].left,
        graphRects[1].bottom - graphRects[1].top,
        Context->WindowHandle,
        NULL,
        NULL,
        &graphCreateParams
        );
    Graph_SetTooltip(Context->GraphReceiveHandle, TRUE);
}

VOID NetworkDeviceUpdateGraphs(
    _Inout_ PDV_NETADAPTER_SYSINFO_CONTEXT Context
    )
{
    Context->GraphSendState.Valid = FALSE;
    Context->GraphSendState.TooltipIndex = ULONG_MAX;
    Graph_Update(Context->GraphSendHandle);

    Context->GraphReceiveState.Valid = FALSE;
    Context->GraphReceiveState.TooltipIndex = ULONG_MAX;
    Graph_Update(Context->GraphReceiveHandle);
}

VOID NetworkDeviceLayoutGraphs(
    _Inout_ PDV_NETADAPTER_SYSINFO_CONTEXT Context
    )
{
    RECT labelRects[2];
    RECT graphRects[2];
    HDWP deferHandle;

    Context->GraphSendState.Valid = FALSE;
    Context->GraphSendState.TooltipIndex = ULONG_MAX;
    Context->GraphReceiveState.Valid = FALSE;
    Context->GraphReceiveState.TooltipIndex = ULONG_MAX;

    NetworkDeviceGetGraphRects(Context, labelRects, graphRects);

    deferHandle = BeginDeferWindowPos(4);

    deferHandle = DeferWindowPos(
        deferHandle,
        Context->LabelSendHandle,
        NULL,
        labelRects[0].left,
        labelRects[0].top,
        labelRects[0].right - labelRects[0].left,
        labelRects[0].bottom - labelRects[0].top,
        SWP_NOACTIVATE | SWP_NOZORDER
        );
    deferHandle = DeferWindowPos(
        deferHandle,
        Context->GraphSendHandle,
        NULL,
        graphRects[0].left,
        graphRects[0].top,
        graphRects[0].right - graphRects[0].left,
        graphRects[0].bottom - graphRects[0].top,
        SWP_NOACTIVATE | SWP_NOZORDER
        );

    deferHandle = DeferWindowPos(
        deferHandle,
        Context->LabelReceiveHandle,
        NULL,
        labelRects[1].left,
        labelRects[1].top,
        labelRects[1].right - labelRects[1].left,
        labelRects[1].bottom - labelRects[1].top,
        SWP_NOACTIVATE | SWP_NOZORDER
        );
    deferHandle = DeferWindowPos(
        deferHandle,
        Context->GraphReceiveHandle,
        NULL,
        graphRects[1].left,
        graphRects[1].top,
        graphRects[1].right - graphRects[1].left,
        graphRects[1].bottom - graphRects[1].top,
        SWP_NOACTIVATE | SWP_NOZORDER
        );

    EndDeferWindowPos(deferHandle);
}

VOID NetworkDeviceNotifySendGraph(
    _Inout_ PDV_NETADAPTER_SYSINFO_CONTEXT Context,
    _In_ NMHDR *Header
    )
{
    switch (Header->code)
    {
    case GCN_GETDRAWINFO:
        {
            PPH_GRAPH_GETDRAWINFO getDrawInfo = (PPH_GRAPH_GETDRAWINFO)Header;
            PPH_GRAPH_DRAW_INFO drawInfo = getDrawInfo->DrawInfo;

            drawInfo->Flags = PH_GRAPH_USE_GRID_X | PH_GRAPH_USE_GRID_Y | PH_GRAPH_LABEL_MAX_Y;
            NetGraphSetColors(Context->SysinfoSection->Parameters, drawInfo, NetGraphSend);

            PhGraphStateGetDrawInfo(
                &Context->GraphSendState,
                getDrawInfo,
                Context->AdapterEntry->OutboundBuffer.Count
                );

            if (!Context->GraphSendState.Valid)
            {
                FLOAT max = 4 * 1024; // Minimum scaling 4KB
                FLOAT dataMax;

                PhCopyConvertCircularBufferULONG64(&Context->AdapterEntry->OutboundBuffer, Context->GraphSendState.Data1, drawInfo->LineDataCount);

                dataMax = PhMaxMemorySingles(Context->GraphSendState.Data1, drawInfo->LineDataCount);

                if (max < dataMax)
                    max = dataMax;

                if (max != 0)
                {
                    // Scale the data.

                    PhDivideSinglesBySingle(
                        Context->GraphSendState.Data1,
                        max,
                        drawInfo->LineDataCount
                        );
                }

                drawInfo->LabelYFunction = PhSiSizeLabelYFunction;
                drawInfo->LabelYFunctionParameter = max;

                Context->GraphSendState.Valid = TRUE;
            }
        }
        break;
    case GCN_GETTOOLTIPTEXT:
        {
            PPH_GRAPH_GETTOOLTIPTEXT getTooltipText = (PPH_GRAPH_GETTOOLTIPTEXT)Header;

            if (getTooltipText->Index < getTooltipText->TotalCount)
            {
                if (Context->GraphSendState.TooltipIndex != getTooltipText->Index)
                {
                    ULONG64 value;
                    PH_FORMAT format[4];

                    value = PhGetItemCircularBuffer_ULONG64(
                        &Context->AdapterEntry->OutboundBuffer,
                        getTooltipText->Index
                        );

                    // R: %s\nS: %s\n%s
                    PhInitFormatS(&format[0], L"S: ");
                    PhInitFormatSize(&format[1], value);
                    PhInitFormatC(&format[2], L'\n');
                    PhInitFormatSR(&format[3], PH_AUTO_T(PH_STRING, PhGetStatisticsTimeString(NULL, getTooltipText->Index))->sr);

                    PhMoveReference(&Context->GraphSendState.TooltipText, PhFormat(format, RTL_NUMBER_OF(format), 0));
                }

                getTooltipText->Text = PhGetStringRef(Context->GraphSendState.TooltipText);
            }
        }
        break;
    }
}

VOID NetworkDeviceNotifyReceiveGraph(
    _Inout_ PDV_NETADAPTER_SYSINFO_CONTEXT Context,
    _In_ NMHDR *Header
    )
{
    switch (Header->code)
    {
    case GCN_GETDRAWINFO:
        {
            PPH_GRAPH_GETDRAWINFO getDrawInfo = (PPH_GRAPH_GETDRAWINFO)Header;
            PPH_GRAPH_DRAW_INFO drawInfo = getDrawInfo->DrawInfo;

            drawInfo->Flags = PH_GRAPH_USE_GRID_X | PH_GRAPH_USE_GRID_Y | PH_GRAPH_LABEL_MAX_Y;
            NetGraphSetColors(Context->SysinfoSection->Parameters, drawInfo, NetGraphReceive);

            PhGraphStateGetDrawInfo(
                &Context->GraphReceiveState,
                getDrawInfo,
                Context->AdapterEntry->InboundBuffer.Count
                );

            if (!Context->GraphReceiveState.Valid)
            {
                FLOAT max = 4 * 1024; // Minimum scaling 4KB
                FLOAT dataMax;

                PhCopyConvertCircularBufferULONG64(&Context->AdapterEntry->InboundBuffer, Context->GraphReceiveState.Data1, drawInfo->LineDataCount);

                dataMax = PhMaxMemorySingles(Context->GraphReceiveState.Data1, drawInfo->LineDataCount);

                if (max < dataMax)
                    max = dataMax;

                if (max != 0)
                {
                    // Scale the data.

                    PhDivideSinglesBySingle(
                        Context->GraphReceiveState.Data1,
                        max,
                        drawInfo->LineDataCount
                        );
                }

                drawInfo->LabelYFunction = PhSiSizeLabelYFunction;
                drawInfo->LabelYFunctionParameter = max;

                Context->GraphReceiveState.Valid = TRUE;
            }
        }
        break;
    case GCN_GETTOOLTIPTEXT:
        {
            PPH_GRAPH_GETTOOLTIPTEXT getTooltipText = (PPH_GRAPH_GETTOOLTIPTEXT)Header;

            if (getTooltipText->Index < getTooltipText->TotalCount)
            {
                if (Context->GraphReceiveState.TooltipIndex != getTooltipText->Index)
                {
                    ULONG64 value;
                    PH_FORMAT format[4];

                    value = PhGetItemCircularBuffer_ULONG64(
                        &Context->AdapterEntry->InboundBuffer,
                        getTooltipText->Index
                        );

                    // R: %s\nS: %s\n%s
                    PhInitFormatS(&format[0], L"R: ");
                    PhInitFormatSize(&format[1], value);
                    PhInitFormatC(&format[2], L'\n');
                    PhInitFormatSR(&format[3], PH_AUTO_T(PH_STRING, PhGetStatisticsTimeString(NULL, getTooltipText->Index))->sr);

                    PhMoveReference(&Context->GraphReceiveState.TooltipText, PhFormat(format, RTL_NUMBER_OF(format), 0));
                }

                getTooltipText->Text = PhGetStringRef(Context->GraphReceiveState.TooltipText);
            }
        }
        break;
    }
}

_Function_class_(PH_GRAPH_MESSAGE_CALLBACK)
BOOLEAN NetworkDeviceGraphMessageCallback(
    _In_ HWND WindowHandle,
    _In_ ULONG Message,
    _In_ PVOID Parameter1,
    _In_ PVOID Parameter2,
    _In_ PVOID Context
    )
{
    PDV_NETADAPTER_SYSINFO_CONTEXT context = (PDV_NETADAPTER_SYSINFO_CONTEXT)Context;
    NMHDR *header = (NMHDR *)Parameter1;

    if (WindowHandle == context->GraphSendHandle)
    {
        NetworkDeviceNotifySendGraph(context, header);
    }
    else if (WindowHandle == context->GraphReceiveHandle)
    {
        NetworkDeviceNotifyReceiveGraph(context, header);
    }

    return TRUE;
}

VOID NetworkDeviceTickDialog(
    _Inout_ PDV_NETADAPTER_SYSINFO_CONTEXT Context
    )
{
    NetworkDeviceUpdateGraphs(Context);
    NetworkDeviceUpdatePanel(Context);
}

VOID NetworkDeviceUpdateTitle(
    _In_ PDV_NETADAPTER_SYSINFO_CONTEXT Context
    )
{
    if (Context->AdapterEntry->PendingQuery)
    {
        if (Context->AdapterTextLabel)
            PhSetWindowText(Context->AdapterTextLabel, PhTranslate(L"Pending..."));
        if (Context->AdapterNameLabel)
            PhSetWindowText(Context->AdapterNameLabel, PhTranslate(L"Pending..."));
    }
    else
    {
        if (Context->AdapterTextLabel)
            PhSetWindowText(Context->AdapterTextLabel, PhGetStringOrDefault(Context->AdapterEntry->AdapterAlias, PhTranslate(L"Unknown")));
        if (Context->AdapterNameLabel)
            PhSetWindowText(Context->AdapterNameLabel, PhGetStringOrDefault(Context->AdapterEntry->AdapterName, PhTranslate(L"Unknown")));
    }
}

VOID NetworkDeviceUpdateAdapterNameText(
    _In_ PDV_NETADAPTER_ENTRY AdapterEntry
    )
{
    NetworkDeviceUpdateDeviceInfo(NULL, AdapterEntry);
}

_Function_class_(USER_THREAD_START_ROUTINE)
NTSTATUS NetworkDeviceQueryNameWorkQueueItem(
    _In_ PDV_NETADAPTER_ENTRY AdapterEntry
    )
{
    // Update the adapter aliases, index and guids (dmex)
    NetworkDeviceUpdateAdapterNameText(AdapterEntry);

#ifdef FORCE_DELAY_LABEL_WORKQUEUE
    PhDelayExecution(4000);
#endif

    InterlockedExchange((volatile LONG*)&AdapterEntry->JustProcessed, TRUE);
    AdapterEntry->PendingQuery = FALSE;

    PhDereferenceObject(AdapterEntry);
    return STATUS_SUCCESS;
}

VOID NetworkDeviceQueueNameUpdate(
    _In_ PDV_NETADAPTER_ENTRY AdapterEntry
    )
{
    AdapterEntry->PendingQuery = TRUE;

    PhReferenceObject(AdapterEntry);
    PhQueueItemWorkQueue(PhGetGlobalWorkQueue(), NetworkDeviceQueryNameWorkQueueItem, AdapterEntry);
}

INT_PTR CALLBACK NetworkDeviceDialogProc(
    _In_ HWND WindowHandle,
    _In_ UINT WindowMessage,
    _In_ WPARAM wParam,
    _In_ LPARAM lParam
    )
{
    PDV_NETADAPTER_SYSINFO_CONTEXT context = NULL;

    if (WindowMessage == WM_INITDIALOG)
    {
        context = (PDV_NETADAPTER_SYSINFO_CONTEXT)lParam;

        PhSetWindowContext(WindowHandle, PH_WINDOW_CONTEXT_DEFAULT, context);
    }
    else
    {
        context = PhGetWindowContext(WindowHandle, PH_WINDOW_CONTEXT_DEFAULT);
    }

    if (context == NULL)
        return FALSE;

    switch (WindowMessage)
    {
    case WM_INITDIALOG:
        {
            context->WindowHandle = WindowHandle;
            context->AdapterTextLabel = GetDlgItem(WindowHandle, IDC_TITLE);
            context->AdapterNameLabel = GetDlgItem(WindowHandle, IDC_DEVICENAME);
            context->LabelSendHandle = GetDlgItem(WindowHandle, IDC_UP_L);
            context->LabelReceiveHandle = GetDlgItem(WindowHandle, IDC_DOWN_L);

            PhInitializeLayoutManager(&context->LayoutManager, WindowHandle);
            PhAddLayoutItem(&context->LayoutManager, context->AdapterTextLabel, NULL, PH_ANCHOR_LEFT | PH_ANCHOR_TOP | PH_ANCHOR_RIGHT | PH_LAYOUT_FORCE_INVALIDATE);
            PhAddLayoutItem(&context->LayoutManager, context->AdapterNameLabel, NULL, PH_ANCHOR_LEFT | PH_ANCHOR_TOP | PH_ANCHOR_RIGHT | PH_LAYOUT_FORCE_INVALIDATE);

            SetWindowFont(context->AdapterTextLabel, context->SysinfoSection->Parameters->LargeFont, FALSE);
            SetWindowFont(context->AdapterNameLabel, context->SysinfoSection->Parameters->MediumFont, FALSE);
            NetworkDeviceUpdateTitle(context);

            context->PanelWindowHandle = HardwareDeviceCreatePanel(
                &context->LayoutManager,
                MAKEINTRESOURCE(IDD_NETADAPTER_PANEL),
                NetworkDevicePanelDialogProc,
                context,
                &context->GraphMargin
                );
            if (context->PanelWindowHandle)
                PhUpdateWindow(context->PanelWindowHandle);

            context->GraphMarginScaled = context->GraphMargin;
            PhGetMarginDpiValue(&context->GraphMarginScaled, context->SysinfoSection->Parameters->WindowDpi, TRUE);

            NetworkDeviceInitializeDialogDpi(context);
            NetworkDeviceCreateGraphs(context);
            NetworkDeviceLayoutGraphs(context);
            NetworkDeviceUpdateGraphs(context);
            NetworkDeviceUpdatePanel(context);

            PhInitializeWindowTheme(WindowHandle, !!PhGetIntegerSetting(SETTING_ENABLE_THEME_SUPPORT));
        }
        break;
    case WM_DESTROY:
        {
            PhDeleteLayoutManager(&context->LayoutManager);

            PhDeleteGraphState(&context->GraphSendState);
            PhDeleteGraphState(&context->GraphReceiveState);

            if (context->GraphSendHandle)
                DestroyWindow(context->GraphSendHandle);
            if (context->GraphReceiveHandle)
                DestroyWindow(context->GraphReceiveHandle);
            if (context->PanelWindowHandle)
                DestroyWindow(context->PanelWindowHandle);
        }
        break;
    case WM_NCDESTROY:
        {
            PhRemoveWindowContext(WindowHandle, PH_WINDOW_CONTEXT_DEFAULT);
        }
        break;
    case WM_DPICHANGED_AFTERPARENT:
        {
            NetworkDeviceInitializeDialogDpi(context);

            context->GraphMarginScaled = context->GraphMargin;
            PhGetMarginDpiValue(&context->GraphMarginScaled, context->SysinfoSection->Parameters->WindowDpi, TRUE);

            if (context->SysinfoSection->Parameters->LargeFont)
            {
                SetWindowFont(context->AdapterTextLabel, context->SysinfoSection->Parameters->LargeFont, FALSE);
            }

            if (context->SysinfoSection->Parameters->MediumFont)
            {
                SetWindowFont(context->AdapterNameLabel, context->SysinfoSection->Parameters->MediumFont, FALSE);
            }

            PhLayoutManagerUpdate(&context->LayoutManager, context->SysinfoSection->Parameters->WindowDpi);
            PhLayoutManagerLayout(&context->LayoutManager);
            NetworkDeviceLayoutGraphs(context);
        }
        break;
    case WM_SIZE:
        {
            PhLayoutManagerLayout(&context->LayoutManager);
            NetworkDeviceLayoutGraphs(context);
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

_Function_class_(PH_SYSINFO_SECTION_CALLBACK)
BOOLEAN NetworkDeviceSectionCallback(
    _In_ PPH_SYSINFO_SECTION Section,
    _In_ PH_SYSINFO_SECTION_MESSAGE Message,
    _In_ PVOID Parameter1,
    _In_ PVOID Parameter2
    )
{
    PDV_NETADAPTER_SYSINFO_CONTEXT context = (PDV_NETADAPTER_SYSINFO_CONTEXT)Section->Context;

    switch (Message)
    {
    case SysInfoCreate:
        {
            NetworkDeviceQueueNameUpdate(context->AdapterEntry);
        }
        return TRUE;
    case SysInfoDestroy:
        {
            PhDereferenceObject(context->AdapterEntry);
            PhFree(context);
        }
        return TRUE;
    case SysInfoTick:
        {
            if (context->WindowHandle)
            {
                if (InterlockedExchangeAcquire((volatile LONG*)&context->AdapterEntry->JustProcessed, FALSE))
                {
                    NetworkDeviceUpdateTitle(context);
                }

                if (IsWindowVisible(context->WindowHandle))
                    NetworkDeviceTickDialog(context);
            }
        }
        return TRUE;
    case SysInfoViewChanging:
        {
            PH_SYSINFO_VIEW_TYPE view = (PH_SYSINFO_VIEW_TYPE)PtrToUlong(Parameter1);
            PPH_SYSINFO_SECTION section = (PPH_SYSINFO_SECTION)Parameter2;

            if (view == SysInfoSummaryView || section != Section)
                return TRUE;

            if (context->GraphSendHandle)
            {
                context->GraphSendState.Valid = FALSE;
                context->GraphSendState.TooltipIndex = ULONG_MAX;
                Graph_Draw(context->GraphSendHandle);
            }

            if (context->GraphReceiveHandle)
            {
                context->GraphReceiveState.Valid = FALSE;
                context->GraphReceiveState.TooltipIndex = ULONG_MAX;
                Graph_Draw(context->GraphReceiveHandle);
            }

            if (context->WindowHandle)
                NetworkDeviceUpdatePanel(context);
        }
        return TRUE;
    case SysInfoCreateDialog:
        {
            PPH_SYSINFO_CREATE_DIALOG createDialog = (PPH_SYSINFO_CREATE_DIALOG)Parameter1;

            createDialog->Instance = PluginInstance->DllBase;
            createDialog->Template = MAKEINTRESOURCE(IDD_NETADAPTER_DIALOG);
            createDialog->DialogProc = NetworkDeviceDialogProc;
            createDialog->Parameter = context;
        }
        return TRUE;
    case SysInfoGraphGetDrawInfo:
        {
            PPH_GRAPH_DRAW_INFO drawInfo = (PPH_GRAPH_DRAW_INFO)Parameter1;

            drawInfo->Flags = PH_GRAPH_USE_GRID_X | PH_GRAPH_USE_GRID_Y | PH_GRAPH_LABEL_MAX_Y | PH_GRAPH_USE_LINE_2;
            NetGraphSetColors(Section->Parameters, drawInfo, NetGraphBoth);
            PhGetDrawInfoGraphBuffers(&Section->GraphState.Buffers, drawInfo, context->AdapterEntry->InboundBuffer.Count);

            if (!Section->GraphState.Valid)
            {
                FLOAT max = 4 * 1024; // Minimum scaling 4KB
                FLOAT dataMax;

                PhCopyConvertCircularBufferULONG64(&context->AdapterEntry->InboundBuffer, Section->GraphState.Data1, drawInfo->LineDataCount);
                PhCopyConvertCircularBufferULONG64(&context->AdapterEntry->OutboundBuffer, Section->GraphState.Data2, drawInfo->LineDataCount);

                dataMax = PhAddPlusMaxMemorySingles(Section->GraphState.Data1, Section->GraphState.Data2, drawInfo->LineDataCount);

                if (max < dataMax)
                    max = dataMax;

                if (max != 0)
                {
                    // Scale the data.

                    PhDivideSinglesBySingle(
                        Section->GraphState.Data1,
                        max,
                        drawInfo->LineDataCount
                        );
                    PhDivideSinglesBySingle(
                        Section->GraphState.Data2,
                        max,
                        drawInfo->LineDataCount
                        );
                }

                drawInfo->LabelYFunction = PhSiSizeLabelYFunction;
                drawInfo->LabelYFunctionParameter = max;

                Section->GraphState.Valid = TRUE;
            }
        }
        return TRUE;
    case SysInfoGraphGetTooltipText:
        {
            PPH_SYSINFO_GRAPH_GET_TOOLTIP_TEXT getTooltipText = (PPH_SYSINFO_GRAPH_GET_TOOLTIP_TEXT)Parameter1;
            ULONG64 adapterInboundValue;
            ULONG64 adapterOutboundValue;
            PH_FORMAT format[6];

            adapterInboundValue = PhGetItemCircularBuffer_ULONG64(
                &context->AdapterEntry->InboundBuffer,
                getTooltipText->Index
                );

            adapterOutboundValue = PhGetItemCircularBuffer_ULONG64(
                &context->AdapterEntry->OutboundBuffer,
                getTooltipText->Index
                );

            // R: %s\nS: %s\n%s
            PhInitFormatS(&format[0], L"R: ");
            PhInitFormatSize(&format[1], adapterInboundValue);
            PhInitFormatS(&format[2], L"\nS: ");
            PhInitFormatSize(&format[3], adapterOutboundValue);
            PhInitFormatC(&format[4], L'\n');
            PhInitFormatSR(&format[5], PH_AUTO_T(PH_STRING, PhGetStatisticsTimeString(NULL, getTooltipText->Index))->sr);

            PhMoveReference(&Section->GraphState.TooltipText, PhFormat(format, RTL_NUMBER_OF(format), 0));
            getTooltipText->Text = PhGetStringRef(Section->GraphState.TooltipText);
        }
        return TRUE;
    case SysInfoGraphDrawPanel:
        {
            PPH_SYSINFO_DRAW_PANEL drawPanel = (PPH_SYSINFO_DRAW_PANEL)Parameter1;
            PH_FORMAT format[6];

            if (context->AdapterEntry->PendingQuery)
                PhMoveReference(&drawPanel->Title, PhCreateString(PhTranslate(L"Pending...")));
            else
            {
                if (context->AdapterEntry->AdapterAlias)
                    PhSetReference(&drawPanel->Title, context->AdapterEntry->AdapterAlias);
                else
                    PhSetReference(&drawPanel->Title, context->AdapterEntry->AdapterName);
            }

            if (!drawPanel->Title)
                drawPanel->Title = PhCreateString(PhTranslate(L"Unknown"));

            PhInitFormatS(&format[0], L"R: ");
            DeviceInitFormatRateSize(&format[1], context->AdapterEntry->CurrentNetworkReceive);
            PhInitFormatS(&format[2], L"/s");
            PhInitFormatS(&format[3], L"\nS: ");
            DeviceInitFormatRateSize(&format[4], context->AdapterEntry->CurrentNetworkSend);
            PhInitFormatS(&format[5], L"/s");

            drawPanel->SubTitle = PhFormat(format, RTL_NUMBER_OF(format), 0);
        }
        return TRUE;
    }

    return FALSE;
}

VOID NetworkDeviceSysInfoInitializing(
    _In_ PPH_PLUGIN_SYSINFO_POINTERS Pointers,
    _In_ _Assume_refs_(1) PDV_NETADAPTER_ENTRY AdapterEntry
    )
{
    PDV_NETADAPTER_SYSINFO_CONTEXT context;
    PH_SYSINFO_SECTION section;

    context = PhAllocateZero(sizeof(DV_NETADAPTER_SYSINFO_CONTEXT));
    PhInitializeEvent(&context->DetailsWindowInitializedEvent);
    context->AdapterEntry = PhReferenceObject(AdapterEntry);
    context->AdapterEntry->PendingQuery = TRUE;

    memset(&section, 0, sizeof(PH_SYSINFO_SECTION));
    section.Context = context;
    section.Callback = NetworkDeviceSectionCallback;
    section.Name = PhGetStringRef(context->AdapterEntry->AdapterId.InterfaceGuidString);
    section.Flags = PH_SYSINFO_SECTION_CATEGORY_NETWORK;

    context->SysinfoSection = Pointers->CreateSection(&section);
}
