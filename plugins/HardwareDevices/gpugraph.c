/*
 * Copyright (c) 2022 Winsider Seminars & Solutions, Inc.  All rights reserved.
 *
 * This file is part of System Informer.
 *
 * Authors:
 *
 *     dmex    2022-2026
 *
 */

#include "devices.h"
#include "gpugraphcolors.h"
#include <devguid.h>

PPH_OBJECT_TYPE GraphicsSysinfoEntryType = NULL;
BOOLEAN GraphicsEnableAvxSupport = FALSE;

_Function_class_(PH_GRAPH_MESSAGE_CALLBACK)
BOOLEAN GraphicsDeviceGraphMessageCallback(
    _In_ HWND WindowHandle,
    _In_ ULONG Message,
    _In_ PVOID Parameter1,
    _In_ PVOID Parameter2,
    _In_ PVOID Context
    );

PPH_STRING GraphicsDeviceGetAdapterDescription(
    _Inout_ PDV_GPU_ENTRY Entry
    )
{
    ULONG deviceIndex;
    D3DKMT_HANDLE adapterHandle;
    BOOLEAN npuDevice = FALSE;

    if (NT_SUCCESS(GraphicsOpenAdapterFromDeviceName(&adapterHandle, NULL, PhGetString(Entry->Id.DevicePath))))
    {
        GX_ADAPTER_ATTRIBUTES adapterAttributes;

        if (NT_SUCCESS(GraphicsQueryAdapterAttributes(
            adapterHandle,
            &adapterAttributes
            )))
        {
            npuDevice = !!adapterAttributes.TypeNpu;
        }

        GraphicsCloseAdapterHandle(adapterHandle);
    }

    if (GraphicsQueryDeviceInterfaceAdapterIndex(Entry, &deviceIndex))
    {
        SIZE_T returnLength;
        PH_FORMAT format[2];
        WCHAR formatBuffer[512];

        PhInitFormatS(&format[0], npuDevice ? PhTranslate(L"NPU ") : PhTranslate(L"GPU "));
        PhInitFormatU(&format[1], deviceIndex);

        if (PhFormatToBuffer(format, RTL_NUMBER_OF(format), formatBuffer, sizeof(formatBuffer), &returnLength))
        {
            PH_STRINGREF text;

            text.Buffer = formatBuffer;
            text.Length = returnLength - sizeof(UNICODE_NULL);

            return PhCreateString2(&text);
        }
        else
        {
            return PhFormat(format, RTL_NUMBER_OF(format), 0);
        }
    }
    else
    {
        return PhCreateString(npuDevice ? L"NPU" : L"GPU");
    }
}

VOID GraphicsDeviceSysInfoInitializing(
    _In_ PPH_PLUGIN_SYSINFO_POINTERS Pointers,
    _In_ PDV_GPU_ENTRY DeviceEntry
    )
{
    static PH_INITONCE initOnce = PH_INITONCE_INIT;
    PDV_GPU_SYSINFO_CONTEXT context;
    PH_SYSINFO_SECTION section;

    if (PhBeginInitOnce(&initOnce))
    {
        GraphicsSysinfoEntryType = PhCreateObjectType(L"GpuSysInfoContext", 0, NULL);
        PhEndInitOnce(&initOnce);
    }

    context = PhCreateObjectZero(sizeof(DV_GPU_SYSINFO_CONTEXT), GraphicsSysinfoEntryType);
    PhInitializeEvent(&context->NodeWindowInitializedEvent);
    PhInitializeRundownProtection(&context->NodeWindowRundown);
    context->DeviceEntry = PhReferenceObject(DeviceEntry);

    memset(&section, 0, sizeof(PH_SYSINFO_SECTION));
    section.Context = context;
    section.Callback = GraphicsDeviceSectionCallback;
    section.Name = PhGetStringRef(context->DeviceEntry->Id.DevicePath);
    section.Flags = PH_SYSINFO_SECTION_CATEGORY_GPU;

    context->SysinfoSection = Pointers->CreateSection(&section);
}

static VOID GraphicsDeviceSetGpuChoices(
    _Inout_ PDV_GPU_SYSINFO_CONTEXT Context
    )
{
    PPH_LIST names = GraphicsReferenceNodeNames(Context->DeviceEntry, &Context->NodeGeneration);

    if (names)
    {
        GpuGraphSetChoices(Context->GpuGrid, (PPH_STRING *)names->Items, names->Count);
        PhDereferenceObjects(names->Items, names->Count);
        PhDereferenceObject(names);
    }
    else
    {
        GpuGraphSetChoices(Context->GpuGrid, NULL, 0);
    }
}

VOID GraphicsDeviceCreateGraphs(
    _In_ PDV_GPU_SYSINFO_CONTEXT Context
    )
{
    Context->GpuGrid = PhAllocateZero(sizeof(GPU_GRAPH_GRID));
    GpuGraphCreateControls(
        Context->GpuGrid,
        Context->GpuDialog,
        Context->DeviceEntry->HavePerformanceData,
        GraphicsDeviceGraphMessageCallback,
        Context
        );
    GpuGraphSetFont(Context->GpuGrid, Context->SysinfoSection->Parameters);
    GraphicsDeviceSetGpuChoices(Context);
}

VOID GraphicsDeviceLayoutGraphs(
    _In_ PDV_GPU_SYSINFO_CONTEXT Context
    )
{
    if (Context->GpuGrid)
    {
        GpuGraphLayoutGrid(
            Context->GpuGrid,
            Context->GpuDialog,
            &Context->GpuGraphMarginScaled,
            Context->SysinfoSection->Parameters->WindowDpi
            );
    }
}

