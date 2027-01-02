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
 * Encode tightly packed YUV420 frames with the virtio-video FWHT encoder.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vviovideo.h"
#include "vvcli.h"

#define VV_FWHT_HEADER 44u

static unsigned int ReadBe32(const BYTE *p)
{
    return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) | ((unsigned int)p[2] << 8) | p[3];
}

/* A stateful FWHT v3 packet contains one coded picture and its header. */
static size_t FwhtSize(const BYTE *p, size_t available, size_t reported, unsigned int width, unsigned int height)
{
    unsigned int payload;
    if (available < VV_FWHT_HEADER || ReadBe32(p) != 0x4f4f4f4f || ReadBe32(p + 4) != 0xffffffff ||
        ReadBe32(p + 8) != 3 || ReadBe32(p + 12) != width || ReadBe32(p + 16) != height)
    {
        return 0;
    }
    payload = ReadBe32(p + 40);
    /* A multiplanar device may leave the top-level bytesused at zero.
     * Use the in-band length only for a validated FWHT v3 picture. */
    if (!payload || payload > available - VV_FWHT_HEADER || (reported && reported != payload + VV_FWHT_HEADER))
    {
        return 0;
    }
    return VV_FWHT_HEADER + payload;
}

static unsigned int Dimension(const char *text)
{
    unsigned long n;
    return ParseNumber(text, &n) && n <= 16384 && !(n & 1) ? (unsigned int)n : 0;
}

int main(int argc, char **argv)
{
    VV_DEVICE *device = NULL;
    unsigned long index = 0;
    VV_STREAM *stream = NULL;
    FILE *input = NULL, *output = NULL, *sizes = NULL;
    VV_STREAM_PARAMS params = {0};
    VV_OUTPUT_BUFFER packet = {0};
    VV_INPUT_BUFFER raw = {0};
    unsigned int width, height, count = 0;
    char path[1024];
    unsigned int submitted = 0;
    size_t packedSize, n;
    int done = 0, created = 0, sizesCreated = 0;
    int rc, result = 1;

    if (argc == 2 && !strcmp(argv[1], "--list"))
    {
        return ListDevices(VV_ENCODER);
    }
    if (!ParseDeviceIndex(&argc, &argv, &index))
    {
        return 1;
    }
    if (argc != 5 || !(width = Dimension(argv[3])) || !(height = Dimension(argv[4])))
    {
        fprintf(stderr, "usage: vvencode --list | [--device N] input.yuv output.fwht width height\n");
        return 1;
    }
    rc = snprintf(path, sizeof(path), "%s.sizes", argv[2]);
    if (rc < 0 || (size_t)rc >= sizeof(path))
    {
        return 1;
    }
    device = OpenDevice(VV_ENCODER, index);
    if (!device)
    {
        goto Out;
    }
    params.codec = VV_CODEC_FWHT;
    params.pixel_format = VV_PIXFMT_YUV420;
    params.width = width;
    params.height = height;
    rc = VioVideoCreateStream(device, &params, &stream);
    if (rc != VV_OK)
    {
        ReportError("encoder setup", rc);
        goto Out;
    }
    /* The input file has no device padding between pictures. */
    packedSize = (size_t)width * height * 3 / 2;
    input = fopen(argv[1], "rb");
    if (!input || _fseeki64(input, 0, SEEK_END) != 0 || _ftelli64(input) <= 0 || _ftelli64(input) % packedSize ||
        _fseeki64(input, 0, SEEK_SET) != 0)
    {
        fprintf(stderr, "expected a nonempty file of whole YUV420 frames\n");
        goto Out;
    }
    output = fopen(argv[2], "wbx");
    if (output)
    {
        created = 1;
        sizes = fopen(path, "wx");
        sizesCreated = sizes != NULL;
    }
    if (!output || !sizes)
    {
        fprintf(stderr, "cannot create new output files\n");
        goto Out;
    }
    /* Fill available inputs, then consume output to make progress. */
    while (!done || count < submitted)
    {
        if (!done)
        {
            rc = VioVideoAcquireInput(stream, &raw, 15000);
            if (rc == VV_OK)
            {
                if (raw.capacity < packedSize)
                {
                    goto Out;
                }
                n = fread(raw.data, 1, packedSize, input);
                if (n != packedSize)
                {
                    VioVideoReleaseInput(stream, &raw);
                    if (n || !feof(input) || ferror(input) || !submitted)
                    {
                        goto Out;
                    }
                    done = 1;
                    continue;
                }
                memset((BYTE *)raw.data + packedSize, 0, raw.capacity - packedSize);
                rc = VioVideoSubmitInput(stream, &raw, raw.capacity);
                if (rc != VV_OK)
                {
                    ReportError("submitting frame", rc);
                    goto Out;
                }
                ++submitted;
                continue;
            }
            if (rc != VV_ERROR_NO_BUFFER)
            {
                ReportError("acquiring input", rc);
                goto Out;
            }
        }
        /* This sample expects one picture per input and no delayed packets. */
        rc = VioVideoAcquireOutput(stream, &packet, 15000);
        if (rc != VV_OK)
        {
            ReportError("receiving packet", rc);
            goto Out;
        }
        if (count >= submitted)
        {
            fprintf(stderr, "unexpected extra packet after %u frames\n", count);
            goto Out;
        }
        n = FwhtSize((const BYTE *)packet.data, packet.capacity, packet.size, width, height);
        if (!n)
        {
            fprintf(stderr, "invalid FWHT packet for frame %u\n", count);
            goto Out;
        }
        if (fwrite(packet.data, 1, n, output) != n || fprintf(sizes, "%zu\n", n) < 0)
        {
            perror("writing encoded packet");
            goto Out;
        }
        rc = VioVideoReleaseOutput(stream, &packet);
        if (rc != VV_OK)
        {
            ReportError("releasing packet", rc);
            goto Out;
        }
        ++count;
    }
    if (!count || !feof(input) || ferror(input))
    {
        goto Out;
    }
    rc = VioVideoDrain(stream);
    if (rc == VV_OK)
    {
        rc = VioVideoAcquireOutput(stream, &packet, 15000);
        if (rc != VV_ERROR_EOF)
        {
            fprintf(stderr, "expected end of stream after %u packets (%d)\n", count, rc);
            goto Out;
        }
    }
    else if (rc != VV_ERROR_UNSUPPORTED)
    {
        ReportError("encoder drain", rc);
        goto Out;
    }
    /* FWHT has no delayed packets here. We validated one packet per
     * frame and drain checked every input even if the device rejected it. */
    result = 0;

Out:
    rc = VioVideoDestroyStream(stream);
    if (rc != VV_OK)
    {
        ReportError("destroying stream", rc);
        result = 1;
    }
    if (input)
    {
        fclose(input);
    }
    if (output && fclose(output) != 0)
    {
        result = 1;
    }
    if (sizes && fclose(sizes) != 0)
    {
        result = 1;
    }
    if (!result)
    {
        printf("encoded %u frames into %s\n", count, argv[2]);
    }
    else
    {
        if (created)
        {
            remove(argv[2]);
        }
        if (sizesCreated)
        {
            remove(path);
        }
    }
    VioVideoClose(device);
    return result;
}
