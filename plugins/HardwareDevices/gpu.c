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
#include <extendedtoolsintf.h>

BOOLEAN GraphicsGraphShowText = FALSE;
BOOLEAN GraphicsEnableScaleGraph = FALSE;
BOOLEAN GraphicsEnableScaleText = FALSE;
BOOLEAN GraphicsPropagateCpuUsage = FALSE;

static VOID GraphicsDeleteNodeHistory(
    _Inout_ PDV_GPU_ENTRY Entry
    )
{
    if (Entry->GpuNodesHistory)
    {
        for (ULONG node = 0; node < Entry->NumberOfNodes; node++)
            PhDeleteCircularBuffer_FLOAT(&Entry->GpuNodesHistory[node]);

        PhFree(Entry->GpuNodesHistory);
    }

    if (Entry->NodeNameList)
    {
        PhDereferenceObjects(Entry->NodeNameList->Items, Entry->NodeNameList->Count);
        PhDereferenceObject(Entry->NodeNameList);
    }
}

PPH_LIST GraphicsReferenceNodeNames(
    _In_ PDV_GPU_ENTRY Entry,
    _Out_opt_ PULONG Generation
    )
{
    PPH_LIST names;

    PhAcquireQueuedLockShared(&Entry->NodeLock);

    names = Entry->NodeNameList;
    if (names)
    {
        PhReferenceObject(names);
        PhReferenceObjects(names->Items, names->Count);
    }

    if (Generation)
        *Generation = Entry->NodeGeneration;

    PhReleaseQueuedLockShared(&Entry->NodeLock);
    return names;
}

/**
 * Deletes a graphics device entry and releases its resources.
 *
 * \param Object Graphics device entry object.
 * \param Flags Object deletion flags.
 */
_Function_class_(PH_TYPE_DELETE_PROCEDURE)
VOID GraphicsDeviceEntryDeleteProcedure(
    _In_ PVOID Object,
    _In_ ULONG Flags
    )
{
    PDV_GPU_ENTRY entry = Object;

    PhAcquireQueuedLockExclusive(&GraphicsDevicesListLock);
    PhRemoveItemList(GraphicsDevicesList, PhFindItemList(GraphicsDevicesList, entry));
    PhReleaseQueuedLockExclusive(&GraphicsDevicesListLock);

    DeleteGraphicsDeviceId(&entry->Id);
    PhClearReference(&entry->DeviceName);

    PhDeleteCircularBuffer_FLOAT(&entry->GpuUsageHistory);
    PhDeleteCircularBuffer_ULONG64(&entry->DedicatedHistory);
    PhDeleteCircularBuffer_ULONG64(&entry->SharedHistory);
    PhDeleteCircularBuffer_ULONG64(&entry->CommitHistory);
    PhDeleteCircularBuffer_FLOAT(&entry->PowerHistory);
    PhDeleteCircularBuffer_FLOAT(&entry->TemperatureHistory);
    PhDeleteCircularBuffer_ULONG(&entry->FanHistory);

    GraphicsDeleteNodeHistory(entry);

    if (entry->TotalRunningTimeNodesDelta)
        PhFree(entry->TotalRunningTimeNodesDelta);
    if (entry->SystemRunningTimeNodesDelta)
        PhFree(entry->SystemRunningTimeNodesDelta);
}

/**
 * Initializes the graphics device list and related settings.
 */
VOID GraphicsDeviceInitialize(
    VOID
    )
{
    GraphicsDevicesList = PhCreateList(1);
    GraphicsDeviceEntryType = PhCreateObjectType(L"GraphicsDeviceEntry", 0, GraphicsDeviceEntryDeleteProcedure);
    GraphicsGraphShowText = !!PhGetIntegerSetting(SETTING_GRAPH_SHOW_TEXT);
    GraphicsEnableAvxSupport = !!PhGetIntegerSetting(SETTING_ENABLE_AVX_SUPPORT);
    GraphicsEnableScaleGraph = !!PhGetIntegerSetting(SETTING_ENABLE_GRAPH_MAX_SCALE);
    GraphicsEnableScaleText = !!PhGetIntegerSetting(SETTING_ENABLE_GRAPH_MAX_TEXT);
    GraphicsPropagateCpuUsage = !!PhGetIntegerSetting(SETTING_PROPAGATE_CPU_USAGE);
}