static VOID GraphicsDeviceNotifyGpuSlot(
    _In_ PDV_GPU_SYSINFO_CONTEXT Context,
    _Inout_ PGPU_GRAPH_CELL Cell,
    _In_ NMHDR *Header
    )
{
    PDV_GPU_ENTRY entry = Context->DeviceEntry;
    GPU_GRAPH_HISTORY history = { 0 };
    BOOLEAN locked = FALSE;

    if (Header->code != GCN_GETDRAWINFO && Header->code != GCN_GETTOOLTIPTEXT)
        return;

    history.Parameters = Context->SysinfoSection->Parameters;
    history.ScaleGraph = GraphicsEnableScaleGraph;
    history.ScaleText = GraphicsEnableScaleText;
    history.Precision = 2;

    switch (Cell->Source)
    {
    case GPU_SOURCE_DEDICATED:
        history.Memory = &entry->DedicatedHistory;
        history.Limit = entry->DedicatedLimit;
        break;
    case GPU_SOURCE_SHARED:
        history.Memory = &entry->SharedHistory;
        history.Limit = entry->SharedLimit;
        break;
    case GPU_SOURCE_OVERALL:
        history.Usage = &entry->GpuUsageHistory;
        break;
    default:
        PhAcquireQueuedLockShared(&entry->NodeLock);
        locked = TRUE;
        if (Context->NodeGeneration == entry->NodeGeneration && entry->GpuNodesHistory && Cell->Source < entry->NumberOfNodes)
            history.Usage = &entry->GpuNodesHistory[Cell->Source];
        break;
    }

    if (Header->code == GCN_GETDRAWINFO)
        GpuGraphDrawSlot(Context->GpuGrid, Cell, &history, (PPH_GRAPH_GETDRAWINFO)Header);
    else
        GpuGraphGetSlotTooltip(Cell, &history, (PPH_GRAPH_GETTOOLTIPTEXT)Header);

    if (locked)
        PhReleaseQueuedLockShared(&entry->NodeLock);
}

VOID GraphicsDeviceNotifyDedicatedGraph(
    _In_ PDV_GPU_SYSINFO_CONTEXT Context,
    _In_ NMHDR *Header
    )
{
    PPH_GRAPH_STATE state = &Context->GpuGrid->Cells[GpuGraphDedicated].State;

    switch (Header->code)
    {
    case GCN_GETDRAWINFO:
        {
            PPH_GRAPH_GETDRAWINFO getDrawInfo = (PPH_GRAPH_GETDRAWINFO)Header;
            PPH_GRAPH_DRAW_INFO drawInfo = getDrawInfo->DrawInfo;

            drawInfo->Flags = PH_GRAPH_USE_GRID_X | PH_GRAPH_USE_GRID_Y | (GraphicsEnableScaleText ? PH_GRAPH_LABEL_MAX_Y : 0);
            Context->SysinfoSection->Parameters->ColorSetupFunction(drawInfo, GpuGraphGetColorSetting(SETTING_COLOR_PRIVATE), 0, Context->SysinfoSection->Parameters->WindowDpi);

            PhGraphStateGetDrawInfo(
                state,
                getDrawInfo,
                Context->DeviceEntry->DedicatedHistory.Count
                );

            if (!state->Valid)
            {
                FLOAT max = 0;

                if (Context->DeviceEntry->DedicatedLimit != 0 && !GraphicsEnableScaleGraph)
                {
                    max = (FLOAT)Context->DeviceEntry->DedicatedLimit;
                }

                {
                    FLOAT dataMax;

                    PhCopyConvertCircularBufferULONG64(&Context->DeviceEntry->DedicatedHistory, state->Data1, drawInfo->LineDataCount);

                    dataMax = PhMaxMemorySingles(state->Data1, drawInfo->LineDataCount);

                    if (max < dataMax)
                        max = dataMax;
                }

                if (max != 0)
                {
                    PhDivideSinglesBySingle(state->Data1, max, drawInfo->LineDataCount);
                }

                if (GraphicsEnableScaleText)
                {
                    drawInfo->LabelYFunction = PhSiSizeLabelYFunction;
                    drawInfo->LabelYFunctionParameter = max;
                }

                state->Valid = TRUE;
            }
        }
        break;
    case GCN_GETTOOLTIPTEXT:
        {
            PPH_GRAPH_GETTOOLTIPTEXT getTooltipText = (PPH_GRAPH_GETTOOLTIPTEXT)Header;

            if (getTooltipText->Index < getTooltipText->TotalCount)
            {
                if (state->TooltipIndex != getTooltipText->Index)
                {
                    ULONG64 usedPages;
                    PH_FORMAT format[3];

                    usedPages = PhGetItemCircularBuffer_ULONG64(&Context->DeviceEntry->DedicatedHistory, getTooltipText->Index);

                    // Dedicated Memory: %s\n%s
                    PhInitFormatSize(&format[0], usedPages);
                    PhInitFormatC(&format[1], L'\n');
                    PhInitFormatSR(&format[2], PH_AUTO_T(PH_STRING, PhGetStatisticsTimeString(NULL, getTooltipText->Index))->sr);

                    PhMoveReference(&state->TooltipText, PhFormat(format, RTL_NUMBER_OF(format), 0));
                }

                getTooltipText->Text = PhGetStringRef(state->TooltipText);
            }
        }
        break;
    }
}

