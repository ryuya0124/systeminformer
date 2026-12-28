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
#include "ndiswlan.h"

/**
 * Deletes a network adapter entry and releases its resources.
 *
 * \param Object Network adapter entry object.
 * \param Flags Object deletion flags.
 */
_Function_class_(PH_TYPE_DELETE_PROCEDURE)
VOID NetworkEntryDeleteProcedure(
    _In_ PVOID Object,
    _In_ ULONG Flags
    )
{
    PDV_NETADAPTER_ENTRY entry = Object;

    PhAcquireQueuedLockExclusive(&NetworkDevicesListLock);
    PhRemoveItemList(NetworkDevicesList, PhFindItemList(NetworkDevicesList, entry));
    PhReleaseQueuedLockExclusive(&NetworkDevicesListLock);

    DeleteNetAdapterId(&entry->AdapterId);
    PhClearReference(&entry->AdapterName);
    PhClearReference(&entry->AdapterAlias);

    PhDeleteCircularBuffer_ULONG64(&entry->InboundBuffer);
    PhDeleteCircularBuffer_ULONG64(&entry->OutboundBuffer);
}

/**
 * Initializes the network adapter device list and object type.
 */
VOID NetworkDevicesInitialize(
    VOID
    )
{
    NetworkDevicesList = PhCreateList(1);
    NetworkDeviceEntryType = PhCreateObjectType(L"NetworkDeviceEntry", 0, NetworkEntryDeleteProcedure);
}

/**
 * Refreshes all tracked network adapters and samples traffic counters.
 *
 * \param RunCount Current provider update count.
 */
