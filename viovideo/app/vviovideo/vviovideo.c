/*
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

/* The library negotiates formats, manages mapped slots and waits for
 * individual overlapped requests on the calling thread. */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setupapi.h>

#include "vviovideo.h"
#include "..\..\sys\public.h"
#include "..\..\sys\viovideo.h"

#define VV_INPUT_COUNT    4
#define VV_OUTPUT_COUNT   2

#define VV_MAX_PLANE_SIZE (128u * 1024u * 1024u)
#define VV_INPUT_TIMEOUT  15000

struct VV_DEVICE
{
    HANDLE handle;
    BOOL encoder;
    BOOL needs_reopen;
    unsigned int buffer_limit;
};

/* A slot owns one mapping and one overlapped request for its lifetime.
 * Serialized API calls move it between the application and the device. */
typedef struct _VV_SLOT
{
    void *data;
    OVERLAPPED io;
    VIOVIDEO_RESOURCE_QUEUE_INPUT request;
    struct virtio_video_resource_queue_resp reply;
    DWORD returned;
    BOOL pending;
} VV_SLOT;

struct VV_STREAM
{
    VV_DEVICE *device;
    unsigned int stream_id;
    unsigned int coded_format;
    unsigned int raw_format;
    unsigned int width;
    unsigned int height;

    VV_SLOT inputs[VV_INPUT_COUNT];
    VV_SLOT outputs[VV_OUTPUT_COUNT];
    unsigned int input_count;
    unsigned int output_count;
    size_t input_buffer_size;
    size_t output_buffer_size;
    unsigned int next_input;
    unsigned int next_output;
    unsigned int input_warnings;
    VV_INPUT_BUFFER *writer;
    VV_OUTPUT_BUFFER *reader;

    VV_OUTPUT_FORMAT layout;
    OVERLAPPED event_io;
    struct virtio_video_event event;
    DWORD event_bytes;
    VV_RESULT failure;
    DWORD failure_error;
    BOOL draining;
    BOOL drain_sent;
    BOOL drained;
    DWORD drain_error;
    BOOL eos;
};

/* Cancellation is asynchronous. Keep the request storage until completion. */
static void VioVideoCancelIo(HANDLE handle, OVERLAPPED *overlapped)
{
    DWORD bytes;

    CancelIoEx(handle, overlapped);
    GetOverlappedResult(handle, overlapped, &bytes, TRUE);
}

/* Each control operation waits on its own event. */
static BOOL VioVideoIoctl(HANDLE handle,
                          ULONG code,
                          const void *input,
                          DWORD inputLength,
                          void *output,
                          DWORD outputLength,
                          DWORD *returned)
{
    OVERLAPPED overlapped = {0};
    DWORD bytes = 0, error;
    BOOL ok;

    overlapped.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!overlapped.hEvent)
    {
        return FALSE;
    }
    ok = DeviceIoControl(handle, code, (LPVOID)input, inputLength, output, outputLength, &bytes, &overlapped);
    if (!ok && GetLastError() == ERROR_IO_PENDING)
    {
        ok = GetOverlappedResult(handle, &overlapped, &bytes, TRUE);
    }
    error = GetLastError();
    CloseHandle(overlapped.hEvent);
    if (!ok)
    {
        SetLastError(error);
        return FALSE;
    }
    if (returned != NULL)
    {
        *returned = bytes;
    }
    return ok;
}

/* A rejected device parameter is not necessarily a bad API argument.
 * Preserve its Windows error for the negotiation helpers. */
static VV_RESULT VioVideoSystemError(DWORD error)
{
    SetLastError(error);
    switch (error)
    {
        case ERROR_NO_SYSTEM_RESOURCES:
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY:
        case ERROR_WORKING_SET_QUOTA:
        case ERROR_NOT_ENOUGH_QUOTA:
            return VV_ERROR_NO_MEMORY;
        case ERROR_BUSY:
        case ERROR_SHARING_VIOLATION:
            return VV_ERROR_BUSY;
        case ERROR_NOT_SUPPORTED:
            return VV_ERROR_UNSUPPORTED;
        default:
            return VV_ERROR_IO;
    }
}

struct VV_DEVICE_LIST
{
    VV_DEVICE_TYPE type;
    size_t count;
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W *interfaces;
};

void VioVideoFreeDeviceList(VV_DEVICE_LIST *list)
{
    size_t i;
    if (list)
    {
        for (i = 0; i < list->count; i++)
        {
            free(list->interfaces[i]);
        }
        free(list->interfaces);
        free(list);
    }
}

VV_RESULT VioVideoListDevices(VV_DEVICE_TYPE type, VV_DEVICE_LIST **out, size_t *count)
{
    const GUID *guid = type == VV_ENCODER ? &GUID_DEVINTERFACE_VIOVIDEO_ENCODER : &GUID_DEVINTERFACE_VIOVIDEO;
    HDEVINFO devices;
    VV_DEVICE_LIST *list;
    SP_DEVICE_INTERFACE_DATA item = {sizeof(item)};
    DWORD error, required;

    if (!out || !count)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    *out = NULL;
    *count = 0;
    if (type != VV_DECODER && type != VV_ENCODER)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    devices = SetupDiGetClassDevsW(guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devices == INVALID_HANDLE_VALUE)
    {
        return VioVideoSystemError(GetLastError());
    }
    list = (VV_DEVICE_LIST *)calloc(1, sizeof(*list));
    if (!list)
    {
        error = ERROR_NOT_ENOUGH_MEMORY;
        goto Fail;
    }
    list->type = type;
    while (SetupDiEnumDeviceInterfaces(devices, NULL, guid, (DWORD)list->count, &item))
    {
        PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail;
        PSP_DEVICE_INTERFACE_DETAIL_DATA_W *entries;

        required = 0;
        if (SetupDiGetDeviceInterfaceDetailW(devices, &item, NULL, 0, &required, NULL))
        {
            error = ERROR_INVALID_DATA;
            goto Fail;
        }
        error = GetLastError();
        if (error != ERROR_INSUFFICIENT_BUFFER)
        {
            goto Fail;
        }
        if (required < sizeof(*detail))
        {
            error = ERROR_INVALID_DATA;
            goto Fail;
        }
        if (list->count >= SIZE_MAX / sizeof(*entries) || list->count == MAXDWORD)
        {
            error = ERROR_ARITHMETIC_OVERFLOW;
            goto Fail;
        }
        entries = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W *)realloc(list->interfaces, (list->count + 1) * sizeof(*entries));
        if (!entries)
        {
            error = ERROR_NOT_ENOUGH_MEMORY;
            goto Fail;
        }
        list->interfaces = entries;
        detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)malloc(required);
        if (!detail)
        {
            error = ERROR_NOT_ENOUGH_MEMORY;
            goto Fail;
        }
        entries[list->count++] = detail;
        detail->cbSize = sizeof(*detail);
        if (!SetupDiGetDeviceInterfaceDetailW(devices, &item, detail, required, NULL, NULL))
        {
            error = GetLastError();
            goto Fail;
        }
    }
    error = GetLastError();
    if (error != ERROR_NO_MORE_ITEMS)
    {
        goto Fail;
    }
    SetupDiDestroyDeviceInfoList(devices);
    *count = list->count;
    *out = list;
    return VV_OK;