VOID GraphicsDeviceNotifySharedGraph(
    _In_ PDV_GPU_SYSINFO_CONTEXT Context,
    _In_ NMHDR *Header
    )
{
    PPH_GRAPH_STATE state = &Context->GpuGrid->Cells[GpuGraphShared].State;

    switch (Header->code)
    {
    case GCN_GETDRAWINFO:
        {
            PPH_GRAPH_GETDRAWINFO getDrawInfo = (PPH_GRAPH_GETDRAWINFO)Header;
            PPH_GRAPH_DRAW_INFO drawInfo = getDrawInfo->DrawInfo;

            drawInfo->Flags = PH_GRAPH_USE_GRID_X | PH_GRAPH_USE_GRID_Y | PH_GRAPH_USE_LINE_2 | (GraphicsEnableScaleText ? PH_GRAPH_LABEL_MAX_Y : 0);
            if (PhGetIntegerSetting(SETTING_TASK_MANAGER_COLORS))
                Context->SysinfoSection->Parameters->ColorSetupFunction(drawInfo, GPU_GRAPH_SHARED_COLOR, GPU_GRAPH_DEDICATED_COLOR, Context->SysinfoSection->Parameters->WindowDpi);
            else
                Context->SysinfoSection->Parameters->ColorSetupFunction(drawInfo, PhGetIntegerSetting(SETTING_COLOR_PHYSICAL), PhGetIntegerSetting(SETTING_COLOR_CPU_KERNEL), Context->SysinfoSection->Parameters->WindowDpi);

            PhGraphStateGetDrawInfo(
                state,
                getDrawInfo,
                Context->DeviceEntry->CommitHistory.Count
                );

            if (!state->Valid)
            {
                FLOAT max = 1024 * 1024;

                {
                    FLOAT max1;
                    FLOAT max2;

                    PhCopyConvertCircularBufferULONG64(&Context->DeviceEntry->SharedHistory, state->Data1, drawInfo->LineDataCount);
                    PhCopyConvertCircularBufferULONG64(&Context->DeviceEntry->CommitHistory, state->Data2, drawInfo->LineDataCount);

                    max1 = PhMaxMemorySingles(state->Data1, drawInfo->LineDataCount);
                    max2 = PhMaxMemorySingles(state->Data2, drawInfo->LineDataCount);

                    if (max < max1)
                        max = max1;
                    if (max < max2)
                        max = max2;
                }

                max = max * 2;

                if (max != 0)
                {
                    PhDivideSinglesBySingle(state->Data1, max, drawInfo->LineDataCount);
                    PhDivideSinglesBySingle(state->Data2, max, drawInfo->LineDataCount);
                }

                if (GraphicsEnableScaleText)
                {
                    drawInfo->LabelYFunction = PhSiSizeLabelYFunction;
                    drawInfo->LabelYFunctionParameter = max;
                }

                state->Valid = TRUE;
            }
        }
        break;
    case GCN_GETTOOLTIPTEXT:
        {
            PPH_GRAPH_GETTOOLTIPTEXT getTooltipText = (PPH_GRAPH_GETTOOLTIPTEXT)Header;

            if (getTooltipText->Index < getTooltipText->TotalCount)
            {
                if (state->TooltipIndex != getTooltipText->Index)
                {
                    ULONG64 shared;
                    ULONG64 commit;
                    PH_FORMAT format[8];

                    shared = PhGetItemCircularBuffer_ULONG64(&Context->DeviceEntry->SharedHistory, getTooltipText->Index);
                    commit = PhGetItemCircularBuffer_ULONG64(&Context->DeviceEntry->CommitHistory, getTooltipText->Index);

                    // Shared Memory: %s\n%s
                    PhInitFormatS(&format[0], PhTranslate(L"Shared: "));
                    PhInitFormatSize(&format[1], shared);
                    PhInitFormatS(&format[2], PhTranslate(L"\nCommit: "));
                    PhInitFormatSize(&format[3], commit);
                    PhInitFormatS(&format[4], PhTranslate(L"\nTotal: "));
                    PhInitFormatSize(&format[5], shared + commit);
                    PhInitFormatC(&format[6], L'\n');
                    PhInitFormatSR(&format[7], PH_AUTO_T(PH_STRING, PhGetStatisticsTimeString(NULL, getTooltipText->Index))->sr);

                    PhMoveReference(&state->TooltipText, PhFormat(format, RTL_NUMBER_OF(format), 0));
                }

                getTooltipText->Text = PhGetStringRef(state->TooltipText);
            }
        }
        break;
    }
}

PPH_STRING GraphicsDevicePowerLabelYFunction(
    _In_ PPH_GRAPH_DRAW_INFO DrawInfo,
    _In_ ULONG DataIndex,
    _In_ FLOAT Value,
    _In_ FLOAT Parameter
    )
{
    PH_FORMAT format[2];

    PhInitFormatF(&format[0], Value * Parameter, 1);
    PhInitFormatC(&format[1], L'%');

    return PhFormat(format, RTL_NUMBER_OF(format), 0);
}

VOID GraphicsDeviceNotifyPowerUsageGraph(
    _In_ PDV_GPU_SYSINFO_CONTEXT Context,
    _In_ NMHDR* Header
    )
{
    PPH_GRAPH_STATE state = &Context->GpuGrid->Cells[GpuGraphPower].State;

    switch (Header->code)
    {
    case GCN_GETDRAWINFO:
        {
            PPH_GRAPH_GETDRAWINFO getDrawInfo = (PPH_GRAPH_GETDRAWINFO)Header;
            PPH_GRAPH_DRAW_INFO drawInfo = getDrawInfo->DrawInfo;
            ULONG i;

            drawInfo->Flags = PH_GRAPH_USE_GRID_X | PH_GRAPH_USE_GRID_Y | (GraphicsEnableScaleText ? PH_GRAPH_LABEL_MAX_Y : 0);
            Context->SysinfoSection->Parameters->ColorSetupFunction(drawInfo, GpuGraphGetColorSetting(SETTING_COLOR_POWER_USAGE), 0, Context->SysinfoSection->Parameters->WindowDpi);

            PhGraphStateGetDrawInfo(
                state,
                getDrawInfo,
                Context->DeviceEntry->PowerHistory.Count
                );

            if (!state->Valid)
            {
                FLOAT max = 100.0f;

                for (i = 0; i < drawInfo->LineDataCount; i++)
                {
                    FLOAT data = state->Data1[i] = PhGetItemCircularBuffer_FLOAT(&Context->DeviceEntry->PowerHistory, i);

                    if (max < data)
                        max = data;
                }

                if (max != 0)
                {
                    PhDivideSinglesBySingle(state->Data1, max, drawInfo->LineDataCount);
                }

                if (GraphicsEnableScaleText)
                {
                    drawInfo->LabelYFunction = GraphicsDevicePowerLabelYFunction;
                    drawInfo->LabelYFunctionParameter = max;
                }

                state->Valid = TRUE;
            }
        }
        break;
    case GCN_GETTOOLTIPTEXT:
        {
            PPH_GRAPH_GETTOOLTIPTEXT getTooltipText = (PPH_GRAPH_GETTOOLTIPTEXT)Header;

            if (getTooltipText->Index < getTooltipText->TotalCount)
            {
                if (state->TooltipIndex != getTooltipText->Index)
                {
                    FLOAT powerUsage;
                    PH_FORMAT format[4];

                    powerUsage = PhGetItemCircularBuffer_FLOAT(&Context->DeviceEntry->PowerHistory, getTooltipText->Index);

                    PhInitFormatF(&format[0], powerUsage, 1);
                    PhInitFormatC(&format[1], L'%');
                    PhInitFormatC(&format[2], L'\n');
                    PhInitFormatSR(&format[3], PH_AUTO_T(PH_STRING, PhGetStatisticsTimeString(NULL, getTooltipText->Index))->sr);

                    PhMoveReference(&state->TooltipText, PhFormat(format, RTL_NUMBER_OF(format), 0));
                }

                getTooltipText->Text = PhGetStringRef(state->TooltipText);
            }
        }
        break;
    }
}

