/*
 * Copyright (c) 2022 Winsider Seminars & Solutions, Inc.  All rights reserved.
 *
 * This file is part of System Informer.
 *
 * Authors:
 *
 *     wj32    2011-2016
 *     dmex    2017-2026
 *
 */

/*
 * This file contains the System Information framework. The "framework" handles creation, layout and
 * events for the top-level window itself. It manages the list of sections.
 *
 * A section is an object that provides information to the user about a type of system resource. The
 * CPU, Memory and I/O sections are added automatically to every System Information window. Plugins
 * can also add sections to the window. There are two views: summary and section. In summary view,
 * rows of graphs are displayed in the window, one graph for each section. The section is
 * responsible for providing the graph data and any text to draw on the left-hand side of the graph.
 * In section view, the graphs become mini-graphs on the left-hand side of the window. The section
 * displays its own embedded dialog in the remaining space. Any controls contained in this dialog,
 * including graphs, are the responsibility of the section.
 *
 * Users can enter section view by:
 * * Clicking on a graph or mini-graph.
 * * Pressing a number from 1 to 9.
 * * Using the tab or arrow keys to select a graph and pressing space or enter.
 *
 * Users can return to summary view by:
 * * Clicking "Back" on the left-hand side of the window.
 * * Pressing Backspace.
 * * Using the tab or arrow keys to select "Back" and pressing space or enter.
 */

#include <phapp.h>
#include <settings.h>
#include <sysinfo.h>
#include <sysinfop.h>

#include <mainwnd.h>
#include <guisup.h>
#include <phplug.h>
#include <phsettings.h>
#include <emenu.h>

HWND PhSipWindow = NULL;
static HANDLE PhSipThread = NULL;
static PPH_LIST PhSipDialogList = NULL;
static PH_EVENT InitializedEvent = PH_EVENT_INIT;
static PCWSTR InitialSectionName;
static RECT MinimumSize;
static PH_CALLBACK_REGISTRATION ProcessesUpdatedRegistration;
static PH_CALLBACK_REGISTRATION SettingsUpdatedRegistration;

// 全セクションの所有権と保存順は AllSectionList に集約し、表示と更新には SectionList を使う。
static PPH_LIST AllSectionList;
static PPH_LIST SectionList;
static PH_SYSINFO_PARAMETERS CurrentParameters = {0};
static PH_SYSINFO_VIEW_TYPE CurrentView;
static PPH_SYSINFO_SECTION CurrentSection;
static BOOLEAN InSizeMove = FALSE;
static BOOLEAN DeferredSysInfoUpdate = FALSE;
static HWND ContainerControl;
static HWND SeparatorControl;
static HWND RestoreSummaryControl;
static WNDPROC RestoreSummaryControlOldWndProc;
static BOOLEAN RestoreSummaryControlHot;
static BOOLEAN RestoreSummaryControlHasFocus;
static HFONT SidebarTitleFont;
static LONG SectionScrollOffset;
static LONG SectionScrollMax;
static LONG SectionScrollPage;
static LONG SectionWheelRemainder;
#if defined(SYSINFO_SCROLL_ANCHOR)
static ULONG SummaryScrollEnabled;
static LONG SummaryScrollOffset;
static LONG SummaryScrollMax;
static LONG SummaryScrollPage;
static LONG SummaryContentHeight;
static LONG SummaryGraphHeight;
static LONG SummaryGraphSpacing;
#endif

static BOOLEAN PhSipHandleSectionMouseWheel(_In_ WPARAM wParam, _In_ LPARAM lParam);
static VOID PhSipPaintSidebar(_In_ HWND WindowHandle);
static VOID PhSipFocusSection(_In_ PPH_SYSINFO_SECTION Section);

static VOID PhSipFillContainerBackground(
    _In_ HDC hdc,
    _In_ PRECT rect
    )
{
    switch (PhSiGetGraphPalette())
    {
    case PhSiGraphPaletteLight:
        SetDCBrushColor(hdc, GetSysColor(COLOR_WINDOW));
        FillRect(hdc, rect, PhStockDcBrush);
        break;
    case PhSiGraphPaletteDark:
    case PhSiGraphPaletteOldSchool:
        SetDCBrushColor(hdc, PhThemeWindowBackgroundColor);
        FillRect(hdc, rect, PhStockDcBrush);
        break;
    }
}

VOID PhSipSaveSectionOrder(
    VOID
    )
{
    PH_STRING_BUILDER sb;
    ULONG i;
    PPH_SYSINFO_SECTION section;
    PPH_STRING orderString;

    PhInitializeStringBuilder(&sb, 128);

    for (i = 0; i < AllSectionList->Count; i++)
    {
        section = AllSectionList->Items[i];
        PhAppendStringBuilder(&sb, &section->Name);
        if (i < AllSectionList->Count - 1)
            PhAppendCharStringBuilder(&sb, L',');
    }

    orderString = PhFinalStringBuilderString(&sb);
    PhSetStringSetting2(SETTING_SYSINFO_SECTION_ORDER, &orderString->sr);
    PhDereferenceObject(orderString);
}

static BOOLEAN PhSipMatchesSectionName(
    _In_ PPH_SYSINFO_SECTION Section,
    _In_ PPH_STRINGREF Name
    )
{
    if (PhEqualStringRef(&Section->Name, Name, TRUE))
        return TRUE;

    // 旧設定では個別ディスクとネットワークの名前がすべて同じだった。
    return !FlagOn(Section->Flags, PH_SYSINFO_SECTION_AGGREGATE) &&
        FlagOn(Section->Flags, PH_SYSINFO_SECTION_CATEGORY_DISK | PH_SYSINFO_SECTION_CATEGORY_NETWORK) &&
        PhEqualStringRef2(Name, L"Unknown", TRUE);
}

static ULONG PhSipSectionSortKey(
    _In_ PPH_SYSINFO_SECTION Section
    )
{
    if (Section->Callback == PhSipCpuSectionCallback)
        return 0;
    if (Section->Callback == PhSipMemorySectionCallback)
        return 1;
    if (Section->Callback == PhSipIoSectionCallback)
        return 2;
    if (FlagOn(Section->Flags, PH_SYSINFO_SECTION_CATEGORY_DISK))
        return 3;
    if (FlagOn(Section->Flags, PH_SYSINFO_SECTION_CATEGORY_NETWORK))
        return 4;
    if (FlagOn(Section->Flags, PH_SYSINFO_SECTION_CATEGORY_GPU))
        return 5;

    return 6;
}

VOID PhSipLoadSectionOrder(
    VOID
    )
{
    PH_STRINGREF remainingPart = PhGetStringRef(PhaGetStringSetting(SETTING_SYSINFO_SECTION_ORDER));
    PH_STRINGREF part;
    PPH_LIST ordered = PhCreateList(AllSectionList->Count);

    while (remainingPart.Length != 0)
    {
        PhSplitStringRefAtChar(&remainingPart, L',', &part, &remainingPart);

        for (ULONG i = 0; i < AllSectionList->Count; i++)
        {
            PPH_SYSINFO_SECTION section = AllSectionList->Items[i];

            if (PhSipMatchesSectionName(section, &part) && PhFindItemList(ordered, section) == ULONG_MAX)
            {
                PhAddItemList(ordered, section);
                break;
            }
        }
    }

    // 保存済みの相対順は変えず、新規項目だけをカテゴリ順、同一カテゴリ内は登録順に挿入する。
    for (ULONG i = 0; i < AllSectionList->Count; i++)
    {
        PPH_SYSINFO_SECTION section = AllSectionList->Items[i];
        ULONG index = ordered->Count;
        ULONG key;

        if (PhFindItemList(ordered, section) != ULONG_MAX)
            continue;

        key = PhSipSectionSortKey(section);
        while (index && PhSipSectionSortKey(ordered->Items[index - 1]) > key)
            index--;

        PhInsertItemList(ordered, index, section);
    }

    PhMoveReference(&AllSectionList, ordered);
}

static VOID PhSipRebuildVisibleSections(
    VOID
    )
{
    BOOLEAN showAggregate = !!PhGetIntegerSetting(SETTING_SYSINFO_SHOW_AGGREGATE_SECTIONS);
    BOOLEAN hasDisk = FALSE;
    BOOLEAN hasNetwork = FALSE;
    BOOLEAN hasGpu = FALSE;
    PPH_LIST visibleSections = PhCreateList(AllSectionList->Count);

    for (ULONG i = 0; i < AllSectionList->Count; i++)
    {
        PPH_SYSINFO_SECTION section = AllSectionList->Items[i];

        if (FlagOn(section->Flags, PH_SYSINFO_SECTION_AGGREGATE))
            continue;

        if (FlagOn(section->Flags, PH_SYSINFO_SECTION_CATEGORY_DISK))
            hasDisk = TRUE;
        if (FlagOn(section->Flags, PH_SYSINFO_SECTION_CATEGORY_NETWORK))
            hasNetwork = TRUE;
        if (FlagOn(section->Flags, PH_SYSINFO_SECTION_CATEGORY_GPU))
            hasGpu = TRUE;
    }

    for (ULONG i = 0; i < AllSectionList->Count; i++)
    {
        PPH_SYSINFO_SECTION section = AllSectionList->Items[i];

        // 個別表示がないカテゴリは合算を残す。カテゴリのない I/O は常に設定に従う。
        BOOLEAN visible = showAggregate || !FlagOn(section->Flags, PH_SYSINFO_SECTION_AGGREGATE) ||
            (!hasDisk && FlagOn(section->Flags, PH_SYSINFO_SECTION_CATEGORY_DISK)) ||
            (!hasNetwork && FlagOn(section->Flags, PH_SYSINFO_SECTION_CATEGORY_NETWORK)) ||
            (!hasGpu && FlagOn(section->Flags, PH_SYSINFO_SECTION_CATEGORY_GPU));

        if (!visible)
        {
            section->GraphHot = FALSE;
            section->PanelHot = FALSE;
            ShowWindow(section->GraphHandle, SW_HIDE);
            ShowWindow(section->PanelHandle, SW_HIDE);
            if (section->DialogHandle)
                ShowWindow(section->DialogHandle, SW_HIDE);

            continue;
        }

        PhAddItemList(visibleSections, section);

        if (FlagOn(section->Flags, PH_SYSINFO_SECTION_AGGREGATE) && PhFindItemList(SectionList, section) == ULONG_MAX)
        {
            ULONG style = GC_STYLE_FADEOUT | GC_STYLE_DRAW_PANEL;

            section->GraphState.Valid = FALSE;
            section->GraphState.TooltipIndex = ULONG_MAX;
            section->Callback(section, SysInfoViewChanging, UlongToPtr(CurrentView), CurrentSection);
            PhSetWindowStyle(section->GraphHandle, style, CurrentView == SysInfoSummaryView ? style : 0);

            // 詳細表示ではスクロール位置に応じてカードの配置時に表示する。
            if (CurrentView == SysInfoSummaryView)
                ShowWindow(section->GraphHandle, SW_SHOW);
        }
    }

    PhMoveReference(&SectionList, visibleSections);

    if (CurrentSection && PhFindItemList(SectionList, CurrentSection) == ULONG_MAX)
    {
        if (SectionList->Count)
            PhSipEnterSectionView(SectionList->Items[0]);
        else
            PhSipRestoreSummaryView();
    }
}

VOID PhSipShowSectionContextMenu(
    _In_ PPH_SYSINFO_SECTION Section,
    _In_ HWND WindowHandle,
    _In_ HWND TargetWindow,
    _In_ INT X,
    _In_ INT Y
    )
{
    PPH_EMENU menu;
    PPH_EMENU_ITEM moveUpItem;
    PPH_EMENU_ITEM moveDownItem;
    PPH_EMENU_ITEM selectedItem;
    ULONG index = PhFindItemList(SectionList, Section);

    if (index == ULONG_MAX)
        return;

    menu = PhCreateEMenu();
    moveUpItem = PhCreateEMenuItem(0, 1, L"Move Up", NULL, NULL);
    moveDownItem = PhCreateEMenuItem(0, 2, L"Move Down", NULL, NULL);

    if (index == 0)
        moveUpItem->Flags |= PH_EMENU_DISABLED;
    if (index == SectionList->Count - 1)
        moveDownItem->Flags |= PH_EMENU_DISABLED;

    PhInsertEMenuItem(menu, moveUpItem, ULONG_MAX);
    PhInsertEMenuItem(menu, moveDownItem, ULONG_MAX);
    PhInsertEMenuItem(menu, PhCreateEMenuSeparator(), ULONG_MAX);
    PhInsertEMenuItem(menu, PhCreateEMenuItem(
        PhGetIntegerSetting(SETTING_SYSINFO_SHOW_AGGREGATE_SECTIONS) ? PH_EMENU_CHECKED : 0,
        3, PH_UI_TEXT(L"Show aggregate sections"), NULL, NULL), ULONG_MAX);

    if (X == -1 && Y == -1)
    {
        RECT rect;
        GetWindowRect(TargetWindow, &rect);
        X = rect.left + (rect.right - rect.left) / 2;
        Y = rect.top + (rect.bottom - rect.top) / 2;
    }

    selectedItem = PhShowEMenu(
        menu,
        WindowHandle,
        PH_EMENU_SHOW_LEFTRIGHT,
        PH_ALIGN_LEFT | PH_ALIGN_TOP,
        X,
        Y
        );

    if (selectedItem && SectionList)
    {
        if ((selectedItem->Id == 1 && index > 0) || (selectedItem->Id == 2 && index + 1 < SectionList->Count))
        {
            ULONG otherIndex = selectedItem->Id == 1 ? index - 1 : index + 1;
            PPH_SYSINFO_SECTION other = SectionList->Items[otherIndex];
            ULONG allIndex = PhFindItemList(AllSectionList, Section);
            ULONG otherAllIndex = PhFindItemList(AllSectionList, other);

            // 非表示の項目を元の位置に残し、表示中の隣り合う二項目だけを交換する。
            AllSectionList->Items[allIndex] = other;
            AllSectionList->Items[otherAllIndex] = Section;
            SectionList->Items[index] = other;
            SectionList->Items[otherIndex] = Section;
            PhSipSaveSectionOrder();

            PhSipOnSize(PhSipWindow, 0, 0, 0);
            InvalidateRect(PhSipWindow, NULL, TRUE);
        }
        else if (selectedItem->Id == 3)
        {
            HWND focus = GetFocus();

            PhSetIntegerSetting(SETTING_SYSINFO_SHOW_AGGREGATE_SECTIONS,
                !PhGetIntegerSetting(SETTING_SYSINFO_SHOW_AGGREGATE_SECTIONS));
            PhSipRebuildVisibleSections();

            // 非表示中に変わった配色や DPI も反映して再配置する。
            PhSipOnUserMessage(SI_MSG_SYSINFO_CHANGE_SETTINGS, 0, 0);

            if (focus && IsChild(PhSipWindow, focus) && !IsWindowVisible(focus) && SectionList->Count)
                PhSipFocusSection(CurrentSection ? CurrentSection : SectionList->Items[0]);

            InvalidateRect(PhSipWindow, NULL, TRUE);
        }
    }

    PhDestroyEMenu(menu);
}