Fail:
    SetupDiDestroyDeviceInfoList(devices);
    VioVideoFreeDeviceList(list);
    return VioVideoSystemError(error);
}

VV_RESULT VioVideoOpen(const VV_DEVICE_LIST *list, size_t index, VV_DEVICE **out)
{
    VIOVIDEO_DEVICE_INFO info;
    VV_DEVICE *device;
    DWORD returned, error;

    if (!out)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    *out = NULL;
    if (!list || index >= list->count)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    device = (VV_DEVICE *)calloc(1, sizeof(*device));
    if (!device)
    {
        return VV_ERROR_NO_MEMORY;
    }
    device->handle = CreateFileW(list->interfaces[index]->DevicePath,
                                 GENERIC_READ | GENERIC_WRITE,
                                 0,
                                 NULL,
                                 OPEN_EXISTING,
                                 FILE_FLAG_OVERLAPPED,
                                 NULL);
    if (device->handle == INVALID_HANDLE_VALUE)
    {
        error = GetLastError();
        free(device);
        return VioVideoSystemError(error);
    }
    if (!VioVideoIoctl(device->handle, IOCTL_VIOVIDEO_GET_INFO, NULL, 0, &info, sizeof(info), &returned))
    {
        error = GetLastError();
    }
    else if (returned != sizeof(info) || info.command_queue_size < 6)
    {
        VioVideoClose(device);
        return VV_ERROR_PROTOCOL;
    }
    else
    {
        device->encoder = list->type == VV_ENCODER;
        /* Reserve a command chain for control while both queues are full. */
        device->buffer_limit = info.command_queue_size / 2 - 1;
        *out = device;
        return VV_OK;
    }
    VioVideoClose(device);
    return VioVideoSystemError(error);
}

void VioVideoClose(VV_DEVICE *device)
{
    if (device)
    {
        CloseHandle(device->handle);
        free(device);
    }
}

static unsigned int VioVideoCodedFormat(VV_CODEC codec)
{
    switch (codec)
    {
        case VV_CODEC_MPEG2:
            return VIRTIO_VIDEO_FORMAT_MPEG2;
        case VV_CODEC_MPEG4:
            return VIRTIO_VIDEO_FORMAT_MPEG4;
        case VV_CODEC_H264:
            return VIRTIO_VIDEO_FORMAT_H264;
        case VV_CODEC_HEVC:
            return VIRTIO_VIDEO_FORMAT_HEVC;
        case VV_CODEC_VP8:
            return VIRTIO_VIDEO_FORMAT_VP8;
        case VV_CODEC_VP9:
            return VIRTIO_VIDEO_FORMAT_VP9;
        case VV_CODEC_FWHT:
            return VIRTIO_VIDEO_FORMAT_FWHT;
        default:
            return 0;
    }
}

static unsigned int VioVideoRawFormat(VV_PIXEL_FORMAT format)
{
    switch (format)
    {
        case VV_PIXFMT_NV12:
            return VIRTIO_VIDEO_FORMAT_NV12;
        case VV_PIXFMT_YUV420:
            return VIRTIO_VIDEO_FORMAT_YUV420;
        case VV_PIXFMT_YVU420:
            return VIRTIO_VIDEO_FORMAT_YVU420;
        case VV_PIXFMT_BGRA8888:
            return VIRTIO_VIDEO_FORMAT_BGRA8888;
        case VV_PIXFMT_ARGB8888:
            return VIRTIO_VIDEO_FORMAT_ARGB8888;
        default:
            return 0;
    }
}

static unsigned int VioVideoFrameFlags(unsigned int flags)
{
    unsigned int result = 0;
    if (flags & VIRTIO_VIDEO_BUFFER_FLAG_IFRAME)
    {
        result |= VV_FRAME_FLAG_I;
    }
    if (flags & VIRTIO_VIDEO_BUFFER_FLAG_PFRAME)
    {
        result |= VV_FRAME_FLAG_P;
    }
    if (flags & VIRTIO_VIDEO_BUFFER_FLAG_BFRAME)
    {
        result |= VV_FRAME_FLAG_B;
    }
    return result;
}

static VV_RESULT VioVideoGetParams(VV_STREAM *stream, ULONG queueType, struct virtio_video_params *params)
{
    VIOVIDEO_QUEUE_INPUT input;
    struct virtio_video_get_params_resp resp;
    DWORD bytes;

    ZeroMemory(&input, sizeof(input));
    input.stream_id = stream->stream_id;
    input.queue_type = queueType;
    if (!VioVideoIoctl(stream->device->handle,
                       IOCTL_VIOVIDEO_GET_PARAMS,
                       &input,
                       sizeof(input),
                       &resp,
                       sizeof(resp),
                       &bytes))
    {
        return VioVideoSystemError(GetLastError());
    }
    if (bytes != sizeof(resp) || resp.hdr.type != VIRTIO_VIDEO_RESP_OK_GET_PARAMS ||
        (resp.hdr.stream_id != 0 && resp.hdr.stream_id != stream->stream_id) || resp.params.queue_type != queueType)
    {
        return VV_ERROR_PROTOCOL;
    }
    *params = resp.params;
    return VV_OK;
}

