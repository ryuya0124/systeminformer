#ifndef _NET_GRAPH_COLORS_H
#define _NET_GRAPH_COLORS_H

typedef enum _NET_GRAPH_SERIES
{
    NetGraphReceive,
    NetGraphSend,
    NetGraphBoth
} NET_GRAPH_SERIES;

static BOOLEAN NetGraphUseTaskManagerColors(
    VOID
    )
{
    ULONG mode;

    if (!PhGetIntegerSetting(SETTING_TASK_MANAGER_COLORS))
        return FALSE;

    // 本体のグラフモード定数は SDK 非公開。旧設定の 1 はテーマ設定に従って解決する。
    mode = PhGetIntegerSetting(SETTING_GRAPH_COLOR_MODE);
    if (mode == 1)
        return !!PhGetIntegerSetting(SETTING_ENABLE_THEME_SUPPORT);

    return mode != 3 && mode != 4;
}

static VOID NetGraphSetColors(
    _In_ PPH_SYSINFO_PARAMETERS Parameters,
    _Inout_ PPH_GRAPH_DRAW_INFO DrawInfo,
    _In_ NET_GRAPH_SERIES Series
    )
{
    BOOLEAN modern = NetGraphUseTaskManagerColors();
    COLORREF receive = 0;
    COLORREF send = 0;

    if (Series != NetGraphSend)
        receive = modern ? RGB(0xE0, 0x8A, 0x3C) : PhGetIntegerSetting(SETTING_COLOR_IO_READ_OTHER);
    if (Series != NetGraphReceive)
        send = modern ? RGB(0xC2, 0x66, 0x29) : PhGetIntegerSetting(SETTING_COLOR_IO_WRITE);

    Parameters->ColorSetupFunction(
        DrawInfo,
        Series == NetGraphSend ? send : receive,
        Series == NetGraphBoth ? send : 0,
        Parameters->WindowDpi
        );
}

#endif
