/*
 * viovideo-test: exercise the viovideo driver against a virtio-video device.
 *
 * Commands:
 *   info                       print the device configuration
 *   check                      check argument validation
 *
 * Copyright (c) 2026 Alibaba Cloud Computing Ltd.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met :
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and / or other materials provided with the distribution.
 * 3. Neither the names of the copyright holders nor the names of their contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setupapi.h>

#include "..\sys\public.h"
#include "..\sys\viovideo.h"

static HANDLE g_device = INVALID_HANDLE_VALUE;

/* Opens the first device exposing the viovideo interface */
static HANDLE OpenDevice(void)
{
    HDEVINFO devices;
    SP_DEVICE_INTERFACE_DATA interfaceData;
    PSP_DEVICE_INTERFACE_DETAIL_DATA detail;
    DWORD required = 0;
    HANDLE handle = INVALID_HANDLE_VALUE;

    devices = SetupDiGetClassDevs(&GUID_DEVINTERFACE_VIOVIDEO, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devices == INVALID_HANDLE_VALUE)
    {
        return handle;
    }
    ZeroMemory(&interfaceData, sizeof(interfaceData));
    interfaceData.cbSize = sizeof(interfaceData);
    if (SetupDiEnumDeviceInterfaces(devices, NULL, &GUID_DEVINTERFACE_VIOVIDEO, 0, &interfaceData) &&
        !SetupDiGetDeviceInterfaceDetail(devices, &interfaceData, NULL, 0, &required, NULL) &&
        GetLastError() == ERROR_INSUFFICIENT_BUFFER && required >= sizeof(*detail))
    {
        detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA)malloc(required);
        if (detail != NULL)
        {
            detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA);
            if (SetupDiGetDeviceInterfaceDetail(devices, &interfaceData, detail, required, NULL, NULL))
            {
                handle = CreateFile(detail->DevicePath,
                                    GENERIC_READ | GENERIC_WRITE,
                                    0,
                                    NULL,
                                    OPEN_EXISTING,
                                    FILE_FLAG_OVERLAPPED,
                                    NULL);
            }
            free(detail);
        }
    }
    SetupDiDestroyDeviceInfoList(devices);
    return handle;
}

static BOOL IoctlWait(ULONG code,
                      const void *input,
                      DWORD inputLength,
                      void *output,
                      DWORD outputLength,
                      DWORD *returned,
                      DWORD timeoutMs)
{
    DWORD bytes = 0;
    OVERLAPPED overlapped;

    /* Every request waits for its own completion, concurrent requests do not block each other */
    ZeroMemory(&overlapped, sizeof(overlapped));
    overlapped.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (overlapped.hEvent == NULL)
    {
        return FALSE;
    }
    if (!DeviceIoControl(g_device, code, (LPVOID)input, inputLength, output, outputLength, &bytes, &overlapped))
    {
        if (GetLastError() != ERROR_IO_PENDING)
        {
            goto Failed;
        }
        if (WaitForSingleObject(overlapped.hEvent, timeoutMs) != WAIT_OBJECT_0)
        {
            /* Timed out, the driver completes the cancelled request */
            CancelIoEx(g_device, &overlapped);
            GetOverlappedResult(g_device, &overlapped, &bytes, TRUE);
            SetLastError(WAIT_TIMEOUT);
            goto Failed;
        }
        if (!GetOverlappedResult(g_device, &overlapped, &bytes, FALSE))
        {
            goto Failed;
        }
    }
    CloseHandle(overlapped.hEvent);
    if (returned != NULL)
    {
        *returned = bytes;
    }
    return TRUE;

Failed:
    {
        DWORD err = GetLastError();
        CloseHandle(overlapped.hEvent);
        SetLastError(err);
    }
    return FALSE;
}

static BOOL Ioctl(ULONG code, const void *input, DWORD inputLength, void *output, DWORD outputLength, DWORD *returned)
{
    return IoctlWait(code, input, inputLength, output, outputLength, returned, INFINITE);
}

static int CmdInfo(void)
{
    VIOVIDEO_DEVICE_INFO info;
    if (!Ioctl(IOCTL_VIOVIDEO_GET_INFO, NULL, 0, &info, sizeof(info), NULL))
    {
        return 1;
    }
    printf("version           : %u\n", info.version);
    printf("max_caps_length   : %u\n", info.max_caps_length);
    printf("max_resp_length   : %u\n", info.max_resp_length);
    printf("device_name       : %.32s\n", info.device_name);
    return 0;
}

static int CmdCheck(void)
{
    VIOVIDEO_DEVICE_INFO info;

    if (Ioctl(IOCTL_VIOVIDEO_GET_INFO, NULL, 0, &info, sizeof(info) - 1, NULL) ||
        GetLastError() != ERROR_INSUFFICIENT_BUFFER)
    {
        fprintf(stderr, "short output buffer not rejected as expected\n");
        return 1;
    }
    return CmdInfo();
}

static void Usage(void)
{
    fprintf(stderr, "usage: viovideo-test [info | check]\n");
}

int main(int argc, char **argv)
{
    int result = 0;
    const char *cmd = argc > 1 ? argv[1] : "info";

    /* Keep the progress visible even if the tool dies */
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    g_device = OpenDevice();
    if (g_device == INVALID_HANDLE_VALUE)
    {
        fprintf(stderr, "cannot open the viovideo device: %lu\n", GetLastError());
        return 1;
    }

    if (strcmp(cmd, "info") == 0)
    {
        result = CmdInfo();
    }
    else if (strcmp(cmd, "check") == 0)
    {
        result = CmdCheck();
    }
    else
    {
        Usage();
        result = 1;
    }

    CloseHandle(g_device);
    return result;
}
