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

#ifndef VVCLI_H
#define VVCLI_H

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include "vviovideo.h"

static void ReportError(const char *operation, int status)
{
    if (status == VV_ERROR_IO)
    {
        DWORD error = GetLastError();
        fprintf(stderr, "%s failed (%d), Windows error %lu\n", operation, status, error);
    }
    else
    {
        fprintf(stderr, "%s failed (%d)\n", operation, status);
    }
}

static int ParseNumber(const char *text, unsigned long *value)
{
    char *end;
    errno = 0;
    *value = strtoul(text, &end, 10);
    return *text >= '0' && *text <= '9' && !*end && errno != ERANGE;
}

static int ParseDeviceIndex(int *argc, char ***argv, unsigned long *index)
{
    if (*argc >= 3 && !strcmp((*argv)[1], "--device"))
    {
        if (!ParseNumber((*argv)[2], index))
        {
            fprintf(stderr, "invalid device index\n");
            return 0;
        }
        *argc -= 2;
        *argv += 2;
    }
    return 1;
}

static int ListDevices(VV_DEVICE_TYPE type)
{
    size_t count, i;
    VV_DEVICE_LIST *list;
    VV_RESULT rc = VioVideoListDevices(type, &list, &count);
    if (rc != VV_OK)
    {
        ReportError("device enumeration", rc);
        return 1;
    }
    for (i = 0; i < count; i++)
    {
        printf("%zu  %s\n", i, type == VV_ENCODER ? "encoder" : "decoder");
    }
    VioVideoFreeDeviceList(list);
    return 0;
}

static VV_DEVICE *OpenDevice(VV_DEVICE_TYPE type, unsigned long index)
{
    size_t count;
    VV_DEVICE_LIST *list;
    VV_RESULT rc = VioVideoListDevices(type, &list, &count);
    VV_DEVICE *device;
    if (rc != VV_OK)
    {
        ReportError("device enumeration", rc);
        return NULL;
    }
    rc = VioVideoOpen(list, index, &device);
    if (rc != VV_OK)
    {
        fprintf(stderr, "cannot open device %lu of %zu (%d)\n", index, count, rc);
    }
    VioVideoFreeDeviceList(list);
    return device;
}
#endif
