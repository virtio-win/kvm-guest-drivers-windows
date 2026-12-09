/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026 Alibaba Cloud Computing Ltd. */
#include <windows.h>
#include <setupapi.h>
#include <initguid.h>
#include "fwcfg_api.h"

static BOOL MakeName(FWCFG_NAME_REQUEST *request, const char *name)
{
    size_t length;
    if (name == NULL || (length = strnlen_s(name, FWCFG_NAME_LENGTH)) == 0 || length == FWCFG_NAME_LENGTH)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    ZeroMemory(request, sizeof(*request));
    memcpy(request->Name, name, length);
    return TRUE;
}

HANDLE WINAPI FwCfgOpen(DWORD deviceIndex)
{
    HDEVINFO devices;
    SP_DEVICE_INTERFACE_DATA interfaceData = {sizeof(interfaceData)};
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail = NULL;
    DWORD size = 0, error;
    HANDLE handle = INVALID_HANDLE_VALUE;

    devices = SetupDiGetClassDevsW(&GUID_DEVINTERFACE_FWCFG, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devices == INVALID_HANDLE_VALUE)
    {
        return INVALID_HANDLE_VALUE;
    }
    if (!SetupDiEnumDeviceInterfaces(devices, NULL, &GUID_DEVINTERFACE_FWCFG, deviceIndex, &interfaceData))
    {
        goto done;
    }
    if (SetupDiGetDeviceInterfaceDetailW(devices, &interfaceData, NULL, 0, &size, NULL) ||
        GetLastError() != ERROR_INSUFFICIENT_BUFFER)
    {
        goto done;
    }
    detail = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, size);
    if (detail == NULL)
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        goto done;
    }
    detail->cbSize = sizeof(*detail);
    if (SetupDiGetDeviceInterfaceDetailW(devices, &interfaceData, detail, size, NULL, NULL))
    {
        handle = CreateFileW(detail->DevicePath,
                             GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE,
                             NULL,
                             OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL,
                             NULL);
    }
done:
    error = handle == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    if (detail != NULL)
    {
        HeapFree(GetProcessHeap(), 0, detail);
    }
    SetupDiDestroyDeviceInfoList(devices);
    SetLastError(error);
    return handle;
}

BOOL WINAPI FwCfgClose(HANDLE device)
{
    return CloseHandle(device);
}

static BOOL GetInfo(HANDLE device, DWORD code, void *request, DWORD size, FWCFG_ENTRY_INFO *info)
{
    DWORD returned = 0;
    if (info == NULL)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    ZeroMemory(info, sizeof(*info));
    if (!DeviceIoControl(device, code, request, size, info, sizeof(*info), &returned, NULL))
    {
        return FALSE;
    }
    if (returned != sizeof(*info) || memchr(info->Name, 0, sizeof(info->Name)) == NULL)
    {
        SetLastError(ERROR_INVALID_DATA);
        return FALSE;
    }
    return TRUE;
}

BOOL WINAPI FwCfgEnumerate(HANDLE device, DWORD index, FWCFG_ENTRY_INFO *info)
{
    return GetInfo(device, IOCTL_FWCFG_ENUM_ENTRY, &index, sizeof(index), info);
}

BOOL WINAPI FwCfgQuery(HANDLE device, const char *name, FWCFG_ENTRY_INFO *info)
{
    FWCFG_NAME_REQUEST request;
    return MakeName(&request, name) && GetInfo(device, IOCTL_FWCFG_QUERY_ENTRY, &request, sizeof(request), info);
}

BOOL WINAPI FwCfgRead(HANDLE device, const char *name, DWORD offset, void *buffer, DWORD length, DWORD *bytesRead)
{
    FWCFG_IO_REQUEST request;
    if (bytesRead != NULL)
    {
        *bytesRead = 0;
    }
    if (bytesRead == NULL || (length != 0 && buffer == NULL) || length > FWCFG_MAX_TRANSFER)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!MakeName(&request.Entry, name))
    {
        return FALSE;
    }
    request.Offset = offset;
    request.Length = length;
    return DeviceIoControl(device, IOCTL_FWCFG_READ_ENTRY, &request, sizeof(request), buffer, length, bytesRead, NULL);
}

BOOL WINAPI FwCfgWrite(HANDLE device, const char *name, DWORD offset, const void *buffer, DWORD length)
{
    FWCFG_IO_REQUEST header;
    FWCFG_IO_REQUEST *request;
    DWORD returned = 0, error;
    BOOL ok;
    if ((length != 0 && buffer == NULL) || length > FWCFG_MAX_TRANSFER)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!MakeName(&header.Entry, name))
    {
        return FALSE;
    }
    header.Offset = offset;
    header.Length = length;
    request = HeapAlloc(GetProcessHeap(), 0, sizeof(header) + length);
    if (request == NULL)
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    memcpy(request, &header, sizeof(header));
    if (length != 0)
    {
        memcpy(request + 1, buffer, length);
    }
    ok = DeviceIoControl(device, IOCTL_FWCFG_WRITE_ENTRY, request, sizeof(header) + length, NULL, 0, &returned, NULL);
    error = GetLastError();
    HeapFree(GetProcessHeap(), 0, request);
    SetLastError(error);
    return ok;
}
