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

/*
 * Example user of the vviovideo helper library: decodes a bitstream
 * through the viovideo driver and writes the raw frames.
 *
 * Use codec and pixel format names, for example fwht yuv420.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

#include "vviovideo.h"
#include "vvcli.h"

static VV_CODEC Codec(const char *text)
{
    if (!_stricmp(text, "mpeg2"))
    {
        return VV_CODEC_MPEG2;
    }
    if (!_stricmp(text, "mpeg4"))
    {
        return VV_CODEC_MPEG4;
    }
    if (!_stricmp(text, "h264"))
    {
        return VV_CODEC_H264;
    }
    if (!_stricmp(text, "hevc"))
    {
        return VV_CODEC_HEVC;
    }
    if (!_stricmp(text, "vp8"))
    {
        return VV_CODEC_VP8;
    }
    if (!_stricmp(text, "vp9"))
    {
        return VV_CODEC_VP9;
    }
    if (!_stricmp(text, "fwht"))
    {
        return VV_CODEC_FWHT;
    }
    return VV_CODEC_UNKNOWN;
}

static VV_PIXEL_FORMAT PixelFormat(const char *text)
{
    if (!_stricmp(text, "nv12"))
    {
        return VV_PIXFMT_NV12;
    }
    if (!_stricmp(text, "yuv420"))
    {
        return VV_PIXFMT_YUV420;
    }
    if (!_stricmp(text, "yvu420"))
    {
        return VV_PIXFMT_YVU420;
    }
    if (!_stricmp(text, "bgra8888"))
    {
        return VV_PIXFMT_BGRA8888;
    }
    if (!_stricmp(text, "argb8888"))
    {
        return VV_PIXFMT_ARGB8888;
    }
    return VV_PIXFMT_UNKNOWN;
}

/* Consume available frames between submissions, then wait for EOS on drain. */
static int WriteFrames(VV_STREAM *stream,
                       FILE *output,
                       VV_OUTPUT_BUFFER *frame,
                       unsigned int *frames,
                       unsigned int *warnings,
                       int drain)
{
    for (;;)
    {
        int rc = VioVideoAcquireOutput(stream, frame, drain ? 10000 : 0);
        if (rc == VV_OK || rc == VV_ERROR_EOF)
        {
            *warnings += frame->input_warnings;
        }
        if (rc != VV_OK)
        {
            if (rc == (drain ? VV_ERROR_EOF : VV_ERROR_NO_DATA))
            {
                return 0;
            }
            ReportError("receiving frame", rc);
            return 1;
        }
        if (fwrite(frame->data, 1, frame->size, output) != frame->size)
        {
            perror("writing decoded frame");
            return 1;
        }
        rc = VioVideoReleaseOutput(stream, frame);
        if (rc != VV_OK)
        {
            ReportError("releasing frame", rc);
            return 1;
        }
        (*frames)++;
    }
}