VOID PhShowSystemInformationDialog(
    _In_opt_ PCWSTR SectionName
    )
{
    InitialSectionName = SectionName;

    // The sysinfo thread clears PhSipWindow (WM_NCDESTROY) before its message
    // loop exits; if the window is gone, reap the old thread before recreating.
    if (PhSipThread && !ReadPointerAcquire(&PhSipWindow))
    {
        NtWaitForSingleObject(PhSipThread, FALSE, NULL);
        NtClose(PhSipThread);
        PhSipThread = NULL;
    }

    if (!PhSipThread)
    {
        PhResetEvent(&InitializedEvent);

        if (!NT_SUCCESS(PhCreateThreadEx(&PhSipThread, PhSipSysInfoThreadStart, NULL)))
        {
            PhShowStatus(PhMainWndHandle, L"Unable to create the window.", 0, ERROR_OUTOFMEMORY);
            return;
        }

        PhWaitForEvent(&InitializedEvent, NULL);

        // 初回は初期化時に選択済み。無効な名前で概要表示に戻さない。
        SectionName = NULL;
    }

    SendMessage(PhSipWindow, SI_MSG_SYSINFO_ACTIVATE, (WPARAM)SectionName, 0);
}

_Function_class_(USER_THREAD_START_ROUTINE)
NTSTATUS PhSipSysInfoThreadStart(
    _In_ PVOID Parameter
    )
{
    PH_AUTO_POOL autoPool;
    BOOL result;
    MSG message;
    HACCEL acceleratorTable;
    BOOLEAN processed;
    HWND windowHandle;

    PhInitializeAutoPool(&autoPool);

    windowHandle = PhCreateDialog(
        PhInstanceHandle,
        MAKEINTRESOURCE(IDD_SYSINFO),
        NULL,
        PhSipSysInfoDialogProc,
        NULL
        );

    PhSipWindow = windowHandle;

    PhSetEvent(&InitializedEvent);

    acceleratorTable = LoadAccelerators(PhInstanceHandle, MAKEINTRESOURCE(IDR_SYSINFO_ACCEL));

    while (result = GetMessage(&message, NULL, 0, 0))
    {
        if (result == INT_ERROR)
            break;

        processed = FALSE;

        if (
            message.hwnd == windowHandle ||
            IsChild(windowHandle, message.hwnd)
            )
        {
            // 右ペインの入力欄にフォーカスがあっても、ポインター直下のサイドバーを優先する。
            if (message.message == WM_MOUSEWHEEL && IsChild(ContainerControl, message.hwnd) &&
                PhSipHandleSectionMouseWheel(message.wParam, message.lParam))
            {
                processed = TRUE;
            }
            else if (TranslateAccelerator(windowHandle, acceleratorTable, &message))
                processed = TRUE;
        }

        if (!processed && PhSipDialogList)
        {
            ULONG i;

            for (i = 0; i < PhSipDialogList->Count; i++)
            {
                if (IsDialogMessage((HWND)PhSipDialogList->Items[i], &message))
                {
                    processed = TRUE;
                    break;
                }
            }
        }

        if (!processed)
        {
            if (!IsDialogMessage(windowHandle, &message))
            {
                TranslateMessage(&message);
                DispatchMessage(&message);
            }
        }

        PhDrainAutoPool(&autoPool);
    }

    PhDeleteAutoPool(&autoPool);

    // Note: PhSipWindow is cleared during WM_NCDESTROY, and PhSipThread is
    // reaped by PhShowSystemInformationDialog on the main thread. Clearing
    // them here would race the main thread's create/reuse path. (dmex)

    if (PhSipDialogList)
    {
        PhDereferenceObject(PhSipDialogList);
        PhSipDialogList = NULL;
    }

    return STATUS_SUCCESS;
}

_Function_class_(DLGPROC)
INT_PTR CALLBACK PhSipSysInfoDialogProc(
    _In_ HWND hwndDlg,
    _In_ UINT uMsg,
    _In_ WPARAM wParam,
    _In_ LPARAM lParam
    )
{
    switch (uMsg)
    {
    case WM_INITDIALOG:
        {
            PhSipWindow = hwndDlg;
            PhSipOnInitDialog();
        }
        break;
    case WM_DESTROY:
        {
            PhSipOnDestroy();
        }
        break;
    case WM_NCDESTROY:
        {
            PhSipOnNcDestroy();
        }
        break;
    case WM_NCACTIVATE:
        {
            COLORREF borderColor = PhGetWindowActiveBorderColor((BOOLEAN)wParam);
            if (borderColor)
                PhSetWindowBorderColor(hwndDlg, borderColor);
        }
        break;
    case WM_SYSCOMMAND:
        {
            if (PhSipOnSysCommand((ULONG)wParam, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)))
                return 0;
        }
        break;
    case WM_ENTERSIZEMOVE:
        InSizeMove = TRUE;
        break;
    case WM_EXITSIZEMOVE:
        {
            InSizeMove = FALSE;

            if (DeferredSysInfoUpdate)
            {
                DeferredSysInfoUpdate = FALSE;
                PostMessage(PhSipWindow, SI_MSG_SYSINFO_UPDATE, 0, 0);
            }
        }
        break;
    case WM_SIZE:
        {
            PhSipOnSize(hwndDlg, (UINT)wParam, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        }
        break;
    case WM_ERASEBKGND:
        if (CurrentView == SysInfoSectionView && SectionList)
            return TRUE;
        break;
    case WM_PAINT:
        if (CurrentView == SysInfoSectionView && SectionList)
        {
            PhSipPaintSidebar(hwndDlg);
            return TRUE;
        }
        break;
    case WM_VSCROLL:
        {
#if defined(SYSINFO_SCROLL_ANCHOR)
            if (PhSipSummaryScrollEnabled())
            {
                PhSipHandleSummaryVScroll(wParam);
                return 0;
            }
#endif
        }
        break;
    case WM_MOUSEWHEEL:
        {
            if (PhSipHandleSectionMouseWheel(wParam, lParam))
                return TRUE;
#if defined(SYSINFO_SCROLL_ANCHOR)
            if (PhSipSummaryScrollEnabled())
            {
                PhSipHandleSummaryMouseWheel(wParam);
                return 0;
            }
#endif
        }
        break;
    case WM_SIZING:
        {
            PhSipOnSizing((ULONG)wParam, (PRECT)lParam);
        }
        break;
    case WM_THEMECHANGED:
        {
            PhSipOnThemeChanged();
        }
        break;
    case WM_COMMAND:
        {
            PhSipOnCommand((HWND)lParam, LOWORD(wParam), HIWORD(wParam));
        }
        break;
    case WM_NOTIFY:
        {
            LRESULT result;

            if (PhSipOnNotify((NMHDR *)lParam, &result))
            {
                SetWindowLongPtr(hwndDlg, DWLP_MSGRESULT, result);
                return TRUE;
            }
        }
        break;
    case WM_DRAWITEM:
        {
            if (PhSipOnDrawItem(wParam, (DRAWITEMSTRUCT *)lParam))
                return TRUE;
        }
        break;
    case WM_CTLCOLORBTN:
    case WM_CTLCOLORDLG:
    case WM_CTLCOLORSTATIC:
        {
            SetBkMode((HDC)wParam, TRANSPARENT);

            if (PhEnableThemeSupport)
            {
                switch (PhSiGetGraphPalette())
                {
                case PhSiGraphPaletteLight:
                    SetTextColor((HDC)wParam, RGB(0x0, 0x0, 0x0));
                    SetDCBrushColor((HDC)wParam, RGB(0xef, 0xef, 0xef)); // GetSysColor(COLOR_WINDOW)
                    break;
                case PhSiGraphPaletteDark:
                case PhSiGraphPaletteOldSchool:
                    SetTextColor((HDC)wParam, RGB(0xff, 0xff, 0xff));
                    SetDCBrushColor((HDC)wParam, PhThemeWindowBackgroundColor); // RGB(30, 30, 30));
                    break;
                }
            }
            else
            {
                SetTextColor((HDC)wParam, GetSysColor(COLOR_WINDOWTEXT));
                SetDCBrushColor((HDC)wParam, GetSysColor(COLOR_WINDOW));
            }

            return (INT_PTR)PhStockDcBrush;
        }
        break;
    case WM_DPICHANGED:
        {
            PhSipInitializeParameters();

            if (SectionList)
            {
                for (ULONG i = 0; i < SectionList->Count; i++)
                {
                    PPH_SYSINFO_SECTION section = SectionList->Items[i];

                    if (section->DialogHandle)
                    {
                        section->Callback(section, SysInfoDpiChanged, UlongToPtr(LOWORD(wParam)), NULL);
                    }
                }
            }

            PhSipOnUserMessage(SI_MSG_SYSINFO_CHANGE_SETTINGS, 0, 0);
        }
        break;
    }

    if (uMsg >= SI_MSG_SYSINFO_FIRST && uMsg <= SI_MSG_SYSINFO_LAST)
    {
        PhSipOnUserMessage(uMsg, wParam, lParam);
    }

    return FALSE;
}

_Function_class_(DLGPROC)
INT_PTR CALLBACK PhSipContainerDialogProc(
    _In_ HWND WindowHandle,
    _In_ UINT WindowMessage,
    _In_ WPARAM wParam,
    _In_ LPARAM lParam
    )
{
    switch (WindowMessage)
    {
    case WM_INITDIALOG:
        {
            PhSetWindowStyle(WindowHandle, WS_CLIPCHILDREN, WS_CLIPCHILDREN);
        }
        break;
    case WM_ERASEBKGND:
        {
            RECT clipRect;

            SetBkMode((HDC)wParam, TRANSPARENT);

            if (GetClipBox((HDC)wParam, &clipRect) <= NULLREGION)
                return TRUE;

            PhSipFillContainerBackground((HDC)wParam, &clipRect);

            return TRUE;
        }
        break;
    case WM_CTLCOLORBTN:
    case WM_CTLCOLORDLG:
    case WM_CTLCOLORSTATIC:
        {
            SetBkMode((HDC)wParam, TRANSPARENT);

            if (PhEnableThemeSupport)
            {
                switch (PhSiGetGraphPalette())
                {
                case PhSiGraphPaletteLight:
                    SetTextColor((HDC)wParam, RGB(0x0, 0x0, 0x0));
                    SetDCBrushColor((HDC)wParam, GetSysColor(COLOR_WINDOW));
                    break;
                case PhSiGraphPaletteDark:
                case PhSiGraphPaletteOldSchool:
                    SetTextColor((HDC)wParam, RGB(0xff, 0xff, 0xff));
                    SetDCBrushColor((HDC)wParam, PhThemeWindowBackgroundColor);
                    break;
                }
            }
            else
            {
                SetTextColor((HDC)wParam, GetSysColor(COLOR_WINDOWTEXT));
                SetDCBrushColor((HDC)wParam, GetSysColor(COLOR_WINDOW));
            }

            return (INT_PTR)PhStockDcBrush;
        }
        break;
    }

    return FALSE;
}

VOID PhSipOnInitDialog(
    VOID
    )
{
    //RECT clientRect;
    PH_STRINGREF sectionName;
    PPH_SYSINFO_SECTION section;

    InSizeMove = FALSE;
    DeferredSysInfoUpdate = FALSE;

    PhSetApplicationWindowIcon(PhSipWindow);

    PhSetControlTheme(PhSipWindow, L"explorer");
    PhSetWindowStyle(PhSipWindow, WS_CLIPCHILDREN, WS_CLIPCHILDREN);

    PhRegisterCallback(
        PhGetGeneralCallback(GeneralCallbackProcessProviderUpdatedEvent),
        PhSipSysInfoUpdateHandler,
        PhSipWindow,
        &ProcessesUpdatedRegistration
        );
    PhRegisterCallback(
        PhGetGeneralCallback(GeneralCallbackSettingsUpdated),
        PhSipSysInfoSettingsCallback,
        PhSipWindow,
        &SettingsUpdatedRegistration
        );

    ContainerControl = PhCreateDialog(
        PhInstanceHandle,
        MAKEINTRESOURCE(IDD_CONTAINER),
        PhSipWindow,
        PhSipContainerDialogProc,
        NULL
        );

    // 登録中はプラグインの FindSection から先に登録された項目を参照できるようにする。
    AllSectionList = PhCreateList(8);
    SectionList = PhReferenceObject(AllSectionList);
    PhSipInitializeParameters();
    CurrentView = SysInfoSummaryView;
    CurrentSection = NULL;

    PhSipCreateInternalSection(L"CPU", 0, PhSipCpuSectionCallback);
    PhSipCreateInternalSection(L"Memory", 0, PhSipMemorySectionCallback);
    PhSipCreateInternalSection(L"I/O", PH_SYSINFO_SECTION_AGGREGATE, PhSipIoSectionCallback);

    if (PhPluginsEnabled)
    {
        PH_PLUGIN_SYSINFO_POINTERS pointers;

        pointers.WindowHandle = PhSipWindow;
        pointers.CreateSection = PhSipCreateSection;
        pointers.FindSection = PhSipFindSection;
        pointers.EnterSectionView = PhSipEnterSectionView;
        pointers.RestoreSummaryView = PhSipRestoreSummaryView;
        PhInvokeCallback(PhGetGeneralCallback(GeneralCallbackSystemInformationInitializing), &pointers);
    }

    PhSipLoadSectionOrder();
    PhSipRebuildVisibleSections();

    SeparatorControl = PhCreateWindow(
        WC_STATIC,
        NULL,
        WS_CHILD | WS_CLIPSIBLINGS | SS_OWNERDRAW,
        0,
        0,
        0,
        0,
        PhSipWindow,
        NULL,
        NULL,
        NULL
        );
    RestoreSummaryControl = PhCreateWindow(
        WC_STATIC,
        NULL,
        WS_CHILD | WS_CLIPSIBLINGS | WS_TABSTOP | SS_OWNERDRAW | SS_NOTIFY,
        0,
        0,
        0,
        0,
        PhSipWindow,
        NULL,
        NULL,
        NULL
        );

    SummaryScrollEnabled = PhGetIntegerSetting(SETTING_SYSINFO_WINDOW_SCROLL_ENABLED);

    RestoreSummaryControlOldWndProc = PhGetWindowProcedure(RestoreSummaryControl);
    PhSetWindowProcedure(RestoreSummaryControl, PhSipPanelHookWndProc);
    RestoreSummaryControlHot = FALSE;
    RestoreSummaryControlHasFocus = FALSE;
    SectionScrollOffset = 0;
    SectionScrollMax = 0;
    SectionScrollPage = 0;
    SectionWheelRemainder = 0;

    //PhGetClientRect(PhSipWindow, &clientRect);
    MinimumSize.left = 0;
    MinimumSize.top = 0;
    MinimumSize.right = 430;
    MinimumSize.bottom = 290;
    MapDialogRect(PhSipWindow, &MinimumSize);

    MinimumSize.right += CurrentParameters.PanelWidth;
    MinimumSize.right += PhGetSystemMetrics(SM_CXFRAME, CurrentParameters.WindowDpi) * 2;
    MinimumSize.bottom += PhGetSystemMetrics(SM_CYFRAME, CurrentParameters.WindowDpi) * 2;

    if (SectionList->Count != 0)
    {
        //ULONG newMinimumHeight;
        //
        //newMinimumHeight =
        //    GetSystemMetrics(SM_CYCAPTION) +
        //    CurrentParameters.WindowPadding +
        //    CurrentParameters.MinimumGraphHeight * SectionList->Count +
        //    CurrentParameters.MinimumGraphHeight + // Back button
        //    CurrentParameters.GraphPadding * SectionList->Count +
        //    CurrentParameters.WindowPadding +
        //    clientRect.bottom - buttonRect.top +
        //    GetSystemMetrics(SM_CYFRAME) * 2;
        //
        //if (newMinimumHeight > (ULONG)MinimumSize.bottom)
        //    MinimumSize.bottom = newMinimumHeight;
    }

    if (PhValidWindowPlacementFromSetting(SETTING_SYSINFO_WINDOW_POSITION))
        PhLoadWindowPlacementFromSetting(SETTING_SYSINFO_WINDOW_POSITION, SETTING_SYSINFO_WINDOW_SIZE, PhSipWindow);
    else
        PhCenterWindow(PhSipWindow, NULL);

    if (InitialSectionName)
        PhInitializeStringRefLongHint(&sectionName, InitialSectionName);
    else
        sectionName = PhaGetStringSetting(SETTING_SYSINFO_WINDOW_SECTION)->sr;

    if (sectionName.Length != 0 && (section = PhSipFindSection(&sectionName)))
    {
        PhSipEnterSectionView(section);
    }
    else if (PhCsTaskManagerColors && SectionList->Count > 0)
    {
        PhSipEnterSectionView(SectionList->Items[0]);
    }

    PhRegisterWindowCallback(PhSipWindow, PH_PLUGIN_WINDOW_EVENT_TYPE_TOPMOST, NULL);

    //PhInitializeWindowTheme(PhSipWindow, PhEnableThemeSupport);
    PhInitializeThemeWindowFrame(PhSipWindow);

    PhSipOnSize(PhSipWindow, 0, 0, 0);
    PhSipOnUserMessage(SI_MSG_SYSINFO_UPDATE, 0, 0);
}