PPH_STRING GraphicsDeviceTemperatureLabelYFunction(
    _In_ PPH_GRAPH_DRAW_INFO DrawInfo,
    _In_ ULONG DataIndex,
    _In_ FLOAT Value,
    _In_ FLOAT Parameter
    )
{
    PH_FORMAT format[2];

    PhInitFormatF(&format[0], Value * Parameter, 1);
    PhInitFormatS(&format[1], L"\u00b0C\n");

    return PhFormat(format, RTL_NUMBER_OF(format), 0);
}

VOID GraphicsDeviceNotifyTemperatureGraph(
    _In_ PDV_GPU_SYSINFO_CONTEXT Context,
    _In_ NMHDR* Header
    )
{
    PPH_GRAPH_STATE state = &Context->GpuGrid->Cells[GpuGraphTemperature].State;

    switch (Header->code)
    {
    case GCN_GETDRAWINFO:
        {
            PPH_GRAPH_GETDRAWINFO getDrawInfo = (PPH_GRAPH_GETDRAWINFO)Header;
            PPH_GRAPH_DRAW_INFO drawInfo = getDrawInfo->DrawInfo;
            ULONG i;

            drawInfo->Flags = PH_GRAPH_USE_GRID_X | PH_GRAPH_USE_GRID_Y | (GraphicsEnableScaleText ? PH_GRAPH_LABEL_MAX_Y : 0);
            Context->SysinfoSection->Parameters->ColorSetupFunction(drawInfo, GpuGraphGetColorSetting(SETTING_COLOR_TEMPERATURE), 0, Context->SysinfoSection->Parameters->WindowDpi);

            PhGraphStateGetDrawInfo(
                state,
                getDrawInfo,
                Context->DeviceEntry->TemperatureHistory.Count
                );

            if (!state->Valid)
            {
                FLOAT max = 100.0f;

                for (i = 0; i < drawInfo->LineDataCount; i++)
                {
                    FLOAT data = state->Data1[i] = PhGetItemCircularBuffer_FLOAT(&Context->DeviceEntry->TemperatureHistory, i);

                    if (max < data)
                        max = data;
                }

                if (max != 0)
                {
                    PhDivideSinglesBySingle(state->Data1, max, drawInfo->LineDataCount);
                }

                if (GraphicsEnableScaleText)
                {
                    drawInfo->LabelYFunction = GraphicsDeviceTemperatureLabelYFunction;
                    drawInfo->LabelYFunctionParameter = max;
                }

                state->Valid = TRUE;
            }
        }
        break;
    case GCN_GETTOOLTIPTEXT:
        {
            PPH_GRAPH_GETTOOLTIPTEXT getTooltipText = (PPH_GRAPH_GETTOOLTIPTEXT)Header;

            if (getTooltipText->Index < getTooltipText->TotalCount)
            {
                if (state->TooltipIndex != getTooltipText->Index)
                {
                    FLOAT temp;
                    PH_FORMAT format[3];

                    temp = PhGetItemCircularBuffer_FLOAT(&Context->DeviceEntry->TemperatureHistory, getTooltipText->Index);

                    //if (PhGetIntegerSetting(SETTING_NAME_ENABLE_FAHRENHEIT))
                    //{
                    //    PhInitFormatF(&format[0], (temp * 1.8 + 32), 1);
                    //    PhInitFormatS(&format[1], L"\u00b0F\n");
                    //    PhInitFormatSR(&format[2], PH_AUTO_T(PH_STRING, PhGetStatisticsTimeString(NULL, getTooltipText->Index))->sr);
                    //}
                    //else
                    {
                        PhInitFormatF(&format[0], temp, 1);
                        PhInitFormatS(&format[1], L"\u00b0C\n");
                        PhInitFormatSR(&format[2], PH_AUTO_T(PH_STRING, PhGetStatisticsTimeString(NULL, getTooltipText->Index))->sr);
                    }

                    PhMoveReference(&state->TooltipText, PhFormat(format, RTL_NUMBER_OF(format), 0));
                }

                getTooltipText->Text = PhGetStringRef(state->TooltipText);
            }
        }
        break;
    }
}

PPH_STRING GraphicsDeviceFanLabelYFunction(
    _In_ PPH_GRAPH_DRAW_INFO DrawInfo,
    _In_ ULONG DataIndex,
    _In_ FLOAT Value,
    _In_ FLOAT Parameter
    )
{
    PH_FORMAT format[2];

    PhInitFormatU(&format[0], (ULONG)(Value * Parameter));
    PhInitFormatS(&format[1], PhTranslate(L" RPM\n"));

    return PhFormat(format, RTL_NUMBER_OF(format), 0);
}