/**
 * Returns the friendly name of a graphics device.
 *
 * \param Entry Graphics device entry.
 * \return Referenced name string, or NULL when the adapter could not be resolved.
 * \remarks The name is resolved once and cached on the entry. Entries restored from
 * settings are created before the device has been enumerated, so an unresolved name
 * is retried on the next call. (dmex)
 */
_Success_(return != NULL)
PPH_STRING GraphicsDeviceGetName(
    _In_ PDV_GPU_ENTRY Entry
    )
{
    PPH_STRING deviceName;

    deviceName = ReadPointerAcquire(&Entry->DeviceName);

    if (!deviceName)
    {
        PPH_STRING newDeviceName;

        newDeviceName = GraphicsQueryAdapterName(PhGetString(Entry->Id.DevicePath));

        if (newDeviceName)
        {
            // Try to install the resolved name. (dmex)
            deviceName = InterlockedCompareExchangePointer(
                &Entry->DeviceName,
                newDeviceName,
                NULL
                );

            if (!deviceName)
            {
                // We stored the name; the cache now owns our reference.
                deviceName = newDeviceName;
            }
            else
            {
                // Another thread won the race; discard our copy.
                PhDereferenceObject(newDeviceName);
            }
        }
    }

    if (deviceName)
        PhReferenceObject(deviceName);

    return deviceName;
}

static BOOLEAN GraphicsUpdateMemoryUsage(
    _Inout_ PDV_GPU_ENTRY Entry,
    _In_ D3DKMT_HANDLE AdapterHandle,
    _In_ LUID AdapterLuid,
    _In_ ULONG NumberOfSegments,
    _In_ BOOLEAN Initialize
    )
{
    D3DKMT_SEGMENTSIZEINFO segmentInfo = { 0 };
    ULONG64 dedicatedLimit = 0;
    ULONG64 sharedLimit = 0;
    ULONG64 dedicatedUsage = 0;
    ULONG64 sharedUsage = 0;
    ULONG64 dedicatedCommit = 0;
    ULONG64 sharedCommit = 0;
    ULONG64 counterDedicated;
    ULONG64 counterShared;
    NTSTATUS status;

    if (Initialize && !NT_SUCCESS(GraphicsQueryAdapterInformation(
        AdapterHandle,
        KMTQAITYPE_GETSEGMENTSIZE,
        &segmentInfo,
        sizeof(segmentInfo)
        )))
    {
        memset(&segmentInfo, 0, sizeof(segmentInfo));
    }

    // 初回もセグメントの走査は一度だけ行い、上限と使用量を同時に取得する。
    status = GraphicsQueryAdapterSegmentLimits(
        AdapterLuid,
        NumberOfSegments,
        &sharedUsage,
        &sharedCommit,
        Initialize ? &sharedLimit : NULL,
        &dedicatedUsage,
        &dedicatedCommit,
        Initialize ? &dedicatedLimit : NULL
        );

    if (Initialize)
    {
        if (!NT_SUCCESS(status) && !segmentInfo.DedicatedVideoMemorySize && !segmentInfo.SharedSystemMemorySize)
            return FALSE;

        // セグメントのコミット上限と物理容量は異なるため、専用・共有ごとに容量を優先する。
        Entry->DedicatedLimit = segmentInfo.DedicatedVideoMemorySize ? segmentInfo.DedicatedVideoMemorySize : dedicatedLimit;
        Entry->SharedLimit = segmentInfo.SharedSystemMemorySize ? segmentInfo.SharedSystemMemorySize : sharedLimit;
        Entry->CommitLimit = sharedCommit + dedicatedCommit;
    }

    // コミット量は常にセグメント統計から取得し、常駐量だけを有効なカウンタ値で置き換える。
    counterDedicated = GraphicsDevicePluginInterfaceGetGpuAdapterDedicated(AdapterLuid);
    counterShared = GraphicsDevicePluginInterfaceGetGpuAdapterShared(AdapterLuid);
    Entry->CurrentDedicatedUsage = counterDedicated ? counterDedicated : dedicatedUsage;
    Entry->CurrentSharedUsage = counterShared ? counterShared : sharedUsage;
    Entry->CurrentCommitUsage = sharedCommit + dedicatedCommit;
    return TRUE;
}