static VV_RESULT VioVideoSetParams(VV_STREAM *stream, struct virtio_video_params *params)
{
    VIOVIDEO_SET_PARAMS_INPUT input;
    struct virtio_video_cmd_hdr resp;

    ZeroMemory(&input, sizeof(input));
    input.stream_id = stream->stream_id;
    input.params = *params;
    if (!VioVideoIoctl(stream->device->handle,
                       IOCTL_VIOVIDEO_SET_PARAMS,
                       &input,
                       sizeof(input),
                       &resp,
                       sizeof(resp),
                       NULL))
    {
        return VioVideoSystemError(GetLastError());
    }
    return VV_OK;
}

static VV_RESULT VioVideoCreateResource(VV_STREAM *stream, ULONG queueType, size_t size, unsigned int *resourceId)
{
    VIOVIDEO_RESOURCE_CREATE_INPUT input;

    ZeroMemory(&input, sizeof(input));
    input.stream_id = stream->stream_id;
    input.queue_type = queueType;
    input.num_planes = 1;
    input.plane_sizes[0] = (ULONG)size;
    if (!VioVideoIoctl(stream->device->handle,
                       IOCTL_VIOVIDEO_RESOURCE_CREATE,
                       &input,
                       sizeof(input),
                       resourceId,
                       sizeof(*resourceId),
                       NULL))
    {
        return VioVideoSystemError(GetLastError());
    }
    return VV_OK;
}

static VV_RESULT VioVideoDestroyResources(VV_STREAM *stream, ULONG queueType)
{
    VIOVIDEO_QUEUE_INPUT input;
    struct virtio_video_cmd_hdr resp;

    ZeroMemory(&input, sizeof(input));
    input.stream_id = stream->stream_id;
    input.queue_type = queueType;
    if (!VioVideoIoctl(stream->device->handle,
                       IOCTL_VIOVIDEO_RESOURCE_DESTROY_ALL,
                       &input,
                       sizeof(input),
                       &resp,
                       sizeof(resp),
                       NULL))
    {
        return VioVideoSystemError(GetLastError());
    }
    return VV_OK;
}

static VV_RESULT VioVideoQueueClear(VV_STREAM *stream, ULONG queueType)
{
    VIOVIDEO_QUEUE_INPUT input;
    struct virtio_video_resource_queue_resp resp;

    ZeroMemory(&input, sizeof(input));
    input.stream_id = stream->stream_id;
    input.queue_type = queueType;
    if (!VioVideoIoctl(stream->device->handle,
                       IOCTL_VIOVIDEO_QUEUE_CLEAR,
                       &input,
                       sizeof(input),
                       &resp,
                       sizeof(resp),
                       NULL))
    {
        return VioVideoSystemError(GetLastError());
    }
    return VV_OK;
}

/* The application serializes stream calls. Only the caller consumes this
 * outstanding event. Destruction cancels it before releasing the storage. */
static VV_RESULT VioVideoFail(VV_STREAM *stream, VV_RESULT result, DWORD error)
{
    if (!stream->failure)
    {
        stream->failure = result;
        stream->failure_error = error;
    }
    SetLastError(stream->failure_error);
    return stream->failure;
}

static VV_RESULT VioVideoReadEvent(VV_STREAM *stream, BOOL initial)
{
    DWORD returned;

    if (!GetOverlappedResult(stream->device->handle, &stream->event_io, &returned, FALSE))
    {
        return VioVideoFail(stream, VV_ERROR_IO, GetLastError());
    }
    if (returned != sizeof(stream->event) || stream->event.stream_id != stream->stream_id)
    {
        return VioVideoFail(stream, VV_ERROR_PROTOCOL, ERROR_INVALID_DATA);
    }
    if (initial)
    {
        return stream->event.event_type == VIRTIO_VIDEO_EVENT_DECODER_RESOLUTION_CHANGED ? VV_OK
                                                                                         : VioVideoFail(stream,
                                                                                                        VV_ERROR_PROTOCOL,
                                                                                                        ERROR_INVALID_DATA);
    }
    /* The initial decoder format was already negotiated. There is no
     * safe way to keep using the old allocation after another change. */
    if (!stream->device->encoder && stream->event.event_type == VIRTIO_VIDEO_EVENT_DECODER_RESOLUTION_CHANGED)
    {
        return VioVideoFail(stream, VV_ERROR_FORMAT_CHANGED, ERROR_MEDIA_CHANGED);
    }
    return VioVideoFail(stream, VV_ERROR_IO, ERROR_IO_DEVICE);
}

static VV_RESULT VioVideoPollEvent(VV_STREAM *stream)
{
    if (stream->failure)
    {
        SetLastError(stream->failure_error);
        return stream->failure;
    }
    if (!stream->event_io.hEvent)
    {
        return VV_OK;
    }
    switch (WaitForSingleObject(stream->event_io.hEvent, 0))
    {
        case WAIT_TIMEOUT:
            return VV_OK;
        case WAIT_OBJECT_0:
            break;
        default:
            return VioVideoFail(stream, VV_ERROR_IO, GetLastError());
    }
    return VioVideoReadEvent(stream, FALSE);
}

static VV_RESULT VioVideoPostEvent(VV_STREAM *stream)
{
    stream->event_io.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!stream->event_io.hEvent)
    {
        return VioVideoSystemError(GetLastError());
    }
    if (!DeviceIoControl(stream->device->handle,
                         IOCTL_VIOVIDEO_GET_EVENT,
                         NULL,
                         0,
                         &stream->event,
                         sizeof(stream->event),
                         &stream->event_bytes,
                         &stream->event_io))
    {
        if (GetLastError() != ERROR_IO_PENDING)
        {
            DWORD error = GetLastError();
            CloseHandle(stream->event_io.hEvent);
            stream->event_io.hEvent = NULL;
            return VioVideoSystemError(error);
        }
    }
    return VV_OK;
}