VOID NetworkDevicesUpdate(
    _In_ ULONG RunCount
    )
{
    PhAcquireQueuedLockShared(&NetworkDevicesListLock);

    for (ULONG i = 0; i < NetworkDevicesList->Count; i++)
    {
        HANDLE deviceHandle = NULL;
        PDV_NETADAPTER_ENTRY entry;
        ULONG64 networkInOctets = 0;
        ULONG64 networkOutOctets = 0;

        entry = PhReferenceObjectUnsafe(NetworkDevicesList->Items[i]);

        if (!entry)
            continue;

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
                    // Check the network adapter supports the OIDs we're going to be using.
                    if (NetworkAdapterQuerySupported(deviceHandle))
                    {
                        entry->DeviceSupported = TRUE;
                    }

                    entry->CheckedDeviceSupport = TRUE;
                }

                if (!entry->DeviceSupported)
                {
                    // Device is faulty. Close the handle so we can fallback to GetIfEntry.
                    NtClose(deviceHandle);
                    deviceHandle = NULL;
                }
            }
        }

        if (deviceHandle)
        {
            NDIS_STATISTICS_INFO interfaceStats;
            NDIS_LINK_STATE interfaceState;

            if (NT_SUCCESS(NetworkAdapterQueryStatistics(deviceHandle, &interfaceStats)))
            {
                if (FlagOn(interfaceStats.SupportedStatistics, NDIS_STATISTICS_FLAGS_VALID_BYTES_RCV))
                    networkInOctets = interfaceStats.ifHCInOctets;
                else
                    networkInOctets = NetworkAdapterQueryValue(deviceHandle, OID_GEN_BYTES_RCV);

                if (FlagOn(interfaceStats.SupportedStatistics, NDIS_STATISTICS_FLAGS_VALID_BYTES_XMIT))
                    networkOutOctets = interfaceStats.ifHCOutOctets;
                else
                    networkOutOctets = NetworkAdapterQueryValue(deviceHandle, OID_GEN_BYTES_XMIT);
            }
            else
            {
                networkInOctets = NetworkAdapterQueryValue(deviceHandle, OID_GEN_BYTES_RCV);
                networkOutOctets = NetworkAdapterQueryValue(deviceHandle, OID_GEN_BYTES_XMIT);
            }

            if (NT_SUCCESS(NetworkAdapterQueryLinkState(deviceHandle, &interfaceState)))
            {
                entry->DevicePresent = interfaceState.MediaConnectState == MediaConnectStateConnected;
            }
            else
            {
                entry->DevicePresent = FALSE;
            }

            NtClose(deviceHandle);
        }
        else
        {
            MIB_IF_ROW2 interfaceRow;

            if (NetworkAdapterQueryInterfaceRow(&entry->AdapterId, MibIfEntryNormal, &interfaceRow))
            {
                networkInOctets = interfaceRow.InOctets;
                networkOutOctets = interfaceRow.OutOctets;

                // HACK: Pull the Adapter name from the current query. (dmex)
                if (!entry->AdapterName && PhCountStringZ(interfaceRow.Description) > 0)
                    entry->AdapterName = PhCreateString(interfaceRow.Description);

                // HACK: Hide the device when it's not operational. (dmex)
                if (interfaceRow.OperStatus == IfOperStatusUp)
                    entry->DevicePresent = TRUE;
                else
                    entry->DevicePresent = FALSE;
            }
            else
            {
                entry->DevicePresent = FALSE;
            }
        }

        if (!entry->DevicePresent)
        {
            entry->NetworkReceiveRaw = 0;
            entry->NetworkSendRaw = 0;
            PhInitializeDelta(&entry->NetworkSendDelta);
            PhInitializeDelta(&entry->NetworkReceiveDelta);
            // Re-arm the first sample, otherwise the counters of the device we reconnect to are
            // reported as a single tick's delta. (dmex)
            entry->HaveFirstSample = FALSE;
        }
        else
        {
            //if (entry->NetworkReceiveRaw < networkInOctets)
            entry->NetworkReceiveRaw = networkInOctets;
            //if (entry->NetworkSendRaw < networkOutOctets)
            entry->NetworkSendRaw = networkOutOctets;

            // Clamped: the adapter counters restart when the device is reset. (dmex)
            PhUpdateDeltaClamped(&entry->NetworkSendDelta, entry->NetworkSendRaw);
            PhUpdateDeltaClamped(&entry->NetworkReceiveDelta, entry->NetworkReceiveRaw);
        }

        // Note: the DevicePresent check keeps the first sample armed across the ticks where the
        // device is missing, so the counters of the device we reconnect to are not reported as a
        // single tick's delta. (dmex)

        if (entry->DevicePresent && !entry->HaveFirstSample)
        {
            entry->NetworkSendDelta.Delta = 0;
            entry->NetworkReceiveDelta.Delta = 0;
            entry->HaveFirstSample = TRUE;
        }

        if (RunCount != 0 && NetRateIntervalMs != 0)
        {
            entry->CurrentNetworkSend = entry->NetworkSendDelta.Delta;
            entry->CurrentNetworkReceive = entry->NetworkReceiveDelta.Delta;

            entry->CurrentNetworkSend *= 1000;
            entry->CurrentNetworkSend /= NetRateIntervalMs;
            entry->CurrentNetworkReceive *= 1000;
            entry->CurrentNetworkReceive /= NetRateIntervalMs;

            PhAddItemCircularBuffer_ULONG64(&entry->OutboundBuffer, entry->CurrentNetworkSend);
            PhAddItemCircularBuffer_ULONG64(&entry->InboundBuffer, entry->CurrentNetworkReceive);
        }

        PhDereferenceObjectDeferDelete(entry);
    }

    PhReleaseQueuedLockShared(&NetworkDevicesListLock);
}

/**
 * Updates cached display information for a network adapter entry.
 *
 * \param DeviceHandle Optional adapter device handle.
 * \param AdapterEntry Target network adapter entry.
 */
