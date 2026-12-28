#ifndef _GPU_GRAPH_GRID_H
#define _GPU_GRAPH_GRID_H

// 先頭の 4 枠だけが切り替え可能。下段のグラフは従来の描画処理を使う。
#define GPU_GRAPH_SLOT_COUNT 4
#define GPU_GRAPH_ID_BASE 5300
#define GPU_GRAPH_SECONDS 60

typedef enum _GPU_GRAPH_INDEX
{
    GpuGraphDedicated = GPU_GRAPH_SLOT_COUNT,
    GpuGraphShared,
    GpuGraphPower,
    GpuGraphTemperature,
    GpuGraphFan,
    GpuGraphCount
} GPU_GRAPH_INDEX;

// ノードの添字と混同しないように、固定の選択肢は末尾の値を使う。
#define GPU_SOURCE_DEDICATED (ULONG_MAX - 3)
#define GPU_SOURCE_SHARED (ULONG_MAX - 2)
#define GPU_SOURCE_OVERALL (ULONG_MAX - 1)

typedef struct _GPU_GRAPH_CELL
{
    HWND Label;
    HWND Graph;
    PH_GRAPH_STATE State;
    ULONG Source;
    BOOLEAN UserSelected;
    PULONG SampleIndices;
    ULONG PointCount;
} GPU_GRAPH_CELL, *PGPU_GRAPH_CELL;

typedef struct _GPU_GRAPH_GRID
{
    GPU_GRAPH_CELL Cells[GpuGraphCount];
    ULONG Count;
    LONG LabelHeight;
    PULONG SampleAges;
    ULONG SampleCapacity;
    ULONG SampleCount;
} GPU_GRAPH_GRID, *PGPU_GRAPH_GRID;

typedef struct _GPU_GRAPH_HISTORY
{
    PPH_CIRCULAR_BUFFER_FLOAT Usage;
    PPH_CIRCULAR_BUFFER_ULONG64 Memory;
    ULONG64 Limit;
    PPH_SYSINFO_PARAMETERS Parameters;
    BOOLEAN ScaleGraph;
    BOOLEAN ScaleText;
    USHORT Precision;
    PPH_STRING (*GetMaxProcessString)(_In_ LONG Index);
} GPU_GRAPH_HISTORY, *PGPU_GRAPH_HISTORY;

static VOID GpuGraphGetDefaults(
    _In_reads_opt_(NodeCount) PPH_STRING *Names,
    _In_ ULONG NodeCount,
    _Out_writes_(GPU_GRAPH_SLOT_COUNT) PULONG Sources
    )
{
    static PCWSTR const preferred[] = { L"3D", L"Copy", L"Video Encode", L"Video Decode" };
    PCWSTR localized[] = { L"3D", PhTranslate(L"Copy"), PhTranslate(L"Video Encode"), PhTranslate(L"Video Decode") };
    ULONG next = 0;
    ULONG fallback = GPU_SOURCE_DEDICATED;

    // 先に全枠の優先ノードを確保し、後ろの枠の候補を補完で消費しない。
    for (ULONG i = 0; i < GPU_GRAPH_SLOT_COUNT; i++)
        Sources[i] = ULONG_MAX;

    for (ULONG n = 0; n < NodeCount; n++)
    {
        if (PhIsNullOrEmptyString(Names[n]))
            continue;

        for (ULONG i = 0; i < GPU_GRAPH_SLOT_COUNT; i++)
        {
            if (Sources[i] == ULONG_MAX &&
                (PhEqualString2(Names[n], preferred[i], TRUE) || PhEqualString2(Names[n], localized[i], TRUE)))
            {
                Sources[i] = n;
                break;
            }
        }
    }

    for (ULONG i = 0; i < GPU_GRAPH_SLOT_COUNT; i++)
    {
        if (Sources[i] != ULONG_MAX)
            continue;

        while (next < NodeCount)
        {
            ULONG j;

            for (j = 0; j < GPU_GRAPH_SLOT_COUNT; j++)
            {
                if (Sources[j] == next)
                    break;
            }

            if (j == GPU_GRAPH_SLOT_COUNT)
                break;
            next++;
        }

        if (next < NodeCount)
            Sources[i] = next++;
        else if (fallback < GPU_SOURCE_OVERALL)
            Sources[i] = fallback++;
        else
            Sources[i] = GPU_SOURCE_OVERALL;
    }
}