VOID PhSipOnDestroy(
    VOID
    )
{
    InSizeMove = FALSE;
    DeferredSysInfoUpdate = FALSE;

    PhUnregisterWindowCallback(PhSipWindow);
    PhUnregisterCallback(PhGetGeneralCallback(GeneralCallbackSettingsUpdated), &SettingsUpdatedRegistration);
    PhUnregisterCallback(PhGetGeneralCallback(GeneralCallbackProcessProviderUpdatedEvent), &ProcessesUpdatedRegistration);

    if (CurrentSection)
        PhSetStringSetting2(SETTING_SYSINFO_WINDOW_SECTION, &CurrentSection->Name);
    else
        PhSetStringSetting(SETTING_SYSINFO_WINDOW_SECTION, L"");

    PhSaveWindowPlacementToSetting(SETTING_SYSINFO_WINDOW_POSITION, SETTING_SYSINFO_WINDOW_SIZE, PhSipWindow);
    PhSipSaveWindowState();

    PostQuitMessage(0);
}

VOID PhSipOnNcDestroy(
    VOID
    )
{
    ULONG i;
    PPH_SYSINFO_SECTION section;

    for (i = 0; i < AllSectionList->Count; i++)
    {
        section = AllSectionList->Items[i];
        PhSipDestroySection(section);
    }

    CurrentSection = NULL;
    PhClearReference(&SectionList);
    PhClearReference(&AllSectionList);
    PhSipDeleteParameters();

    // Publish the window teardown last so the main thread's
    // PhShowSystemInformationDialog reaps this thread and recreates the
    // window instead of activating a destroyed handle. (dmex)
    WritePointerRelease(&PhSipWindow, NULL);
}

BOOLEAN PhSipOnSysCommand(
    _In_ ULONG Type,
    _In_ LONG CursorScreenX,
    _In_ LONG CursorScreenY
    )
{
    switch (Type)
    {
    case SC_MINIMIZE:
        {
            // Save the current window state because we may not have a chance to later.
            PhSipSaveWindowState();
        }
        break;
    }

    return FALSE;
}

VOID PhSipOnSize(
    _In_ HWND WindowHandle,
    _In_ UINT State,
    _In_ LONG Width,
    _In_ LONG Height
    )
{
    if (State != SIZE_MINIMIZED)
    {
        if (SectionList && SectionList->Count != 0)
        {
            if (CurrentView == SysInfoSummaryView)
                PhSipLayoutSummaryView();
            else if (CurrentView == SysInfoSectionView)
                PhSipLayoutSectionView();
        }
    }
}

VOID PhSipOnSizing(
    _In_ ULONG Edge,
    _In_ PRECT DragRectangle
    )
{
    PhResizingMinimumSize(DragRectangle, Edge, MinimumSize.right, MinimumSize.bottom);
}

VOID PhSipOnThemeChanged(
    VOID
    )
{
    if (SectionList)
        PhSipOnUserMessage(SI_MSG_SYSINFO_CHANGE_SETTINGS, 0, 0);
}