static VV_RESULT VioVideoPrepareSlot(VV_STREAM *stream, VV_SLOT *slot, ULONG type, size_t capacity)
{
    VIOVIDEO_MAP_INPUT map = {0};
    UINT64 address = 0;
    DWORD returned;
    VV_RESULT rc;

    slot->io.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!slot->io.hEvent)
    {
        return VioVideoSystemError(GetLastError());
    }
    map.stream_id = stream->stream_id;
    map.queue_type = type;
    rc = VioVideoCreateResource(stream, type, capacity, &map.resource_id);
    if (rc != VV_OK)
    {
        return rc;
    }
    slot->request.resource_id = map.resource_id;
    if (!VioVideoIoctl(stream->device->handle,
                       IOCTL_VIOVIDEO_MAP_RESOURCE,
                       &map,
                       sizeof(map),
                       &address,
                       sizeof(address),
                       &returned))
    {
        return VioVideoSystemError(GetLastError());
    }
    if (returned != sizeof(address) || !address || (UINT64)(ULONG_PTR)address != address)
    {
        return VV_ERROR_PROTOCOL;
    }
    slot->data = (void *)(ULONG_PTR)address;
    slot->request.stream_id = map.stream_id;
    slot->request.queue_type = type;
    return VV_OK;
}

static void VioVideoCloseSlot(VV_STREAM *stream, VV_SLOT *slot)
{
    HANDLE event = slot->io.hEvent;
    if (slot->pending)
    {
        VioVideoCancelIo(stream->device->handle, &slot->io);
    }
    if (event)
    {
        CloseHandle(event);
    }
}

static VV_RESULT VioVideoPost(VV_STREAM *stream, VV_SLOT *slot, size_t size)
{
    HANDLE event = slot->io.hEvent;
    ZeroMemory(&slot->io, sizeof(slot->io));
    slot->io.hEvent = event;
    ResetEvent(event);
    slot->request.size = (ULONG)size;
    if (!DeviceIoControl(stream->device->handle,
                         IOCTL_VIOVIDEO_RESOURCE_QUEUE,
                         &slot->request,
                         sizeof(slot->request),
                         &slot->reply,
                         sizeof(slot->reply),
                         &slot->returned,
                         &slot->io) &&
        GetLastError() != ERROR_IO_PENDING)
    {
        return VioVideoFail(stream, VV_ERROR_IO, GetLastError());
    }
    slot->pending = TRUE;
    return VV_OK;
}

static VV_RESULT VioVideoStartOutputs(VV_STREAM *stream)
{
    unsigned int i;
    VV_RESULT rc = VioVideoPostEvent(stream);
    if (rc == VV_OK)
    {
        rc = VioVideoPollEvent(stream);
    }
    for (i = 0; i < stream->output_count && rc == VV_OK; i++)
    {
        rc = VioVideoPost(stream, &stream->outputs[i], 0);
    }
    return rc;
}

static VV_RESULT VioVideoFinishSlot(VV_STREAM *stream, VV_SLOT *slot)
{
    DWORD bytes;
    BOOL input = slot->request.queue_type == VIRTIO_VIDEO_QUEUE_TYPE_INPUT;

    if (!GetOverlappedResult(stream->device->handle, &slot->io, &bytes, FALSE))
    {
        return VioVideoFail(stream, VV_ERROR_IO, GetLastError());
    }
    slot->pending = FALSE;
    if (bytes != sizeof(slot->reply) || slot->reply.hdr.type != VIRTIO_VIDEO_RESP_OK_RESOURCE_QUEUE ||
        slot->reply.hdr.stream_id != stream->stream_id)
    {
        return VioVideoFail(stream, VV_ERROR_PROTOCOL, ERROR_INVALID_DATA);
    }
    if (slot->reply.flags & VIRTIO_VIDEO_BUFFER_FLAG_ERR)
    {
        if (!input || stream->device->encoder)
        {
            return VioVideoFail(stream, VV_ERROR_PROTOCOL, ERROR_INVALID_DATA);
        }
        stream->input_warnings++;
    }
    return VV_OK;
}

/* An input can fail without producing either output or a stream event.
 * Process completed inputs before reporting readiness, including on polls.
 * Only consume output in submission order. */
typedef enum
{
    VV_WAIT_INPUT,
    VV_WAIT_OUTPUT,
    VV_WAIT_FORMAT,
    VV_WAIT_DRAIN
} VV_WAIT_TARGET;

static VV_RESULT VioVideoWait(VV_STREAM *stream, VV_WAIT_TARGET target, DWORD timeout)
{
    ULONGLONG deadline = timeout && timeout != INFINITE ? GetTickCount64() + timeout : 0;
    HANDLE events[VV_INPUT_COUNT + 2];
    VV_SLOT *inputs[VV_INPUT_COUNT];
    VV_SLOT *output = &stream->outputs[stream->next_output];

    if (stream->failure)
    {
        SetLastError(stream->failure_error);
        return stream->failure;
    }
    for (;;)
    {
        unsigned int i;
        DWORD count = 0, pending, wait, remaining = timeout;
        BOOL ready;
        VV_RESULT rc;

        for (i = 0; i < stream->input_count; i++)
        {
            if (stream->inputs[i].pending)
            {
                inputs[count] = &stream->inputs[i];
                events[count++] = stream->inputs[i].io.hEvent;
            }
        }
        pending = count;
        ready = (target == VV_WAIT_INPUT && !stream->inputs[stream->next_input].pending) ||
                (target == VV_WAIT_DRAIN && !pending);
        if (!count && ready)
        {
            return VioVideoPollEvent(stream);
        }
        events[count++] = stream->event_io.hEvent;
        if (!ready && target != VV_WAIT_FORMAT && !stream->eos && output->pending)
        {
            events[count++] = output->io.hEvent;
        }

        if (ready)
        {
            remaining = 0;
        }
        else if (deadline)
        {
            ULONGLONG now = GetTickCount64();
            remaining = now < deadline ? (DWORD)(deadline - now) : 0;
        }
        wait = WaitForMultipleObjects(count, events, FALSE, remaining);
        if (wait == WAIT_FAILED)
        {
            return VioVideoFail(stream, VV_ERROR_IO, GetLastError());
        }
        if (wait == WAIT_TIMEOUT)
        {
            if (ready)
            {
                return VV_OK;
            }
            return timeout ? VV_ERROR_TIMEOUT : (target == VV_WAIT_INPUT ? VV_ERROR_NO_BUFFER : VV_ERROR_NO_DATA);
        }
        if (wait < WAIT_OBJECT_0 + pending)
        {
            rc = VioVideoFinishSlot(stream, inputs[wait - WAIT_OBJECT_0]);
            if (rc != VV_OK)
            {
                return rc;
            }
            continue;
        }
        if (wait == WAIT_OBJECT_0 + pending)
        {
            return VioVideoReadEvent(stream, target == VV_WAIT_FORMAT);
        }
        if (wait != WAIT_OBJECT_0 + pending + 1 || count != pending + 2)
        {
            return VioVideoFail(stream, VV_ERROR_IO, ERROR_INVALID_DATA);
        }
        return target == VV_WAIT_OUTPUT ? VioVideoFinishSlot(stream, output) : VV_ERROR_NO_BUFFER;
    }
}

