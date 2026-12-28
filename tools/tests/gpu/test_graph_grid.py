"""GPU の既定選択・時系列・メモリ表示の回帰テスト。実機や Windows SDK は不要。"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[3]
SOURCE = (ROOT / "plugins/include/gpugraphgrid.h").read_text(encoding="utf-8")


def function(name, source=SOURCE, result="static VOID"):
    start = source.index(f"{result} {name}(")
    return source[start:source.index("\n}", start) + 2]


# Win32 と描画先だけを置き換え、選択・時間軸・描画点の計算は本体から取り出す。
PREAMBLE = r"""
#ifdef __linux__
#define _POSIX_C_SOURCE 200809L
#endif
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <wchar.h>
#ifdef _WIN32
#define wcscasecmp _wcsicmp
#endif
#ifndef _In_
#define _In_
#define _Inout_
#define _Out_
#define _In_reads_(n)
#define _In_reads_opt_(n)
#define _Out_writes_(n)
#endif
#define TRUE 1
#define FALSE 0
#undef ULONG_MAX
#define ULONG_MAX UINT32_MAX
#define PH_TICKS_PER_MS 10000LL
#define PH_TICKS_PER_SEC 10000000LL
#define PhReAllocate realloc
#define PhIsNullOrEmptyString(s) (!(s) || !*(s))
#define PhEqualString2(s,t,ic) (wcscasecmp(s,t) == 0)
#define PhGetIntegerSetting(key) 0
#define PhGetItemCircularBuffer_FLOAT(h,i) ((h)->Data[i])
#define PhGetItemCircularBuffer_ULONG64(h,i) ((h)->Data[i])
#define PH_GRAPH_USE_GRID_X 1
#define PH_GRAPH_USE_GRID_Y 2
#define PH_GRAPH_LABEL_MAX_Y 4
#define PhSiSizeLabelYFunction 1
#define PhSiDoubleLabelYFunction 2
#define min(a,b) ((a)<(b)?(a):(b))
typedef void VOID, *HWND;
typedef uint32_t ULONG, *PULONG;
typedef uint64_t ULONG64;
typedef uint16_t USHORT;
typedef int32_t LONG, BOOLEAN;
typedef float FLOAT;
typedef const wchar_t *PCWSTR, *PPH_STRING;
typedef struct { int64_t QuadPart; } LARGE_INTEGER;
typedef struct { ULONG Count; FLOAT *Data; } *PPH_CIRCULAR_BUFFER_FLOAT;
typedef struct { ULONG Count; ULONG64 *Data; } *PPH_CIRCULAR_BUFFER_ULONG64;
typedef struct { ULONG AllocatedCount, TooltipIndex; BOOLEAN Valid; FLOAT *Data1; PPH_STRING Text, TooltipText; } PH_GRAPH_STATE, *PPH_GRAPH_STATE;
typedef struct { ULONG Step, LineDataCount, Flags, LabelYFunction; LONG Width; FLOAT LabelYFunctionParameter; } *PPH_GRAPH_DRAW_INFO;
typedef struct { PPH_GRAPH_DRAW_INFO DrawInfo; } *PPH_GRAPH_GETDRAWINFO;
typedef struct { void (*ColorSetupFunction)(PPH_GRAPH_DRAW_INFO, ULONG, ULONG, LONG); LONG WindowDpi; } *PPH_SYSINFO_PARAMETERS;
static void colors(PPH_GRAPH_DRAW_INFO d, ULONG x, ULONG y, LONG dpi) {}
static PCWSTR PhTranslate(PCWSTR s) {
    if (!wcscmp(s, L"Copy")) return L"コピー";
    if (!wcscmp(s, L"Video Encode")) return L"ビデオ エンコード";
    if (!wcscmp(s, L"Video Decode")) return L"ビデオ デコード";
    return s;
}
static ULONG interval;
static BOOLEAN PhGetStatisticsTime(void *item, ULONG i, LARGE_INTEGER *time) {
    time->QuadPart = (1000 - (int64_t)i * interval / 1000) * PH_TICKS_PER_SEC;
    return TRUE;
}
static ULONG MulDiv(ULONG a, ULONG b, ULONG d) { return (ULONG)(((ULONG64)a*b+d/2)/d); }
static void PhDivideSinglesBySingle(FLOAT *a, FLOAT d, ULONG n) {
    for (ULONG i = 0; i < n; i++) a[i] /= d;
}
static void PhGraphStateGetDrawInfo(PPH_GRAPH_STATE s, PPH_GRAPH_GETDRAWINFO g, ULONG n) {
    g->DrawInfo->LineDataCount = n;
    if (s->AllocatedCount < n) {
        s->Data1 = realloc(s->Data1, n * sizeof(FLOAT));
        s->AllocatedCount = n;
        s->Valid = FALSE;
    }
}