static VOID GpuGraphAddChoice(
    _Inout_ PGPU_GRAPH_GRID Grid,
    _In_ PCWSTR Label,
    _In_ ULONG Source
    )
{
    for (ULONG i = 0; i < GPU_GRAPH_SLOT_COUNT; i++)
    {
        PGPU_GRAPH_CELL cell = &Grid->Cells[i];
        LONG index = ComboBox_AddString(cell->Label, Label);

        if (index < 0)
            continue;

        ComboBox_SetItemData(cell->Label, index, Source);

        if (cell->Source == Source)
        {
            ComboBox_SetCurSel(cell->Label, index);
            PhMoveReference(&cell->State.Text, PhCreateString(Label));
        }
    }
}

static VOID GpuGraphSetChoices(
    _Inout_ PGPU_GRAPH_GRID Grid,
    _In_reads_opt_(NodeCount) PPH_STRING *Names,
    _In_ ULONG NodeCount
    )
{
    ULONG defaults[GPU_GRAPH_SLOT_COUNT];

    GpuGraphGetDefaults(Names, NodeCount, defaults);

    for (ULONG i = 0; i < GPU_GRAPH_SLOT_COUNT; i++)
    {
        PGPU_GRAPH_CELL cell = &Grid->Cells[i];

        ComboBox_ResetContent(cell->Label);
        if (!cell->UserSelected || (cell->Source < GPU_SOURCE_DEDICATED && cell->Source >= NodeCount))
        {
            cell->Source = defaults[i];
            cell->UserSelected = FALSE;
        }
    }

    for (ULONG n = 0; n < NodeCount; n++)
    {
        BOOLEAN duplicate = FALSE;

        if (!PhIsNullOrEmptyString(Names[n]))
        {
            for (ULONG j = 0; j < NodeCount; j++)
            {
                if (j != n && !PhIsNullOrEmptyString(Names[j]) && PhEqualString(Names[n], Names[j], TRUE))
                {
                    duplicate = TRUE;
                    break;
                }
            }
        }

        if (duplicate || PhIsNullOrEmptyString(Names[n]))
        {
            PPH_STRING label = PhFormatString(PhTranslate(L"Node %lu"), n);

            if (duplicate)
                PhMoveReference(&label, PhFormatString(L"%s (%s)", Names[n]->Buffer, label->Buffer));

            GpuGraphAddChoice(Grid, label->Buffer, n);
            PhDereferenceObject(label);
        }
        else
        {
            GpuGraphAddChoice(Grid, Names[n]->Buffer, n);
        }
    }

    GpuGraphAddChoice(Grid, PhTranslate(L"Dedicated GPU memory"), GPU_SOURCE_DEDICATED);
    GpuGraphAddChoice(Grid, PhTranslate(L"Shared GPU memory"), GPU_SOURCE_SHARED);
    GpuGraphAddChoice(Grid, PhTranslate(L"Overall GPU"), GPU_SOURCE_OVERALL);
}

static VOID GpuGraphCreateControls(
    _Inout_ PGPU_GRAPH_GRID Grid,
    _In_ HWND Dialog,
    _In_ BOOLEAN ShowSensors,
    _In_ PPH_GRAPH_MESSAGE_CALLBACK Callback,
    _In_opt_ PVOID Context
    )
{
    static const ULONG labels[] =
    {
        IDC_DEDICATED_L, IDC_SHARED_L, IDC_POWER_USAGE_L, IDC_TEMPERATURE_L, IDC_FAN_RPM_L
    };
    PH_GRAPH_CREATEPARAMS params = { 0 };
    ULONG first = Grid->Count;

    params.Size = sizeof(PH_GRAPH_CREATEPARAMS);
    params.Callback = Callback;
    params.Context = Context;

    // センサー情報が後から利用可能になった場合は、既存の枠を保ったまま最下段だけ追加する。
    Grid->Count = ShowSensors ? GpuGraphCount : GpuGraphPower;
    if (!first)
        ShowWindow(GetDlgItem(Dialog, IDC_GPU_L), SW_HIDE);

    for (ULONG i = first; i < GpuGraphCount; i++)
    {
        PGPU_GRAPH_CELL cell = &Grid->Cells[i];

        if (i < GPU_GRAPH_SLOT_COUNT)
        {
            cell->Label = PhCreateWindow(
                WC_COMBOBOX,
                NULL,
                WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP | CBS_NOINTEGRALHEIGHT,
                0, 0, 100, 240,
                Dialog,
                UlongToPtr(GPU_GRAPH_ID_BASE + GpuGraphCount + i),
                NULL,
                NULL
                );
        }
        else
        {
            cell->Label = GetDlgItem(Dialog, labels[i - GPU_GRAPH_SLOT_COUNT]);
            ShowWindow(cell->Label, i < Grid->Count ? SW_SHOW : SW_HIDE);
            if (i >= Grid->Count)
                continue;
        }

        PhInitializeGraphState(&cell->State);
        cell->Graph = PhCreateWindow(
            PH_GRAPH_CLASSNAME,
            NULL,
            WS_VISIBLE | WS_CHILD | WS_BORDER | WS_CLIPSIBLINGS,
            0, 0, 0, 0,
            Dialog,
            UlongToPtr(GPU_GRAPH_ID_BASE + i),
            NULL,
            &params
            );
        Graph_SetTooltip(cell->Graph, TRUE);
    }
}