/**
 * Refreshes all tracked graphics devices and samples current counters.
 *
 * \param RunCount Current provider update count.
 */
VOID GraphicsDevicesUpdate(
    _In_ ULONG RunCount
    )
{
    PhAcquireQueuedLockShared(&GraphicsDevicesListLock);

    for (ULONG i = 0; i < GraphicsDevicesList->Count; i++)
    {
        PDV_GPU_ENTRY entry;
        BOOLEAN initialized = FALSE;

        entry = PhReferenceObjectUnsafe(GraphicsDevicesList->Items[i]);

        if (!entry)
            continue;

        if (!entry->DeviceSupported)
        {
            D3DKMT_HANDLE adapterHandle;
            LUID adapterLuid = { 0 };
            ULONG numberOfSegments;
            ULONG numberOfNodes;

            if (NT_SUCCESS(GraphicsOpenAdapterFromDeviceName(&adapterHandle, &adapterLuid, PhGetString(entry->Id.DevicePath))))
            {
                if (NT_SUCCESS(GraphicsQueryAdapterNodeInformation(adapterLuid, &numberOfSegments, &numberOfNodes)))
                {
                    if (GraphicsUpdateMemoryUsage(entry, adapterHandle, adapterLuid, numberOfSegments, TRUE))
                    {
                        PPH_CIRCULAR_BUFFER_FLOAT history = NULL;
                        PPH_LIST names = NULL;

                        entry->NumberOfSegments = numberOfSegments;

                        if (entry->TotalRunningTimeNodesDelta)
                        {
                            PhFree(entry->TotalRunningTimeNodesDelta);
                            entry->TotalRunningTimeNodesDelta = NULL;
                        }
                        if (entry->SystemRunningTimeNodesDelta)
                        {
                            PhFree(entry->SystemRunningTimeNodesDelta);
                            entry->SystemRunningTimeNodesDelta = NULL;
                        }

                        if (numberOfNodes)
                        {
                            ULONG sampleCount = PhGetIntegerSetting(SETTING_SAMPLE_COUNT);

                            // 初期化時のハンドルで一度だけ取得し、Nodes 画面と共用する。
                            names = GraphicsQueryDeviceNodeList(adapterHandle, numberOfNodes);
                            history = PhAllocateZero(sizeof(PH_CIRCULAR_BUFFER_FLOAT) * numberOfNodes);
                            for (ULONG node = 0; node < numberOfNodes; node++)
                                PhInitializeCircularBuffer_FLOAT(&history[node], sampleCount);

                            entry->TotalRunningTimeNodesDelta = PhAllocateZero(sizeof(PH_UINT64_DELTA) * numberOfNodes);
                            entry->SystemRunningTimeNodesDelta = PhAllocateZero(sizeof(PH_UINT64_DELTA) * numberOfNodes);
                        }

                        // 再接続時は旧ノード数で解放してから、新しい履歴と名前を同時に公開する。
                        PhAcquireQueuedLockExclusive(&entry->NodeLock);
                        GraphicsDeleteNodeHistory(entry);
                        entry->NumberOfNodes = numberOfNodes;
                        entry->GpuNodesHistory = history;
                        entry->NodeNameList = names;
                        WriteULongRelease(&entry->NodeGeneration, entry->NodeGeneration + 1);
                        PhReleaseQueuedLockExclusive(&entry->NodeLock);

                        // Prime the deltas with the current counters so the first sample isn't
                        // computed against zero (cumulative running time clamps to 100%).
                        for (ULONG node = 0; node < numberOfNodes; node++)
                        {
                            ULONG64 runningTime;
                            ULONG64 systemRunningTime;

                            if (NT_SUCCESS(GraphicsQueryAdapterNodeRunningTime(adapterLuid, node, &runningTime, &systemRunningTime)))
                            {
                                PhUpdateDelta(&entry->TotalRunningTimeNodesDelta[node], runningTime);
                                PhUpdateDelta(&entry->SystemRunningTimeNodesDelta[node], systemRunningTime);
                            }
                        }

                        initialized = TRUE;
                    }
                }

                GraphicsCloseAdapterHandle(adapterHandle);
            }

            entry->DeviceSupported = initialized;
        }

        if (entry->DeviceSupported)
        {
            D3DKMT_HANDLE adapterHandle;
            LUID adapterLuid = { 0 };
            FLOAT powerUsage;
            FLOAT temperature;
            ULONG fanRPM;

            if (NT_SUCCESS(GraphicsOpenAdapterFromDeviceName(&adapterHandle, &adapterLuid, PhGetString(entry->Id.DevicePath))))
            {
                if (!initialized)
                    GraphicsUpdateMemoryUsage(entry, adapterHandle, adapterLuid, entry->NumberOfSegments, FALSE);

                if (NT_SUCCESS(GraphicsQueryAdapterDevicePerfData(adapterHandle, &powerUsage, &temperature, &fanRPM)))
                {
                    entry->HavePerformanceData = TRUE;
                    entry->CurrentPowerUsage = powerUsage;
                    entry->CurrentTemperature = temperature;
                    entry->CurrentFanRPM = fanRPM;
                }
                else
                {
                    entry->CurrentPowerUsage = 0;
                    entry->CurrentTemperature = 0;
                    entry->CurrentFanRPM = 0;
                }

                GraphicsCloseAdapterHandle(adapterHandle);
            }
            else
            {
                entry->CurrentSharedUsage = 0;
                entry->CurrentDedicatedUsage = 0;
                entry->CurrentCommitUsage = 0;
                entry->CurrentPowerUsage = 0;
                entry->CurrentTemperature = 0;
                entry->CurrentFanRPM = 0;
                entry->DeviceSupported = FALSE;
                entry->DevicePresent = FALSE;
            }

            if (entry->DeviceSupported && entry->TotalRunningTimeNodesDelta)
            {
                FLOAT value;

                if (value = GraphicsDevicePluginInterfaceGetGpuAdapterUtilization(adapterLuid))
                {
                    entry->CurrentGpuUsage = value;

                    for (ULONG n = 0; n < entry->NumberOfNodes; n++)
                    {
                        value = GraphicsDevicePluginInterfaceGetGpuAdapterEngineUtilization(adapterLuid, n);
                        PhAddItemCircularBuffer_FLOAT(&entry->GpuNodesHistory[n], value);
                    }
                }
                else
                {
                    ULONG64 maxSystemDelta = 0;

                    for (ULONG n = 0; n < entry->NumberOfNodes; n++)
                    {
                        ULONG64 runningTime = 0;
                        ULONG64 systemRunningTime = 0;

                        GraphicsQueryAdapterNodeRunningTime(adapterLuid, n, &runningTime, &systemRunningTime);
                        PhUpdateDelta(&entry->TotalRunningTimeNodesDelta[n], runningTime);
                        PhUpdateDelta(&entry->SystemRunningTimeNodesDelta[n], systemRunningTime);

                        if (entry->SystemRunningTimeNodesDelta[n].Delta > maxSystemDelta)
                            maxSystemDelta = entry->SystemRunningTimeNodesDelta[n].Delta;
                    }

                    FLOAT elapsedTime = (FLOAT)maxSystemDelta;
                    FLOAT tempValue = 0.0f;

                    if (elapsedTime != 0)
                    {
                        for (ULONG node = 0; node < entry->NumberOfNodes; node++)
                        {
                            FLOAT usage = (FLOAT)(entry->TotalRunningTimeNodesDelta[node].Delta / elapsedTime);

                            if (usage > 1)
                                usage = 1;
                            if (usage > tempValue)
                                tempValue = usage;

                            if (RunCount != 0)
                            {
                                PhAddItemCircularBuffer_FLOAT(&entry->GpuNodesHistory[node], usage);
                            }
                        }

                        entry->CurrentGpuUsage = tempValue;
                    }
                    else
                    {
                        if (RunCount != 0)
                        {
                            for (ULONG node = 0; node < entry->NumberOfNodes; node++)
                            {
                                PhAddItemCircularBuffer_FLOAT(&entry->GpuNodesHistory[node], 0);
                            }
                        }

                        entry->CurrentGpuUsage = 0.0f;
                    }
                }
            }

            entry->DevicePresent = entry->DeviceSupported;
        }
        else
        {
            if (RunCount != 0)
            {
                for (ULONG node = 0; node < entry->NumberOfNodes; node++)
                {
                    PhAddItemCircularBuffer_FLOAT(&entry->GpuNodesHistory[node], 0);
                }
            }

            entry->CurrentGpuUsage = 0.0f;
            entry->CurrentDedicatedUsage = 0;
            entry->CurrentSharedUsage = 0;
            entry->CurrentCommitUsage = 0;
            entry->CurrentPowerUsage = 0.f;
            entry->CurrentTemperature = 0.f;
            entry->CurrentFanRPM = 0;
            entry->DevicePresent = FALSE;
        }

        if (RunCount != 0)
        {
            PhAddItemCircularBuffer_FLOAT(&entry->GpuUsageHistory, entry->CurrentGpuUsage);
            PhAddItemCircularBuffer_ULONG64(&entry->DedicatedHistory, entry->CurrentDedicatedUsage);
            PhAddItemCircularBuffer_ULONG64(&entry->SharedHistory, entry->CurrentSharedUsage);
            PhAddItemCircularBuffer_ULONG64(&entry->CommitHistory, entry->CurrentCommitUsage);
            PhAddItemCircularBuffer_FLOAT(&entry->PowerHistory, entry->CurrentPowerUsage);
            PhAddItemCircularBuffer_FLOAT(&entry->TemperatureHistory, entry->CurrentTemperature);
            PhAddItemCircularBuffer_ULONG(&entry->FanHistory, entry->CurrentFanRPM);
        }

        PhDereferenceObjectDeferDelete(entry);
    }

    PhReleaseQueuedLockShared(&GraphicsDevicesListLock);
}

