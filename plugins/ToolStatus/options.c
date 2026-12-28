/*
 * Copyright (c) 2022 Winsider Seminars & Solutions, Inc.  All rights reserved.
 *
 * This file is part of System Informer.
 *
 * Authors:
 *
 *     wj32    2010-2013
 *     dmex    2011-2026
 *
 */

#include "toolstatus.h"

static const struct
{
    PCWSTR Text;
    ULONG Value;
} GraphTypes[] =
{
    { PH_UI_TEXT(L"None"), TASKBAR_ICON_NONE },
    { PH_UI_TEXT(L"CPU usage"), TASKBAR_ICON_CPU_USAGE },
    { PH_UI_TEXT(L"CPU history"), TASKBAR_ICON_CPU_HISTORY },
    { PH_UI_TEXT(L"I/O history"), TASKBAR_ICON_IO_HISTORY },
    { PH_UI_TEXT(L"Commit charge history"), TASKBAR_ICON_COMMIT_HISTORY },
    { PH_UI_TEXT(L"Physical memory history"), TASKBAR_ICON_PHYSICAL_HISTORY },
};

INT_PTR CALLBACK OptionsDlgProc(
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
            HWND graphTypeHandle = GetDlgItem(WindowHandle, IDC_CURRENT);
            ULONG graphType = PhGetIntegerSetting(SETTING_NAME_TASKBARDISPLAYSTYLE);

            Button_SetCheck(GetDlgItem(WindowHandle, IDC_ENABLE_TOOLBAR), ToolStatusConfig.ToolBarEnabled ? BST_CHECKED : BST_UNCHECKED);
            Button_SetCheck(GetDlgItem(WindowHandle, IDC_ENABLE_STATUSBAR), ToolStatusConfig.StatusBarEnabled ? BST_CHECKED : BST_UNCHECKED);
            Button_SetCheck(GetDlgItem(WindowHandle, IDC_RESOLVEGHOSTWINDOWS), ToolStatusConfig.ResolveGhostWindows ? BST_CHECKED : BST_UNCHECKED);
            Button_SetCheck(GetDlgItem(WindowHandle, IDC_ENABLE_AUTOHIDE_MENU), ToolStatusConfig.AutoHideMenu ? BST_CHECKED : BST_UNCHECKED);
#if TOOLSTATUS_ENABLE_MENUBAR
            Button_SetCheck(GetDlgItem(WindowHandle, IDC_ENABLE_MENUBAR), ToolStatusConfig.EnableMenuBar ? BST_CHECKED : BST_UNCHECKED);
#endif
            Button_SetCheck(GetDlgItem(WindowHandle, IDC_ENABLE_AUTOFOCUS_SEARCH), ToolStatusConfig.SearchAutoFocus ? BST_CHECKED : BST_UNCHECKED);
            Button_SetCheck(GetDlgItem(WindowHandle, IDC_ENABLE_LARGETOOLBARICON), ToolStatusConfig.ToolBarLargeIcons ? BST_CHECKED : BST_UNCHECKED);

            // 翻訳名が重複しても設定値を復元できるように、項目ごとに識別子を保持する。
            for (ULONG i = 0; i < RTL_NUMBER_OF(GraphTypes); i++)
            {
                LONG index = ComboBox_AddString(graphTypeHandle, PhTranslate(GraphTypes[i].Text));

                if (index >= 0)
                {
                    ComboBox_SetItemData(graphTypeHandle, index, GraphTypes[i].Value);
                    if (GraphTypes[i].Value == graphType)
                        ComboBox_SetCurSel(graphTypeHandle, index);
                }
            }
            if (ComboBox_GetCurSel(graphTypeHandle) == CB_ERR)
                ComboBox_SetCurSel(graphTypeHandle, 0);
        }
        break;
    case WM_DESTROY:
        {
            HWND graphTypeHandle = GetDlgItem(WindowHandle, IDC_CURRENT);
            LONG index = ComboBox_GetCurSel(graphTypeHandle);

            ReBarSaveLayoutSettings();

            ToolStatusConfig.ToolBarEnabled = Button_GetCheck(GetDlgItem(WindowHandle, IDC_ENABLE_TOOLBAR)) == BST_CHECKED;
            ToolStatusConfig.StatusBarEnabled = Button_GetCheck(GetDlgItem(WindowHandle, IDC_ENABLE_STATUSBAR)) == BST_CHECKED;
            ToolStatusConfig.ResolveGhostWindows = Button_GetCheck(GetDlgItem(WindowHandle, IDC_RESOLVEGHOSTWINDOWS)) == BST_CHECKED;
            ToolStatusConfig.AutoHideMenu = Button_GetCheck(GetDlgItem(WindowHandle, IDC_ENABLE_AUTOHIDE_MENU)) == BST_CHECKED;
#if TOOLSTATUS_ENABLE_MENUBAR
            ToolStatusConfig.EnableMenuBar = Button_GetCheck(GetDlgItem(WindowHandle, IDC_ENABLE_MENUBAR)) == BST_CHECKED;
#endif
            ToolStatusConfig.SearchAutoFocus = Button_GetCheck(GetDlgItem(WindowHandle, IDC_ENABLE_AUTOFOCUS_SEARCH)) == BST_CHECKED;
            ToolStatusConfig.ToolBarLargeIcons = Button_GetCheck(GetDlgItem(WindowHandle, IDC_ENABLE_LARGETOOLBARICON)) == BST_CHECKED;

            PhSetIntegerSetting(SETTING_NAME_TOOLSTATUS_CONFIG, ToolStatusConfig.Flags);

            {
                ULONG bandStyle;

                if (RebarGetBandIndexStyle(0, &bandStyle))
                {
                    ClearFlag(bandStyle, RBBS_BREAK);
                    RebarSetBandIndexStyle(0, bandStyle);
                }
            }

            ToolbarDestroyControls();
            ToolbarCreateControls();
            ReBarSaveLayoutSettings();

            if (index != CB_ERR)
                PhSetIntegerSetting(SETTING_NAME_TASKBARDISPLAYSTYLE, (ULONG)ComboBox_GetItemData(graphTypeHandle, index));
            TaskbarListIconType = PhGetIntegerSetting(SETTING_NAME_TASKBARDISPLAYSTYLE);
            TaskbarIsDirty = TRUE;

            TaskbarInitialize();

            SendMessage(MainWindowHandle, WM_DPICHANGED, 0, 0);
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