VOID PhSipOnCommand(
    _In_ HWND HwndControl,
    _In_ ULONG Id,
    _In_ ULONG Code
    )
{
    switch (Id)
    {
    case IDCANCEL:
        DestroyWindow(PhSipWindow);
        break;
    case IDC_BACK:
        {
            PhSipRestoreSummaryView();
        }
        break;
    case IDC_REFRESH:
        {
            SystemInformer_Refresh();
        }
        break;
    case IDC_PAUSE:
        {
            SystemInformer_SetUpdateAutomatically(!SystemInformer_GetUpdateAutomatically());
        }
        break;
    case IDC_MAXSCREEN:
        {
            static WINDOWPLACEMENT windowLayout = { sizeof(WINDOWPLACEMENT) };
            ULONG windowStyle = PhGetWindowStyle(PhSipWindow);

            if (FlagOn(windowStyle, WS_OVERLAPPEDWINDOW))
            {
                MONITORINFO info = { sizeof(MONITORINFO) };

                if (
                    GetWindowPlacement(PhSipWindow, &windowLayout) &&
                    GetMonitorInfo(MonitorFromWindow(PhSipWindow, MONITOR_DEFAULTTOPRIMARY), &info)
                    )
                {
                    PhSetWindowStyle(PhSipWindow, WS_OVERLAPPEDWINDOW, 0);
                    SetWindowPos(
                        PhSipWindow,
                        HWND_TOPMOST,
                        info.rcMonitor.left,
                        info.rcMonitor.top,
                        (info.rcMonitor.right - info.rcMonitor.left),
                        (info.rcMonitor.bottom - info.rcMonitor.top),
                        SWP_NOOWNERZORDER | SWP_FRAMECHANGED
                        );
                }
            }
            else
            {
                PhSetWindowStyle(PhSipWindow, WS_OVERLAPPEDWINDOW, WS_OVERLAPPEDWINDOW);
                SetWindowPlacement(PhSipWindow, &windowLayout);
                SetWindowPos(PhSipWindow, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            }
        }
        break;
    }

    if (SectionList && Id >= ID_DIGIT1 && Id <= ID_DIGIT9)
    {
        ULONG index;

        index = Id - ID_DIGIT1;

        if (index < SectionList->Count)
            PhSipEnterSectionView(SectionList->Items[index]);
    }

    if (SectionList && Code == STN_CLICKED)
    {
        ULONG i;
        PPH_SYSINFO_SECTION section;

        for (i = 0; i < SectionList->Count; i++)
        {
            section = SectionList->Items[i];

            if (Id == section->PanelId)
            {
                PhSipEnterSectionView(section);
                break;
            }
        }
    }

    if (HwndControl == RestoreSummaryControl)
    {
        if (Code == STN_CLICKED)
        {
            PhSipRestoreSummaryView();
        }
    }
}

_Function_class_(PH_GRAPH_MESSAGE_CALLBACK)
BOOLEAN NTAPI PhSipGraphCallback(
    _In_ HWND GraphHandle,
    _In_ ULONG GraphMessage,
    _In_ PVOID Parameter1,
    _In_ PVOID Parameter2,
    _In_ PVOID Context
    )
{
    switch (GraphMessage)
    {
    case GCN_GETDRAWINFO:
        {
            PPH_GRAPH_GETDRAWINFO getDrawInfo = (PPH_GRAPH_GETDRAWINFO)Parameter1;
            PPH_GRAPH_DRAW_INFO drawInfo = getDrawInfo->DrawInfo;
            PPH_SYSINFO_SECTION section = (PPH_SYSINFO_SECTION)Context;

            section->Callback(section, SysInfoGraphGetDrawInfo, drawInfo, NULL);

            if (CurrentView == SysInfoSectionView)
            {
                drawInfo->Flags &= ~(PH_GRAPH_USE_GRID_X | PH_GRAPH_USE_GRID_Y | PH_GRAPH_LABEL_MAX_Y);
            }
            else
            {
                LONG badWidth = CurrentParameters.PanelWidth;

                // Try not to draw max data point labels that will get covered by the
                // fade-out part of the graph.
                if (!PhEnableGraphSmoothing && badWidth < drawInfo->Width)
                    drawInfo->LabelMaxYIndexLimit = (drawInfo->Width - badWidth) / 2;
                else
                    drawInfo->LabelMaxYIndexLimit = ULONG_MAX;
            }
        }
        break;
    case GCN_GETTOOLTIPTEXT:
        {
            PPH_GRAPH_GETTOOLTIPTEXT getTooltipText = (PPH_GRAPH_GETTOOLTIPTEXT)Parameter1;
            PPH_SYSINFO_SECTION section = (PPH_SYSINFO_SECTION)Context;

            if (getTooltipText->Index < getTooltipText->TotalCount)
            {
                PH_SYSINFO_GRAPH_GET_TOOLTIP_TEXT graphGetTooltipText;

                graphGetTooltipText.Index = getTooltipText->Index;
                PhInitializeEmptyStringRef(&graphGetTooltipText.Text);

                section->Callback(section, SysInfoGraphGetTooltipText, &graphGetTooltipText, NULL);

                getTooltipText->Text = graphGetTooltipText.Text;
            }
        }
        break;
    case GCN_DRAWPANEL:
        {
            PPH_GRAPH_DRAWPANEL drawPanel = (PPH_GRAPH_DRAWPANEL)Parameter1;
            PPH_SYSINFO_SECTION section = (PPH_SYSINFO_SECTION)Context;

            if (CurrentView == SysInfoSummaryView)
            {
                PhSipDrawPanel(section, drawPanel->hdc, &drawPanel->Rect);
            }
        }
        break;
    case GCN_MOUSEEVENT:
        {
            PPH_GRAPH_MOUSEEVENT mouseEvent = (PPH_GRAPH_MOUSEEVENT)Parameter1;
            PPH_SYSINFO_SECTION section = (PPH_SYSINFO_SECTION)Context;

            if (mouseEvent->Message == WM_LBUTTONDOWN)
            {
                PhSipEnterSectionView(section);
            }
        }
        break;
    }

    return TRUE;
}

_Success_(return)
BOOLEAN PhSipOnNotify(
    _In_ NMHDR *Header,
    _Out_ LRESULT *Result
    )
{
    switch (Header->code)
    {
    case GCN_GETDRAWINFO:
        {
            PPH_GRAPH_GETDRAWINFO getDrawInfo = (PPH_GRAPH_GETDRAWINFO)Header;
            PPH_GRAPH_DRAW_INFO drawInfo = getDrawInfo->DrawInfo;
            ULONG i;
            PPH_SYSINFO_SECTION section;

            for (i = 0; i < SectionList->Count; i++)
            {
                section = SectionList->Items[i];

                if (getDrawInfo->Header.hwndFrom == section->GraphHandle)
                {
                    section->Callback(section, SysInfoGraphGetDrawInfo, drawInfo, NULL);

                    if (CurrentView == SysInfoSectionView)
                    {
                        drawInfo->Flags &= ~(PH_GRAPH_USE_GRID_X | PH_GRAPH_USE_GRID_Y | PH_GRAPH_LABEL_MAX_Y);
                    }
                    else
                    {
                        LONG badWidth = CurrentParameters.PanelWidth;

                        // Try not to draw max data point labels that will get covered by the
                        // fade-out part of the graph.
                        if (!PhEnableGraphSmoothing && badWidth < drawInfo->Width)
                            drawInfo->LabelMaxYIndexLimit = (drawInfo->Width - badWidth) / 2;
                        else
                            drawInfo->LabelMaxYIndexLimit = ULONG_MAX;
                    }

                    break;
                }
            }
        }
        break;
    case GCN_GETTOOLTIPTEXT:
        {
            PPH_GRAPH_GETTOOLTIPTEXT getTooltipText = (PPH_GRAPH_GETTOOLTIPTEXT)Header;
            ULONG i;
            PPH_SYSINFO_SECTION section;

            if (getTooltipText->Index < getTooltipText->TotalCount)
            {
                for (i = 0; i < SectionList->Count; i++)
                {
                    section = SectionList->Items[i];

                    if (getTooltipText->Header.hwndFrom == section->GraphHandle)
                    {
                        PH_SYSINFO_GRAPH_GET_TOOLTIP_TEXT graphGetTooltipText;

                        graphGetTooltipText.Index = getTooltipText->Index;
                        PhInitializeEmptyStringRef(&graphGetTooltipText.Text);

                        section->Callback(section, SysInfoGraphGetTooltipText, &graphGetTooltipText, NULL);

                        getTooltipText->Text = graphGetTooltipText.Text;

                        break;
                    }
                }
            }
        }
        break;
    case GCN_DRAWPANEL:
        {
            PPH_GRAPH_DRAWPANEL drawPanel = (PPH_GRAPH_DRAWPANEL)Header;
            ULONG i;
            PPH_SYSINFO_SECTION section;

            if (CurrentView == SysInfoSummaryView)
            {
                for (i = 0; i < SectionList->Count; i++)
                {
                    section = SectionList->Items[i];

                    if (drawPanel->Header.hwndFrom == section->GraphHandle)
                    {
                        PhSipDrawPanel(section, drawPanel->hdc, &drawPanel->Rect);
                        break;
                    }
                }
            }
        }
        break;
    case GCN_MOUSEEVENT:
        {
            PPH_GRAPH_MOUSEEVENT mouseEvent = (PPH_GRAPH_MOUSEEVENT)Header;
            ULONG i;
            PPH_SYSINFO_SECTION section;

            for (i = 0; i < SectionList->Count; i++)
            {
                section = SectionList->Items[i];

                if (mouseEvent->Header.hwndFrom == section->GraphHandle)
                {
                    if (mouseEvent->Message == WM_LBUTTONDOWN)
                    {
                        PhSipEnterSectionView(section);
                    }

                    break;
                }
            }
        }
        break;
    }

    return FALSE;
}

BOOLEAN PhSipOnDrawItem(
    _In_ ULONG_PTR Id,
    _In_ PDRAWITEMSTRUCT DrawItemStruct
    )
{
    ULONG i;
    PPH_SYSINFO_SECTION section;

    if (DrawItemStruct->hwndItem == RestoreSummaryControl)
    {
        PhSipDrawRestoreSummaryPanel(DrawItemStruct);
        return TRUE;
    }
    else if (DrawItemStruct->hwndItem == SeparatorControl)
    {
        PhSipDrawSeparator(DrawItemStruct);
        return TRUE;
    }

    for (i = 0; i < SectionList->Count; i++)
    {
        section = SectionList->Items[i];

        if (Id == section->PanelId)
        {
            PhSipDrawPanel(section, DrawItemStruct->hDC, &DrawItemStruct->rcItem);
            return TRUE;
        }
    }

    return FALSE;
}

VOID PhSipOnUserMessage(
    _In_ ULONG Message,
    _In_ ULONG_PTR WParam,
    _In_ ULONG_PTR LParam
    )
{
    switch (Message)
    {
    case SI_MSG_SYSINFO_ACTIVATE:
        {
            PWSTR sectionName = (PWSTR)WParam;

            if (SectionList && sectionName)
            {
                PH_STRINGREF sectionNameSr;
                PPH_SYSINFO_SECTION section;

                PhInitializeStringRefLongHint(&sectionNameSr, sectionName);
                section = PhSipFindSection(&sectionNameSr);

                if (section)
                    PhSipEnterSectionView(section);
                else
                    PhSipRestoreSummaryView();
            }

            if (IsMinimized(PhSipWindow))
                ShowWindow(PhSipWindow, SW_RESTORE);
            else if (!IsWindowVisible(PhSipWindow) &&
                PhGetIntegerSetting(SETTING_SYSINFO_WINDOW_STATE) == SW_MAXIMIZE)
                ShowWindow(PhSipWindow, SW_SHOWMAXIMIZED);
            else
                ShowWindow(PhSipWindow, SW_SHOW);

            SetForegroundWindow(PhSipWindow);
        }
        break;
    case SI_MSG_SYSINFO_UPDATE:
        {
            ULONG i;
            PPH_SYSINFO_SECTION section;

            if (InSizeMove)
            {
                DeferredSysInfoUpdate = TRUE;
                break;
            }

            if (SectionList)
            {
                for (i = 0; i < SectionList->Count; i++)
                {
                    section = SectionList->Items[i];

                    section->Callback(section, SysInfoTick, NULL, NULL);

                    section->GraphState.Valid = FALSE;
                    section->GraphState.TooltipIndex = ULONG_MAX;

                    // 選択中の詳細画面は、対応するカードが画面外でも更新する。
                    if (CurrentView == SysInfoSectionView && !IsWindowVisible(section->GraphHandle))
                        continue;

                    Graph_Update(section->GraphHandle);
                    InvalidateRect(section->PanelHandle, NULL, FALSE);
                }
            }
        }
        break;
    case SI_MSG_SYSINFO_CHANGE_SETTINGS:
        {
            ULONG i;
            PPH_SYSINFO_SECTION section;
            PH_GRAPH_OPTIONS options;

            PhSipUpdateColorParameters();

            if (SectionList)
            {
                for (i = 0; i < SectionList->Count; i++)
                {
                    section = SectionList->Items[i];
                    Graph_GetOptions(section->GraphHandle, &options);
                    options.FadeOutBackColor = CurrentParameters.GraphBackColor;
                    options.FadeOutWidth = CurrentParameters.PanelWidth + PH_SYSINFO_FADE_ADD;
                    Graph_SetOptions(section->GraphHandle, &options);
                    Graph_Draw(section->GraphHandle);
                    InvalidateRect(section->GraphHandle, NULL, FALSE);
                }
            }

            PhSipOnSize(PhSipWindow, 0, 0, 0);
        }
        break;
    }
}

VOID PhSiNotifyChangeSettings(
    VOID
    )
{
    PhSipUpdateColorParameters();
}

static HFONT PhSipCreateGraphLabelFont(
    _In_ LONG WindowDpi
    )
{
    LOGFONT logFont;
    HFONT fontHandle;

    if (PhGetSystemParametersInfo(SPI_GETICONTITLELOGFONT, sizeof(LOGFONT), &logFont, WindowDpi))
    {
        logFont.lfHeight += PhMultiplyDivideSigned(1, WindowDpi, 72);
        fontHandle = CreateFontIndirect(&logFont);
        if (fontHandle) return fontHandle;
    }

    return PhCreateApplicationFont(WindowDpi);
}

static VOID PhSipDeleteGraphFonts(
    _Inout_ PPH_GRAPH_DRAW_INFO DrawInfo
    )
{
    HFONT textFont = DrawInfo->CachedTextFont;
    HFONT labelYFont = DrawInfo->CachedLabelYFont;

    if (DrawInfo->CachedTextFont)
    {
        DeleteFont(textFont);
        DrawInfo->CachedTextFont = NULL;
    }

    if (DrawInfo->CachedLabelYFont)
    {
        if (labelYFont != textFont)
            DeleteFont(labelYFont);

        DrawInfo->CachedLabelYFont = NULL;
    }

    DrawInfo->CachedFontDpi = 0;
}

// Mixes Weight/255 of Color2 into Color1.
static COLORREF PhSipMixColor(
    _In_ COLORREF Color1,
    _In_ COLORREF Color2,
    _In_ ULONG Weight
    )
{
    return RGB(
        (GetRValue(Color1) * (255 - Weight) + GetRValue(Color2) * Weight) / 255,
        (GetGValue(Color1) * (255 - Weight) + GetGValue(Color2) * Weight) / 255,
        (GetBValue(Color1) * (255 - Weight) + GetBValue(Color2) * Weight) / 255
        );
}

static COLORREF PhpMapTaskManagerGraphColor(
    _In_ COLORREF Color,
    _In_ BOOLEAN DarkMode
    )
{
    if (Color == PhCsColorCpuKernel || Color == 0x00ff00)
        return DarkMode ? RGB(0x38, 0xA8, 0xE8) : RGB(0x11, 0x7D, 0xBB);
    if (Color == PhCsColorCpuUser || Color == 0x0000ff)
        return DarkMode ? RGB(0x74, 0xCC, 0xFF) : RGB(0x0B, 0x5A, 0x8A);
    if (Color == PhCsColorPrivate || Color == 0x0077ff)
        return DarkMode ? RGB(0xB8, 0x6B, 0xE6) : RGB(0x8B, 0x12, 0xAE);
    if (Color == PhCsColorPhysical || Color == 0xff8000)
        return DarkMode ? RGB(0x4C, 0xC2, 0xFF) : RGB(0x00, 0x78, 0xD4);
    if (Color == PhCsColorIoReadOther || Color == 0x00ffff)
        return DarkMode ? RGB(0x52, 0xC4, 0x5A) : RGB(0x4D, 0x9A, 0x2A);
    if (Color == PhCsColorIoWrite || Color == 0xff0077)
        return DarkMode ? RGB(0x2F, 0xA8, 0x8E) : RGB(0x2E, 0x7D, 0x6B);

    return Color;
}

PH_SI_GRAPH_PALETTE PhSiGetGraphPalette(
    VOID
    )
{
    COLORREF backColor = PhThemeWindowBackgroundColor;

    if (PH_GRAPH_MODE_IS_OLD_COLORS(PhCsGraphColorMode))
        return PhSiGraphPaletteOldSchool;

    // The theme palette is current even for Automatic, which follows Windows.
    if (PhEnableThemeSupport && GetRValue(backColor) * 299 + GetGValue(backColor) * 587 + GetBValue(backColor) * 114 < 128 * 1000)
        return PhSiGraphPaletteDark;

    return PhSiGraphPaletteLight;
}

_Function_class_(PH_SYSINFO_COLOR_SETUP_FUNCTION)
VOID PhSiSetColorsGraphDrawInfo(
    _Out_ PPH_GRAPH_DRAW_INFO DrawInfo,
    _In_ COLORREF Color1,
    _In_ COLORREF Color2,
    _In_ LONG WindowDpi
    )
{
    PH_SI_GRAPH_PALETTE palette = PhSiGetGraphPalette();

    if (DrawInfo->CachedFontDpi != WindowDpi || !DrawInfo->CachedTextFont || !DrawInfo->CachedLabelYFont)
    {
        PhSipDeleteGraphFonts(DrawInfo);

        if (!DrawInfo->CachedTextFont)
        {
            DrawInfo->CachedTextFont = PhSipCreateGraphLabelFont(WindowDpi);
        }

        if (!DrawInfo->CachedLabelYFont)
        {
            DrawInfo->CachedLabelYFont = DrawInfo->CachedTextFont;
        }

        DrawInfo->CachedFontDpi = WindowDpi;
    }

    // Cache per-graph fonts so one window's DPI does not replace another's handles.

    if (FlagOn(DrawInfo->Flags, PH_GRAPH_LABEL_MAX_Y))
        DrawInfo->LabelYFont = DrawInfo->CachedLabelYFont;
    else
        DrawInfo->LabelYFont = NULL;

    DrawInfo->TextFont = DrawInfo->CachedTextFont;

    // Set up the colors.

    if (PhCsTaskManagerColors && palette != PhSiGraphPaletteOldSchool)
    {
        BOOLEAN darkMode = palette == PhSiGraphPaletteDark;
        ULONG fillWeight = darkMode ? 96 : 68;

        DrawInfo->BackColor = darkMode ? RGB(0x1A, 0x1A, 0x1A) : RGB(0xFF, 0xFF, 0xFF);
        DrawInfo->LineColor1 = PhpMapTaskManagerGraphColor(Color1, darkMode);
        DrawInfo->LineColor2 = PhpMapTaskManagerGraphColor(Color2, darkMode);
        DrawInfo->LineBackColor1 = PhSipMixColor(DrawInfo->BackColor, DrawInfo->LineColor1, fillWeight);
        DrawInfo->LineBackColor2 = PhSipMixColor(DrawInfo->BackColor, DrawInfo->LineColor2, fillWeight);
        DrawInfo->GridColor = PhSipMixColor(DrawInfo->BackColor, DrawInfo->LineColor1, darkMode ? 44 : 48);
        DrawInfo->LabelYColor = darkMode ? RGB(0xB8, 0xB8, 0xB8) : RGB(0x58, 0x58, 0x58);
        DrawInfo->TextColor = darkMode ? RGB(0xF2, 0xF2, 0xF2) : RGB(0x1A, 0x1A, 0x1A);
        DrawInfo->TextBoxColor = DrawInfo->BackColor;
        return;
    }

    switch (palette)
    {
    case PhSiGraphPaletteLight:
        DrawInfo->BackColor = RGB(0xef, 0xef, 0xef);
        DrawInfo->LineColor1 = PhHalveColorBrightness(Color1);
        DrawInfo->LineBackColor1 = PhMakeColorBrighter(Color1, 125);
        DrawInfo->LineColor2 = PhHalveColorBrightness(Color2);
        DrawInfo->LineBackColor2 = PhMakeColorBrighter(Color2, 125);
        DrawInfo->GridColor = RGB(0xc7, 0xc7, 0xc7);
        DrawInfo->LabelYColor = PhEnableGraphSmoothing ? RGB(0x40, 0x40, 0x40) : RGB(0xa0, 0x60, 0x20);
        DrawInfo->TextColor = RGB(0x00, 0x00, 0x00);
        DrawInfo->TextBoxColor = RGB(0xe7, 0xe7, 0xe7);
        break;
    case PhSiGraphPaletteDark:
        DrawInfo->BackColor = PhThemeWindowBackgroundColor;
        DrawInfo->LineColor1 = Color1;
        DrawInfo->LineBackColor1 = PhHalveColorBrightness(Color1);
        DrawInfo->LineColor2 = Color2;
        DrawInfo->LineBackColor2 = PhHalveColorBrightness(Color2);
        DrawInfo->GridColor = PhSipMixColor(PhThemeWindowBackgroundColor, PhThemeWindowTextColor, 28);
        DrawInfo->LabelYColor = PhEnableGraphSmoothing ? PhSipMixColor(PhThemeWindowTextColor, PhThemeWindowBackgroundColor, 40) : RGB(0xd0, 0xa0, 0x70);
        DrawInfo->TextColor = PhSipMixColor(PhThemeWindowTextColor, PhThemeWindowBackgroundColor, 40);
        DrawInfo->TextBoxColor = PhSipMixColor(PhThemeWindowBackgroundColor, PhThemeWindowTextColor, 20);
        break;
    case PhSiGraphPaletteOldSchool:
        DrawInfo->BackColor = RGB(0x00, 0x00, 0x00);
        DrawInfo->LineColor1 = Color1;
        DrawInfo->LineBackColor1 = PhHalveColorBrightness(Color1);
        DrawInfo->LineColor2 = Color2;
        DrawInfo->LineBackColor2 = PhHalveColorBrightness(Color2);
        DrawInfo->GridColor = RGB(0x00, 0x57, 0x00);
        DrawInfo->LabelYColor = PhEnableGraphSmoothing ? RGB(0xc8, 0xc8, 0xc8) : RGB(0xd0, 0xa0, 0x70);
        DrawInfo->TextColor = RGB(0x00, 0xff, 0x00);
        DrawInfo->TextBoxColor = RGB(0x00, 0x22, 0x00);
        break;
    }
}

_Function_class_(PH_GRAPH_LABEL_Y_FUNCTION)
PPH_STRING PhSiSizeLabelYFunction(
    _In_ PPH_GRAPH_DRAW_INFO DrawInfo,
    _In_ ULONG DataIndex,
    _In_ FLOAT Value,
    _In_ FLOAT Parameter
    )
{
    ULONG64 size;

    size = (ULONG64)(Value * Parameter);

    if (size != 0)
    {
        PH_FORMAT format;

        format.Type = SizeFormatType | FormatUsePrecision | FormatUseRadix;
        format.Precision = 0;
        format.Radix = (UCHAR)PhMaxSizeUnit;
        format.u.Size = size;

        return PhFormat(&format, 1, 0);
    }
    else
    {
        return PhReferenceEmptyString();
    }
}

_Function_class_(PH_GRAPH_LABEL_Y_FUNCTION)
PPH_STRING PhSiDoubleLabelYFunction(
    _In_ PPH_GRAPH_DRAW_INFO DrawInfo,
    _In_ ULONG DataIndex,
    _In_ FLOAT Value,
    _In_ FLOAT Parameter
    )
{
    FLOAT value;

    value = (FLOAT)(Value * Parameter);

    if (value != 0)
    {
        PH_FORMAT format[2];

        PhInitFormatF(&format[0], value * 100.f, PhMaxPrecisionUnit);
        PhInitFormatC(&format[1], L'%');

        return PhFormat(format, RTL_NUMBER_OF(format), 0);
    }
    else
    {
        return PhReferenceEmptyString();
    }
}

_Function_class_(PH_GRAPH_LABEL_Y_FUNCTION)
PPH_STRING PhSiUInt64LabelYFunction(
    _In_ PPH_GRAPH_DRAW_INFO DrawInfo,
    _In_ ULONG DataIndex,
    _In_ FLOAT Value,
    _In_ FLOAT Parameter
    )
{
    ULONG64 value = (ULONG64)(Value * Parameter);

    if (value != 0)
    {
        return PhFormatUInt64(value, TRUE);
    }
    else
    {
        return PhReferenceEmptyString();
    }
}

VOID PhSipRegisterDialog(
    _In_ HWND DialogWindowHandle
    )
{
    if (!PhSipDialogList)
        PhSipDialogList = PhCreateList(4);

    PhAddItemList(PhSipDialogList, DialogWindowHandle);
}

VOID PhSipUnregisterDialog(
    _In_ HWND DialogWindowHandle
    )
{
    ULONG index;

    if ((index = PhFindItemList(PhSipDialogList, DialogWindowHandle)) != ULONG_MAX)
        PhRemoveItemList(PhSipDialogList, index);
}

VOID PhSipInitializeParameters(
    VOID
    )
{
    LOGFONT logFont;
    LOGFONT titleFont;
    HDC hdc;
    TEXTMETRIC textMetrics;
    HFONT originalFont;

    PhSipDeleteParameters();

    memset(&CurrentParameters, 0, sizeof(PH_SYSINFO_PARAMETERS));
    memset(&logFont, 0, sizeof(LOGFONT));

    CurrentParameters.WindowDpi = PhGetWindowDpi(PhSipWindow);
    CurrentParameters.SysInfoWindowHandle = PhSipWindow;
    CurrentParameters.ContainerWindowHandle = ContainerControl;

    if (PhGetSystemParametersInfo(SPI_GETICONTITLELOGFONT, sizeof(LOGFONT), &logFont, CurrentParameters.WindowDpi))
    {
        CurrentParameters.Font = CreateFontIndirect(&logFont);
    }
    else
    {
        CurrentParameters.Font = PhCreateApplicationFont(CurrentParameters.WindowDpi);
    }

    hdc = GetDC(PhSipWindow);

    if (CurrentParameters.Font)
        GetObject(CurrentParameters.Font, sizeof(LOGFONT), &logFont);

    logFont.lfHeight -= PhMultiplyDivideSigned(3, CurrentParameters.WindowDpi, 72);
    CurrentParameters.MediumFont = CreateFontIndirect(&logFont);

    titleFont = logFont;
    titleFont.lfWeight = FW_SEMIBOLD;
    SidebarTitleFont = CreateFontIndirect(&titleFont);

    logFont.lfHeight -= PhMultiplyDivideSigned(3, CurrentParameters.WindowDpi, 72);
    CurrentParameters.LargeFont = CreateFontIndirect(&logFont);

    PhSipUpdateColorParameters();

    CurrentParameters.ColorSetupFunction = PhSiSetColorsGraphDrawInfo;

    originalFont = SelectFont(hdc, CurrentParameters.Font);
    GetTextMetrics(hdc, &textMetrics);
    CurrentParameters.FontHeight = textMetrics.tmHeight;
    CurrentParameters.FontAverageWidth = textMetrics.tmAveCharWidth;

    SelectFont(hdc, CurrentParameters.MediumFont);
    GetTextMetrics(hdc, &textMetrics);
    CurrentParameters.MediumFontHeight = textMetrics.tmHeight;
    CurrentParameters.MediumFontAverageWidth = textMetrics.tmAveCharWidth;

    SelectFont(hdc, originalFont);

    // Internal padding and other values
    CurrentParameters.PanelPadding = PhScaleToDisplay(PH_SYSINFO_PANEL_PADDING, CurrentParameters.WindowDpi);
    CurrentParameters.WindowPadding = PhScaleToDisplay(PH_SYSINFO_WINDOW_PADDING, CurrentParameters.WindowDpi);
    CurrentParameters.GraphPadding = PhScaleToDisplay(PH_SYSINFO_GRAPH_PADDING, CurrentParameters.WindowDpi);
    CurrentParameters.SmallGraphWidth = PhScaleToDisplay(PH_SYSINFO_SMALL_GRAPH_WIDTH, CurrentParameters.WindowDpi);
    CurrentParameters.SmallGraphPadding = PhScaleToDisplay(PH_SYSINFO_SMALL_GRAPH_PADDING, CurrentParameters.WindowDpi);
    CurrentParameters.SeparatorWidth = PH_SYSINFO_SEPARATOR_WIDTH;
    CurrentParameters.CpuPadding = PhScaleToDisplay(PH_SYSINFO_CPU_PADDING, CurrentParameters.WindowDpi);
    CurrentParameters.MemoryPadding = PhScaleToDisplay(PH_SYSINFO_MEMORY_PADDING, CurrentParameters.WindowDpi);

#if defined(SYSINFO_SCROLL_ANCHOR)
    CurrentParameters.MinimumGraphHeight = PhGetIntegerSetting(SETTING_SYSINFO_MINIMUM_GRAPH_HEIGHT);
#else
    CurrentParameters.MinimumGraphHeight =
        CurrentParameters.PanelPadding +
        CurrentParameters.MediumFontHeight +
        CurrentParameters.PanelPadding;
#endif

    CurrentParameters.SectionViewGraphHeight = max(
        CurrentParameters.PanelPadding * 2 + (LONG)CurrentParameters.MediumFontHeight +
        (LONG)CurrentParameters.FontHeight * 2 + PhScaleToDisplay(2, CurrentParameters.WindowDpi),
        PhScaleToDisplay(52, CurrentParameters.WindowDpi)
        );
    CurrentParameters.PanelWidth = max(
        (LONG)CurrentParameters.MediumFontAverageWidth * 14,
        PhScaleToDisplay(136, CurrentParameters.WindowDpi)
        );

    ReleaseDC(PhSipWindow, hdc);
}

VOID PhSipDeleteParameters(
    VOID
    )
{
    if (CurrentParameters.Font)
        DeleteFont(CurrentParameters.Font);
    if (CurrentParameters.MediumFont)
        DeleteFont(CurrentParameters.MediumFont);
    if (CurrentParameters.LargeFont)
        DeleteFont(CurrentParameters.LargeFont);
    if (SidebarTitleFont)
        DeleteFont(SidebarTitleFont);

    SidebarTitleFont = NULL;
    CurrentParameters.Font = NULL;
    CurrentParameters.MediumFont = NULL;
    CurrentParameters.LargeFont = NULL;
}

VOID PhSipUpdateColorParameters(
    VOID
    )
{
    switch (PhSiGetGraphPalette())
    {
    case PhSiGraphPaletteLight:
        CurrentParameters.GraphBackColor = PhCsTaskManagerColors ? RGB(0xFF, 0xFF, 0xFF) : RGB(0xef, 0xef, 0xef);
        CurrentParameters.PanelForeColor = RGB(0x00, 0x00, 0x00);
        break;
    case PhSiGraphPaletteDark:
        CurrentParameters.GraphBackColor = PhCsTaskManagerColors ? RGB(0x1A, 0x1A, 0x1A) : PhThemeWindowBackgroundColor;
        CurrentParameters.PanelForeColor = PhThemeWindowTextColor;
        break;
    case PhSiGraphPaletteOldSchool:
        CurrentParameters.GraphBackColor = RGB(0x00, 0x00, 0x00);
        CurrentParameters.PanelForeColor = RGB(0xff, 0xff, 0xff);
        break;
    }
}

_Function_class_(PH_SYSINFO_CREATE_SECTION)
PPH_SYSINFO_SECTION PhSipCreateSection(
    _In_ PPH_SYSINFO_SECTION Template
    )
{
    PPH_SYSINFO_SECTION section;
    PH_GRAPH_OPTIONS options;
    PH_GRAPH_CREATEPARAMS graphCreateParams;

    section = PhAllocateZero(sizeof(PH_SYSINFO_SECTION));
    section->Name = Template->Name;
    section->Flags = Template->Flags;
    section->Callback = Template->Callback;
    section->Context = Template->Context;

    memset(&options, 0, sizeof(PH_GRAPH_OPTIONS));
    options.FadeOutBackColor = CurrentParameters.GraphBackColor;
    options.FadeOutWidth = CurrentParameters.PanelWidth + PH_SYSINFO_FADE_ADD;
    options.DefaultCursor = PhLoadCursor(NULL, IDC_HAND);

    memset(&graphCreateParams, 0, sizeof(PH_GRAPH_CREATEPARAMS));
    graphCreateParams.Size = sizeof(PH_GRAPH_CREATEPARAMS);
    graphCreateParams.Callback = PhSipGraphCallback;
    graphCreateParams.Options = options;
    graphCreateParams.Context = section;

    section->GraphHandle = PhCreateWindow(
        PH_GRAPH_CLASSNAME,
        NULL,
        WS_VISIBLE | WS_CHILD | WS_BORDER | WS_TABSTOP | GC_STYLE_FADEOUT | GC_STYLE_DRAW_PANEL,
        0,
        0,
        0,
        0,
        PhSipWindow,
        NULL,
        NULL,
        &graphCreateParams
        );
    PhInitializeGraphState(&section->GraphState);
    if (PhEnableTooltipSupport) Graph_SetTooltip(section->GraphHandle, TRUE);
    section->Parameters = &CurrentParameters;

    section->PanelId = IDDYNAMIC + AllSectionList->Count * 2 + 2;
    section->PanelHandle = PhCreateWindow(
        WC_STATIC,
        NULL,
        WS_CHILD | SS_OWNERDRAW | SS_NOTIFY,
        0,
        0,
        0,
        0,
        PhSipWindow,
        UlongToHandle(section->PanelId),
        NULL,
        NULL
        );

    section->GraphWindowProc = PhGetWindowProcedure(section->GraphHandle);
    section->PanelWindowProc = PhGetWindowProcedure(section->PanelHandle);

    PhSetWindowContext(section->GraphHandle, 0xF, section);
    PhSetWindowContext(section->PanelHandle, 0xF, section);

    PhSetWindowProcedure(section->GraphHandle, PhSipGraphHookWndProc);
    PhSetWindowProcedure(section->PanelHandle, PhSipPanelHookWndProc);

    PhAddItemList(AllSectionList, section);

    section->Callback(section, SysInfoCreate, NULL, NULL);

    return section;
}

VOID PhSipDestroySection(
    _In_ PPH_SYSINFO_SECTION Section
    )
{
    Section->Callback(Section, SysInfoDestroy, NULL, NULL);

    PhDeleteGraphState(&Section->GraphState);
    PhFree(Section);
}

_Function_class_(PH_SYSINFO_FIND_SECTION)
PPH_SYSINFO_SECTION PhSipFindSection(
    _In_ PPH_STRINGREF Name
    )
{
    ULONG i;
    PPH_SYSINFO_SECTION section;

    for (i = 0; i < SectionList->Count; i++)
    {
        section = SectionList->Items[i];

        if (PhSipMatchesSectionName(section, Name))
            return section;
    }

    return NULL;
}

PPH_SYSINFO_SECTION PhSipCreateInternalSection(
    _In_ PWSTR Name,
    _In_ ULONG Flags,
    _In_ PPH_SYSINFO_SECTION_CALLBACK Callback
    )
{
    PH_SYSINFO_SECTION section;

    memset(&section, 0, sizeof(PH_SYSINFO_SECTION));
    PhInitializeStringRefLongHint(&section.Name, Name);
    section.Flags = Flags;
    section.Callback = Callback;

    return PhSipCreateSection(&section);
}

static LONG PhSipSectionStep(
    VOID
    )
{
    return CurrentParameters.SectionViewGraphHeight + (LONG)CurrentParameters.SmallGraphPadding;
}

static LONG PhSipSeparatorLeft(
    VOID
    )
{
    return CurrentParameters.WindowPadding * 2 + (LONG)CurrentParameters.SmallGraphWidth +
        (LONG)CurrentParameters.SmallGraphPadding + CurrentParameters.PanelWidth;
}

static BOOLEAN PhSipSectionCardVisible(
    _In_ LONG Top,
    _In_ LONG AvailableHeight
    )
{
    return Top >= 0 && Top <= AvailableHeight - CurrentParameters.SectionViewGraphHeight;
}

static COLORREF PhSipCardBackground(
    _In_opt_ PPH_SYSINFO_SECTION Section,
    _In_ BOOLEAN DarkMode
    )
{
    if (Section && Section == CurrentSection)
        return DarkMode ? RGB(0x1E, 0x32, 0x48) : RGB(0xE5, 0xF1, 0xFB);

    if (Section ?
        Section->GraphHot || Section->PanelHot || (Section->HasFocus && !Section->HideFocus) :
        RestoreSummaryControlHot || RestoreSummaryControlHasFocus)
    {
        return DarkMode ? RGB(0x28, 0x28, 0x28) : RGB(0xF3, 0xF3, 0xF3);
    }

    return DarkMode ? PhThemeWindowBackgroundColor : RGB(0xFF, 0xFF, 0xFF);
}

static VOID PhSipInvalidateSidebar(
    VOID
    )
{
    RECT rect;

    if (PhGetClientRect(PhSipWindow, &rect))
    {
        rect.right = PhSipSeparatorLeft();
        InvalidateRect(PhSipWindow, &rect, FALSE);
    }
}

static VOID PhSipPaintSidebar(
    _In_ HWND WindowHandle
    )
{
    PAINTSTRUCT paint;
    HDC hdc;
    LONG padding = CurrentParameters.WindowPadding;
    LONG separatorLeft = PhSipSeparatorLeft();
    LONG availableHeight = SectionScrollPage;
    LONG top = -SectionScrollOffset;
    LONG barWidth = PhScaleToDisplay(3, CurrentParameters.WindowDpi);
    BOOLEAN darkMode = PhThemeWindowUseDarkBackground();

    if (!(hdc = BeginPaint(WindowHandle, &paint)))
        return;

    SetDCBrushColor(hdc, darkMode ? PhThemeWindowBackgroundColor : RGB(0xFF, 0xFF, 0xFF));
    FillRect(hdc, &paint.rcPaint, PhStockDcBrush);

    // 子ウィンドウを除く余白を同じ色で描き、グラフと統計を一枚のカードにまとめる。
    for (ULONG i = 0; i <= SectionList->Count; i++, top += PhSipSectionStep())
    {
        PPH_SYSINFO_SECTION section = i < SectionList->Count ? SectionList->Items[i] : NULL;
        RECT card;

        if (!PhSipSectionCardVisible(top, availableHeight))
            continue;

        card.left = padding / 2;
        card.right = separatorLeft - padding;
        card.top = padding + top;
        card.bottom = card.top + CurrentParameters.SectionViewGraphHeight;
        InflateRect(&card, 0, (LONG)CurrentParameters.SmallGraphPadding / 2);
        SetDCBrushColor(hdc, PhSipCardBackground(section, darkMode));
        FillRect(hdc, &card, PhStockDcBrush);

        if (section && section == CurrentSection)
        {
            card.left = (padding - barWidth) / 2;
            card.right = card.left + barWidth;
            InflateRect(&card, 0, -CurrentParameters.SectionViewGraphHeight / 4);
            SetDCBrushColor(hdc, darkMode ? RGB(0x4C, 0xC2, 0xFF) : RGB(0x00, 0x67, 0xC0));
            FillRect(hdc, &card, PhStockDcBrush);
        }
    }

    if (SectionScrollMax > 0 && availableHeight > 0)
    {
        RECT thumb;
        LONG height = MulDiv(availableHeight, availableHeight, availableHeight + SectionScrollMax);

        height = min(availableHeight, max(height, PhScaleToDisplay(20, CurrentParameters.WindowDpi)));
        thumb.left = separatorLeft - (padding + barWidth) / 2;
        thumb.right = thumb.left + barWidth;
        thumb.top = padding + MulDiv(SectionScrollOffset, availableHeight - height, SectionScrollMax);
        thumb.bottom = thumb.top + height;
        SetDCBrushColor(hdc, darkMode ? RGB(0x60, 0x60, 0x60) : RGB(0xBE, 0xBE, 0xBE));
        FillRect(hdc, &thumb, PhStockDcBrush);
    }

    EndPaint(WindowHandle, &paint);
}

VOID PhSipDrawRestoreSummaryPanel(
    _In_ PDRAWITEMSTRUCT DrawItemStruct
    )
{
    PCWSTR backText = PhTranslate(L"Back");
    BOOLEAN darkMode = PhThemeWindowUseDarkBackground();
    HDC hdc = DrawItemStruct->hDC;
    HFONT oldFont;

    SetBkMode(hdc, TRANSPARENT);
    SetDCBrushColor(hdc, PhSipCardBackground(NULL, darkMode));
    FillRect(hdc, &DrawItemStruct->rcItem, PhStockDcBrush);
    SetTextColor(hdc, darkMode ? RGB(0xF2, 0xF2, 0xF2) : RGB(0x1A, 0x1A, 0x1A));

    // 旧カタログにはウィザード用の「< &Back」しかないため、単独の訳がない場合に補う。
    if (PRIMARYLANGID(PhGetUILanguageId()) == LANG_JAPANESE && PhEqualStringZ(backText, L"Back", FALSE))
        backText = L"戻る";

    oldFont = SelectFont(hdc, SidebarTitleFont ? SidebarTitleFont : CurrentParameters.MediumFont);
    DrawText(hdc, backText, (INT)PhCountStringZ(backText), &DrawItemStruct->rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (oldFont)
        SelectFont(hdc, oldFont);
}

VOID PhSipDrawSeparator(
    _In_ PDRAWITEMSTRUCT DrawItemStruct
    )
{
    SetDCBrushColor(DrawItemStruct->hDC, PhThemeWindowUseDarkBackground() ? RGB(0x36, 0x36, 0x36) : RGB(0xDF, 0xDF, 0xDF));
    FillRect(DrawItemStruct->hDC, &DrawItemStruct->rcItem, PhStockDcBrush);
}

VOID PhSipDrawPanel(
    _In_ PPH_SYSINFO_SECTION Section,
    _In_ HDC hdc,
    _In_ PRECT Rect
    )
{
    PH_SYSINFO_DRAW_PANEL sysInfoDrawPanel;

    if (CurrentView == SysInfoSectionView)
    {
        SetDCBrushColor(hdc, PhSipCardBackground(Section, PhThemeWindowUseDarkBackground()));
        FillRect(hdc, Rect, PhStockDcBrush);
    }

    sysInfoDrawPanel.hdc = hdc;
    sysInfoDrawPanel.Rect = *Rect;
    sysInfoDrawPanel.Rect.right = CurrentParameters.PanelWidth;
    sysInfoDrawPanel.CustomDraw = FALSE;

    sysInfoDrawPanel.Title = NULL;
    sysInfoDrawPanel.SubTitle = NULL;
    sysInfoDrawPanel.SubTitleOverflow = NULL;

    Section->Callback(Section, SysInfoGraphDrawPanel, &sysInfoDrawPanel, NULL);

    if (!sysInfoDrawPanel.CustomDraw)
    {
        sysInfoDrawPanel.Rect.right = Rect->right;
        PhSipDefaultDrawPanel(Section, &sysInfoDrawPanel);
    }

    PhClearReference(&sysInfoDrawPanel.Title);
    PhClearReference(&sysInfoDrawPanel.SubTitle);
    PhClearReference(&sysInfoDrawPanel.SubTitleOverflow);
}

static VOID PhSipDrawSidebarText(
    _In_ PPH_SYSINFO_DRAW_PANEL DrawPanel
    )
{
    HDC hdc = DrawPanel->hdc;
    RECT rect = DrawPanel->Rect;
    BOOLEAN darkMode = PhThemeWindowUseDarkBackground();
    HFONT oldFont;
    ULONG flags = DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX;
    LONG gap = PhScaleToDisplay(3, CurrentParameters.WindowDpi);
    LONG titleHeight = (LONG)CurrentParameters.MediumFontHeight;
    LONG lineHeight = (LONG)CurrentParameters.FontHeight;
    LONG blockHeight = titleHeight;
    PH_STRINGREF lines[2] = { 0 };

    rect.left += (LONG)CurrentParameters.SmallGraphPadding + CurrentParameters.PanelPadding;
    rect.right -= CurrentParameters.PanelPadding;

    oldFont = SelectFont(hdc, CurrentParameters.Font);

    if (DrawPanel->SubTitle)
    {
        PhSplitStringRefAtChar(&DrawPanel->SubTitle->sr, L'\n', &lines[0], &lines[1]);

        // 必要な幅は改行ごとに測り、収まらない場合のみ短い表記を使う。
        if (DrawPanel->SubTitleOverflow)
        {
            for (ULONG i = 0; i < RTL_NUMBER_OF(lines); i++)
            {
                SIZE size;

                if (lines[i].Length &&
                    GetTextExtentPoint32(hdc, lines[i].Buffer, (INT)(lines[i].Length / sizeof(WCHAR)), &size) &&
                    size.cx > rect.right - rect.left)
                {
                    PhSplitStringRefAtChar(&DrawPanel->SubTitleOverflow->sr, L'\n', &lines[0], &lines[1]);
                    break;
                }
            }
        }

        blockHeight += gap + lineHeight * (lines[1].Length ? 2 : 1);
    }

    rect.top += max(0L, (rect.bottom - rect.top - blockHeight) / 2);
    rect.bottom = rect.top + titleHeight;

    if (DrawPanel->Title)
    {
        SelectFont(hdc, SidebarTitleFont ? SidebarTitleFont : CurrentParameters.MediumFont);
        SetTextColor(hdc, darkMode ? RGB(0xF2, 0xF2, 0xF2) : RGB(0x1A, 0x1A, 0x1A));
        DrawText(hdc, DrawPanel->Title->Buffer, (INT)(DrawPanel->Title->Length / sizeof(WCHAR)), &rect, flags);
    }

    SelectFont(hdc, CurrentParameters.Font);
    SetTextColor(hdc, darkMode ? RGB(0xA8, 0xA8, 0xA8) : RGB(0x5A, 0x5A, 0x5A));
    rect.top = rect.bottom + gap;
    rect.bottom = rect.top + lineHeight;

    for (ULONG i = 0; i < RTL_NUMBER_OF(lines); i++)
    {
        if (lines[i].Length)
            DrawText(hdc, lines[i].Buffer, (INT)(lines[i].Length / sizeof(WCHAR)), &rect, flags);

        OffsetRect(&rect, 0, lineHeight);
    }

    if (oldFont)
        SelectFont(hdc, oldFont);
}

VOID PhSipDefaultDrawPanel(
    _In_ PPH_SYSINFO_SECTION Section,
    _In_ PPH_SYSINFO_DRAW_PANEL DrawPanel
    )
{
    HDC hdc;
    RECT rect;
    ULONG flags;

    hdc = DrawPanel->hdc;

    SetBkMode(hdc, TRANSPARENT);

    if (CurrentView == SysInfoSectionView)
    {
        PhSipDrawSidebarText(DrawPanel);
        return;
    }

    if (PhEnableThemeSupport)
        SetTextColor(hdc, PhSiGetGraphPalette() == PhSiGraphPaletteLight ? RGB(0, 0, 0) : RGB(255, 255, 255));
    else
        SetTextColor(hdc, CurrentParameters.PanelForeColor);

    rect.left = CurrentParameters.SmallGraphPadding + CurrentParameters.PanelPadding;
    rect.top = CurrentParameters.PanelPadding;
    rect.right = DrawPanel->Rect.right;
    rect.bottom = DrawPanel->Rect.bottom;
    flags = DT_NOPREFIX;

    if (PhEnableGraphSmoothing && DrawPanel->Title)
    {
        COLORREF textColor = GetTextColor(hdc);
        RECT titleRect = rect;
        RECT subTitleRect = rect;
        RECT chipRect;
        HFONT oldFont;

        // Chip behind the title block so the grid and lines don't run through the text.
        oldFont = SelectFont(hdc, CurrentParameters.MediumFont);
        DrawText(hdc, DrawPanel->Title->Buffer, (ULONG)DrawPanel->Title->Length / sizeof(WCHAR), &titleRect, flags | DT_SINGLELINE | DT_CALCRECT);
        chipRect = titleRect;

        if (DrawPanel->SubTitle)
        {
            SelectFont(hdc, CurrentParameters.Font);
            subTitleRect.top += CurrentParameters.MediumFontHeight + CurrentParameters.PanelPadding;
            DrawText(hdc, DrawPanel->SubTitle->Buffer, (ULONG)DrawPanel->SubTitle->Length / sizeof(WCHAR), &subTitleRect, flags | DT_CALCRECT);
            chipRect.right = max(chipRect.right, subTitleRect.right);
            chipRect.bottom = min(subTitleRect.bottom, DrawPanel->Rect.bottom);
        }

        if (oldFont) SelectFont(hdc, oldFont);

        InflateRect(&chipRect, CurrentParameters.PanelPadding, CurrentParameters.PanelPadding / 2);
        PhStabilizeGraphTextBox(&Section->PanelTextBoxState, &chipRect, FALSE);
        PhDrawGraphTextBox(hdc, &chipRect, CurrentParameters.GraphBackColor, PhSipMixColor(CurrentParameters.GraphBackColor, textColor, 38));
    }

    if (DrawPanel->Title)
    {
        HFONT oldFont = SelectFont(hdc, CurrentParameters.MediumFont);
        DrawText(hdc, DrawPanel->Title->Buffer, (ULONG)DrawPanel->Title->Length / sizeof(WCHAR), &rect, flags | DT_SINGLELINE);
        if (oldFont) SelectFont(hdc, oldFont);

        // Smooth graphs: the panel values are muted under the title.
        if (PhEnableGraphSmoothing)
            SetTextColor(hdc, PhSipMixColor(GetTextColor(hdc), CurrentParameters.GraphBackColor, 70));
    }

    if (DrawPanel->SubTitle)
    {
        HFONT oldFont;
        RECT measureRect;
        SIZE textSize;
        LONG lineHeight;
        LONG lineWidth;
        LONG rectHeight;
        LONG rectWidth;
        LONG textHeight;
        LONG textWidth;

        rect.top += CurrentParameters.MediumFontHeight + CurrentParameters.PanelPadding;
        measureRect = rect;

        oldFont = SelectFont(hdc, CurrentParameters.Font);
        GetTextExtentPoint32(hdc, DrawPanel->SubTitle->Buffer, (ULONG)DrawPanel->SubTitle->Length / sizeof(WCHAR), &textSize);
        DrawText(hdc, DrawPanel->SubTitle->Buffer, (ULONG)DrawPanel->SubTitle->Length / sizeof(WCHAR), &measureRect, flags | DT_CALCRECT);

        lineHeight = textSize.cy;
        lineWidth = textSize.cx;
        rectHeight = rect.bottom - rect.top;
        rectWidth = rect.right - rect.left;
        textHeight = measureRect.bottom - measureRect.top;
        textWidth = measureRect.right - measureRect.left;
        //dprintf(
        //    "[rectHeight: %u, rectwidth: %u] [lineHeight: %u, lineWidth: %u] [textHeight: %u, textWidth: %u]\n",
        //    rectHeight, rectWidth,
        //    lineHeight, lineWidth,
        //    textHeight, textWidth
        //    );

        if (rectHeight > lineHeight)
        {
            if (rectHeight > textHeight)
            {
                if (lineWidth < rectWidth || !DrawPanel->SubTitleOverflow)
                {
                    // Text fits; draw normally.
                    DrawText(hdc, DrawPanel->SubTitle->Buffer, (ULONG)DrawPanel->SubTitle->Length / sizeof(WCHAR), &rect, flags);
                }
                else
                {
                    // Text doesn't fit; draw the alternative text.
                    DrawText(hdc, DrawPanel->SubTitleOverflow->Buffer, (ULONG)DrawPanel->SubTitleOverflow->Length / sizeof(WCHAR), &rect, flags);
                }
            }
            else
            {
                PH_STRINGREF titlePart;
                PH_STRINGREF remainingPart;

                // dmex: Multiline text doesn't fit; split the string and draw the first line.
                if (DrawPanel->SubTitleOverflow)
                {
                    if (PhSplitStringRefAtChar(&DrawPanel->SubTitleOverflow->sr, L'\n', &titlePart, &remainingPart))
                        DrawText(hdc, titlePart.Buffer, (ULONG)titlePart.Length / sizeof(WCHAR), &rect, flags);
                    else
                        DrawText(hdc, DrawPanel->SubTitleOverflow->Buffer, (ULONG)DrawPanel->SubTitleOverflow->Length / sizeof(WCHAR), &rect, flags);
                }
                else
                {
                    if (PhSplitStringRefAtChar(&DrawPanel->SubTitle->sr, L'\n', &titlePart, &remainingPart))
                        DrawText(hdc, titlePart.Buffer, (ULONG)titlePart.Length / sizeof(WCHAR), &rect, flags);
                    else
                        DrawText(hdc, DrawPanel->SubTitle->Buffer, (ULONG)DrawPanel->SubTitle->Length / sizeof(WCHAR), &rect, flags);
                }
            }
        }

        if (oldFont)
        {
            SelectFont(hdc, oldFont);
        }
    }
}

#if defined(SYSINFO_SCROLL_ANCHOR)
BOOLEAN PhSipSummaryScrollEnabled(
    VOID
    )
{
    return CurrentView == SysInfoSummaryView && SummaryScrollEnabled && SectionList && SectionList->Count != 0;
}

VOID PhSipSetSummaryScrollOffset(
    _In_ LONG Offset
    )
{
    LONG delta;

    if (Offset < 0)
        Offset = 0;
    else if (Offset > SummaryScrollMax)
        Offset = SummaryScrollMax;

    delta = SummaryScrollOffset - Offset;
    SummaryScrollOffset = Offset;

    if (delta != 0 && CurrentView == SysInfoSummaryView)
    {
        ScrollWindowEx(PhSipWindow, 0, delta, NULL, NULL, NULL, NULL, SW_ERASE | SW_INVALIDATE | SW_SCROLLCHILDREN);
    }
}

VOID PhSipUpdateSummaryScrollInfo(
    _In_ LONG AvailableHeight
    )
{
    if (AvailableHeight <= 0 || !PhSipSummaryScrollEnabled())
    {
        ShowScrollBar(PhSipWindow, SB_VERT, FALSE);
        SummaryScrollOffset = 0;
        SummaryScrollMax = 0;
        SummaryScrollPage = 0;
        SummaryContentHeight = 0;
        return;
    }

    SCROLLINFO si;
    RtlZeroMemory(&si, sizeof(SCROLLINFO));
    si.cbSize = sizeof(SCROLLINFO);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = max(0, SummaryContentHeight - 1);
    si.nPage = AvailableHeight;
    si.nPos = SummaryScrollOffset;
    SetScrollInfo(PhSipWindow, SB_VERT, &si, TRUE);
    SummaryScrollMax = max(0L, SummaryContentHeight - AvailableHeight);
    ShowScrollBar(PhSipWindow, SB_VERT, SummaryScrollMax > 0);
}

VOID PhSipHandleSummaryVScroll(
    _In_ WPARAM wParam
    )
{
    if (!PhSipSummaryScrollEnabled())
        return;

    SCROLLINFO si;
    RtlZeroMemory(&si, sizeof(SCROLLINFO));
    si.cbSize = sizeof(SCROLLINFO);
    si.fMask = SIF_TRACKPOS;
    GetScrollInfo(PhSipWindow, SB_VERT, &si);

    LONG newOffset = SummaryScrollOffset;
    LONG scrollStep = SummaryGraphSpacing ? SummaryGraphSpacing : CurrentParameters.MinimumGraphHeight;

    switch (LOWORD(wParam))
    {
    case SB_LINEUP:
        newOffset -= scrollStep;
        break;
    case SB_LINEDOWN:
        newOffset += scrollStep;
        break;
    case SB_PAGEUP:
        newOffset -= SummaryScrollPage;
        break;
    case SB_PAGEDOWN:
        newOffset += SummaryScrollPage;
        break;
    case SB_THUMBTRACK:
    case SB_THUMBPOSITION:
        newOffset = si.nTrackPos;
        break;
    }

    PhSipSetSummaryScrollOffset(newOffset);
    PhSipLayoutSummaryView();
}

VOID PhSipHandleSummaryMouseWheel(
    _In_ WPARAM wParam
    )
{
    if (!PhSipSummaryScrollEnabled())
        return;

    SHORT delta = HIWORD(wParam);
    if (!delta)
        return;

    LONG lines = delta / WHEEL_DELTA;
    if (lines == 0)
        lines = (delta > 0) ? 1 : -1;

    LONG scrollStep = SummaryGraphSpacing ? SummaryGraphSpacing : CurrentParameters.MinimumGraphHeight;
    PhSipSetSummaryScrollOffset(SummaryScrollOffset - lines * scrollStep);
    PhSipLayoutSummaryView();
}

VOID PhSipEnsureSummarySectionVisible(
    _In_ PPH_SYSINFO_SECTION Section
    )
{
    if (!PhSipSummaryScrollEnabled() || !SectionList)
        return;

    ULONG index;
    RECT clientRect;

    for (index = 0; index < SectionList->Count; index++)
    {
        if (SectionList->Items[index] == Section)
            break;
    }

    if (index == SectionList->Count)
        return;

    LONG top = CurrentParameters.WindowPadding + (LONG)index * SummaryGraphSpacing;
    LONG bottom = top + SummaryGraphHeight;

    if (!PhGetClientRect(PhSipWindow, &clientRect))
        return;

    LONG viewportTop = CurrentParameters.WindowPadding;
    LONG viewportBottom = clientRect.bottom - CurrentParameters.WindowPadding;
    LONG relativeTop = top - SummaryScrollOffset;
    LONG relativeBottom = bottom - SummaryScrollOffset;
    LONG newOffset = SummaryScrollOffset;

    if (relativeTop < viewportTop)
    {
        newOffset -= (viewportTop - relativeTop);
    }
    else if (relativeBottom > viewportBottom)
    {
        newOffset += (relativeBottom - viewportBottom);
    }

    if (newOffset != SummaryScrollOffset)
    {
        PhSipSetSummaryScrollOffset(newOffset);
        PhSipLayoutSummaryView();
    }
}
#endif

VOID PhSipLayoutSummaryView(
    VOID
    )
{
    RECT clientRect;
    LONG availableHeight;
    LONG availableWidth;
    LONG graphHeight;
    ULONG i;
    PPH_SYSINFO_SECTION section;
    HDWP deferHandle;
    LONG y;

    if (!PhGetClientRect(PhSipWindow, &clientRect))
        return;

    availableHeight = clientRect.bottom - CurrentParameters.WindowPadding * 2;
    availableWidth = clientRect.right - CurrentParameters.WindowPadding * 2;

#if defined(SYSINFO_SCROLL_ANCHOR)
    if (!SectionList || SectionList->Count == 0)
        return;

    BOOL useScroll = PhSipSummaryScrollEnabled();
    LONG numerator = (LONG)availableHeight - (LONG)CurrentParameters.GraphPadding * (SectionList->Count - 1);

    if (numerator < 0)
        numerator = 0;

    graphHeight = numerator / SectionList->Count;

    if (useScroll)
    {
        if ((LONG)graphHeight < (LONG)CurrentParameters.MinimumGraphHeight)
            graphHeight = CurrentParameters.MinimumGraphHeight;

        SummaryGraphHeight = graphHeight;
        SummaryGraphSpacing = graphHeight + CurrentParameters.GraphPadding;
        SummaryContentHeight = CurrentParameters.WindowPadding * 2 + SectionList->Count * SummaryGraphSpacing - CurrentParameters.GraphPadding;

        SummaryScrollPage = availableHeight ? availableHeight : 1;
        SummaryScrollMax = max(0L, SummaryContentHeight - (LONG)clientRect.bottom);
        PhSipSetSummaryScrollOffset(SummaryScrollOffset);
    }
    else
    {
        SummaryGraphHeight = graphHeight;
        SummaryGraphSpacing = graphHeight + CurrentParameters.GraphPadding;
        SummaryContentHeight = availableHeight;

        SummaryScrollOffset = 0;
        SummaryScrollMax = 0;
    }
#else
    graphHeight = (availableHeight - CurrentParameters.GraphPadding * (SectionList->Count - 1)) / SectionList->Count;
#endif

    deferHandle = BeginDeferWindowPos(SectionList->Count);

#if defined(SYSINFO_SCROLL_ANCHOR)
    y = CurrentParameters.WindowPadding - SummaryScrollOffset;
#else
    y = CurrentParameters.WindowPadding;
#endif

    for (i = 0; i < SectionList->Count; i++)
    {
        section = SectionList->Items[i];

        deferHandle = DeferWindowPos(
            deferHandle,
            section->GraphHandle,
            NULL,
            CurrentParameters.WindowPadding,
            y,
            availableWidth,
            graphHeight,
            SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_SHOWWINDOW
            );
        y += graphHeight + CurrentParameters.GraphPadding;

        section->GraphState.Valid = FALSE;
    }

    EndDeferWindowPos(deferHandle);

#if defined(SYSINFO_SCROLL_ANCHOR)
    PhSipUpdateSummaryScrollInfo(clientRect.bottom);
#endif
}

static LONG PhSipVisibleSectionOffset(
    _In_ ULONG Index
    )
{
    LONG offset = min(SectionScrollOffset, SectionScrollMax);
    LONG top;
    LONG bottom;

    if (Index > SectionList->Count)
        return offset;

    top = (LONG)Index * PhSipSectionStep();
    bottom = top + CurrentParameters.SectionViewGraphHeight;

    if (top < offset)
        offset = top;
    else if (bottom > offset + SectionScrollPage)
        offset = bottom - SectionScrollPage;

    return min(offset, SectionScrollMax);
}

// スクロール時の移動対象は左側のカードと「戻る」だけに限定する。
static VOID PhSipLayoutSectionCards(
    VOID
    )
{
    LONG padding = CurrentParameters.WindowPadding;
    LONG graphWidth = (LONG)CurrentParameters.SmallGraphWidth;
    LONG panelWidth = (LONG)CurrentParameters.SmallGraphPadding + CurrentParameters.PanelWidth;
    LONG height = CurrentParameters.SectionViewGraphHeight;
    LONG top = -SectionScrollOffset;
    PPH_SYSINFO_SECTION *newlyVisible = PhAllocateStack(sizeof(PPH_SYSINFO_SECTION) * SectionList->Count);
    ULONG newlyVisibleCount = 0;
    HDWP deferHandle = BeginDeferWindowPos((INT)SectionList->Count * 2 + 1);

    for (ULONG i = 0; i <= SectionList->Count && deferHandle; i++, top += PhSipSectionStep())
    {
        BOOLEAN visible = PhSipSectionCardVisible(top, SectionScrollPage);
        UINT flags = SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW);

        if (i == SectionList->Count)
        {
            if (!visible)
                RestoreSummaryControlHot = FALSE;

            deferHandle = DeferWindowPos(deferHandle, RestoreSummaryControl, NULL, padding, padding + top,
                graphWidth + panelWidth, height, flags);
        }
        else
        {
            PPH_SYSINFO_SECTION section = SectionList->Items[i];

            if (!visible)
            {
                section->GraphHot = FALSE;
                section->PanelHot = FALSE;
            }
            else if (newlyVisible && !IsWindowVisible(section->GraphHandle))
            {
                newlyVisible[newlyVisibleCount++] = section;
            }

            deferHandle = DeferWindowPos(deferHandle, section->GraphHandle, NULL, padding, padding + top,
                graphWidth, height, flags);
            if (deferHandle)
                deferHandle = DeferWindowPos(deferHandle, section->PanelHandle, NULL, padding + graphWidth,
                    padding + top, panelWidth, height, flags);
        }
    }

    if (deferHandle && EndDeferWindowPos(deferHandle))
    {
        // 配置が確定した後、新たに表示されたカードだけを最新の履歴で描画する。
        for (ULONG i = 0; i < newlyVisibleCount; i++)
        {
            PPH_SYSINFO_SECTION section = newlyVisible[i];

            section->GraphState.Valid = FALSE;
            section->GraphState.TooltipIndex = ULONG_MAX;
            Graph_Update(section->GraphHandle);
            InvalidateRect(section->PanelHandle, NULL, FALSE);
        }
    }

    if (newlyVisible)
        PhFreeStack(newlyVisible);

    PhSipInvalidateSidebar();
}

static VOID PhSipSetSectionScrollOffset(
    _In_ LONG Offset
    )
{
    Offset = max(0L, min(Offset, SectionScrollMax));

    if (SectionScrollOffset != Offset)
    {
        SectionScrollOffset = Offset;
        PhSipLayoutSectionCards();
    }
}

static BOOLEAN PhSipHandleSectionMouseWheel(
    _In_ WPARAM wParam,
    _In_ LPARAM lParam
    )
{
    POINT point = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
    RECT clientRect;
    RECT containerRect;
    LONG distance;

    if (CurrentView != SysInfoSectionView || !SectionList || !SectionScrollMax)
        return FALSE;

    if (!GetWindowRect(ContainerControl, &containerRect) || point.x >= containerRect.left ||
        !ScreenToClient(PhSipWindow, &point) || !PhGetClientRect(PhSipWindow, &clientRect) ||
        !PtInRect(&clientRect, point))
    {
        return FALSE;
    }

    // 高精度ホイールでは一画素に満たない移動量を次回に繰り越す。
    distance = SectionWheelRemainder + GET_WHEEL_DELTA_WPARAM(wParam) * PhSipSectionStep();
    SectionWheelRemainder = distance % WHEEL_DELTA;
    PhSipSetSectionScrollOffset(SectionScrollOffset - distance / WHEEL_DELTA);
    return TRUE;
}

VOID PhSipLayoutSectionView(
    VOID
    )
{
    RECT clientRect;
    LONG availableHeight;
    LONG separatorLeft = PhSipSeparatorLeft();
    LONG containerLeft = separatorLeft + (LONG)CurrentParameters.SeparatorWidth;
    HDWP deferHandle;

#if defined(SYSINFO_SCROLL_ANCHOR)
    ShowScrollBar(PhSipWindow, SB_VERT, FALSE);
#endif

    if (!PhGetClientRect(PhSipWindow, &clientRect))
        return;

    availableHeight = max(0L, clientRect.bottom - CurrentParameters.WindowPadding * 2);
    SectionScrollPage = availableHeight;
    SectionScrollMax = max(0L, (LONG)SectionList->Count * PhSipSectionStep() +
        CurrentParameters.SectionViewGraphHeight - availableHeight);
    SectionScrollOffset = PhSipVisibleSectionOffset(PhFindItemList(SectionList, CurrentSection));
    SectionWheelRemainder = 0;

    for (ULONG i = 0; i < SectionList->Count; i++)
    {
        PPH_SYSINFO_SECTION section = SectionList->Items[i];

        section->GraphState.Valid = FALSE;
        InvalidateRect(section->PanelHandle, NULL, FALSE);
    }

    PhSipLayoutSectionCards();
    InvalidateRect(RestoreSummaryControl, NULL, FALSE);
    InvalidateRect(SeparatorControl, NULL, FALSE);

    deferHandle = BeginDeferWindowPos(2);
    if (!deferHandle)
        return;

    deferHandle = DeferWindowPos(
        deferHandle,
        SeparatorControl,
        NULL,
        separatorLeft,
        0,
        CurrentParameters.SeparatorWidth,
        clientRect.bottom,
        SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_SHOWWINDOW
        );
    if (!deferHandle)
        return;

    deferHandle = DeferWindowPos(
        deferHandle,
        ContainerControl,
        NULL,
        containerLeft,
        0,
        max(0L, clientRect.right - containerLeft),
        CurrentParameters.WindowPadding + availableHeight,
        SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_SHOWWINDOW
        );

    if (!deferHandle || !EndDeferWindowPos(deferHandle))
        return;

    if (CurrentSection && CurrentSection->DialogHandle)
    {
        SetWindowPos(
            CurrentSection->DialogHandle,
            NULL,
            CurrentParameters.WindowPadding,
            CurrentParameters.WindowPadding,
            max(0L, clientRect.right - containerLeft - CurrentParameters.WindowPadding * 2),
            availableHeight,
            SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER
            );
    }
}

_Function_class_(PH_SYSINFO_ENTER_SECTION_VIEW)
VOID PhSipEnterSectionView(
    _In_ PPH_SYSINFO_SECTION NewSection
    )
{
    ULONG i;
    ULONG index = PhFindItemList(SectionList, NewSection);
    PPH_SYSINFO_SECTION section;
    BOOLEAN fromSummaryView;
    HDWP containerDeferHandle;

    if (index == ULONG_MAX)
        return;

    if (CurrentSection == NewSection)
    {
        PhSipSetSectionScrollOffset(PhSipVisibleSectionOffset(index));
        return;
    }

    fromSummaryView = CurrentView == SysInfoSummaryView;
    CurrentView = SysInfoSectionView;
    CurrentSection = NewSection;

    containerDeferHandle = BeginDeferWindowPos(SectionList->Count);

    PhSipEnterSectionViewInner(NewSection, fromSummaryView, &containerDeferHandle);

    for (i = 0; i < SectionList->Count; i++)
    {
        section = SectionList->Items[i];

        if (section != NewSection)
            PhSipEnterSectionViewInner(section, fromSummaryView, &containerDeferHandle);
    }

    PhSipLayoutSectionView();

    if (!fromSummaryView && NewSection->DialogHandle)
    {
        // Keep the outgoing dialog visible until the incoming dialog has painted.
        SetWindowPos(
            NewSection->DialogHandle,
            HWND_TOP,
            0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW
            );
        RedrawWindow(
            NewSection->DialogHandle,
            NULL,
            NULL,
            RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN | (IsWindowVisible(PhSipWindow) ? RDW_UPDATENOW : 0)
            );
    }

    EndDeferWindowPos(containerDeferHandle);

    if (fromSummaryView && NewSection->DialogHandle)
        RedrawWindow(NewSection->DialogHandle, NULL, NULL, RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN);
}

VOID PhSipEnterSectionViewInner(
    _In_ PPH_SYSINFO_SECTION Section,
    _In_ BOOLEAN FromSummaryView,
    _Inout_ HDWP *ContainerDeferHandle
    )
{
    Section->Callback(Section, SysInfoViewChanging, UlongToPtr(CurrentView), CurrentSection);

    if (FromSummaryView)
        PhSetWindowStyle(Section->GraphHandle, GC_STYLE_FADEOUT | GC_STYLE_DRAW_PANEL, 0);

    if (Section == CurrentSection && !Section->DialogHandle)
        PhSipCreateSectionDialog(Section);

    if (Section->DialogHandle)
    {
        if (Section == CurrentSection)
        {
            if (FromSummaryView)
                *ContainerDeferHandle = DeferWindowPos(*ContainerDeferHandle, Section->DialogHandle, NULL, 0, 0, 0, 0, SWP_SHOWWINDOW_ONLY);
        }
        else
            *ContainerDeferHandle = DeferWindowPos(*ContainerDeferHandle, Section->DialogHandle, NULL, 0, 0, 0, 0, SWP_HIDEWINDOW_ONLY | SWP_NOREDRAW);
    }
}

_Function_class_(PH_SYSINFO_RESTORE_SUMMARY_VIEW)
VOID PhSipRestoreSummaryView(
    VOID
    )
{
    ULONG i;
    PPH_SYSINFO_SECTION section;

    if (CurrentView == SysInfoSummaryView)
        return;

    CurrentView = SysInfoSummaryView;
    CurrentSection = NULL;

    for (i = 0; i < SectionList->Count; i++)
    {
        section = SectionList->Items[i];

        section->Callback(section, SysInfoViewChanging, UlongToPtr(CurrentView), NULL);

        PhSetWindowStyle(section->GraphHandle, GC_STYLE_FADEOUT | GC_STYLE_DRAW_PANEL, GC_STYLE_FADEOUT | GC_STYLE_DRAW_PANEL);
        ShowWindow(section->PanelHandle, SW_HIDE);

        if (section->DialogHandle)
            ShowWindow(section->DialogHandle, SW_HIDE);
    }

    ShowWindow(ContainerControl, SW_HIDE);
    ShowWindow(RestoreSummaryControl, SW_HIDE);
    ShowWindow(SeparatorControl, SW_HIDE);

    PhSipLayoutSummaryView();
    InvalidateRect(PhSipWindow, NULL, TRUE);
}

VOID PhSipCreateSectionDialog(
    _In_ PPH_SYSINFO_SECTION Section
    )
{
    PH_SYSINFO_CREATE_DIALOG createDialog;

    memset(&createDialog, 0, sizeof(PH_SYSINFO_CREATE_DIALOG));

    if (Section->Callback(Section, SysInfoCreateDialog, &createDialog, NULL))
    {
        if (!createDialog.CustomCreate)
        {
            Section->DialogHandle = PhCreateDialogFromTemplate(
                ContainerControl,
                DS_SETFONT | DS_FIXEDSYS | DS_CONTROL | WS_CHILD | WS_CLIPCHILDREN,
                createDialog.Instance,
                createDialog.Template,
                createDialog.DialogProc,
                createDialog.Parameter
                );

            if (PhEnableThemeSupport)
            {
                PhInitializeWindowTheme(Section->DialogHandle, PhEnableThemeSupport);
            }
        }
    }
}

static VOID PhSipFocusSection(
    _In_ PPH_SYSINFO_SECTION Section
    )
{
#if defined(SYSINFO_SCROLL_ANCHOR)
    if (CurrentView == SysInfoSummaryView)
        PhSipEnsureSummarySectionVisible(Section);
#endif
    SetFocus(Section->GraphHandle);
}

static VOID PhSipMoveSectionFocus(
    _In_opt_ PPH_SYSINFO_SECTION Section,
    _In_ WPARAM Key
    )
{
    ULONG index = Section ? PhFindItemList(SectionList, Section) : SectionList->Count;

    if (Key == VK_UP || Key == VK_LEFT)
    {
        if (index == 0 || index > SectionList->Count)
            return;

        index--;
    }
    else if (Key == VK_DOWN || Key == VK_RIGHT)
    {
        if (index >= SectionList->Count)
            return;

        index++;
    }
    else
    {
        return;
    }

    // 非表示のコントロールにフォーカスを移す前にカードを表示する。
    if (CurrentView == SysInfoSectionView)
        PhSipSetSectionScrollOffset(PhSipVisibleSectionOffset(index));

    if (index < SectionList->Count)
        PhSipFocusSection(SectionList->Items[index]);
    else if (CurrentView == SysInfoSectionView)
        SetFocus(RestoreSummaryControl);
}

static VOID PhSipInvalidateCard(
    _In_opt_ PPH_SYSINFO_SECTION Section
    )
{
    if (CurrentView == SysInfoSectionView)
    {
        InvalidateRect(Section ? Section->PanelHandle : RestoreSummaryControl, NULL, FALSE);
        PhSipInvalidateSidebar();
    }
    else if (Section && IsWindowVisible(Section->GraphHandle))
    {
        Graph_Draw(Section->GraphHandle);
        InvalidateRect(Section->GraphHandle, NULL, FALSE);
    }
}

_Function_class_(WNDPROC)
LRESULT CALLBACK PhSipGraphHookWndProc(
    _In_ HWND hwnd,
    _In_ UINT uMsg,
    _In_ WPARAM wParam,
    _In_ LPARAM lParam
    )
{
    PPH_SYSINFO_SECTION section;
    WNDPROC oldWndProc;

    if (!(section = PhGetWindowContext(hwnd, 0xF)))
        return 0;

    oldWndProc = section->GraphWindowProc;

    switch (uMsg)
    {
    case WM_DESTROY:
        {
            PhSetWindowProcedure(hwnd, oldWndProc);
            PhRemoveWindowContext(hwnd, 0xF);
        }
        break;
    case WM_MOUSEWHEEL:
        if (PhSipHandleSectionMouseWheel(wParam, lParam))
            return 0;
        break;
    case WM_LBUTTONDOWN:
        if (CurrentView == SysInfoSectionView)
            SetFocus(hwnd);
        break;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        section->HasFocus = uMsg == WM_SETFOCUS;
        PhSipInvalidateCard(section);
        break;
    case WM_GETDLGCODE:
        if (wParam == VK_SPACE || wParam == VK_RETURN ||
            wParam == VK_UP || wParam == VK_DOWN ||
            wParam == VK_LEFT || wParam == VK_RIGHT)
            return DLGC_WANTALLKEYS;
        break;
    case WM_KEYDOWN:
        if (wParam == VK_SPACE || wParam == VK_RETURN)
            PhSipEnterSectionView(section);
        else
            PhSipMoveSectionFocus(section, wParam);
        break;
    case WM_MOUSEMOVE:
        {
            TRACKMOUSEEVENT trackMouseEvent;

            trackMouseEvent.cbSize = sizeof(TRACKMOUSEEVENT);
            trackMouseEvent.dwFlags = TME_LEAVE;
            trackMouseEvent.hwndTrack = hwnd;
            trackMouseEvent.dwHoverTime = 0;
            TrackMouseEvent(&trackMouseEvent);

            if (!section->GraphHot)
            {
                section->GraphHot = TRUE;
                PhSipInvalidateCard(section);
            }
        }
        break;
    case WM_MOUSELEAVE:
        section->GraphHot = FALSE;
        PhSipInvalidateCard(section);
        break;
    case WM_NCLBUTTONDOWN:
        {
            PhSipEnterSectionView(section);
        }
        break;
    case WM_CONTEXTMENU:
        {
            PhSipShowSectionContextMenu(section, hwnd, (HWND)wParam, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            return 0;
        }
        break;
    case WM_UPDATEUISTATE:
        {
            switch (LOWORD(wParam))
            {
            case UIS_SET:
                if (HIWORD(wParam) & UISF_HIDEFOCUS)
                    section->HideFocus = TRUE;
                break;
            case UIS_CLEAR:
                if (HIWORD(wParam) & UISF_HIDEFOCUS)
                    section->HideFocus = FALSE;
                break;
            case UIS_INITIALIZE:
                section->HideFocus = !!(HIWORD(wParam) & UISF_HIDEFOCUS);
                break;
            }
        }
        if (section->HasFocus)
            PhSipInvalidateCard(section);
        break;
    }

    return CallWindowProc(oldWndProc, hwnd, uMsg, wParam, lParam);
}

_Function_class_(WNDPROC)
LRESULT CALLBACK PhSipPanelHookWndProc(
    _In_ HWND hwnd,
    _In_ UINT uMsg,
    _In_ WPARAM wParam,
    _In_ LPARAM lParam
    )
{
    PPH_SYSINFO_SECTION section;
    WNDPROC oldWndProc;

    section = PhGetWindowContext(hwnd, 0xF);

    if (section)
        oldWndProc = section->PanelWindowProc;
    else
        oldWndProc = RestoreSummaryControlOldWndProc;

    switch (uMsg)
    {
    case WM_DESTROY:
        {
            PhSetWindowProcedure(hwnd, oldWndProc);
            PhRemoveWindowContext(hwnd, 0xF);
        }
        break;
    case WM_MOUSEWHEEL:
        if (PhSipHandleSectionMouseWheel(wParam, lParam))
            return 0;
        break;
    case WM_LBUTTONDOWN:
        if (section)
            SetFocus(section->GraphHandle);
        break;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        if (!section)
        {
            RestoreSummaryControlHasFocus = uMsg == WM_SETFOCUS;
            PhSipInvalidateCard(NULL);
        }
        break;
    case WM_SETCURSOR:
        {
            PhSetCursor(PhLoadCursor(NULL, IDC_HAND));
        }
        return TRUE;
    case WM_GETDLGCODE:
        if (wParam == VK_SPACE || wParam == VK_RETURN ||
            wParam == VK_UP || wParam == VK_DOWN ||
            wParam == VK_LEFT || wParam == VK_RIGHT)
            return DLGC_WANTALLKEYS;
        break;
    case WM_KEYDOWN:
        {
            if (wParam == VK_SPACE || wParam == VK_RETURN)
            {
                if (section)
                    PhSipEnterSectionView(section);
                else
                    PhSipRestoreSummaryView();
            }
            else
            {
                PhSipMoveSectionFocus(section, wParam);
            }
        }
        break;
    case WM_MOUSEMOVE:
        {
            TRACKMOUSEEVENT trackMouseEvent;

            trackMouseEvent.cbSize = sizeof(TRACKMOUSEEVENT);
            trackMouseEvent.dwFlags = TME_LEAVE;
            trackMouseEvent.hwndTrack = hwnd;
            trackMouseEvent.dwHoverTime = 0;
            TrackMouseEvent(&trackMouseEvent);

            if (section ? !section->PanelHot : !RestoreSummaryControlHot)
            {
                if (section)
                    section->PanelHot = TRUE;
                else
                    RestoreSummaryControlHot = TRUE;

                PhSipInvalidateCard(section);
            }
        }
        break;
    case WM_MOUSELEAVE:
        if (section)
            section->PanelHot = FALSE;
        else
            RestoreSummaryControlHot = FALSE;
        PhSipInvalidateCard(section);
        break;
    case WM_CONTEXTMENU:
        {
            if (section)
            {
                PhSipShowSectionContextMenu(section, hwnd, (HWND)wParam, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
                return 0;
            }
        }
        break;
    }

    return CallWindowProc(oldWndProc, hwnd, uMsg, wParam, lParam);
}

VOID PhSipSaveWindowState(
    VOID
    )
{
    WINDOWPLACEMENT placement = { sizeof(placement) };

    GetWindowPlacement(PhSipWindow, &placement);

    if (placement.showCmd == SW_NORMAL)
        PhSetIntegerSetting(SETTING_SYSINFO_WINDOW_STATE, SW_NORMAL);
    else if (placement.showCmd == SW_MAXIMIZE)
        PhSetIntegerSetting(SETTING_SYSINFO_WINDOW_STATE, SW_MAXIMIZE);
}

_Function_class_(PH_CALLBACK_FUNCTION)
VOID NTAPI PhSipSysInfoUpdateHandler(
    _In_opt_ PVOID Parameter,
    _In_opt_ PVOID Context
    )
{
    PostMessage(PhSipWindow, SI_MSG_SYSINFO_UPDATE, 0, 0);
}

_Function_class_(PH_CALLBACK_FUNCTION)
VOID NTAPI PhSipSysInfoSettingsCallback(
    _In_opt_ PVOID Parameter,
    _In_opt_ PVOID Context
    )
{
    PostMessage(PhSipWindow, SI_MSG_SYSINFO_CHANGE_SETTINGS, 0, 0);
}