static VOID GpuGraphDeleteGrid(
    _Inout_ PGPU_GRAPH_GRID Grid
    )
{
    for (ULONG i = 0; i < Grid->Count; i++)
    {
        PhDeleteGraphState(&Grid->Cells[i].State);
        if (Grid->Cells[i].SampleIndices)
            PhFree(Grid->Cells[i].SampleIndices);
    }

    if (Grid->SampleAges)
        PhFree(Grid->SampleAges);

    memset(Grid, 0, sizeof(GPU_GRAPH_GRID));
}

static VOID GpuGraphSetFont(
    _Inout_ PGPU_GRAPH_GRID Grid,
    _In_ PPH_SYSINFO_PARAMETERS Parameters
    )
{
    Grid->LabelHeight = Parameters->FontHeight;

    for (ULONG i = 0; i < Grid->Count; i++)
    {
        HWND label = Grid->Cells[i].Label;

        SetWindowFont(label, Parameters->Font, FALSE);
        if (i < GPU_GRAPH_SLOT_COUNT)
            SendMessage(label, CB_SETDROPPEDWIDTH, PhScaleToDisplay(270, Parameters->WindowDpi), 0);
    }
}

static VOID GpuGraphInvalidateCell(
    _Inout_ PGPU_GRAPH_CELL Cell
    )
{
    Cell->State.Valid = FALSE;
    Cell->State.TooltipIndex = ULONG_MAX;
}

static VOID GpuGraphRedrawCell(
    _Inout_ PGPU_GRAPH_CELL Cell
    )
{
    if (!Cell->Graph)
        return;

    GpuGraphInvalidateCell(Cell);
    Graph_MoveGrid(Cell->Graph, 0);
    Graph_Draw(Cell->Graph);
    Graph_UpdateTooltip(Cell->Graph);
    InvalidateRect(Cell->Graph, NULL, FALSE);
}

static BOOLEAN GpuGraphSelectSource(
    _Inout_ PGPU_GRAPH_GRID Grid,
    _In_ HWND Combo
    )
{
    for (ULONG i = 0; i < GPU_GRAPH_SLOT_COUNT; i++)
    {
        PGPU_GRAPH_CELL cell = &Grid->Cells[i];

        if (cell->Label == Combo)
        {
            LONG index = ComboBox_GetCurSel(Combo);

            if (index != CB_ERR)
            {
                ULONG source = (ULONG)ComboBox_GetItemData(Combo, index);

                if (source != ULONG_MAX && source != cell->Source)
                {
                    cell->Source = source;
                    cell->UserSelected = TRUE;
                    PhMoveReference(&cell->State.Text, PhGetComboBoxString(Combo, index));
                    GpuGraphRedrawCell(cell);
                }
            }

            return TRUE;
        }
    }

    return FALSE;
}

