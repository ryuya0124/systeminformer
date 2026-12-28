"""GPU の既定選択と時系列の回帰テスト。実機や Windows SDK は不要。"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[3]
SOURCE = (ROOT / "plugins/include/gpugraphgrid.h").read_text(encoding="utf-8")


def function(name):
    start = SOURCE.index(f"static VOID {name}(")
    return SOURCE[start:SOURCE.index("\n}", start) + 2]


# Win32 と描画先だけを置き換え、選択・時間軸・描画点の計算は本体から取り出す。
PREAMBLE = r"""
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
typedef struct { ULONG AllocatedCount, TooltipIndex; BOOLEAN Valid; FLOAT *Data1; PPH_STRING Text; } PH_GRAPH_STATE, *PPH_GRAPH_STATE;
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
static ULONG MulDiv(ULONG a, ULONG b, ULONG d) { return ((ULONG64)a*b+d/2)/d; }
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


class GraphGridTests(unittest.TestCase):
    def test_sources_and_timeline(self):
        compiler = shutil.which("cl.exe") or shutil.which("clang") or shutil.which("cc")
        if not compiler:
            self.skipTest("C コンパイラーが必要です")
        declarations = SOURCE[SOURCE.index("#define GPU_GRAPH_SLOT_COUNT"):SOURCE.index("static VOID GpuGraphGetDefaults")]
        functions = [function(name) for name in (
            "GpuGraphGetDefaults", "GpuGraphInvalidateCell", "GpuGraphUpdateTimeline", "GpuGraphDrawSlot",
        )]
        with tempfile.TemporaryDirectory() as temp:
            source = Path(temp) / "grid.c"
            exe = Path(temp) / "grid.exe"
            source.write_text("\n".join([PREAMBLE, declarations, *functions, CASES]), encoding="utf-8")
            if Path(compiler).name.lower() == "cl.exe":
                options = ["/nologo", "/std:clatest", "/utf-8", f"/Fe:{exe}"]
            else:
                options = ["-std=c17", "-o", str(exe)]
            subprocess.run([compiler, *options, str(source)], cwd=temp, check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
