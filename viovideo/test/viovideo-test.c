/*
 * viovideo-test: exercise the viovideo driver against a virtio-video device.
 *
 * Commands:
 *   info                       print the device configuration
 *   caps                       print the capabilities of both queues
 *   check                      check argument validation and event cancellation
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
#include <errno.h>
#include <string.h>
#include <setupapi.h>

#include "..\sys\public.h"
#include "..\sys\viovideo.h"

static HANDLE g_device = INVALID_HANDLE_VALUE;

/* Opens the selected device exposing the viovideo interface */
static HANDLE OpenDevice(const GUID *interfaceGuid, DWORD index)
{
    HDEVINFO devices;
    SP_DEVICE_INTERFACE_DATA interfaceData;
    PSP_DEVICE_INTERFACE_DETAIL_DATA detail;
    DWORD required = 0;
    HANDLE handle = INVALID_HANDLE_VALUE;

    devices = SetupDiGetClassDevs(interfaceGuid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devices == INVALID_HANDLE_VALUE)
    {
        return handle;
    }
    ZeroMemory(&interfaceData, sizeof(interfaceData));
    interfaceData.cbSize = sizeof(interfaceData);
    if (SetupDiEnumDeviceInterfaces(devices, NULL, interfaceGuid, index, &interfaceData) &&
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
    DWORD error = GetLastError();
    SetupDiDestroyDeviceInfoList(devices);
    SetLastError(error);
    return handle;
}

static const char *FormatName(ULONG format)
{
    switch (format)
    {
        case VIRTIO_VIDEO_FORMAT_ARGB8888:
            return "ARGB8888";
        case VIRTIO_VIDEO_FORMAT_BGRA8888:
            return "BGRA8888";
        case VIRTIO_VIDEO_FORMAT_NV12:
            return "NV12";
        case VIRTIO_VIDEO_FORMAT_YUV420:
            return "YUV420";
        case VIRTIO_VIDEO_FORMAT_YVU420:
            return "YVU420";
        case VIRTIO_VIDEO_FORMAT_MPEG2:
            return "MPEG2";
        case VIRTIO_VIDEO_FORMAT_MPEG4:
            return "MPEG4";
        case VIRTIO_VIDEO_FORMAT_H264:
            return "H264";
        case VIRTIO_VIDEO_FORMAT_HEVC:
            return "HEVC";
        case VIRTIO_VIDEO_FORMAT_VP8:
            return "VP8";
        case VIRTIO_VIDEO_FORMAT_VP9:
            return "VP9";
        case VIRTIO_VIDEO_FORMAT_FWHT:
            return "FWHT";
        default:
            return "?";
    }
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

static int CmdCaps(void)
{
    static BYTE buffer[8192];
    ULONG queueType;
    ULONG i, j;

    for (queueType = VIRTIO_VIDEO_QUEUE_TYPE_INPUT; queueType <= VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT; queueType++)
    {
        const struct virtio_video_query_capability_resp *resp = (const struct virtio_video_query_capability_resp *)
                                                                                                            buffer;
        PUCHAR p = buffer + sizeof(*resp);
        DWORD len = 0;

        if (!Ioctl(IOCTL_VIOVIDEO_QUERY_CAPABILITY, &queueType, sizeof(queueType), buffer, sizeof(buffer), &len))
        {
            return 1;
        }
        if (len < sizeof(*resp) || len > sizeof(buffer))
        {
            return 1;
        }
        printf("%s queue: %u format descriptors (%lu bytes)\n",
               queueType == VIRTIO_VIDEO_QUEUE_TYPE_INPUT ? "INPUT" : "OUTPUT",
               resp->num_descs,
               len);
        for (i = 0; i < resp->num_descs; i++)
        {
            const struct virtio_video_format_desc *desc = (const struct virtio_video_format_desc *)p;
            PUCHAR q;
            if ((size_t)(buffer + len - p) < sizeof(*desc))
            {
                return 1;
            }
            q = p + sizeof(*desc);
            printf("  [%u] %s (0x%x) mask 0x%llx planes_layout 0x%x align %u frames %u\n",
                   i,
                   FormatName(desc->format),
                   desc->format,
                   (unsigned long long)desc->mask,
                   desc->planes_layout,
                   desc->plane_align,
                   desc->num_frames);
            for (j = 0; j < desc->num_frames; j++)
            {
                const struct virtio_video_format_frame *frame = (const struct virtio_video_format_frame *)q;
                if ((size_t)(buffer + len - q) < sizeof(*frame) ||
                    frame->num_rates > ((size_t)(buffer + len - q) -
                                        sizeof(*frame)) / sizeof(struct virtio_video_format_range))
                {
                    return 1;
                }
                printf("      frame[%u] width %u..%u/%u height %u..%u/%u rates %u\n",
                       j,
                       frame->width.min,
                       frame->width.max,
                       frame->width.step,
                       frame->height.min,
                       frame->height.max,
                       frame->height.step,
                       frame->num_rates);
                q += sizeof(*frame) + frame->num_rates * sizeof(struct virtio_video_format_range);
            }
            p = q;
        }
    }
    return 0;
}

static int CmdCheck(void)
{
    VIOVIDEO_DEVICE_INFO info;
    VIOVIDEO_STREAM_INPUT missing = {0};
    VIOVIDEO_RESOURCE_CREATE_INPUT resource = {0};
    UINT32 id;
    unsigned int i;

    if (Ioctl(IOCTL_VIOVIDEO_GET_INFO, NULL, 0, &info, sizeof(info) - 1, NULL) ||
        GetLastError() != ERROR_INSUFFICIENT_BUFFER)
    {
        fprintf(stderr, "short output buffer not rejected as expected\n");
        return 1;
    }
    if (Ioctl(IOCTL_VIOVIDEO_STREAM_DESTROY, &missing, sizeof(missing), NULL, 0, NULL) ||
        GetLastError() != ERROR_INVALID_HANDLE)
    {
        fprintf(stderr, "invalid stream ID not rejected as expected\n");
        return 1;
    }
    resource.queue_type = VIRTIO_VIDEO_QUEUE_TYPE_INPUT;
    resource.num_planes = 1;
    if (Ioctl(IOCTL_VIOVIDEO_RESOURCE_CREATE, &resource, sizeof(resource), &id, sizeof(id), NULL) ||
        GetLastError() != ERROR_INVALID_PARAMETER)
    {
        fprintf(stderr, "zero-length resource not rejected as expected\n");
        return 1;
    }

    /* No stream is active. Cancel each event request and verify its final
     * completion before reusing the stack buffers or the file object. */
    for (i = 0; i < 1000; i++)
    {
        struct virtio_video_event event;
        OVERLAPPED ov = {0};
        DWORD bytes;
        BOOL ok;

        ov.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
        if (ov.hEvent == NULL)
        {
            return 1;
        }
        ok = DeviceIoControl(g_device, IOCTL_VIOVIDEO_GET_EVENT, NULL, 0, &event, sizeof(event), &bytes, &ov);
        if (ok || GetLastError() != ERROR_IO_PENDING)
        {
            CloseHandle(ov.hEvent);
            return 1;
        }
        CancelIoEx(g_device, &ov);
        ok = GetOverlappedResult(g_device, &ov, &bytes, TRUE);
        if (ok || GetLastError() != ERROR_OPERATION_ABORTED)
        {
            CloseHandle(ov.hEvent);
            return 1;
        }
        CloseHandle(ov.hEvent);
    }
    printf("argument checks and %u cancellations passed\n", i);
    return CmdInfo();
}

static void Usage(void)
{
    fprintf(stderr, "usage: viovideo-test [--encoder] [--device N] [info | caps | check]\n");
}

int main(int argc, char **argv)
{
    int result = 0;
    BOOL encoder = argc > 1 && strcmp(argv[1], "--encoder") == 0;
    int index = encoder ? 2 : 1;
    const char *cmd;
    DWORD deviceIndex = 0;
    if (argc > index + 1 && !strcmp(argv[index], "--device"))
    {
        char *end;
        const char *arg = argv[index + 1];
        errno = 0;
        deviceIndex = strtoul(arg, &end, 10);
        if (*arg < '0' || *arg > '9' || *end || errno == ERANGE)
        {
            Usage();
            return 1;
        }
        index += 2;
    }
    cmd = argc > index ? argv[index] : "info";

    /* Keep the progress visible even if the tool dies */
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    g_device = OpenDevice(encoder ? &GUID_DEVINTERFACE_VIOVIDEO_ENCODER : &GUID_DEVINTERFACE_VIOVIDEO, deviceIndex);
    if (g_device == INVALID_HANDLE_VALUE)
    {
        fprintf(stderr, "cannot open the viovideo device: %lu\n", GetLastError());
        return 1;
    }

    if (strcmp(cmd, "info") == 0)
    {
        result = CmdInfo();
    }
    else if (strcmp(cmd, "caps") == 0)
    {
        result = CmdCaps();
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