/* A format change can take effect before a later parameter is rejected.
 * On invalid parameter, accept only a verified change of pixel format
 * that leaves the existing single-plane buffer geometry intact. */
static VV_RESULT VioVideoSetCaptureFormat(VV_STREAM *stream, struct virtio_video_params *params)
{
    struct virtio_video_params request = {0};
    struct virtio_video_params actual;
    VV_RESULT rc;
    BOOL rejected;

    /* STREAM_CREATE fixes the memory type for both queues. Only carry
     * the negotiated dimensions and crop into this format request. */
    request.queue_type = VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT;
    request.frame_width = params->frame_width;
    request.frame_height = params->frame_height;
    request.crop = params->crop;
    request.format = stream->raw_format;
    request.num_planes = 1;
    request.resource_type = VIRTIO_VIDEO_MEM_TYPE_GUEST_PAGES;
    rc = VioVideoSetParams(stream, &request);
    rejected = rc == VV_ERROR_IO && GetLastError() == ERROR_INVALID_PARAMETER;
    if (rc != VV_OK && !rejected)
    {
        return rc;
    }
    rc = VioVideoGetParams(stream, VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT, &actual);
    if (rc != VV_OK)
    {
        return rc;
    }
    if (actual.format != request.format || actual.num_planes != 1)
    {
        return VV_ERROR_PROTOCOL;
    }
    if (rejected &&
        (params->num_planes != 1 || params->format == request.format || actual.frame_width != params->frame_width ||
         actual.frame_height != params->frame_height || memcmp(&actual.crop, &params->crop, sizeof(actual.crop)) != 0 ||
         actual.plane_formats[0].stride != params->plane_formats[0].stride ||
         actual.plane_formats[0].plane_size != params->plane_formats[0].plane_size))
    {
        return VV_ERROR_PROTOCOL;
    }
    *params = actual;
    return VV_OK;
}

static VV_RESULT VioVideoCheckCapture(VV_STREAM *stream, const struct virtio_video_params *p)
{
    if (p->max_buffers && p->max_buffers < stream->output_count)
    {
        stream->output_count = p->max_buffers;
    }
    return p->min_buffers > stream->output_count ? VV_ERROR_UNSUPPORTED : VV_OK;
}

static VV_RESULT VioVideoCreateOutput(VV_STREAM *stream)
{
    unsigned int i;
    for (i = 0; i < stream->output_count; i++)
    {
        VV_RESULT rc = VioVideoPrepareSlot(stream,
                                           &stream->outputs[i],
                                           VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT,
                                           stream->output_buffer_size);
        if (rc != VV_OK)
        {
            return rc;
        }
    }
    return VV_OK;
}

/* Validate the minimum footprint without multiplying unchecked device
 * dimensions. Trailing alignment padding is allowed. */
static BOOL VioVideoLayoutFits(unsigned int format,
                               unsigned int width,
                               unsigned int height,
                               unsigned int stride,
                               size_t size)
{
    unsigned int rows;
    if (!width || !height || width > 16384 || height > 16384 || !stride)
    {
        return FALSE;
    }
    switch (format)
    {
        case VIRTIO_VIDEO_FORMAT_NV12:
        case VIRTIO_VIDEO_FORMAT_YUV420:
        case VIRTIO_VIDEO_FORMAT_YVU420:
            if ((width | height | stride) & 1)
            {
                return FALSE;
            }
            rows = height + height / 2;
            break;
        case VIRTIO_VIDEO_FORMAT_ARGB8888:
        case VIRTIO_VIDEO_FORMAT_BGRA8888:
            width *= 4;
            rows = height;
            break;
        default:
            return FALSE;
    }
    return stride >= width && stride <= size / rows;
}

static VV_RESULT VioVideoConfigureDecoderOutput(VV_STREAM *stream)
{
    struct virtio_video_params params;
    VV_RESULT rc;

    rc = VioVideoGetParams(stream, VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT, &params);
    if (rc != VV_OK)
    {
        return rc;
    }
    /* Keep the decoder's negotiated dimensions and stride, including padding. */
    if (params.format != stream->raw_format || params.num_planes != 1)
    {
        rc = VioVideoSetCaptureFormat(stream, &params);
        if (rc != VV_OK)
        {
            return rc;
        }
    }
    if (params.plane_formats[0].plane_size > VV_MAX_PLANE_SIZE ||
        !VioVideoLayoutFits(params.format,
                            params.frame_width,
                            params.frame_height,
                            params.plane_formats[0].stride,
                            params.plane_formats[0].plane_size))
    {
        return VV_ERROR_PROTOCOL;
    }
    if (VioVideoCheckCapture(stream, &params) != VV_OK)
    {
        return VV_ERROR_UNSUPPORTED;
    }
    if (params.crop.left >= params.frame_width || params.crop.top >= params.frame_height ||
        params.crop.width > params.frame_width - params.crop.left ||
        params.crop.height > params.frame_height - params.crop.top)
    {
        return VV_ERROR_PROTOCOL;
    }
    stream->layout.width = params.frame_width;
    stream->layout.height = params.frame_height;
    stream->layout.stride = params.plane_formats[0].stride;
    stream->layout.left = params.crop.left;
    stream->layout.top = params.crop.top;
    stream->layout.visible_width = params.crop.width ? params.crop.width : params.frame_width - params.crop.left;
    stream->layout.visible_height = params.crop.height ? params.crop.height : params.frame_height - params.crop.top;
    stream->layout.frame_size = stream->output_buffer_size = params.plane_formats[0].plane_size;
    return VioVideoCreateOutput(stream);
}