// 上 2 行は各 2 列、メモリは各 1 行、センサーは最下段に 3 列で配置する。
static VOID GpuGraphLayoutGrid(
    _Inout_ PGPU_GRAPH_GRID Grid,
    _In_ HWND Dialog,
    _In_ PRECT Margin,
    _In_ LONG Dpi
    )
{
    RECT client;
    RECT combo;
    LONG width;
    LONG height;
    LONG padding = PhScaleToDisplay(3, Dpi);
    LONG rows = Grid->Count == GpuGraphCount ? 5 : 4;
    LONG comboHeight;
    LONG labelHeight = Grid->LabelHeight;
    LONG available;
    LONG y;
    HDWP deferHandle;

    if (!Grid->Count || !PhGetClientRect(Dialog, &client))
        return;

    width = max(0, client.right - Margin->left - Margin->right);
    height = max(0, client.bottom - Margin->top - Margin->bottom);
    comboHeight = PhGetWindowRect(Grid->Cells[0].Label, &combo) ? combo.bottom - combo.top : PhScaleToDisplay(24, Dpi);
    available = height - 2 * comboHeight - (rows - 2) * labelHeight;
    if (available < 0)
        return;

    padding = min(padding, max(0, (available - rows * PhScaleToDisplay(8, Dpi)) / (2 * rows - 1)));
    available -= (2 * rows - 1) * padding;

    deferHandle = BeginDeferWindowPos(Grid->Count * 2);
    y = Margin->top;

    for (LONG row = 0; row < rows; row++)
    {
        LONG columns = row < 2 ? 2 : (row == 4 ? 3 : 1);
        LONG first = row < 2 ? row * 2 : row + 2;
        LONG header = row < 2 ? comboHeight : labelHeight;
        LONG graphHeight = available * (row + 1) / rows - available * row / rows;
        LONG gap = min(padding * 2, width / columns);
        LONG content = width - gap * (columns - 1);

        for (LONG col = 0; col < columns; col++)
        {
            PGPU_GRAPH_CELL cell = &Grid->Cells[first + col];
            LONG x = Margin->left + content * col / columns + col * gap;
            LONG w = content * (col + 1) / columns - content * col / columns;
            LONG h = row < 2 ? header + PhScaleToDisplay(240, Dpi) : header;

            GpuGraphInvalidateCell(cell);
            deferHandle = DeferWindowPos(deferHandle, cell->Label, NULL, x, y, w, h, SWP_NOACTIVATE | SWP_NOZORDER);
            deferHandle = DeferWindowPos(deferHandle, cell->Graph, NULL, x, y + header + padding, w, graphHeight, SWP_NOACTIVATE | SWP_NOZORDER);
        }

        y += header + graphHeight + padding * 2;
    }

    EndDeferWindowPos(deferHandle);
}

// 統計の時刻は秒単位。同じ秒に複数回更新された場合も採取順を保持する。
static VOID GpuGraphUpdateTimeline(
    _Inout_ PGPU_GRAPH_GRID Grid,
    _In_ ULONG Count
    )
{
    LARGE_INTEGER latest;
    LARGE_INTEGER time;

    Grid->SampleCount = 0;
    if (!Count || !PhGetStatisticsTime(NULL, 0, &latest))
        return;

    time = latest;

    for (ULONG i = 0; i < Count; i++)
    {
        ULONG age;

        if ((i && !PhGetStatisticsTime(NULL, i, &time)) || time.QuadPart > latest.QuadPart ||
            latest.QuadPart - time.QuadPart > GPU_GRAPH_SECONDS * PH_TICKS_PER_SEC)
            break;

        age = (ULONG)((latest.QuadPart - time.QuadPart) / PH_TICKS_PER_MS);
        if (i && age < Grid->SampleAges[i - 1])
            break;

        if (i == Grid->SampleCapacity)
        {
            Grid->SampleCapacity = Grid->SampleCapacity ? Grid->SampleCapacity * 2 : 128;
            Grid->SampleAges = PhReAllocate(Grid->SampleAges, sizeof(ULONG) * Grid->SampleCapacity);
        }

        Grid->SampleAges[i] = age;
        Grid->SampleCount++;
    }

    for (ULONG start = 0; start < Grid->SampleCount; )
    {
        ULONG end = start + 1;

        while (end < Grid->SampleCount && Grid->SampleAges[end] == Grid->SampleAges[start])
            end++;

        for (ULONG i = start + 1; i < end; i++)
            Grid->SampleAges[i] += (i - start) * 1000 / (end - start);

        start = end;
    }
}

static VOID GpuGraphUpdateGrid(
    _Inout_ PGPU_GRAPH_GRID Grid,
    _In_ ULONG Count,
    _In_ BOOLEAN Tick
    )
{
    GpuGraphUpdateTimeline(Grid, Count);

    for (ULONG i = 0; i < Grid->Count; i++)
    {
        PGPU_GRAPH_CELL cell = &Grid->Cells[i];

        if (Tick && i >= GPU_GRAPH_SLOT_COUNT)
        {
            GpuGraphInvalidateCell(cell);
            Graph_Update(cell->Graph);
        }
        else
        {
            // 時刻で配置した枠では、グラフ側の 1 サンプル分のスクロールを行わない。
            GpuGraphRedrawCell(cell);
        }
    }
}