VOID GraphicsDeviceNotifyFanRpmGraph(
    _In_ PDV_GPU_SYSINFO_CONTEXT Context,
    _In_ NMHDR* Header
    )
{
    PPH_GRAPH_STATE state = &Context->GpuGrid->Cells[GpuGraphFan].State;

    switch (Header->code)
    {
    case GCN_GETDRAWINFO:
        {
            PPH_GRAPH_GETDRAWINFO getDrawInfo = (PPH_GRAPH_GETDRAWINFO)Header;
            PPH_GRAPH_DRAW_INFO drawInfo = getDrawInfo->DrawInfo;
            ULONG i;

            drawInfo->Flags = PH_GRAPH_USE_GRID_X | PH_GRAPH_USE_GRID_Y | (GraphicsEnableScaleText ? PH_GRAPH_LABEL_MAX_Y : 0);
            Context->SysinfoSection->Parameters->ColorSetupFunction(drawInfo, GpuGraphGetColorSetting(SETTING_COLOR_FAN_RPM), 0, Context->SysinfoSection->Parameters->WindowDpi);

            PhGraphStateGetDrawInfo(
                state,
                getDrawInfo,
                Context->DeviceEntry->FanHistory.Count
                );

            if (!state->Valid)
            {
                FLOAT max = 1000.0f;

                if (GraphicsEnableAvxSupport && drawInfo->LineDataCount > 128)
                {
                    FLOAT data;

                    PhCopyConvertCircularBufferULONG(
                        &Context->DeviceEntry->FanHistory,
                        state->Data1,
                        drawInfo->LineDataCount
                        );

                    data = PhMaxMemorySingles(
                        state->Data1,
                        drawInfo->LineDataCount
                        );

                    if (max < data)
                        max = data;
                }
                else
                {
                    for (i = 0; i < drawInfo->LineDataCount; i++)
                    {
                        FLOAT data = state->Data1[i] = (FLOAT)PhGetItemCircularBuffer_ULONG(&Context->DeviceEntry->FanHistory, i);

                        if (max < data)
                            max = data;
                    }
                }

                if (max != 0)
                {
                    PhDivideSinglesBySingle(state->Data1, max, drawInfo->LineDataCount);
                }

                if (GraphicsEnableScaleText)
                {
                    drawInfo->LabelYFunction = GraphicsDeviceFanLabelYFunction;
                    drawInfo->LabelYFunctionParameter = max;
                }

                state->Valid = TRUE;
            }
        }
        break;
    case GCN_GETTOOLTIPTEXT:
        {
            PPH_GRAPH_GETTOOLTIPTEXT getTooltipText = (PPH_GRAPH_GETTOOLTIPTEXT)Header;

            if (getTooltipText->Index < getTooltipText->TotalCount)
            {
                if (state->TooltipIndex != getTooltipText->Index)
                {
                    ULONG rpm;
                    PH_FORMAT format[3];

                    rpm = PhGetItemCircularBuffer_ULONG(&Context->DeviceEntry->FanHistory, getTooltipText->Index);

                    PhInitFormatU(&format[0], rpm);
                    PhInitFormatS(&format[1], PhTranslate(L" RPM\n"));
                    PhInitFormatSR(&format[2], PH_AUTO_T(PH_STRING, PhGetStatisticsTimeString(NULL, getTooltipText->Index))->sr);

                    PhMoveReference(&state->TooltipText, PhFormat(format, RTL_NUMBER_OF(format), 0));
                }

                getTooltipText->Text = PhGetStringRef(state->TooltipText);
            }
        }
        break;
    }
}

static VOID GraphicsDeviceUpdateGraphs(
    _In_ PDV_GPU_SYSINFO_CONTEXT Context,
    _In_ BOOLEAN Tick
    )
{
    if (Context->GpuGrid->Count == GpuGraphPower && Context->DeviceEntry->HavePerformanceData)
    {
        GpuGraphCreateControls(Context->GpuGrid, Context->GpuDialog, TRUE, GraphicsDeviceGraphMessageCallback, Context);
        GpuGraphSetFont(Context->GpuGrid, Context->SysinfoSection->Parameters);
        GraphicsDeviceLayoutGraphs(Context);
    }

    if (Context->NodeGeneration != ReadULongAcquire(&Context->DeviceEntry->NodeGeneration))
        GraphicsDeviceSetGpuChoices(Context);

    GpuGraphUpdateGrid(Context->GpuGrid, Context->DeviceEntry->GpuUsageHistory.Count, Tick);
}

VOID GraphicsDeviceUpdatePanel(
    _In_ PDV_GPU_SYSINFO_CONTEXT Context
    )
{
    if (!Context->GpuGrid || !Context->GpuPanel)
        return;

    GpuGraphUpdateMemoryLabels(
        Context->GpuGrid->Cells[GpuGraphDedicated].Label,
        PhTranslate(L"Dedicated memory:"),
        Context->GpuPanelDedicatedUsageLabel,
        Context->GpuPanelDedicatedLimitLabel,
        Context->DeviceEntry->CurrentDedicatedUsage,
        Context->DeviceEntry->DedicatedLimit
        );
    GpuGraphUpdateMemoryLabels(
        Context->GpuGrid->Cells[GpuGraphShared].Label,
        PhTranslate(L"Shared memory:"),
        Context->GpuPanelSharedUsageLabel,
        Context->GpuPanelSharedLimitLabel,
        Context->DeviceEntry->CurrentSharedUsage,
        Context->DeviceEntry->SharedLimit
        );
}