static VV_RESULT VioVideoAllocateStream(VV_DEVICE *device, const VV_STREAM_PARAMS *params, VV_STREAM **out)
{
    VV_STREAM *stream;
    VIOVIDEO_STREAM_CREATE_INPUT create;
    unsigned int coded = VioVideoCodedFormat(params->codec), raw = VioVideoRawFormat(params->pixel_format);
    DWORD error;
    VV_RESULT rc;

    if (!coded || !raw)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    stream = (VV_STREAM *)calloc(1, sizeof(*stream));
    if (stream == NULL)
    {
        return VV_ERROR_NO_MEMORY;
    }
    stream->device = device;
    stream->coded_format = coded;
    stream->raw_format = raw;
    stream->layout.pixel_format = params->pixel_format;
    stream->width = params->width;
    stream->height = params->height;

    ZeroMemory(&create, sizeof(create));
    create.coded_format = stream->coded_format;
    strcpy_s(create.tag, sizeof(create.tag), "vviovideo");
    if (!VioVideoIoctl(device->handle,
                       IOCTL_VIOVIDEO_STREAM_CREATE,
                       &create,
                       sizeof(create),
                       &stream->stream_id,
                       sizeof(stream->stream_id),
                       NULL))
    {
        rc = VioVideoSystemError(GetLastError());
        goto Fail;
    }

    *out = stream;
    return VV_OK;

Fail:
    error = GetLastError();
    free(stream);
    SetLastError(error);
    return rc;
}

static VV_RESULT VioVideoReleaseStream(VV_STREAM *stream)
{
    VIOVIDEO_STREAM_INPUT input = {0};
    struct virtio_video_cmd_hdr resp;
    VV_RESULT rc = VV_OK;
    DWORD error = ERROR_SUCCESS;
    input.stream_id = stream->stream_id;
    if (!VioVideoIoctl(stream->device->handle,
                       IOCTL_VIOVIDEO_STREAM_DESTROY,
                       &input,
                       sizeof(input),
                       &resp,
                       sizeof(resp),
                       NULL))
    {
        error = GetLastError();
        stream->device->needs_reopen = TRUE;
        rc = VV_ERROR_IO;
    }
    free(stream);
    if (rc != VV_OK)
    {
        SetLastError(error);
    }
    return rc;
}

static VV_RESULT VioVideoConfigureInput(VV_STREAM *stream, unsigned int stride)
{
    struct virtio_video_params p = {0};
    unsigned int format = stream->device->encoder ? stream->raw_format : stream->coded_format;
    VV_RESULT rc;

    p.queue_type = VIRTIO_VIDEO_QUEUE_TYPE_INPUT;
    p.format = format;
    p.frame_width = stream->width;
    p.frame_height = stream->height;
    p.num_planes = 1;
    p.plane_formats[0].stride = stride;
    p.resource_type = VIRTIO_VIDEO_MEM_TYPE_GUEST_PAGES;
    rc = VioVideoSetParams(stream, &p);
    if (rc != VV_OK)
    {
        return rc;
    }
    rc = VioVideoGetParams(stream, VIRTIO_VIDEO_QUEUE_TYPE_INPUT, &p);
    if (rc != VV_OK)
    {
        return rc;
    }
    if (p.format != format || p.num_planes != 1 || !p.plane_formats[0].plane_size ||
        p.plane_formats[0].plane_size > VV_MAX_PLANE_SIZE)
    {
        return VV_ERROR_PROTOCOL;
    }
    if (stream->device->encoder &&
        (p.frame_width != stream->width || p.frame_height != stream->height || p.plane_formats[0].stride != stride ||
         !VioVideoLayoutFits(format, stream->width, stream->height, stride, p.plane_formats[0].plane_size)))
    {
        return VV_ERROR_PROTOCOL;
    }
    /* Reserve capture slots before queuing the first decoder input. */
    if (p.min_buffers >= stream->device->buffer_limit)
    {
        return VV_ERROR_UNSUPPORTED;
    }
    stream->output_count = min(VV_OUTPUT_COUNT, stream->device->buffer_limit - max(1u, p.min_buffers));
    stream->input_count = min(VV_INPUT_COUNT, stream->device->buffer_limit - stream->output_count);
    if (p.max_buffers && p.max_buffers < stream->input_count)
    {
        stream->input_count = p.max_buffers;
    }
    if (!stream->input_count || p.min_buffers > stream->input_count)
    {
        return VV_ERROR_UNSUPPORTED;
    }
    stream->input_buffer_size = p.plane_formats[0].plane_size;
    return VV_OK;
}

static VV_RESULT VioVideoConfigureEncoderOutput(VV_STREAM *stream)
{
    struct virtio_video_params p;
    VV_RESULT rc = VioVideoGetParams(stream, VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT, &p);
    /* The reference daemon queries COMPOSE on the coded queue, which
     * vicodec rejects. For aligned FWHT pictures its allocation is
     * three bytes per pixel plus a 44-byte stateful frame header. */
    if (rc == VV_ERROR_IO && GetLastError() == ERROR_INVALID_PARAMETER &&
        stream->coded_format == VIRTIO_VIDEO_FORMAT_FWHT && !(stream->width % 8) && !(stream->height % 8))
    {
        size_t capacity = (size_t)stream->width * stream->height * 3 + 44;
        if (capacity > VV_MAX_PLANE_SIZE)
        {
            return VV_ERROR_UNSUPPORTED;
        }
        stream->output_buffer_size = capacity;
        return VV_OK;
    }
    if (rc != VV_OK)
    {
        return rc;
    }
    if (p.format != stream->coded_format || p.num_planes != 1 || p.frame_width != stream->width ||
        p.frame_height != stream->height || !p.plane_formats[0].plane_size ||
        p.plane_formats[0].plane_size > VV_MAX_PLANE_SIZE)
    {
        return VV_ERROR_PROTOCOL;
    }
    if (VioVideoCheckCapture(stream, &p) != VV_OK)
    {
        return VV_ERROR_UNSUPPORTED;
    }
    stream->output_buffer_size = p.plane_formats[0].plane_size;
    return VV_OK;
}