VOID NetworkDeviceUpdateDeviceInfo(
    _In_opt_ HANDLE DeviceHandle,
    _In_ PDV_NETADAPTER_ENTRY AdapterEntry
    )
{
    if (PhIsNullOrEmptyString(AdapterEntry->AdapterAlias))
    {
        PhMoveReference(&AdapterEntry->AdapterAlias, NetworkAdapterGetInterfaceAliasFromLuid(&AdapterEntry->AdapterId));
    }

    if (PhIsNullOrEmptyString(AdapterEntry->AdapterName))
    {
        HANDLE deviceHandle = NULL;

        if (DeviceHandle)
        {
            deviceHandle = DeviceHandle;
        }
        else
        {
            if (NetAdapterEnableNdis)
            {
                if (NT_SUCCESS(PhCreateFile(
                    &deviceHandle,
                    &AdapterEntry->AdapterId.InterfacePath->sr,
                    FILE_GENERIC_READ,
                    FILE_ATTRIBUTE_NORMAL,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    FILE_OPEN,
                    FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT
                    )))
                {
                    if (!AdapterEntry->CheckedDeviceSupport)
                    {
                        // Check the network adapter supports the OIDs we're going to be using.
                        if (NetworkAdapterQuerySupported(deviceHandle))
                        {
                            AdapterEntry->DeviceSupported = TRUE;
                        }

                        AdapterEntry->CheckedDeviceSupport = TRUE;
                    }

                    if (!AdapterEntry->DeviceSupported)
                    {
                        // Device is faulty. Close the handle so we can fallback to GetIfEntry.
                        NtClose(deviceHandle);
                        deviceHandle = NULL;
                    }
                }
            }
        }

        if (deviceHandle)
        {
            if (PhIsNullOrEmptyString(AdapterEntry->AdapterName))
            {
                PhMoveReference(&AdapterEntry->AdapterName, NetworkAdapterQueryName(deviceHandle));
            }

            if (PhIsNullOrEmptyString(AdapterEntry->AdapterName))
            {
                PhMoveReference(&AdapterEntry->AdapterName, NetworkAdapterQueryNameFromInterfaceGuid(&AdapterEntry->AdapterId.InterfaceGuid));
            }

            if (!DeviceHandle && deviceHandle)
            {
                NtClose(deviceHandle);
            }
        }
        else
        {
            MIB_IF_ROW2 interfaceRow;

            if (PhIsNullOrEmptyString(AdapterEntry->AdapterName))
            {
                PhMoveReference(&AdapterEntry->AdapterName, NetworkAdapterQueryNameFromInterfaceGuid(&AdapterEntry->AdapterId.InterfaceGuid));
            }

            if (PhIsNullOrEmptyString(AdapterEntry->AdapterName))
            {
                if (NetworkAdapterQueryInterfaceRow(&AdapterEntry->AdapterId, MibIfEntryNormalWithoutStatistics, &interfaceRow))
                {
                    if (PhIsNullOrEmptyString(AdapterEntry->AdapterName) && PhCountStringZ(interfaceRow.Description) > 0)
                    {
                        PhMoveReference(&AdapterEntry->AdapterName, PhCreateString(interfaceRow.Description));
                    }
                }
            }
        }
    }
}

/**
 * Initializes a network adapter identifier.
 *
 * \param Id Destination identifier.
 * \param InterfaceIndex Interface index.
 * \param InterfaceLuid Interface LUID.
 * \param InterfaceGuidString Interface GUID string.
 */
VOID InitializeNetAdapterId(
    _Out_ PDV_NETADAPTER_ID Id,
    _In_ NET_IFINDEX InterfaceIndex,
    _In_ IF_LUID InterfaceLuid,
    _In_ PPH_STRING InterfaceGuidString
    )
{
    Id->InterfaceIndex = InterfaceIndex;
    Id->InterfaceLuid = InterfaceLuid;
    PhSetReference(&Id->InterfaceGuidString, InterfaceGuidString);
    Id->InterfacePath = PhConcatStringRef2(&PhNtDevicePathPrefix, &InterfaceGuidString->sr); // PhNtDosDevicesPrefix

    if (NT_SUCCESS(PhStringToGuid(&InterfaceGuidString->sr, &Id->InterfaceGuid)))
    {
        NOTHING;
    }
}

/**
 * Copies a network adapter identifier.
 *
 * \param Destination Destination identifier.
 * \param Source Source identifier.
 */
VOID CopyNetAdapterId(
    _Out_ PDV_NETADAPTER_ID Destination,
    _In_ PDV_NETADAPTER_ID Source
    )
{
    InitializeNetAdapterId(
        Destination,
        Source->InterfaceIndex,
        Source->InterfaceLuid,
        Source->InterfaceGuidString
        );
}

/**
 * Releases references held by a network adapter identifier.
 *
 * \param Id Identifier to release.
 */
VOID DeleteNetAdapterId(
    _Inout_ PDV_NETADAPTER_ID Id
    )
{
    PhClearReference(&Id->InterfaceGuidString);
    PhClearReference(&Id->InterfacePath);
}

/**
 * Compares two network adapter identifiers.
 *
 * \param Id1 First identifier.
 * \param Id2 Second identifier.
 * \return TRUE if both identifiers refer to the same adapter.
 */