// 書式の組み合わせと出力先を検証するため、サイズはバイト単位のまま出力する。
typedef wchar_t WCHAR;
typedef struct { WCHAR text[64]; } PH_FORMAT, *PPH_FORMAT;
typedef struct { PPH_STRING SubTitle, SubTitleOverflow; } *PPH_SYSINFO_DRAW_PANEL;
typedef struct { ULONG TotalCount, Index; PPH_STRING Text; } *PPH_GRAPH_GETTOOLTIPTEXT;
typedef struct { PPH_STRING sr; } TestString;
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
static void copyText(WCHAR *dest, size_t capacity, PCWSTR source, size_t length) {
    assert(length <= capacity);
    for (size_t i = 0; i < length; i++) dest[i] = source[i];
}
static void PhInitFormatS(PPH_FORMAT f, PCWSTR text) {
    copyText(f->text, RTL_NUMBER_OF(f->text), text, wcslen(text) + 1);
}
#define PhInitFormatSR PhInitFormatS
#define PhInitFormatC(f,c) swprintf((f)->text, 64, L"%lc", (c))
#define PhInitFormatSize(f,b) swprintf((f)->text, 64, L"%llu B", (unsigned long long)(b))
#define PhInitFormatFD(f,v,p) swprintf((f)->text, 64, L"%.*f", (int)(p), (double)(v))
#define PhInitFormatF PhInitFormatFD
#define PhMoveReference(dst,src) (*(dst) = (src))
#define PhGetStringRef(s) (s)
#define PhGetStringOrEmpty(s) (s)
#define PhGetStatisticsTimeString(item,index) L"time"
#define PH_AUTO_T(type,s) testString(s)
static TestString *testString(PPH_STRING s) {
    static TestString value;
    value.sr = s;
    return &value;
}
static BOOLEAN PhFormatToBuffer(PPH_FORMAT f, ULONG n, WCHAR *buffer, size_t bytes, void *unused) {
    size_t length = 0;
    for (ULONG i = 0; i < n; i++) {
        size_t chars = wcslen(f[i].text);
        if (length + chars >= bytes / sizeof(WCHAR)) return FALSE;
        copyText(buffer + length, bytes / sizeof(WCHAR) - length, f[i].text, chars);
        length += chars;
    }
    buffer[length] = 0;
    return TRUE;
}
static PPH_STRING PhFormat(PPH_FORMAT f, ULONG n, ULONG capacity) {
    static WCHAR results[16][256];
    static ULONG next;
    assert(next < RTL_NUMBER_OF(results));
    assert(PhFormatToBuffer(f, n, results[next], sizeof(results[next]), NULL));
    return results[next++];
}
#define PhaFormat PhFormat
static void PhSetWindowText(HWND label, PCWSTR text) {
    copyText((WCHAR *)label, 256, text, wcslen(text) + 1);
}
"""


CASES = r"""
int main(void) {
    PPH_STRING names[] = {L"Copy", L"VR", L"Copy", L"Video Decode", L"3D", L"Video Encode", L"OFA_0"};
    PPH_STRING localized[] = {L"ビデオ デコード", L"コピー", L"ビデオ エンコード", L"3D"};
    ULONG d[4];
    GpuGraphGetDefaults(names, 7, d);
    assert(d[0]==4 && d[1]==0 && d[2]==5 && d[3]==3);
    GpuGraphGetDefaults(localized, 4, d);
    assert(d[0]==3 && d[1]==1 && d[2]==2 && d[3]==0);
    GpuGraphGetDefaults(names, 4, d);
    assert(d[0]==1 && d[1]==0 && d[2]==2 && d[3]==3);
    GpuGraphGetDefaults(names, 3, d);
    assert(d[0]==1 && d[1]==0 && d[2]==2 && d[3]==GPU_SOURCE_DEDICATED);
    GpuGraphGetDefaults(names, 2, d);
    assert(d[0]==1 && d[1]==0 && d[2]==GPU_SOURCE_DEDICATED && d[3]==GPU_SOURCE_SHARED);
    GpuGraphGetDefaults(names, 1, d);
    assert(d[0]==GPU_SOURCE_DEDICATED && d[1]==0 && d[2]==GPU_SOURCE_SHARED && d[3]==GPU_SOURCE_OVERALL);
    GpuGraphGetDefaults(NULL, 0, d);
    assert(d[0]==GPU_SOURCE_DEDICATED && d[1]==GPU_SOURCE_SHARED && d[2]==GPU_SOURCE_OVERALL);

    GPU_GRAPH_GRID grid = {0};
    PGPU_GRAPH_CELL cell = &grid.Cells[0];
    GPU_GRAPH_HISTORY h = {0};
    PPH_GRAPH_GETDRAWINFO g = calloc(1, sizeof(*g));
    g->DrawInfo = calloc(1, sizeof(*g->DrawInfo));
    g->DrawInfo->Step = 2;
    g->DrawInfo->Width = 241;
    h.Parameters = calloc(1, sizeof(*h.Parameters));
    h.Parameters->ColorSetupFunction = colors;
    h.Usage = calloc(1, sizeof(*h.Usage));
    h.Usage->Count = 512;
    h.Usage->Data = calloc(512, sizeof(FLOAT));
    for (ULONG n = 0; n < 512; n++) h.Usage->Data[n] = (n % 100) / 100.f;

    ULONG intervals[] = {250, 1000, 5000};
    for (ULONG i = 0; i < 3; i++) {
        interval = intervals[i];
        GpuGraphUpdateTimeline(&grid, 512);
        GpuGraphInvalidateCell(cell);
        GpuGraphDrawSlot(&grid, cell, &h, g);
        assert(cell->PointCount == 121 && g->DrawInfo->LineDataCount == 121);
        assert(cell->SampleIndices[0] == 0 && cell->SampleIndices[120] == 60000 / interval);
        for (ULONG j = 0; j < cell->PointCount; j++) {
            ULONG k = cell->SampleIndices[j];
            assert(k <= 60000 / interval && (!j || k >= cell->SampleIndices[j-1]));
            assert(cell->State.Data1[j] == h.Usage->Data[k]);
        }
    }

    free(h.Usage->Data);
    free(h.Usage);
    h.Usage = NULL;
    h.Memory = calloc(1, sizeof(*h.Memory));
    ULONG64 bytes[] = {1ULL << 34, 1ULL << 35};
    h.Memory->Count = 2;
    h.Memory->Data = bytes;
    h.Limit = 1ULL << 36;
    GpuGraphInvalidateCell(cell);
    GpuGraphDrawSlot(&grid, cell, &h, g);
    assert(cell->State.Data1[0] == .25f && cell->State.Data1[10] == .5f);
    assert(cell->SampleIndices[10] == 1 && g->DrawInfo->LabelYFunction == PhSiSizeLabelYFunction);

    PPH_GRAPH_GETTOOLTIPTEXT tip = calloc(1, sizeof(*tip));
    tip->TotalCount = cell->PointCount;
    tip->Index = 10;
    cell->State.Text = L"VRAM";
    GpuGraphGetSlotTooltip(cell, &h, tip);
    assert(!wcscmp(tip->Text, L"VRAM\n34359738368 B / 68719476736 B\ntime"));
    h.Limit = 0;
    GpuGraphInvalidateCell(cell);
    GpuGraphGetSlotTooltip(cell, &h, tip);
    assert(!wcscmp(tip->Text, L"VRAM\n34359738368 B\ntime"));
    free(tip);

    WCHAR graph[256], current[256], limit[256];
    GpuGraphUpdateMemoryLabels(graph, L"専用メモリ:", current, limit, 0, bytes[0]);
    assert(!wcscmp(graph, L"専用メモリ: 0 B / 17179869184 B"));
    assert(!wcscmp(current, L"0 B") && !wcscmp(limit, L"17179869184 B"));
    GpuGraphUpdateMemoryLabels(graph, L"共有メモリ:", current, limit, bytes[1], 0);
    assert(!wcscmp(graph, L"共有メモリ: 34359738368 B"));

    PPH_SYSINFO_DRAW_PANEL panel = calloc(1, sizeof(*panel));
    GpuGraphSetPanelSubtitle(panel, .25f, 2, 0, bytes[0], 64, 128);
    assert(!wcscmp(panel->SubTitle, L"25.00%\n0 B / 17179869184 B"));
    assert(!wcscmp(panel->SubTitleOverflow, L"25.00%\n0 B"));
    GpuGraphSetPanelSubtitle(panel, .25f, 2, 0, 0, 64, 128);
    assert(!wcscmp(panel->SubTitle, L"25.00%\n64 B / 128 B"));
    free(panel);

    GpuGraphUpdateTimeline(&grid, 0);
    GpuGraphDrawSlot(&grid, cell, &h, g);
    assert(!cell->PointCount && !g->DrawInfo->LineDataCount);
    free(h.Memory);
    free(h.Parameters);
    free(g->DrawInfo);
    free(g);
    free(cell->State.Data1);
    free(cell->SampleIndices);
    free(grid.SampleAges);
    return 0;
}
"""


MEMORY_STUBS = r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#ifndef _In_
#define _In_
#define _Inout_
#endif
#define FALSE 0
#define TRUE 1
#define NT_SUCCESS(s) ((s) >= 0)
#define KMTQAITYPE_GETSEGMENTSIZE 3
typedef void VOID;
typedef int BOOLEAN, NTSTATUS;
typedef uint32_t ULONG, D3DKMT_HANDLE, LUID;
typedef uint64_t ULONG64;
typedef struct { ULONG64 DedicatedVideoMemorySize, SharedSystemMemorySize; } D3DKMT_SEGMENTSIZEINFO;
typedef struct {
    ULONG NumberOfSegments;
    ULONG64 DedicatedLimit, SharedLimit, CommitLimit;
    ULONG64 CurrentDedicatedUsage, CurrentSharedUsage, CurrentCommitUsage;
} DV_GPU_ENTRY, *PDV_GPU_ENTRY;

static D3DKMT_SEGMENTSIZEINFO sizes;
static int sizeStatus, segmentStatus;
static ULONG64 dedicatedCounter, sharedCounter;
static ULONG sizeQueries, segmentQueries;
static int GraphicsQueryAdapterInformation(D3DKMT_HANDLE handle, ULONG type, D3DKMT_SEGMENTSIZEINFO *out, ULONG length) {
    assert(handle == 1 && type == KMTQAITYPE_GETSEGMENTSIZE && length == sizeof(*out));
    sizeQueries++;
    *out = sizes;
    return sizeStatus;
}
static int GraphicsQueryAdapterSegmentLimits(LUID id, ULONG n, ULONG64 *su, ULONG64 *sc, ULONG64 *sl,
                                             ULONG64 *du, ULONG64 *dc, ULONG64 *dl) {
    assert(id == 7 && n == 2 && sizeQueries);
    segmentQueries++;
    if (segmentStatus < 0) return segmentStatus;
    if (su) *su = 10;
    if (du) *du = 20;
    if (sl) *sl = 100;
    if (dl) *dl = 200;
    *sc = 11;
    *dc = 22;
    return 0;
}
static ULONG64 GraphicsDevicePluginInterfaceGetGpuAdapterDedicated(LUID id) {
    assert(id == 7);
    return dedicatedCounter;
}
static ULONG64 GraphicsDevicePluginInterfaceGetGpuAdapterShared(LUID id) {
    assert(id == 7);
    return sharedCounter;
}
"""

