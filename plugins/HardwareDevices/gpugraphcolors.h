#ifndef _GPU_GRAPH_COLORS_H
#define _GPU_GRAPH_COLORS_H

#define GPU_GRAPH_DEDICATED_COLOR RGB(0x4C, 0xC2, 0xFF)
#define GPU_GRAPH_SHARED_COLOR RGB(0x9E, 0x7B, 0xE8)

static ULONG GpuGraphGetColorSetting(
    _In_ PCWSTR Name
    )
{
    static const struct
    {
        PCWSTR Name;
        COLORREF Color;
    } colors[] =
    {
        { SETTING_COLOR_CPU_KERNEL, RGB(0x38, 0xA8, 0xE8) },
        { SETTING_COLOR_PRIVATE, GPU_GRAPH_DEDICATED_COLOR },
        { SETTING_COLOR_PHYSICAL, GPU_GRAPH_SHARED_COLOR },
        { SETTING_COLOR_POWER_USAGE, RGB(0xE5, 0xA9, 0x4C) },
        { SETTING_COLOR_TEMPERATURE, RGB(0xE0, 0x6C, 0x75) },
        { SETTING_COLOR_FAN_RPM, RGB(0x56, 0xB6, 0xC2) }
    };

    if (PhGetIntegerSetting(SETTING_TASK_MANAGER_COLORS))
    {
        for (ULONG i = 0; i < RTL_NUMBER_OF(colors); i++)
        {
            if (PhEqualStringZ(Name, colors[i].Name, FALSE))
                return colors[i].Color;
        }
    }

    return PhGetIntegerSetting(Name);
}

// 共通グリッドが枠ごとに選ぶ色設定だけを差し替える。ほかの設定はそのまま渡す。
#define PhGetIntegerSetting GpuGraphGetColorSetting
#include <gpugraphgrid.h>
#undef PhGetIntegerSetting

#endif