static VOID GraphicsDeviceSetPanelSubtitle(
    _Inout_ PPH_SYSINFO_DRAW_PANEL Panel,
    _In_ PDV_GPU_ENTRY Entry
    )
{
    PH_STRINGREF name = PhGetStringRef(ReadPointerAcquire(&Entry->DeviceName));
    FLOAT temperature = Entry->CurrentTemperature;
    BOOLEAN showTemperature = Entry->HavePerformanceData && temperature > 0.0f;
    ULONG64 limit = Entry->DedicatedLimit;
    ULONG64 usage = Entry->CurrentDedicatedUsage;
    PH_FORMAT format[8];
    ULONG count = 0;

    // 共有メモリのみのアダプターも、使用量ではなく容量を基準に表示を選ぶ。
    if (!limit && (Entry->SharedLimit || !usage))
    {
        limit = Entry->SharedLimit;
        usage = Entry->CurrentSharedUsage;
    }

    // ドライバーの表示名に改行が含まれても、統計を必ず 2 行目に置く。
    for (SIZE_T i = 0; i < name.Length / sizeof(WCHAR); i++)
    {
        if (name.Buffer[i] == L'\r' || name.Buffer[i] == L'\n' || name.Buffer[i] == UNICODE_NULL)
        {
            name.Length = i * sizeof(WCHAR);
            break;
        }
    }

    // 機種名と温度を取得できない場合は、従来の使用率とメモリの 2 行表示を保つ。
    if (!name.Length && !showTemperature && limit)
    {
        GpuGraphSetPanelSubtitle(
            Panel,
            Entry->CurrentGpuUsage,
            0,
            Entry->CurrentDedicatedUsage,
            Entry->DedicatedLimit,
            Entry->CurrentSharedUsage,
            Entry->SharedLimit
            );
        return;
    }

    if (name.Length)
        PhInitFormatSR(&format[count++], name);
    else
        PhInitFormatS(&format[count++], PhTranslate(L"Unknown"));

    PhInitFormatC(&format[count++], L'\n');
    PhInitFormatF(&format[count++], Entry->CurrentGpuUsage * 100.0f, 0);
    PhInitFormatC(&format[count++], L'%');

    if (showTemperature)
    {
        PhInitFormatS(&format[count++], L" (");
        PhInitFormatF(&format[count++], temperature, 0);
        PhInitFormatS(&format[count++], L"\u00b0C)");
    }
    else if (limit || usage)
    {
        PhInitFormatC(&format[count++], L' ');
        GpuGraphInitMemorySize(&format[count++], usage);
        if (limit)
        {
            PhInitFormatS(&format[count++], L" / ");
            PhInitFormatSizeWithPrecision(&format[count++], limit, 1);
        }
    }

    Panel->SubTitle = PhFormat(format, count, 0);
}

BOOLEAN GraphicsDeviceSectionCallback(
    _In_ PPH_SYSINFO_SECTION Section,
    _In_ PH_SYSINFO_SECTION_MESSAGE Message,
    _In_ PVOID Parameter1,
    _In_ PVOID Parameter2
    )
{
    PDV_GPU_SYSINFO_CONTEXT context = (PDV_GPU_SYSINFO_CONTEXT)Section->Context;

    switch (Message)
    {
    case SysInfoDestroy:
        {
            if (context->Description)
            {
                PhDereferenceObject(context->Description);
                context->Description = NULL;
            }

            if (context->GpuDialog)
            {
                GpuGraphDeleteGrid(context->GpuGrid);
                PhFree(context->GpuGrid);
                context->GpuGrid = NULL;
                context->GpuDialog = NULL;
            }

            if (context->DeviceEntry)
            {
                PhDereferenceObject(context->DeviceEntry);
                context->DeviceEntry = NULL;
            }

            PhDereferenceObject(context);
        }
        return TRUE;
    case SysInfoTick:
        {
            if (context->GpuDialog && IsWindowVisible(context->GpuDialog))
            {
                GraphicsDeviceUpdateGraphs(context, TRUE);
                GraphicsDeviceUpdatePanel(context);
            }
        }
        return TRUE;
    case SysInfoViewChanging:
        {
            PH_SYSINFO_VIEW_TYPE view = (PH_SYSINFO_VIEW_TYPE)PtrToUlong(Parameter1);
            PPH_SYSINFO_SECTION section = (PPH_SYSINFO_SECTION)Parameter2;

            if (view == SysInfoSummaryView || section != Section)
                return TRUE;

            if (context->GpuDialog)
            {
                GraphicsDeviceUpdateGraphs(context, FALSE);
                GraphicsDeviceUpdatePanel(context);
            }
        }
        return TRUE;
    case SysInfoCreateDialog:
        {
            PPH_SYSINFO_CREATE_DIALOG createDialog = Parameter1;

            createDialog->Instance = PluginInstance->DllBase;
            createDialog->Template = MAKEINTRESOURCE(IDD_GPUDEVICE_DIALOG);
            createDialog->DialogProc = GraphicsDeviceDialogProc;
            createDialog->Parameter = context;
        }
        return TRUE;
    case SysInfoGraphGetDrawInfo:
        {
            PPH_GRAPH_DRAW_INFO drawInfo = Parameter1;

            drawInfo->Flags = PH_GRAPH_USE_GRID_X | PH_GRAPH_USE_GRID_Y | (GraphicsEnableScaleText ? PH_GRAPH_LABEL_MAX_Y : 0);
            Section->Parameters->ColorSetupFunction(drawInfo, GpuGraphGetColorSetting(SETTING_COLOR_CPU_KERNEL), 0, Section->Parameters->WindowDpi);
            PhGetDrawInfoGraphBuffers(&Section->GraphState.Buffers, drawInfo, context->DeviceEntry->GpuUsageHistory.Count);

            if (!Section->GraphState.Valid)
            {
                PhCopyCircularBuffer_FLOAT(&context->DeviceEntry->GpuUsageHistory, Section->GraphState.Data1, drawInfo->LineDataCount);

                if (GraphicsEnableScaleGraph)
                {
                    FLOAT max = 0;

                    for (ULONG i = 0; i < drawInfo->LineDataCount; i++)
                    {
                        FLOAT data = Section->GraphState.Data1[i];

                        if (max < data)
                            max = data;
                    }

                    if (max != 0)
                    {
                        PhDivideSinglesBySingle(Section->GraphState.Data1, max, drawInfo->LineDataCount);
                    }

                    if (GraphicsEnableScaleText)
                    {
                        drawInfo->LabelYFunction = PhSiDoubleLabelYFunction;
                        drawInfo->LabelYFunctionParameter = max;
                    }
                }
                else
                {
                    if (GraphicsEnableScaleText)
                    {
                        drawInfo->LabelYFunction = PhSiDoubleLabelYFunction;
                        drawInfo->LabelYFunctionParameter = 1.0f;
                    }
                }

                Section->GraphState.Valid = TRUE;
            }
        }
        return TRUE;
    case SysInfoGraphGetTooltipText:
        {
            PPH_SYSINFO_GRAPH_GET_TOOLTIP_TEXT getTooltipText = Parameter1;
            FLOAT gpu;
            PH_FORMAT format[3];

            gpu = PhGetItemCircularBuffer_FLOAT(&context->DeviceEntry->GpuUsageHistory, getTooltipText->Index);

            // %.2f%%%s\n%s
            PhInitFormatF(&format[0], gpu * 100, 2);
            PhInitFormatS(&format[1], L"%\n");
            PhInitFormatSR(&format[2], PH_AUTO_T(PH_STRING, PhGetStatisticsTimeString(NULL, getTooltipText->Index))->sr);

            PhMoveReference(&Section->GraphState.TooltipText, PhFormat(format, RTL_NUMBER_OF(format), 0));

            getTooltipText->Text = PhGetStringRef(Section->GraphState.TooltipText);
        }
        return TRUE;
    case SysInfoGraphDrawPanel:
        {
            PPH_SYSINFO_DRAW_PANEL drawPanel = Parameter1;

            if (!drawPanel)
                break;

            if (PhIsNullOrEmptyString(context->Description))
            {
                PhMoveReference(&context->Description, GraphicsDeviceGetAdapterDescription(context->DeviceEntry));
            }

            if (!PhIsNullOrEmptyString(context->Description))
            {
                drawPanel->Title = PhReferenceObject(context->Description);
            }

            GraphicsDeviceSetPanelSubtitle(drawPanel, context->DeviceEntry);
        }
        return TRUE;
    }

    return FALSE;
}