MEMORY_CASES = r"""
int main(void) {
    DV_GPU_ENTRY entry = {0};
    entry.NumberOfSegments = 2;
    sizes.DedicatedVideoMemorySize = 1ULL << 34;
    assert(GraphicsUpdateMemoryUsage(&entry, 1, 7, 2, TRUE));
    assert(entry.DedicatedLimit == (1ULL << 34) && entry.SharedLimit == 100);
    sizes.DedicatedVideoMemorySize = 0;
    sizes.SharedSystemMemorySize = 1ULL << 35;
    assert(GraphicsUpdateMemoryUsage(&entry, 1, 7, 2, TRUE));
    assert(entry.DedicatedLimit == 200 && entry.SharedLimit == (1ULL << 35));
    sizeStatus = -1;
    assert(GraphicsUpdateMemoryUsage(&entry, 1, 7, 2, TRUE));
    assert(entry.DedicatedLimit == 200 && entry.SharedLimit == 100);
    segmentStatus = -1;
    assert(!GraphicsUpdateMemoryUsage(&entry, 1, 7, 2, TRUE));
    sizeStatus = 0;
    assert(GraphicsUpdateMemoryUsage(&entry, 1, 7, 2, TRUE));
    assert(entry.DedicatedLimit == 0 && entry.SharedLimit == (1ULL << 35));

    assert(sizeQueries == 5 && segmentQueries == 5);
    segmentQueries = 0;
    segmentStatus = 0;
    dedicatedCounter = 1ULL << 33;
    GraphicsUpdateMemoryUsage(&entry, 1, 7, 2, FALSE);
    assert(entry.CurrentDedicatedUsage == dedicatedCounter && entry.CurrentSharedUsage == 10);
    assert(entry.CurrentCommitUsage == 33);
    dedicatedCounter = 0;
    sharedCounter = 42;
    GraphicsUpdateMemoryUsage(&entry, 1, 7, 2, FALSE);
    assert(entry.CurrentDedicatedUsage == 20 && entry.CurrentSharedUsage == 42);
    dedicatedCounter = 81;
    GraphicsUpdateMemoryUsage(&entry, 1, 7, 2, FALSE);
    assert(entry.CurrentDedicatedUsage == 81 && entry.CurrentSharedUsage == 42 && entry.CurrentCommitUsage == 33);
    segmentStatus = -1;
    sharedCounter = 0;
    GraphicsUpdateMemoryUsage(&entry, 1, 7, 2, FALSE);
    assert(entry.CurrentDedicatedUsage == 81 && !entry.CurrentSharedUsage && !entry.CurrentCommitUsage);
    assert(sizeQueries == 5 && segmentQueries == 4);
    return 0;
}
"""


