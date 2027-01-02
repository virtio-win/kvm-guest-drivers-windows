/*
 * Public GUID definitions for the viovideo driver.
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
#ifndef PUBLIC_H
#define PUBLIC_H

#include <initguid.h>

/* {E1C31460-3911-4AB3-B003-AF235A9A2446} - virtio video decoder device interface */
DEFINE_GUID(GUID_DEVINTERFACE_VIOVIDEO, 0xe1c31460, 0x3911, 0x4ab3, 0xb0, 0x03, 0xaf, 0x23, 0x5a, 0x9a, 0x24, 0x46);

/* {D8988DC2-5B81-4CF9-B6C5-E561C5698192} - virtio video encoder device interface */
DEFINE_GUID(GUID_DEVINTERFACE_VIOVIDEO_ENCODER,
            0xd8988dc2,
            0x5b81,
            0x4cf9,
            0xb6,
            0xc5,
            0xe5,
            0x61,
            0xc5,
            0x69,
            0x81,
            0x92);

#endif