_Function_class_(PH_GRAPH_MESSAGE_CALLBACK)
BOOLEAN GraphicsDeviceGraphMessageCallback(
    _In_ HWND WindowHandle,
    _In_ ULONG Message,
    _In_ PVOID Parameter1,
    _In_ PVOID Parameter2,
    _In_ PVOID Context
    )
{
    PDV_GPU_SYSINFO_CONTEXT context = (PDV_GPU_SYSINFO_CONTEXT)Context;
    NMHDR *header = (NMHDR *)Parameter1;
    ULONG index = (ULONG)header->idFrom - GPU_GRAPH_ID_BASE;

    if (!context->GpuGrid || index >= context->GpuGrid->Count)
        return FALSE;

    switch (index)
    {
    case GpuGraphDedicated:
        GraphicsDeviceNotifyDedicatedGraph(context, header);
        break;
    case GpuGraphShared:
        GraphicsDeviceNotifySharedGraph(context, header);
        break;
    case GpuGraphPower:
        GraphicsDeviceNotifyPowerUsageGraph(context, header);
        break;
    case GpuGraphTemperature:
        GraphicsDeviceNotifyTemperatureGraph(context, header);
        break;
    case GpuGraphFan:
        GraphicsDeviceNotifyFanRpmGraph(context, header);
        break;
    default:
        GraphicsDeviceNotifyGpuSlot(context, &context->GpuGrid->Cells[index], header);
        break;
    }

    return TRUE;
}