/**
 * Initializes a graphics device identifier.
 *
 * \param Id Destination identifier.
 * \param DevicePath Device interface path.
 */
VOID InitializeGraphicsDeviceId(
    _Out_ PDV_GPU_ID Id,
    _In_ PPH_STRING DevicePath
    )
{
    PhSetReference(&Id->DevicePath, DevicePath);
}

/**
 * Copies a graphics device identifier.
 *
 * \param Destination Destination identifier.
 * \param Source Source identifier.
 */
VOID CopyGraphicsDeviceId(
    _Out_ PDV_GPU_ID Destination,
    _In_ PDV_GPU_ID Source
    )
{
    InitializeGraphicsDeviceId(
        Destination,
        Source->DevicePath
        );
}

/**
 * Releases references held by a graphics device identifier.
 *
 * \param Id Identifier to release.
 */
VOID DeleteGraphicsDeviceId(
    _Inout_ PDV_GPU_ID Id
    )
{
    PhClearReference(&Id->DevicePath);
}

/**
 * Compares two graphics device identifiers.
 *
 * \param Id1 First identifier.
 * \param Id2 Second identifier.
 * \return TRUE if both identifiers refer to the same device.
 */
BOOLEAN EquivalentGraphicsDeviceId(
    _In_ PDV_GPU_ID Id1,
    _In_ PDV_GPU_ID Id2
    )
{
    return PhEqualString(Id1->DevicePath, Id2->DevicePath, TRUE);
}