static VOID GpuGraphDrawSlot(
    _In_ PGPU_GRAPH_GRID Grid,
    _Inout_ PGPU_GRAPH_CELL Cell,
    _In_ PGPU_GRAPH_HISTORY History,
    _Inout_ PPH_GRAPH_GETDRAWINFO GetDrawInfo
    )
{
    PPH_GRAPH_DRAW_INFO drawInfo = GetDrawInfo->DrawInfo;
    PPH_GRAPH_STATE state = &Cell->State;
    ULONG count = History->Memory ? History->Memory->Count : (History->Usage ? History->Usage->Count : 0);
    ULONG capacity = state->AllocatedCount;
    ULONG color;

    if (History->Memory)
        color = PhGetIntegerSetting(Cell->Source == GPU_SOURCE_DEDICATED ? SETTING_COLOR_PRIVATE : SETTING_COLOR_PHYSICAL);
    else
        color = PhGetIntegerSetting(SETTING_COLOR_CPU_KERNEL);

    drawInfo->Flags = PH_GRAPH_USE_GRID_X | PH_GRAPH_USE_GRID_Y | (History->ScaleText ? PH_GRAPH_LABEL_MAX_Y : 0);
    History->Parameters->ColorSetupFunction(drawInfo, color, 0, History->Parameters->WindowDpi);

    count = min(count, Grid->SampleCount);
    PhGraphStateGetDrawInfo(
        state,
        GetDrawInfo,
        count && drawInfo->Width > 0 ? (drawInfo->Width - 1) / drawInfo->Step + 1 : 0
        );

    if (!state->Valid || !count)
    {
        ULONG points = drawInfo->LineDataCount;
        FLOAT maximum = History->ScaleGraph ? 0 : (History->Memory ? (FLOAT)History->Limit : 1.0f);

        if (state->AllocatedCount > capacity)
            Cell->SampleIndices = PhReAllocate(Cell->SampleIndices, sizeof(ULONG) * state->AllocatedCount);

        Cell->PointCount = 0;

        // 描画側の刻みは 2 ピクセル固定。右端は最新値、他の点が重なる場合はピークを残し、
        // ツールチップとダブルクリックにはその点の元の履歴添字を渡す。
        for (ULONG i = 0; i < count && points; i++)
        {
            ULONG age = Grid->SampleAges[i];
            ULONG point;
            FLOAT value;

            if (age > GPU_GRAPH_SECONDS * 1000)
                break;

            point = MulDiv(age, points - 1, GPU_GRAPH_SECONDS * 1000);
            value = History->Memory ?
                (FLOAT)PhGetItemCircularBuffer_ULONG64(History->Memory, i) :
                PhGetItemCircularBuffer_FLOAT(History->Usage, i);

            if (point < Cell->PointCount && (!point || state->Data1[point] >= value))
                continue;

            if (maximum < value)
                maximum = value;

            if (Cell->PointCount && Cell->PointCount < point)
            {
                ULONG previous = Cell->PointCount - 1;
                ULONG middle = (previous + point) / 2;

                for (ULONG j = Cell->PointCount; j < point; j++)
                {
                    Cell->SampleIndices[j] = j <= middle ? Cell->SampleIndices[previous] : i;
                    state->Data1[j] = j <= middle ? state->Data1[previous] : value;
                }
            }

            Cell->SampleIndices[point] = i;
            state->Data1[point] = value;
            Cell->PointCount = point + 1;
        }

        if (maximum != 0 && maximum != 1 && Cell->PointCount)
            PhDivideSinglesBySingle(state->Data1, maximum, Cell->PointCount);

        drawInfo->LabelYFunction = History->Memory ? PhSiSizeLabelYFunction : PhSiDoubleLabelYFunction;
        drawInfo->LabelYFunctionParameter = maximum;
        state->Valid = TRUE;
    }

    drawInfo->LineDataCount = Cell->PointCount;
}

static VOID GpuGraphInitMemorySize(
    _Out_ PPH_FORMAT Format,
    _In_ ULONG64 Size
    )
{
    // 通常のサイズ書式ではゼロの単位が省略される。
    if (Size)
        PhInitFormatSize(Format, Size);
    else
        PhInitFormatS(Format, L"0 B");
}

