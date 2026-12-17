/*
 * Copyright (C) 2024 Red Hat, Inc.
 * Copyright (C) 2026 Zededa, Inc.
 *
 * Written By: Vadim Rozenfeld <vrozenfe@redhat.com>
 *             Mikhail Malyshev <mike.malyshev@gmail.com>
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

#include "edid.h"

static const UCHAR EdidHeader[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};

#define CTA_EXTENSION_TAG         0x02
#define CTA_VIDEO_DATA_BLOCK      2
#define DISPLAYID_EXTENSION_TAG   0x70
// Detailed timing data blocks: Type I (DisplayID 1.3) and Type VII (DisplayID 2.0), 20 bytes per timing.
#define DISPLAYID_TYPE_I_TIMING   0x03
#define DISPLAYID_TYPE_VII_TIMING 0x22
#define DISPLAYID_TIMING_SIZE     20
#define DETAILED_DESCRIPTOR_SIZE  18

// A timing that one bit of an EDID announces.
typedef struct _EDID_BIT_MODE
{
    UCHAR Byte;
    UCHAR Bit;
    USHORT Width;
    USHORT Height;
    USHORT Rate;
} EDID_BIT_MODE;

// clang-format off
// Established Timings I and II and the manufacturer's timing: base block bytes 35-37 (E-EDID 1.4, Table 3.18). Byte
// 36 bit 4, 1024x768 at 87 Hz, is interlaced and left out.
static const EDID_BIT_MODE EstablishedModes[] = {
    {35, 7, 720, 400, 70},   {35, 6, 720, 400, 88},   {35, 5, 640, 480, 60},   {35, 4, 640, 480, 67},
    {35, 3, 640, 480, 72},   {35, 2, 640, 480, 75},   {35, 1, 800, 600, 56},   {35, 0, 800, 600, 60},
    {36, 7, 800, 600, 72},   {36, 6, 800, 600, 75},   {36, 5, 832, 624, 75},   {36, 3, 1024, 768, 60},
    {36, 2, 1024, 768, 70},  {36, 1, 1024, 768, 75},  {36, 0, 1280, 1024, 75}, {37, 7, 1152, 870, 75},
};

// Established Timings III: bytes 6-11 of a display descriptor with tag 0xF7 (E-EDID 1.4, Table 3.30).
static const EDID_BIT_MODE EstablishedModes3[] = {
    {6, 7, 640, 350, 85},    {6, 6, 640, 400, 85},    {6, 5, 720, 400, 85},    {6, 4, 640, 480, 85},
    {6, 3, 848, 480, 60},    {6, 2, 800, 600, 85},    {6, 1, 1024, 768, 85},   {6, 0, 1152, 864, 75},
    {7, 7, 1280, 768, 60},   {7, 6, 1280, 768, 60},   {7, 5, 1280, 768, 75},   {7, 4, 1280, 768, 85},
    {7, 3, 1280, 960, 60},   {7, 2, 1280, 960, 85},   {7, 1, 1280, 1024, 60},  {7, 0, 1280, 1024, 85},
    {8, 7, 1360, 768, 60},   {8, 6, 1440, 900, 60},   {8, 5, 1440, 900, 60},   {8, 4, 1440, 900, 75},
    {8, 3, 1440, 900, 85},   {8, 2, 1400, 1050, 60},  {8, 1, 1400, 1050, 60},  {8, 0, 1400, 1050, 75},
    {9, 7, 1400, 1050, 85},  {9, 6, 1680, 1050, 60},  {9, 5, 1680, 1050, 60},  {9, 4, 1680, 1050, 75},
    {9, 3, 1680, 1050, 85},  {9, 2, 1600, 1200, 60},  {9, 1, 1600, 1200, 65},  {9, 0, 1600, 1200, 70},
    {10, 7, 1600, 1200, 75}, {10, 6, 1600, 1200, 85}, {10, 5, 1792, 1344, 60}, {10, 4, 1792, 1344, 75},
    {10, 3, 1856, 1392, 60}, {10, 2, 1856, 1392, 75}, {10, 1, 1920, 1200, 60}, {10, 0, 1920, 1200, 60},
    {11, 7, 1920, 1200, 75}, {11, 6, 1920, 1200, 85}, {11, 5, 1920, 1440, 60}, {11, 4, 1920, 1440, 75},
};

typedef struct _EDID_VIC_MODE
{
    UCHAR Vic;
    USHORT Width;
    USHORT Height;
    USHORT Rate;
} EDID_VIC_MODE;

// CTA-861 Video Identification Codes with progressive scan, with the active area Linux's drm_edid.c gives them and
// their field rate (CTA-861-G, Table 3), the 59.94 Hz family as 60. Interlaced VICs, and the ones drm_edid.c marks
// double-clocked, are left out.
static const EDID_VIC_MODE VicModes[] = {
    {1, 640, 480, 60},      {2, 720, 480, 60},      {3, 720, 480, 60},      {4, 1280, 720, 60},
    {12, 2880, 240, 60},    {13, 2880, 240, 60},    {14, 1440, 480, 60},    {15, 1440, 480, 60},
    {16, 1920, 1080, 60},   {17, 720, 576, 50},     {18, 720, 576, 50},     {19, 1280, 720, 50},
    {27, 2880, 288, 50},    {28, 2880, 288, 50},    {29, 1440, 576, 50},    {30, 1440, 576, 50},
    {31, 1920, 1080, 50},   {32, 1920, 1080, 24},   {33, 1920, 1080, 25},   {34, 1920, 1080, 30},
    {35, 2880, 480, 60},    {36, 2880, 480, 60},    {37, 2880, 576, 50},    {38, 2880, 576, 50},
    {41, 1280, 720, 100},   {42, 720, 576, 100},    {43, 720, 576, 100},    {47, 1280, 720, 120},
    {48, 720, 480, 120},    {49, 720, 480, 120},    {52, 720, 576, 200},    {53, 720, 576, 200},
    {56, 720, 480, 240},    {57, 720, 480, 240},    {60, 1280, 720, 24},    {61, 1280, 720, 25},
    {62, 1280, 720, 30},    {63, 1920, 1080, 120},  {64, 1920, 1080, 100},  {65, 1280, 720, 24},
    {66, 1280, 720, 25},    {67, 1280, 720, 30},    {68, 1280, 720, 50},    {69, 1280, 720, 60},
    {70, 1280, 720, 100},   {71, 1280, 720, 120},   {72, 1920, 1080, 24},   {73, 1920, 1080, 25},
    {74, 1920, 1080, 30},   {75, 1920, 1080, 50},   {76, 1920, 1080, 60},   {77, 1920, 1080, 100},
    {78, 1920, 1080, 120},  {79, 1680, 720, 24},    {80, 1680, 720, 25},    {81, 1680, 720, 30},
    {82, 1680, 720, 50},    {83, 1680, 720, 60},    {84, 1680, 720, 100},   {85, 1680, 720, 120},
    {86, 2560, 1080, 24},   {87, 2560, 1080, 25},   {88, 2560, 1080, 30},   {89, 2560, 1080, 50},
    {90, 2560, 1080, 60},   {91, 2560, 1080, 100},  {92, 2560, 1080, 120},  {93, 3840, 2160, 24},
    {94, 3840, 2160, 25},   {95, 3840, 2160, 30},   {96, 3840, 2160, 50},   {97, 3840, 2160, 60},
    {98, 4096, 2160, 24},   {99, 4096, 2160, 25},   {100, 4096, 2160, 30},  {101, 4096, 2160, 50},
    {102, 4096, 2160, 60},  {103, 3840, 2160, 24},  {104, 3840, 2160, 25},  {105, 3840, 2160, 30},
    {106, 3840, 2160, 50},  {107, 3840, 2160, 60},  {108, 1280, 720, 48},   {109, 1280, 720, 48},
    {110, 1680, 720, 48},   {111, 1920, 1080, 48},  {112, 1920, 1080, 48},  {113, 2560, 1080, 48},
    {114, 3840, 2160, 48},  {115, 4096, 2160, 48},  {116, 3840, 2160, 48},  {117, 3840, 2160, 100},
    {118, 3840, 2160, 120}, {119, 3840, 2160, 100}, {120, 3840, 2160, 120}, {121, 5120, 2160, 24},
    {122, 5120, 2160, 25},  {123, 5120, 2160, 30},  {124, 5120, 2160, 48},  {125, 5120, 2160, 50},
    {126, 5120, 2160, 60},  {127, 5120, 2160, 100}, {193, 5120, 2160, 120}, {194, 7680, 4320, 24},
    {195, 7680, 4320, 25},  {196, 7680, 4320, 30},  {197, 7680, 4320, 48},  {198, 7680, 4320, 50},
    {199, 7680, 4320, 60},  {200, 7680, 4320, 100}, {201, 7680, 4320, 120}, {202, 7680, 4320, 24},
    {203, 7680, 4320, 25},  {204, 7680, 4320, 30},  {205, 7680, 4320, 48},  {206, 7680, 4320, 50},
    {207, 7680, 4320, 60},  {208, 7680, 4320, 100}, {209, 7680, 4320, 120}, {210, 10240, 4320, 24},
    {211, 10240, 4320, 25}, {212, 10240, 4320, 30}, {213, 10240, 4320, 48}, {214, 10240, 4320, 50},
    {215, 10240, 4320, 60}, {216, 10240, 4320, 100}, {217, 10240, 4320, 120}, {218, 4096, 2160, 100},
    {219, 4096, 2160, 120},
};
// clang-format on

// The mode list being built: each timing once, at most Max of them.
typedef struct _EDID_MODE_LIST
{
    PEDID_MODE Modes;
    ULONG Count;
    ULONG Max;
} EDID_MODE_LIST;

static void AddMode(EDID_MODE_LIST *list, ULONG width, ULONG height, ULONG rate)
{
    if (width == 0 || height == 0 || width > MAXUSHORT || height > MAXUSHORT || rate == 0 || rate > MAXUSHORT)
    {
        return;
    }
    for (ULONG i = 0; i < list->Count; i++)
    {
        if (list->Modes[i].XResolution == width && list->Modes[i].YResolution == height &&
            list->Modes[i].RefreshRate == rate)
        {
            return;
        }
    }
    if (list->Count < list->Max)
    {
        list->Modes[list->Count].XResolution = (USHORT)width;
        list->Modes[list->Count].YResolution = (USHORT)height;
        list->Modes[list->Count].RefreshRate = (USHORT)rate;
        list->Count++;
    }
}

static void AddBitModes(EDID_MODE_LIST *list, const UCHAR *bytes, const EDID_BIT_MODE *table, ULONG count)
{
    for (ULONG i = 0; i < count; i++)
    {
        if (bytes[table[i].Byte] & (1 << table[i].Bit))
        {
            AddMode(list, table[i].Width, table[i].Height, table[i].Rate);
        }
    }
}

// The refresh rate of a timing, to the nearest Hz: its pixel clock in kHz over its total pixels a frame.
static ULONG TimingRate(ULONG pixelClockKhz, ULONG totalWidth, ULONG totalHeight)
{
    ULONG64 total = (ULONG64)totalWidth * totalHeight;
    if (total == 0)
    {
        return 0;
    }
    return (ULONG)(((ULONG64)pixelClockKhz * 1000 + total / 2) / total);
}

// A 2-byte standard timing: its width, the aspect ratio in bits 7-6 of the second byte and the refresh rate less 60
// in bits 5-0 (E-EDID 1.4, 3.9). Aspect ratio 00 means 16:10 from EDID 1.3 on and 1:1 before.
static void AddStandardTiming(EDID_MODE_LIST *list, const UCHAR *timing, UCHAR revision)
{
    if (timing[0] == 0x00 || (timing[0] == 0x01 && timing[1] == 0x01))
    {
        return; // unused
    }
    ULONG width = (timing[0] + 31) * 8;
    ULONG height;
    switch (timing[1] >> 6)
    {
        case 0:
            height = revision >= 3 ? width * 10 / 16 : width;
            break;
        case 1:
            height = width * 3 / 4;
            break;
        case 2:
            height = width * 4 / 5;
            break;
        default:
            height = width * 9 / 16;
            break;
    }
    AddMode(list, width, height, (timing[1] & 0x3F) + 60);
}

// An 18-byte detailed timing descriptor (E-EDID 1.4, 3.10.2): the pixel clock in 10 kHz units, then the active and
// blanking pixels and lines. False for a display descriptor, whose pixel clock is 0.
static bool GetDetailedTiming(const UCHAR *descriptor, EDID_MODE *mode, bool *interlaced)
{
    ULONG pixelClock = descriptor[0] | (descriptor[1] << 8);
    if (pixelClock == 0)
    {
        return false;
    }
    ULONG hActive = descriptor[2] | ((descriptor[4] & 0xF0) << 4);
    ULONG hBlank = descriptor[3] | ((descriptor[4] & 0x0F) << 8);
    ULONG vActive = descriptor[5] | ((descriptor[7] & 0xF0) << 4);
    ULONG vBlank = descriptor[6] | ((descriptor[7] & 0x0F) << 8);
    mode->XResolution = (USHORT)hActive;
    mode->YResolution = (USHORT)vActive;
    mode->RefreshRate = (USHORT)TimingRate(pixelClock * 10, hActive + hBlank, vActive + vBlank);
    *interlaced = (descriptor[17] & 0x80) != 0;
    return true;
}

static void ParseBaseBlock(EDID_MODE_LIST *list, const UCHAR *base, EDID_MODE *preferred)
{
    UCHAR revision = base[EDID_OFFSET_REVISION];

    AddBitModes(list, base, EstablishedModes, ARRAYSIZE(EstablishedModes));
    for (ULONG offset = 38; offset < 54; offset += 2)
    {
        AddStandardTiming(list, base + offset, revision);
    }

    for (ULONG offset = 54; offset < EDID_OFFSET_EXTENSIONS; offset += DETAILED_DESCRIPTOR_SIZE)
    {
        const UCHAR *descriptor = base + offset;
        EDID_MODE mode = {0};
        bool interlaced = false;

        if (GetDetailedTiming(descriptor, &mode, &interlaced))
        {
            if (interlaced)
            {
                continue;
            }
            // The first detailed timing is the preferred one: always from EDID 1.4 on, before that when the
            // feature byte says so.
            if (offset == 54 && (revision >= 4 || (base[EDID_OFFSET_FEATURES] & 0x02)))
            {
                *preferred = mode;
            }
            AddMode(list, mode.XResolution, mode.YResolution, mode.RefreshRate);
            continue;
        }
        switch (descriptor[3])
        {
            case 0xF7: // Established Timings III
                AddBitModes(list, descriptor, EstablishedModes3, ARRAYSIZE(EstablishedModes3));
                break;
            case 0xFA: // six more standard timings
                for (ULONG i = 5; i < 17; i += 2)
                {
                    AddStandardTiming(list, descriptor + i, revision);
                }
                break;
        }
    }
}

static void AddVic(EDID_MODE_LIST *list, UCHAR svd)
{
    // SVDs 129-192 carry VICs 1-64 with the native flag in bit 7; every other value is the VIC itself.
    UCHAR vic = (svd >= 129 && svd <= 192) ? (svd & 0x7F) : svd;
    for (ULONG i = 0; i < ARRAYSIZE(VicModes); i++)
    {
        if (VicModes[i].Vic == vic)
        {
            AddMode(list, VicModes[i].Width, VicModes[i].Height, VicModes[i].Rate);
            return;
        }
    }
}

static void ParseCtaExtension(EDID_MODE_LIST *list, const UCHAR *ext)
{
    // Byte 2: where the detailed timings start. 0: neither data blocks nor detailed timings; 4: no data blocks;
    // 127: data blocks up to the checksum and no detailed timings.
    ULONG dtdOffset = ext[2];
    if (dtdOffset < 4 || dtdOffset > EDID_OFFSET_CHECKSUM)
    {
        return;
    }
    // The data block collection exists from revision 3 on: a header byte (tag in bits 7-5, length in bits 4-0) and
    // the payload.
    if (ext[1] >= 3)
    {
        for (ULONG offset = 4; offset < dtdOffset;)
        {
            ULONG tag = ext[offset] >> 5;
            ULONG length = ext[offset] & 0x1F;
            if (offset + 1 + length > dtdOffset)
            {
                break;
            }
            if (tag == CTA_VIDEO_DATA_BLOCK)
            {
                for (ULONG i = 1; i <= length; i++)
                {
                    AddVic(list, ext[offset + i]);
                }
            }
            offset += 1 + length;
        }
    }
    for (ULONG offset = dtdOffset; offset + DETAILED_DESCRIPTOR_SIZE <= EDID_OFFSET_CHECKSUM;
         offset += DETAILED_DESCRIPTOR_SIZE)
    {
        EDID_MODE mode = {0};
        bool interlaced = false;
        // A display descriptor, or padding, may come before a timing: QEMU continues its descriptors here.
        if (GetDetailedTiming(ext + offset, &mode, &interlaced) && !interlaced)
        {
            AddMode(list, mode.XResolution, mode.YResolution, mode.RefreshRate);
        }
    }
}

static void ParseDisplayIdExtension(EDID_MODE_LIST *list, const UCHAR *ext, EDID_MODE *preferred)
{
    // The section: version, payload length, product type, extension count, the data blocks, a checksum byte.
    ULONG end = 5 + ext[2];
    if (end >= EDID_OFFSET_CHECKSUM)
    {
        return;
    }
    // The section has a checksum of its own, from the version byte to the checksum byte.
    UCHAR sum = 0;
    for (ULONG i = 1; i <= end; i++)
    {
        sum += ext[i];
    }
    if (sum != 0)
    {
        return;
    }
    // A data block: tag, revision, payload length, payload.
    for (ULONG offset = 5; offset + 3 <= end;)
    {
        UCHAR tag = ext[offset];
        ULONG length = ext[offset + 2];
        if (offset + 3 + length > end)
        {
            break;
        }
        if (tag == DISPLAYID_TYPE_I_TIMING || tag == DISPLAYID_TYPE_VII_TIMING)
        {
            // A Type VII timing has as many bytes beyond 20 as bits 6:4 of the revision byte say. From block revision 2
            // bit 7 of byte 3 means YCbCr 4:2:0 instead of preferred (edid-decode, parse-displayid-block.cpp).
            UCHAR revision = ext[offset + 1];
            ULONG size = DISPLAYID_TIMING_SIZE + (tag == DISPLAYID_TYPE_VII_TIMING ? (revision & 0x70) >> 4 : 0);
            bool preferredBit = (revision & 0x07) < 2;
            for (ULONG t = offset + 3; t + size <= offset + 3 + length; t += size)
            {
                const UCHAR *timing = ext + t;
                // Bytes 0-2: the pixel clock, less 1, in 10 kHz units for Type I and 1 kHz for Type VII. Byte 3: bit 7
                // preferred (see above), bit 4 interlaced. Active and blanking pixels and lines are stored minus 1.
                if (timing[3] & 0x10)
                {
                    continue;
                }
                ULONG pixelClock = (timing[0] | (timing[1] << 8) | (timing[2] << 16)) + 1;
                ULONG width = (timing[4] | (timing[5] << 8)) + 1;
                ULONG hBlank = (timing[6] | (timing[7] << 8)) + 1;
                ULONG height = (timing[12] | (timing[13] << 8)) + 1;
                ULONG vBlank = (timing[14] | (timing[15] << 8)) + 1;
                ULONG rate = TimingRate(tag == DISPLAYID_TYPE_VII_TIMING ? pixelClock : pixelClock * 10,
                                        width + hBlank,
                                        height + vBlank);
                if (preferredBit && (timing[3] & 0x80) && preferred->XResolution == 0 && width <= MAXUSHORT &&
                    height <= MAXUSHORT && rate <= MAXUSHORT)
                {
                    preferred->XResolution = (USHORT)width;
                    preferred->YResolution = (USHORT)height;
                    preferred->RefreshRate = (USHORT)rate;
                }
                AddMode(list, width, height, rate);
            }
        }
        offset += 3 + length;
    }
}

static bool BlockChecksumOk(const UCHAR *block)
{
    UCHAR sum = 0;
    for (ULONG i = 0; i < EDID_BLOCK_SIZE; i++)
    {
        sum += block[i];
    }
    return sum == 0;
}

ULONG EdidValidSize(const UCHAR *edid, ULONG size)
{
    if (edid == NULL || size < EDID_BLOCK_SIZE ||
        RtlCompareMemory(edid, EdidHeader, sizeof(EdidHeader)) != sizeof(EdidHeader) ||
        edid[EDID_OFFSET_VERSION] != 1 || !BlockChecksumOk(edid))
    {
        return 0;
    }
    ULONG blocks = 1;
    while (blocks <= edid[EDID_OFFSET_EXTENSIONS] && (blocks + 1) * EDID_BLOCK_SIZE <= size &&
           BlockChecksumOk(edid + blocks * EDID_BLOCK_SIZE))
    {
        blocks++;
    }
    return blocks * EDID_BLOCK_SIZE;
}

void EdidSetChecksum(UCHAR *block)
{
    UCHAR sum = 0;
    for (ULONG i = 0; i < EDID_OFFSET_CHECKSUM; i++)
    {
        sum += block[i];
    }
    block[EDID_OFFSET_CHECKSUM] = (UCHAR)(0x100 - sum);
}

ULONG EdidGetModes(const UCHAR *edid, ULONG size, PEDID_MODE modes, ULONG maxModes, PEDID_MODE preferred)
{
    EDID_MODE_LIST list = {modes, 0, maxModes};
    EDID_MODE displayIdPreferred = {0};

    preferred->XResolution = 0;
    preferred->YResolution = 0;
    preferred->RefreshRate = 0;
    if (size < EDID_BLOCK_SIZE)
    {
        return 0;
    }
    ParseBaseBlock(&list, edid, preferred);
    for (ULONG offset = EDID_BLOCK_SIZE; offset + EDID_BLOCK_SIZE <= size; offset += EDID_BLOCK_SIZE)
    {
        switch (edid[offset])
        {
            case CTA_EXTENSION_TAG:
                ParseCtaExtension(&list, edid + offset);
                break;
            case DISPLAYID_EXTENSION_TAG:
                ParseDisplayIdExtension(&list, edid + offset, &displayIdPreferred);
                break;
        }
    }
    // A display too large for a detailed timing descriptor states its preferred timing in DisplayID.
    if (preferred->XResolution == 0)
    {
        *preferred = displayIdPreferred;
    }
    return list.Count;
}

// clang-format off
UCHAR g_gpu_edid[EDID_V1_BLOCK_SIZE] = {
    0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF ,0xFF, 0x00, // Header
    0x49, 0x14,                                     // Manufacturef Id
    0x34, 0x12,                                     // Manufacturef product code
    0x00, 0x00, 0x00, 0x00,                         // serial number
    0xff, 0x1d,                                     // year of manufacture
    0x01,                                           // EDID version
    0x04,                                           // EDID revision
    0xa3,                                           // VideoInputDefinition digital, 8-bit, HDMI
    0x00,                                           //MaximumHorizontalImageSize
    0x00,                                           //MaximumVerticallImageSize
    0x78,                                           //DisplayTransferCharacteristics
    0x22,                                           //FeatureSupport
    0xEE, 0x95, 0xA3, 0x54, 0x4C,                   //ColorCharacteristics
    0x99, 0x26, 0x0F, 0x50, 0x54,
    0x00, 0x00,                                     //EstablishedTimings
    0x00,                                           //ManufacturerTimings
    0x01, 0x01,                                     //StandardTimings[8]
    0x01, 0x01,
    0x01, 0x01,
    0x01, 0x01,
    0x01, 0x01,
    0x01, 0x01,
    0x01, 0x01,
    0x01, 0x01,
    0x6c, 0x20, 0x80, 0x30, 0x42, 0x00,             // Descriptor 1
    0x32, 0x30, 0x40, 0xc0, 0x13, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x1e,
    0x00, 0x00, 0x00, 0xFD, 0x00, 0x32,             // Descriptor 2
    0x7d, 0x1e, 0xa0, 0x78, 0x01, 0x0a,
    0x20, 0x20 ,0x20, 0x20, 0x20, 0x20,
    0x00, 0x00, 0x00, 0x10, 0x00, 0x00,             // Descriptor 3
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x10, 0x00, 0x00,             // Descriptor 4
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00,                                           // Number of Extentions
    0x00                                            // CheckSum
};
// clang-format on