BOOLEAN EquivalentNetAdapterId(
    _In_ PDV_NETADAPTER_ID Id1,
    _In_ PDV_NETADAPTER_ID Id2
    )
{
    if (Id1->InterfaceLuid.Value == Id2->InterfaceLuid.Value)
        return TRUE;

    return FALSE;
}

/**
 * Creates and registers a network adapter entry.
 *
 * \param Id Network adapter identifier.
 * \return Newly created network adapter entry.
 */
PDV_NETADAPTER_ENTRY CreateNetAdapterEntry(
    _In_ PDV_NETADAPTER_ID Id
    )
{
    PDV_NETADAPTER_ENTRY entry;
    ULONG sampleCount;

    entry = PhCreateObjectZero(sizeof(DV_NETADAPTER_ENTRY), NetworkDeviceEntryType);
    CopyNetAdapterId(&entry->AdapterId, Id);

    sampleCount = PhGetIntegerSetting(SETTING_SAMPLE_COUNT);
    PhInitializeCircularBuffer_ULONG64(&entry->InboundBuffer, sampleCount);
    PhInitializeCircularBuffer_ULONG64(&entry->OutboundBuffer, sampleCount);

    PhAcquireQueuedLockExclusive(&NetworkDevicesListLock);
    PhAddItemList(NetworkDevicesList, entry);
    PhReleaseQueuedLockExclusive(&NetworkDevicesListLock);

    return entry;
}

static PPH_STRING NetworkAdapterQuerySsid(
    _In_ const GUID* InterfaceGuid
    )
{
    PVOID module = PhLoadLibrary(L"wlanapi.dll");
    PPH_STRING ssid = NULL;

    if (module)
    {
        typeof(&WlanOpenHandle) openHandle = PhGetProcedureAddressT(module, WlanOpenHandle);
        typeof(&WlanQueryInterface) queryInterface = PhGetProcedureAddressT(module, WlanQueryInterface);
        typeof(&WlanFreeMemory) freeMemory = PhGetProcedureAddressT(module, WlanFreeMemory);
        typeof(&WlanCloseHandle) closeHandle = PhGetProcedureAddressT(module, WlanCloseHandle);
        HANDLE client = NULL;
        ULONG version;

        if (openHandle && queryInterface && freeMemory && closeHandle &&
            openHandle(WLAN_API_VERSION_2_0, NULL, &version, &client) == ERROR_SUCCESS && client)
        {
            PVOID data = NULL;
            ULONG length = 0;

            if (queryInterface(client, InterfaceGuid, wlan_intf_opcode_current_connection, NULL,
                &length, &data, NULL) == ERROR_SUCCESS && data && length >= sizeof(WLAN_CONNECTION_ATTRIBUTES))
            {
                PWLAN_CONNECTION_ATTRIBUTES attributes = data;
                PDOT11_SSID value = &attributes->AssociationAttributes.Ssid;

                // SSID は終端文字を含まない最大 32 バイトのデータ。
                if (attributes->State == wlan_interface_state_connected &&
                    value->SIDLength && value->SIDLength <= sizeof(value->SSID))
                {
                    if (!memchr(value->SSID, 0, value->SIDLength))
                        ssid = PhConvertUtf8ToUtf16Ex((PCCH)value->SSID, value->SIDLength);

                    if (!ssid)
                        ssid = PhBufferToHexString(value->SSID, value->SIDLength);
                }
            }

            if (data)
                freeMemory(data);
            closeHandle(client, NULL);
        }

        PhFreeLibrary(module);
    }

    return ssid;
}

static PPH_STRING NetworkAdapterQueryConnectionType(
    _In_ PDV_NETADAPTER_ID Id,
    _In_ NDIS_MEDIA_CONNECT_STATE MediaState
    )
{
    switch (Id->InterfaceLuid.Info.IfType)
    {
    case IF_TYPE_IEEE80211:
        if (MediaState == MediaConnectStateConnected)
        {
            PPH_STRING ssid = NetworkAdapterQuerySsid(&Id->InterfaceGuid);

            if (!PhIsNullOrEmptyString(ssid))
            {
                PPH_STRING type = PhFormatString(L"Wi-Fi (%s)", ssid->Buffer);
                PhDereferenceObject(ssid);
                return type;
            }

            PhClearReference(&ssid);
        }
        return PhCreateString(L"Wi-Fi");
    case IF_TYPE_ETHERNET_CSMACD:
        return PhCreateString(L"Ethernet");
    case IF_TYPE_WWANPP:
    case IF_TYPE_WWANPP2:
        return PhCreateString(L"Cellular");
    case IF_TYPE_PPP:
        return PhCreateString(L"PPP");
    case IF_TYPE_SOFTWARE_LOOPBACK:
        return PhCreateString(L"Loopback");
    case IF_TYPE_TUNNEL:
        return PhCreateString(L"Tunnel");
    default:
        return PhCreateString(L"N/A");
    }
}