static VV_RESULT VioVideoEncoderLayout(const VV_STREAM_PARAMS *params, unsigned int *stride)
{
    unsigned int format = VioVideoRawFormat(params->pixel_format);
    unsigned int bytes = (format == VIRTIO_VIDEO_FORMAT_ARGB8888 || format == VIRTIO_VIDEO_FORMAT_BGRA8888) ? 4u : 1u;
    *stride = params->stride ? params->stride : params->width * bytes;
    return VioVideoLayoutFits(format, params->width, params->height, *stride, VV_MAX_PLANE_SIZE) ? VV_OK
                                                                                                 : VV_ERROR_INVALID_ARGUMENT;
}

VV_RESULT VioVideoCreateStream(VV_DEVICE *device, const VV_STREAM_PARAMS *params, VV_STREAM **out)
{
    unsigned int stride = 0;
    VV_STREAM *stream;
    unsigned int i = 0;
    DWORD error;
    VV_RESULT rc;

    if (!out)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    *out = NULL;
    if (!device || !params || !params->width || !params->height || params->width > 16384 || params->height > 16384)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    if (device->needs_reopen)
    {
        return VV_ERROR_INVALID_STATE;
    }
    if (device->encoder)
    {
        rc = VioVideoEncoderLayout(params, &stride);
        if (rc != VV_OK)
        {
            return rc;
        }
    }
    else if (params->stride)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    rc = VioVideoAllocateStream(device, params, &stream);
    if (rc != VV_OK)
    {
        return rc;
    }
    rc = VioVideoConfigureInput(stream, stride);
    if (rc != VV_OK)
    {
        goto Fail;
    }
    if (device->encoder)
    {
        rc = VioVideoConfigureEncoderOutput(stream);
        if (rc != VV_OK)
        {
            goto Fail;
        }
    }
    for (i = 0; i < stream->input_count; i++)
    {
        rc = VioVideoPrepareSlot(stream, &stream->inputs[i], VIRTIO_VIDEO_QUEUE_TYPE_INPUT, stream->input_buffer_size);
        if (rc != VV_OK)
        {
            goto Fail;
        }
    }
    /* The decoder must wait for its initial resolution event. */
    if (device->encoder)
    {
        rc = VioVideoCreateOutput(stream);
        if (rc != VV_OK)
        {
            goto Fail;
        }
    }
    *out = stream;
    return VV_OK;
Fail:
    error = GetLastError();
    if (VioVideoDestroyStream(stream) != VV_OK)
    {
        return VV_ERROR_IO;
    }
    SetLastError(error);
    return rc;
}

VV_RESULT VioVideoDestroyStream(VV_STREAM *stream)
{
    unsigned int i;

    if (!stream)
    {
        return VV_OK;
    }
    if (stream->event_io.hEvent)
    {
        VioVideoCancelIo(stream->device->handle, &stream->event_io);
        CloseHandle(stream->event_io.hEvent);
        if (stream->outputs[0].request.resource_id)
        {
            VioVideoQueueClear(stream, VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT);
        }
    }
    if (stream->input_count && stream->inputs[0].data)
    {
        VioVideoQueueClear(stream, VIRTIO_VIDEO_QUEUE_TYPE_INPUT);
    }
    for (i = 0; i < stream->output_count; ++i)
    {
        VioVideoCloseSlot(stream, &stream->outputs[i]);
    }
    for (i = 0; i < stream->input_count; ++i)
    {
        VioVideoCloseSlot(stream, &stream->inputs[i]);
    }
    if (stream->outputs[0].request.resource_id)
    {
        VioVideoDestroyResources(stream, VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT);
    }
    if (stream->inputs[0].request.resource_id)
    {
        VioVideoDestroyResources(stream, VIRTIO_VIDEO_QUEUE_TYPE_INPUT);
    }
    return VioVideoReleaseStream(stream);
}

VV_RESULT VioVideoGetOutputFormat(VV_STREAM *stream, VV_OUTPUT_FORMAT *format)
{
    VV_RESULT rc;
    if (!stream || !format || stream->device->encoder)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    rc = VioVideoPollEvent(stream);
    if (rc != VV_OK)
    {
        return rc;
    }
    if (!stream->event_io.hEvent)
    {
        return VV_ERROR_INVALID_STATE;
    }
    *format = stream->layout;
    return VV_OK;
}

/* Wait for the initial capture format before posting any OUTPUT buffers. */
static VV_RESULT VioVideoSetupCapture(VV_STREAM *stream)
{
    VV_RESULT rc = VioVideoPostEvent(stream);
    if (rc != VV_OK)
    {
        return rc;
    }
    rc = VioVideoWait(stream, VV_WAIT_FORMAT, VV_INPUT_TIMEOUT);
    if (rc != VV_OK)
    {
        /* The stream owns any pending event read until teardown. */
        return rc;
    }
    CloseHandle(stream->event_io.hEvent);
    ZeroMemory(&stream->event_io, sizeof(stream->event_io));
    rc = VioVideoConfigureDecoderOutput(stream);
    return (rc == VV_OK) ? VioVideoStartOutputs(stream) : rc;
}