int main(int argc, char **argv)
{
    VV_STREAM_PARAMS params = {VV_CODEC_FWHT, VV_PIXFMT_YUV420, 640, 480};
    VV_DEVICE *device = NULL;
    unsigned long index = 0;
    VV_STREAM *stream = NULL;
    VV_OUTPUT_BUFFER frame = {0};
    VV_OUTPUT_FORMAT layout = {0};
    FILE *input = NULL, *sizes = NULL, *output = NULL;
    char path[1024];
    VV_INPUT_BUFFER buffer = {0};
    long long remaining, chunk;
    unsigned int frames = 0, submitted = 0, warnings = 0;
    int result = 1, created = 0, n, rc;

    if (argc == 2 && !strcmp(argv[1], "--list"))
    {
        return ListDevices(VV_DECODER);
    }
    if (!ParseDeviceIndex(&argc, &argv, &index))
    {
        return 1;
    }
    if (argc != 3 && argc != 7)
    {
        fprintf(stderr, "usage: vvdecode --list | [--device N] input output.yuv [codec pixel_format width height]\n");
        return 1;
    }
    if (argc == 7)
    {
        unsigned long width, height;
        params.codec = Codec(argv[3]);
        params.pixel_format = PixelFormat(argv[4]);
        if (!params.codec || !params.pixel_format || !ParseNumber(argv[5], &width) || !ParseNumber(argv[6], &height) ||
            !width || !height || width > 16384 || height > 16384)
        {
            fprintf(stderr, "invalid format or dimensions\n");
            return 1;
        }
        params.width = width;
        params.height = height;
    }
    n = snprintf(path, sizeof(path), "%s.sizes", argv[1]);
    if (n < 0 || (size_t)n >= sizeof(path))
    {
        return 1;
    }
    input = fopen(argv[1], "rb");
    if (input == NULL || _fseeki64(input, 0, SEEK_END) != 0 || (remaining = _ftelli64(input)) <= 0 ||
        _fseeki64(input, 0, SEEK_SET) != 0)
    {
        fprintf(stderr, "invalid or empty input: %s\n", argv[1]);
        goto Out;
    }
    sizes = fopen(path, "r");
    device = OpenDevice(VV_DECODER, index);
    if (!device)
    {
        goto Out;
    }
    rc = VioVideoCreateStream(device, &params, &stream);
    if (rc != VV_OK)
    {
        ReportError("decoder setup", rc);
        goto Out;
    }
    output = fopen(argv[2], "wbx");
    if (output == NULL)
    {
        fprintf(stderr, "cannot create new output file: %s\n", argv[2]);
        goto Out;
    }

    created = 1;
    while (remaining > 0)
    {
        rc = VioVideoAcquireInput(stream, &buffer, 10000);
        if (rc == VV_ERROR_NO_BUFFER)
        {
            if (WriteFrames(stream, output, &frame, &frames, &warnings, 0))
            {
                goto Out;
            }
            continue;
        }
        if (rc != VV_OK)
        {
            ReportError("acquiring input", rc);
            goto Out;
        }
        chunk = remaining;
        if ((sizes != NULL && fscanf(sizes, "%lld", &chunk) != 1) || chunk <= 0 || chunk > remaining ||
            (unsigned long long)chunk > buffer.capacity || fread(buffer.data, 1, (size_t)chunk, input) != (size_t)chunk)
        {
            VioVideoReleaseInput(stream, &buffer);
            fprintf(stderr, "bad frame length at frame %u (check %s)\n", submitted, path);
            goto Out;
        }
        rc = VioVideoSubmitInput(stream, &buffer, (size_t)chunk);
        if (rc != VV_OK)
        {
            ReportError("submitting input", rc);
            goto Out;
        }
        if (!submitted)
        {
            rc = VioVideoGetOutputFormat(stream, &layout);
            if (rc != VV_OK)
            {
                ReportError("querying output format", rc);
                goto Out;
            }
        }
        if (WriteFrames(stream, output, &frame, &frames, &warnings, 0))
        {
            goto Out;
        }
        submitted++;
        remaining -= chunk;
    }
    if (sizes != NULL && (fscanf(sizes, " %*c") != EOF || ferror(sizes)))
    {
        fprintf(stderr, "trailing frame lengths in %s\n", path);
        goto Out;
    }
    while ((rc = VioVideoDrain(stream)) == VV_ERROR_NO_BUFFER)
    {
        if (WriteFrames(stream, output, &frame, &frames, &warnings, 0))
        {
            goto Out;
        }
    }
    if (rc != VV_OK)
    {
        ReportError("decoder drain", rc);
        goto Out;
    }
    if (WriteFrames(stream, output, &frame, &frames, &warnings, 1) || frames == 0)
    {
        goto Out;
    }
    if (params.codec == VV_CODEC_FWHT && frames != submitted)
    {
        fprintf(stderr, "expected %u FWHT frames, received %u\n", submitted, frames);
        goto Out;
    }
    result = 0;

Out:
    if (warnings)
    {
        fprintf(stderr, "warning: decoder flagged %u input buffers with ERR\n", warnings);
    }
    if (output != NULL && fclose(output) != 0)
    {
        perror("closing decoded output");
        result = 1;
    }
    if (sizes != NULL)
    {
        fclose(sizes);
    }
    if (input != NULL)
    {
        fclose(input);
    }
    rc = VioVideoDestroyStream(stream);
    if (rc != VV_OK)
    {
        ReportError("destroying stream", rc);
        result = 1;
    }
    VioVideoClose(device);
    if (result)
    {
        /* Only an exclusive create in this invocation may be undone. */
        if (created)
        {
            fprintf(stderr, "decode failed after %u frames\n", frames);
            if (remove(argv[2]) != 0)
            {
                perror("removing incomplete output");
            }
        }
        return result;
    }
    printf("decoded %u frames into %s (storage %ux%u, stride %u, visible %ux%u at %u,%u)\n",
           frames,
           argv[2],
           layout.width,
           layout.height,
           layout.stride,
           layout.visible_width,
           layout.visible_height,
           layout.left,
           layout.top);
    return 0;
}