/**
 * Creates and registers a graphics device entry.
 *
 * \param Id Graphics device identifier.
 * \return Newly created graphics device entry.
 */
PDV_GPU_ENTRY CreateGraphicsDeviceEntry(
    _In_ PDV_GPU_ID Id
    )
{
    PDV_GPU_ENTRY entry;
    ULONG sampleCount;

    entry = PhCreateObjectZero(sizeof(DV_GPU_ENTRY), GraphicsDeviceEntryType);

    CopyGraphicsDeviceId(&entry->Id, Id);
    PhInitializeQueuedLock(&entry->NodeLock);

    sampleCount = PhGetIntegerSetting(SETTING_SAMPLE_COUNT);
    PhInitializeCircularBuffer_FLOAT(&entry->GpuUsageHistory, sampleCount);
    PhInitializeCircularBuffer_ULONG64(&entry->DedicatedHistory, sampleCount);
    PhInitializeCircularBuffer_ULONG64(&entry->SharedHistory, sampleCount);
    PhInitializeCircularBuffer_ULONG64(&entry->CommitHistory, sampleCount);
    PhInitializeCircularBuffer_FLOAT(&entry->PowerHistory, sampleCount);
    PhInitializeCircularBuffer_FLOAT(&entry->TemperatureHistory, sampleCount);
    PhInitializeCircularBuffer_ULONG(&entry->FanHistory, sampleCount);

    PhAcquireQueuedLockExclusive(&GraphicsDevicesListLock);
    PhAddItemList(GraphicsDevicesList, entry);
    PhReleaseQueuedLockExclusive(&GraphicsDevicesListLock);

    return entry;
}