VV_RESULT VioVideoAcquireInput(VV_STREAM *stream, VV_INPUT_BUFFER *input, int timeout_ms)
{
    VV_SLOT *slot;
    VV_RESULT rc;
    if (!stream || !input)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    if (stream->writer || stream->reader || stream->draining || stream->eos)
    {
        return VV_ERROR_INVALID_STATE;
    }
    slot = &stream->inputs[stream->next_input];
    rc = VioVideoWait(stream, VV_WAIT_INPUT, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
    if (rc == VV_OK)
    {
        input->data = slot->data;
        input->capacity = stream->input_buffer_size;
        stream->writer = input;
    }
    return rc;
}

VV_RESULT VioVideoReleaseInput(VV_STREAM *stream, VV_INPUT_BUFFER *input)
{
    if (!stream || !input)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    if (stream->writer != input)
    {
        return VV_ERROR_INVALID_STATE;
    }
    stream->writer = NULL;
    ZeroMemory(input, sizeof(*input));
    return VV_OK;
}

VV_RESULT VioVideoSubmitInput(VV_STREAM *stream, VV_INPUT_BUFFER *input, size_t size)
{
    VV_RESULT rc;
    VV_SLOT *slot;
    if (!stream || !input || !size)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    if (stream->writer != input || stream->eos)
    {
        return VV_ERROR_INVALID_STATE;
    }
    slot = &stream->inputs[stream->next_input];
    if (input->data != slot->data || input->capacity != stream->input_buffer_size)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    if (size > stream->input_buffer_size || (stream->device->encoder && size != stream->input_buffer_size))
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    rc = VioVideoPollEvent(stream);
    if (rc != VV_OK)
    {
        return rc;
    }
    VioVideoReleaseInput(stream, input);
    rc = VioVideoPost(stream, slot, size);
    if (rc != VV_OK)
    {
        return rc;
    }
    stream->next_input = (stream->next_input + 1) % stream->input_count;
    if (!stream->event_io.hEvent)
    {
        rc = stream->device->encoder ? VioVideoStartOutputs(stream) : VioVideoSetupCapture(stream);
        if (rc != VV_OK)
        {
            /* The first input is already on the device. Never retry it. */
            DWORD error = rc == VV_ERROR_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
            return VioVideoFail(stream, rc == VV_ERROR_TIMEOUT ? VV_ERROR_IO : rc, error);
        }
    }
    return VV_OK;
}

VV_RESULT VioVideoAcquireOutput(VV_STREAM *stream, VV_OUTPUT_BUFFER *output, int timeout_ms)
{
    VV_SLOT *slot;
    VV_RESULT rc;
    if (!stream || !output)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    if (stream->reader)
    {
        return VV_ERROR_INVALID_STATE;
    }
    rc = VioVideoPollEvent(stream);
    if (rc != VV_OK)
    {
        return rc;
    }
    if (!stream->event_io.hEvent)
    {
        return VV_ERROR_INVALID_STATE;
    }
    if (stream->eos)
    {
        goto EndOfStream;
    }
    slot = &stream->outputs[stream->next_output];
    rc = VioVideoWait(stream, VV_WAIT_OUTPUT, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
    if (rc != VV_OK)
    {
        return rc;
    }
    /* The v3 draft defines size only for encoded output. Like the Linux
     * guest, treat decoder EOS as empty. An encoder can return its final
     * packet with EOS when it supplies the packet length. */
    if (slot->reply.flags & VIRTIO_VIDEO_BUFFER_FLAG_EOS)
    {
        stream->eos = TRUE;
        if (!stream->device->encoder || !slot->reply.size)
        {
            goto EndOfStream;
        }
    }
    if (stream->device->encoder && slot->reply.size > stream->output_buffer_size)
    {
        return VioVideoFail(stream, VV_ERROR_PROTOCOL, ERROR_INVALID_DATA);
    }
    output->data = slot->data;
    output->capacity = stream->output_buffer_size;
    output->size = stream->device->encoder ? slot->reply.size : stream->output_buffer_size;
    output->flags = VioVideoFrameFlags(slot->reply.flags);
    if (!output->size)
    {
        output->flags |= VV_FRAME_FLAG_SIZE_UNKNOWN;
    }
    output->input_warnings = stream->input_warnings;
    stream->input_warnings = 0;
    stream->reader = output;
    return VV_OK;

EndOfStream:
    ZeroMemory(output, sizeof(*output));
    output->input_warnings = stream->input_warnings;
    stream->input_warnings = 0;
    return VV_ERROR_EOF;
}

VV_RESULT VioVideoReleaseOutput(VV_STREAM *stream, VV_OUTPUT_BUFFER *output)
{
    VV_SLOT *slot;
    VV_RESULT rc;
    if (!stream || !output)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    if (stream->reader != output)
    {
        return VV_ERROR_INVALID_STATE;
    }
    slot = &stream->outputs[stream->next_output];
    if (output->data != slot->data)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    stream->reader = NULL;
    ZeroMemory(output, sizeof(*output));
    stream->next_output = (stream->next_output + 1) % stream->output_count;
    rc = VioVideoPollEvent(stream);
    if (rc != VV_OK || stream->eos)
    {
        return rc;
    }
    return VioVideoPost(stream, slot, 0);
}

VV_RESULT VioVideoDrain(VV_STREAM *stream)
{
    VIOVIDEO_STREAM_INPUT input;
    struct virtio_video_resource_queue_resp resp;
    VV_RESULT rc;

    if (!stream)
    {
        return VV_ERROR_INVALID_ARGUMENT;
    }
    if (!stream->event_io.hEvent || stream->writer || stream->reader || stream->drained)
    {
        return VV_ERROR_INVALID_STATE;
    }
    rc = VioVideoPollEvent(stream);
    if (rc != VV_OK)
    {
        return rc;
    }
    /* A decoder may need capture buffers to return its last inputs.
     * An encoder may need the drain command before releasing inputs. */
    stream->draining = TRUE;
    if (!stream->device->encoder)
    {
        rc = VioVideoWait(stream, VV_WAIT_DRAIN, VV_INPUT_TIMEOUT);
        if (rc != VV_OK)
        {
            return rc;
        }
    }
    if (!stream->drain_sent)
    {
        input.stream_id = stream->stream_id;
        if (!VioVideoIoctl(stream->device->handle,
                           IOCTL_VIOVIDEO_STREAM_DRAIN,
                           &input,
                           sizeof(input),
                           &resp,
                           sizeof(resp),
                           NULL))
        {
            DWORD error = GetLastError();
            if (!stream->device->encoder || (error != ERROR_INVALID_PARAMETER && error != ERROR_NOT_SUPPORTED))
            {
                return VioVideoFail(stream, VV_ERROR_IO, error);
            }
            stream->drain_error = error;
        }
        stream->drain_sent = TRUE;
    }
    if (stream->device->encoder)
    {
        rc = VioVideoWait(stream, VV_WAIT_DRAIN, VV_INPUT_TIMEOUT);
        if (rc != VV_OK)
        {
            return rc;
        }
    }
    stream->drained = TRUE;
    if (stream->drain_error)
    {
        SetLastError(stream->drain_error);
        return VV_ERROR_UNSUPPORTED;
    }
    return VV_OK;
}