class GraphGridTests(unittest.TestCase):
    def run_c(self, *parts):
        compiler = shutil.which("cl.exe") or shutil.which("clang") or shutil.which("cc")
        if not compiler:
            self.skipTest("C コンパイラーが必要です")
        with tempfile.TemporaryDirectory() as temp:
            source = Path(temp) / "grid.c"
            exe = Path(temp) / "grid.exe"
            source.write_text("\n".join(parts), encoding="utf-8")
            if Path(compiler).name.lower() == "cl.exe":
                options = ["/nologo", "/std:clatest", "/utf-8", "/W3", "/WX", f"/Fe:{exe}"]
            else:
                options = ["-std=c17", "-Wall", "-Werror", "-o", str(exe)]
            subprocess.run([compiler, *options, str(source)], cwd=temp, check=True)
            subprocess.run([str(exe)], check=True)

    def test_sources_and_timeline(self):
        declarations = SOURCE[SOURCE.index("#define GPU_GRAPH_SLOT_COUNT"):SOURCE.index("static VOID GpuGraphGetDefaults")]
        functions = [function(name) for name in (
            "GpuGraphGetDefaults", "GpuGraphInvalidateCell", "GpuGraphUpdateTimeline", "GpuGraphDrawSlot",
            "GpuGraphInitMemorySize", "GpuGraphSetFormattedText", "GpuGraphUpdateMemoryLabels",
            "GpuGraphSetPanelSubtitle", "GpuGraphGetSlotTooltip",
        )]
        self.run_c(PREAMBLE, declarations, *functions, CASES)

    def test_adapter_memory(self):
        gpu = (ROOT / "plugins/HardwareDevices/gpu.c").read_text(encoding="utf-8")
        self.run_c(
            MEMORY_STUBS,
            function("GraphicsUpdateMemoryUsage", gpu, "static BOOLEAN"),
            MEMORY_CASES,
        )


if __name__ == "__main__":
    unittest.main()