INT_PTR CALLBACK GraphicsDeviceDialogProc(
    _In_ HWND WindowHandle,
    _In_ UINT WindowMessage,
    _In_ WPARAM wParam,
    _In_ LPARAM lParam
    )
{
    PDV_GPU_SYSINFO_CONTEXT context = NULL;

    if (WindowMessage == WM_INITDIALOG)
    {
        context = (PDV_GPU_SYSINFO_CONTEXT)lParam;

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
            PPH_STRING deviceName;

            context->GpuDialog = WindowHandle;

            PhInitializeLayoutManager(&context->GpuLayoutManager, WindowHandle);
            PhAddLayoutItem(&context->GpuLayoutManager, GetDlgItem(WindowHandle, IDC_GPUNAME), NULL, PH_ANCHOR_LEFT | PH_ANCHOR_TOP | PH_ANCHOR_RIGHT | PH_LAYOUT_FORCE_INVALIDATE);

            SetWindowFont(GetDlgItem(WindowHandle, IDC_TITLE), context->SysinfoSection->Parameters->LargeFont, FALSE);
            SetWindowFont(GetDlgItem(WindowHandle, IDC_GPUNAME), context->SysinfoSection->Parameters->MediumFont, FALSE);

            if (PhIsNullOrEmptyString(context->Description))
                PhMoveReference(&context->Description, GraphicsDeviceGetAdapterDescription(context->DeviceEntry));

            PhSetDialogItemText(WindowHandle, IDC_TITLE, PhGetString(context->Description));

            // Show the adapter name below the title. Leave it blank when the device cannot be
            // resolved rather than echoing the title text, which would show "GPU N" twice. (dmex)
            if (deviceName = PH_AUTO_T(PH_STRING, GraphicsDeviceGetName(context->DeviceEntry)))
                PhSetDialogItemText(WindowHandle, IDC_GPUNAME, PhGetString(deviceName));
            else
                PhSetDialogItemText(WindowHandle, IDC_GPUNAME, PhTranslate(L"Unknown"));

            context->GpuPanel = HardwareDeviceCreatePanel(
                &context->GpuLayoutManager,
                MAKEINTRESOURCE(IDD_GPUDEVICE_PANEL),
                GraphicsDevicePanelDialogProc,
                context,
                &context->GpuGraphMargin
                );
            context->GpuGraphMarginScaled = context->GpuGraphMargin;
            PhGetMarginDpiValue(&context->GpuGraphMarginScaled, context->SysinfoSection->Parameters->WindowDpi, TRUE);

            GraphicsDeviceCreateGraphs(context);
            GraphicsDeviceLayoutGraphs(context);
            GraphicsDeviceUpdateGraphs(context, FALSE);
            GraphicsDeviceUpdatePanel(context);

            PhInitializeWindowTheme(WindowHandle, !!PhGetIntegerSetting(SETTING_ENABLE_THEME_SUPPORT));
        }
        break;
    case WM_COMMAND:
        if (HIWORD(wParam) == CBN_SELCHANGE && context->GpuGrid)
            return GpuGraphSelectSource(context->GpuGrid, (HWND)lParam);
        break;
    case WM_DESTROY:
        {
            PhDeleteLayoutManager(&context->GpuLayoutManager);
        }
        break;
    case WM_NCDESTROY:
        {
            PhRemoveWindowContext(WindowHandle, PH_WINDOW_CONTEXT_DEFAULT);
        }
        break;
    case WM_DPICHANGED_AFTERPARENT:
        {
            GpuGraphSetFont(context->GpuGrid, context->SysinfoSection->Parameters);

            context->GpuGraphMarginScaled = context->GpuGraphMargin;
            PhGetMarginDpiValue(&context->GpuGraphMarginScaled, context->SysinfoSection->Parameters->WindowDpi, TRUE);

            if (context->SysinfoSection->Parameters->LargeFont)
            {
                SetWindowFont(GetDlgItem(WindowHandle, IDC_TITLE), context->SysinfoSection->Parameters->LargeFont, FALSE);
            }

            if (context->SysinfoSection->Parameters->MediumFont)
            {
                SetWindowFont(GetDlgItem(WindowHandle, IDC_GPUNAME), context->SysinfoSection->Parameters->MediumFont, FALSE);
            }

            PhLayoutManagerUpdate(&context->GpuLayoutManager, context->SysinfoSection->Parameters->WindowDpi);
            PhLayoutManagerLayout(&context->GpuLayoutManager);
            GraphicsDeviceLayoutGraphs(context);
        }
        break;
    case WM_SIZE:
        {
            PhLayoutManagerLayout(&context->GpuLayoutManager);

            GraphicsDeviceLayoutGraphs(context);
        }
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

static PPH_STRING GraphicsDeviceFormatPciLocation(
    _In_ PCPH_STRINGREF Location
    )
{
    static const WCHAR prefix[] = L"PCI bus %1, device %2, function %3;(";
    SIZE_T offset = RTL_NUMBER_OF(prefix) - 1;
    SIZE_T length = Location->Length / sizeof(WCHAR);
    ULONG values[3];

    // 未展開の PCI 書式だけを認識し、プロパティ自体は書式文字列に使わない。
    if (Location->Length % sizeof(WCHAR) || length < offset ||
        memcmp(Location->Buffer, prefix, offset * sizeof(WCHAR)) != 0)
    {
        return NULL;
    }

    for (ULONG i = 0; i < RTL_NUMBER_OF(values); i++)
    {
        SIZE_T start = offset;
        ULONG value = 0;
        WCHAR delimiter = i == 2 ? L')' : L',';

        while (offset < length && Location->Buffer[offset] >= L'0' && Location->Buffer[offset] <= L'9')
        {
            ULONG digit = (ULONG)(Location->Buffer[offset] - L'0');

            if (value > (ULONG_MAX - digit) / 10)
                return NULL;

            value = value * 10 + digit;
            offset++;
        }

        if (offset == start || offset == length || Location->Buffer[offset] != delimiter)
            return NULL;

        values[i] = value;
        offset++;
    }

    if (offset != length)
        return NULL;

    return PhFormatString(PhTranslate(L"PCI bus %lu, device %lu, function %lu"), values[0], values[1], values[2]);
}

static VOID GraphicsDeviceInitializeDriver(
    _In_ HWND WindowHandle,
    _In_ PDV_GPU_ENTRY Entry
    )
{
    PPH_STRING driverDate = NULL;
    PPH_STRING driverVersion = NULL;
    PPH_STRING location = NULL;

    if (!PhIsNullOrEmptyString(Entry->Id.DevicePath) && GraphicsQueryDeviceProperties(
        Entry->Id.DevicePath->Buffer,
        NULL,
        &driverDate,
        &driverVersion,
        &location,
        NULL,
        NULL
        ))
    {
        // 取得できない項目はダイアログの既定値を残す。
        if (!PhIsNullOrEmptyString(driverVersion))
            PhSetDialogItemText(WindowHandle, IDC_GPU_DRIVER_VERSION, driverVersion->Buffer);
        if (!PhIsNullOrEmptyString(driverDate))
            PhSetDialogItemText(WindowHandle, IDC_GPU_DRIVER_DATE, driverDate->Buffer);
        if (!PhIsNullOrEmptyString(location))
        {
            PPH_STRING formatted = GraphicsDeviceFormatPciLocation(&location->sr);

            PhSetDialogItemText(WindowHandle, IDC_GPU_LOCATION, PhGetStringOrDefault(formatted, location->Buffer));
            PhClearReference(&formatted);
        }
    }

    PhClearReference(&driverDate);
    PhClearReference(&driverVersion);
    PhClearReference(&location);
}

INT_PTR CALLBACK GraphicsDevicePanelDialogProc(
    _In_ HWND WindowHandle,
    _In_ UINT WindowMessage,
    _In_ WPARAM wParam,
    _In_ LPARAM lParam
    )
{
    PDV_GPU_SYSINFO_CONTEXT context = NULL;

    if (WindowMessage == WM_INITDIALOG)
    {
        context = (PDV_GPU_SYSINFO_CONTEXT)lParam;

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

            context->GpuPanelDedicatedUsageLabel = GetDlgItem(WindowHandle, IDC_ZDEDICATEDCURRENT_V);
            context->GpuPanelDedicatedLimitLabel = GetDlgItem(WindowHandle, IDC_ZDEDICATEDLIMIT_V);
            context->GpuPanelSharedUsageLabel = GetDlgItem(WindowHandle, IDC_ZSHAREDCURRENT_V);
            context->GpuPanelSharedLimitLabel = GetDlgItem(WindowHandle, IDC_ZSHAREDLIMIT_V);
            GraphicsDeviceInitializeDriver(WindowHandle, context->DeviceEntry);
        }
        break;
    case WM_NCDESTROY:
        {
            PhRemoveWindowContext(WindowHandle, PH_WINDOW_CONTEXT_DEFAULT);
        }
        break;
    case WM_COMMAND:
        {
            switch (GET_WM_COMMAND_ID(wParam, lParam))
            {
            case IDC_NODES:
                GraphicsDeviceShowNodesDialog(context, context->GpuDialog);
                break;
            case IDC_DETAILS:
                GraphicsDeviceShowDetailsDialog(context, context->GpuDialog);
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
