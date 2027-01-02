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

/* C helpers for the video examples. Compile vviovideo.c and link Setupapi.lib. */
#ifndef VVIOVIDEO_H
#define VVIOVIDEO_H

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

    /* Only VV_OK grants an input or output view. All other results are
     * negative. Use the result for control flow. For VV_ERROR_IO the
     * underlying Windows error is also available through GetLastError(). */
    typedef enum
    {
        VV_OK = 0,
        VV_ERROR_NO_BUFFER = -1, /* input unavailable, service output first */
        VV_ERROR_NO_DATA = -2,   /* output poll found no data */
        VV_ERROR_TIMEOUT = -3,   /* finite wait expired, may retry */
        VV_ERROR_EOF = -4,       /* no more output after drain */
        VV_ERROR_INVALID_ARGUMENT = -5,
        VV_ERROR_INVALID_STATE = -6, /* wrong call order or descriptor */
        VV_ERROR_UNSUPPORTED = -7,
        VV_ERROR_NO_MEMORY = -8,
        VV_ERROR_BUSY = -9,
        VV_ERROR_IO = -10,
        VV_ERROR_PROTOCOL = -11, /* inconsistent device reply or layout */
        VV_ERROR_FORMAT_CHANGED = -12
    } VV_RESULT;

    typedef struct VV_DEVICE VV_DEVICE;
    typedef struct VV_DEVICE_LIST VV_DEVICE_LIST;

    typedef enum
    {
        VV_DECODER,
        VV_ENCODER
    } VV_DEVICE_TYPE;
    typedef enum
    {
        VV_CODEC_UNKNOWN,
        VV_CODEC_H264,
        VV_CODEC_HEVC,
        VV_CODEC_VP8,
        VV_CODEC_VP9,
        VV_CODEC_MPEG2,
        VV_CODEC_MPEG4,
        VV_CODEC_FWHT
    } VV_CODEC;
    typedef enum
    {
        VV_PIXFMT_UNKNOWN,
        VV_PIXFMT_NV12,
        VV_PIXFMT_YUV420,
        VV_PIXFMT_YVU420,
        VV_PIXFMT_ARGB8888,
        VV_PIXFMT_BGRA8888
    } VV_PIXEL_FORMAT;

    /* An empty snapshot is a successful query. Indexes include busy devices
     * and are local to the selected role and snapshot. */
    VV_RESULT VioVideoListDevices(VV_DEVICE_TYPE type, VV_DEVICE_LIST **list, size_t *count);
    VV_RESULT VioVideoOpen(const VV_DEVICE_LIST *list, size_t index, VV_DEVICE **device);
    void VioVideoFreeDeviceList(VV_DEVICE_LIST *list);
    void VioVideoClose(VV_DEVICE *device);

    typedef struct VV_STREAM VV_STREAM;

    typedef struct
    {
        VV_CODEC codec;
        VV_PIXEL_FORMAT pixel_format;
        unsigned int width, height;
        /* Encoder input bytes per row, or zero for the natural stride.
         * Leave zero for decoding. */
        unsigned int stride;
    } VV_STREAM_PARAMS;

    typedef struct
    {
        VV_PIXEL_FORMAT pixel_format;
        unsigned int width, height, stride; /* allocated picture layout */
        size_t frame_size;
        unsigned int left, top, visible_width, visible_height;
    } VV_OUTPUT_FORMAT;

#define VV_FRAME_FLAG_I            1u
#define VV_FRAME_FLAG_P            2u
#define VV_FRAME_FLAG_B            4u
#define VV_FRAME_FLAG_SIZE_UNKNOWN 8u /* validate the packet within capacity, size is zero */

    typedef struct
    {
        void *data;
        size_t capacity;
    } VV_INPUT_BUFFER;

    typedef struct
    {
        const void *data;
        size_t capacity;             /* readable extent of the mapping */
        size_t size;                 /* valid bytes */
        unsigned int input_warnings; /* since previous output, also valid on EOF */
        unsigned int flags;          /* VV_FRAME_FLAG_* */
    } VV_OUTPUT_BUFFER;

    /* Serialize calls. Return each original descriptor unchanged. Never
     * free its data. After a stream I/O error, protocol error or format
     * change, destroy the stream without resubmitting outstanding input. */
    VV_RESULT VioVideoCreateStream(VV_DEVICE *device, const VV_STREAM_PARAMS *params, VV_STREAM **stream);
    /* Consumes the stream and invalidates all views, including on error.
     * On failure close and reopen the device before creating a new stream. */
    VV_RESULT VioVideoDestroyStream(VV_STREAM *stream);

    /* Poll with zero, wait indefinitely with a negative timeout. Finish
     * reading borrowed output first. On NO_BUFFER, consume available
     * output before retrying. Submit the full capacity for raw input or
     * the valid byte count for compressed input. Invalid arguments leave
     * the loan intact. Stop using the pointer after submit or release. */
    VV_RESULT VioVideoAcquireInput(VV_STREAM *stream, VV_INPUT_BUFFER *input, int timeout_ms);
    VV_RESULT VioVideoSubmitInput(VV_STREAM *stream, VV_INPUT_BUFFER *input, size_t size);
    /* Return unused input without queuing it. A successful submission
     * already returns the loan and cannot be withdrawn. */
    VV_RESULT VioVideoReleaseInput(VV_STREAM *stream, VV_INPUT_BUFFER *input);

    /* Decoder layout after the first successful submission. */
    VV_RESULT VioVideoGetOutputFormat(VV_STREAM *stream, VV_OUTPUT_FORMAT *format);

    /* Only VV_OK lends a read-only view until ReleaseOutput. NO_DATA
     * means a poll found no output. EOF does not lend a view. Warnings
     * refer to completed inputs and need not concern this picture. */
    VV_RESULT VioVideoAcquireOutput(VV_STREAM *stream, VV_OUTPUT_BUFFER *output, int timeout_ms);
    VV_RESULT VioVideoReleaseOutput(VV_STREAM *stream, VV_OUTPUT_BUFFER *output);

    /* Return both loans. On NO_BUFFER, consume output and retry drain.
     * On success read through EOF. UNSUPPORTED means the encoder rejected
     * drain and all inputs completed. Delayed packets may be missing. */
    VV_RESULT VioVideoDrain(VV_STREAM *stream);

#ifdef __cplusplus
}
#endif
#endif /* VVIOVIDEO_H */