static VOID NetworkAdapterSelectAddresses(
    _In_ PIP_ADAPTER_ADDRESSES Addresses,
    _In_ ULONG64 InterfaceLuid,
    _Inout_ PDV_NETADAPTER_CONNECTION Connection
    )
{
    PSOCKADDR_IN ipv4 = NULL;
    PSOCKADDR_IN6 ipv6 = NULL;
    ULONG ipv6Priority = 0;

    for (PIP_ADAPTER_ADDRESSES adapter = Addresses; adapter; adapter = adapter->Next)
    {
        if (adapter->Luid.Value != InterfaceLuid)
            continue;

        for (PIP_ADAPTER_UNICAST_ADDRESS item = adapter->FirstUnicastAddress; item; item = item->Next)
        {
            PSOCKADDR address = item->Address.lpSockaddr;
            INT length = item->Address.iSockaddrLength;

            if (!address || length < (INT)sizeof(address->sa_family) ||
                item->DadState == IpDadStateInvalid || item->DadState == IpDadStateDuplicate)
                continue;

            if (!ipv4 && address->sa_family == AF_INET && length >= (INT)sizeof(SOCKADDR_IN))
            {
                PSOCKADDR_IN candidate = (PSOCKADDR_IN)address;

                if (candidate->sin_addr.s_addr != INADDR_ANY)
                    ipv4 = candidate;
            }
            else if (address->sa_family == AF_INET6 && length >= (INT)sizeof(SOCKADDR_IN6))
            {
                PSOCKADDR_IN6 candidate = (PSOCKADDR_IN6)address;
                ULONG priority;

                if (IN6_IS_ADDR_UNSPECIFIED(&candidate->sin6_addr) || IN6_IS_ADDR_MULTICAST(&candidate->sin6_addr))
                    continue;

                // グローバルユニキャスト、リンクローカル、その他の順で先頭のアドレスを使う。
                if ((candidate->sin6_addr.s6_addr[0] & 0xe0) == 0x20)
                    priority = 3;
                else if (IN6_IS_ADDR_LINKLOCAL(&candidate->sin6_addr))
                    priority = 2;
                else
                    priority = 1;

                if (priority > ipv6Priority)
                {
                    ipv6 = candidate;
                    ipv6Priority = priority;
                }
            }
        }
    }

    if (ipv4)
    {
        ULONG length = RTL_NUMBER_OF(Connection->Ipv4Address);

        if (!NT_SUCCESS(PhIpv4AddressToString(&ipv4->sin_addr, 0, Connection->Ipv4Address, &length)))
            Connection->Ipv4Address[0] = UNICODE_NULL;
    }

    if (ipv6)
    {
        ULONG length = RTL_NUMBER_OF(Connection->Ipv6Address);

        if (!NT_SUCCESS(PhIpv6AddressToString(&ipv6->sin6_addr, ipv6->sin6_scope_id, 0, Connection->Ipv6Address, &length)))
            Connection->Ipv6Address[0] = UNICODE_NULL;
    }
}

VOID NetworkAdapterQueryConnection(
    _In_ PDV_NETADAPTER_ID Id,
    _In_ NDIS_MEDIA_CONNECT_STATE MediaState,
    _Out_ PDV_NETADAPTER_CONNECTION Connection
    )
{
    PIP_ADAPTER_ADDRESSES addresses;

    memset(Connection, 0, sizeof(*Connection));
    Connection->Type = NetworkAdapterQueryConnectionType(Id, MediaState);

    addresses = NetworkAdapterGetAddresses(
        AF_UNSPEC,
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_FRIENDLY_NAME
        );

    if (addresses)
    {
        NetworkAdapterSelectAddresses(addresses, Id->InterfaceLuid.Value, Connection);
        PhFree(addresses);
    }
}