static VOID GpuGraphSetFormattedText(
    _In_ HWND Label,
    _In_reads_(Count) PPH_FORMAT Format,
    _In_ ULONG Count
    )
{
    WCHAR buffer[256];

    if (!Label)
        return;

    if (PhFormatToBuffer(Format, Count, buffer, sizeof(buffer), NULL))
        PhSetWindowText(Label, buffer);
    else
        PhSetWindowText(Label, PhGetStringOrEmpty(PhaFormat(Format, Count, 0)));
}

static VOID GpuGraphUpdateMemoryLabels(
    _In_ HWND GraphLabel,
    _In_ PCWSTR Caption,
    _In_ HWND UsageLabel,
    _In_ HWND LimitLabel,
    _In_ ULONG64 Usage,
    _In_ ULONG64 Limit
    )
{
    PH_FORMAT format[5];

    PhInitFormatS(&format[0], Caption);
    PhInitFormatC(&format[1], L' ');
    GpuGraphInitMemorySize(&format[2], Usage);
    PhInitFormatS(&format[3], L" / ");
    PhInitFormatSize(&format[4], Limit);

    GpuGraphSetFormattedText(GraphLabel, format, Limit ? 5 : 3);
    GpuGraphSetFormattedText(UsageLabel, &format[2], 1);
    GpuGraphSetFormattedText(LimitLabel, &format[4], 1);
}

static VOID GpuGraphSetPanelSubtitle(
    _Inout_ PPH_SYSINFO_DRAW_PANEL Panel,
    _In_ FLOAT GpuUsage,
    _In_ USHORT Precision,
    _In_ ULONG64 DedicatedUsage,
    _In_ ULONG64 DedicatedLimit,
    _In_ ULONG64 SharedUsage,
    _In_ ULONG64 SharedLimit
    )
{
    PH_FORMAT format[5];

    PhInitFormatFD(&format[0], GpuUsage * 100, Precision);
    PhInitFormatS(&format[1], L"%\n");

    // 専用メモリが未使用でも、容量が分かる場合は表示を切り替えない。
    if (DedicatedLimit || SharedLimit)
    {
        GpuGraphInitMemorySize(&format[2], DedicatedLimit ? DedicatedUsage : SharedUsage);
        PhInitFormatS(&format[3], L" / ");
        PhInitFormatSize(&format[4], DedicatedLimit ? DedicatedLimit : SharedLimit);
        Panel->SubTitle = PhFormat(format, RTL_NUMBER_OF(format), 64);
        Panel->SubTitleOverflow = PhFormat(format, 3, 64);
    }
    else
    {
        Panel->SubTitle = PhFormat(format, 2, 0);
    }
}

static VOID GpuGraphGetSlotTooltip(
    _Inout_ PGPU_GRAPH_CELL Cell,
    _In_ PGPU_GRAPH_HISTORY History,
    _Inout_ PPH_GRAPH_GETTOOLTIPTEXT Tooltip
    )
{
    PPH_GRAPH_STATE state = &Cell->State;
    ULONG index;

    if (Tooltip->Index >= Tooltip->TotalCount || Tooltip->Index >= Cell->PointCount)
        return;

    index = Cell->SampleIndices[Tooltip->Index];

    if (state->TooltipIndex != index)
    {
        PH_FORMAT format[7];
        ULONG count = 0;

        PhInitFormatS(&format[count++], PhGetStringOrEmpty(state->Text));
        PhInitFormatC(&format[count++], L'\n');

        if (History->Memory)
        {
            if (index >= History->Memory->Count)
                return;

            GpuGraphInitMemorySize(&format[count++], PhGetItemCircularBuffer_ULONG64(History->Memory, index));
            if (History->Limit)
            {
                PhInitFormatS(&format[count++], L" / ");
                PhInitFormatSize(&format[count++], History->Limit);
            }
        }
        else
        {
            if (!History->Usage || index >= History->Usage->Count)
                return;

            PhInitFormatF(&format[count++], PhGetItemCircularBuffer_FLOAT(History->Usage, index) * 100, History->Precision);
            PhInitFormatC(&format[count++], L'%');

            if (History->GetMaxProcessString)
            {
                PhInitFormatSR(&format[count++], PH_AUTO_T(PH_STRING, History->GetMaxProcessString(index))->sr);
            }
        }

        PhInitFormatC(&format[count++], L'\n');
        PhInitFormatSR(&format[count++], PH_AUTO_T(PH_STRING, PhGetStatisticsTimeString(NULL, index))->sr);

        PhMoveReference(&state->TooltipText, PhFormat(format, count, 0));
        state->TooltipIndex = index;
    }

    Tooltip->Text = PhGetStringRef(state->TooltipText);
}

#endif