/**
 * Gets the ExtendedTools plugin interface used for GPU data.
 *
 * \return Cached ExtendedTools interface, or NULL if unavailable.
 */
PEXTENDEDTOOLS_INTERFACE GraphicsDeviceGetPluginInterface(
    VOID
    )
{
    static PEXTENDEDTOOLS_INTERFACE pluginInterface = NULL;
    static PH_INITONCE initOnce = PH_INITONCE_INIT;

    if (PhBeginInitOnce(&initOnce))
    {
        PPH_PLUGIN toolStatusPlugin;

        if (toolStatusPlugin = PhFindPlugin(EXTENDEDTOOLS_PLUGIN_NAME))
        {
            pluginInterface = PhGetPluginInformation(toolStatusPlugin)->Interface;

            // A plugin that is loaded need not publish an interface.
            if (pluginInterface && pluginInterface->Version < EXTENDEDTOOLS_INTERFACE_VERSION)
                pluginInterface = NULL;
        }

        PhEndInitOnce(&initOnce);
    }

    return pluginInterface;
}

/**
 * Queries GPU utilization from the ExtendedTools plugin interface.
 *
 * \param AdapterLuid Adapter LUID.
 * \return GPU utilization value.
 */
FLOAT GraphicsDevicePluginInterfaceGetGpuAdapterUtilization(
    _In_ LUID AdapterLuid
    )
{
    if (GraphicsDeviceGetPluginInterface())
    {
        return GraphicsDeviceGetPluginInterface()->GetGpuAdapterUtilization(AdapterLuid);
    }

    return 0.0f;
}

/**
 * Queries dedicated GPU memory usage from the ExtendedTools plugin interface.
 *
 * \param AdapterLuid Adapter LUID.
 * \return Dedicated memory usage.
 */
ULONG64 GraphicsDevicePluginInterfaceGetGpuAdapterDedicated(
    _In_ LUID AdapterLuid
    )
{
    PEXTENDEDTOOLS_INTERFACE pluginInterface = GraphicsDeviceGetPluginInterface();

    if (pluginInterface && pluginInterface->GetGpuAdapterDedicated)
        return pluginInterface->GetGpuAdapterDedicated(AdapterLuid);

    return 0;
}

/**
 * Queries shared GPU memory usage from the ExtendedTools plugin interface.
 *
 * \param AdapterLuid Adapter LUID.
 * \return Shared memory usage.
 */
ULONG64 GraphicsDevicePluginInterfaceGetGpuAdapterShared(
    _In_ LUID AdapterLuid
    )
{
    PEXTENDEDTOOLS_INTERFACE pluginInterface = GraphicsDeviceGetPluginInterface();

    if (pluginInterface && pluginInterface->GetGpuAdapterShared)
        return pluginInterface->GetGpuAdapterShared(AdapterLuid);

    return 0;
}

/**
 * Queries per-engine GPU utilization from the ExtendedTools plugin interface.
 *
 * \param AdapterLuid Adapter LUID.
 * \param EngineId Engine ordinal.
 * \return Engine utilization value.
 */
FLOAT GraphicsDevicePluginInterfaceGetGpuAdapterEngineUtilization(
    _In_ LUID AdapterLuid,
    _In_ ULONG EngineId
    )
{
    if (GraphicsDeviceGetPluginInterface())
    {
        return GraphicsDeviceGetPluginInterface()->GetGpuAdapterEngineUtilization(AdapterLuid, EngineId);
    }

    return 0.0f;
}
