/*
 * Public definitions for the viovideo driver (virtio-video device).
 *
 * The protocol definitions follow the virtio-video device specification
 * draft (virtio-comment, "Virtio Video Device", revision 3 extended with
 * GET/SET_PARAMS_EXT). The driver and user-mode clients share this header.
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
#ifndef _VIOVIDEO_H_
#define _VIOVIDEO_H_

#ifdef _KERNEL_MODE
#include <ntifs.h>
#else
#include <windows.h>
#endif

#pragma pack(push, 1)

#define VIRTIO_ID_VIDEO_ENC                   30 /* virtio video encoder */
#define VIRTIO_ID_VIDEO_DEC                   31 /* virtio video decoder */

/* Feature bits */
#define VIRTIO_VIDEO_F_RESOURCE_GUEST_PAGES   0
#define VIRTIO_VIDEO_F_RESOURCE_NON_CONTIG    1
#define VIRTIO_VIDEO_F_RESOURCE_VIRTIO_OBJECT 2

/* Image formats */
enum virtio_video_format
{
    /* Raw formats */
    VIRTIO_VIDEO_FORMAT_RAW_MIN = 1,
    VIRTIO_VIDEO_FORMAT_ARGB8888 = VIRTIO_VIDEO_FORMAT_RAW_MIN,
    VIRTIO_VIDEO_FORMAT_BGRA8888,
    VIRTIO_VIDEO_FORMAT_NV12,   /* 12  Y/CbCr 4:2:0 */
    VIRTIO_VIDEO_FORMAT_YUV420, /* 12  YUV 4:2:0 */
    VIRTIO_VIDEO_FORMAT_YVU420, /* 12  YVU 4:2:0 */
    VIRTIO_VIDEO_FORMAT_RAW_MAX = VIRTIO_VIDEO_FORMAT_YVU420,

    /* Coded formats */
    VIRTIO_VIDEO_FORMAT_CODED_MIN = 0x1000,
    VIRTIO_VIDEO_FORMAT_MPEG2 = VIRTIO_VIDEO_FORMAT_CODED_MIN, /* MPEG-2 Part 2 */
    VIRTIO_VIDEO_FORMAT_MPEG4,                                 /* MPEG-4 Part 2 */
    VIRTIO_VIDEO_FORMAT_H264,                                  /* H.264 */
    VIRTIO_VIDEO_FORMAT_HEVC,                                  /* HEVC aka H.265 */
    VIRTIO_VIDEO_FORMAT_VP8,                                   /* VP8 */
    VIRTIO_VIDEO_FORMAT_VP9,                                   /* VP9 */
    VIRTIO_VIDEO_FORMAT_FWHT,                                  /* FWHT, used by the vicodec test codec */
    VIRTIO_VIDEO_FORMAT_CODED_MAX = VIRTIO_VIDEO_FORMAT_FWHT,
};

/* Profiles, only meaningful for encoder streams */
enum virtio_video_profile
{
    VIRTIO_VIDEO_PROFILE_H264_MIN = 0x100,
    VIRTIO_VIDEO_PROFILE_H264_BASELINE = VIRTIO_VIDEO_PROFILE_H264_MIN,
    VIRTIO_VIDEO_PROFILE_H264_MAIN,
    VIRTIO_VIDEO_PROFILE_H264_EXTENDED,
    VIRTIO_VIDEO_PROFILE_H264_HIGH,
    VIRTIO_VIDEO_PROFILE_H264_HIGH10PROFILE,
    VIRTIO_VIDEO_PROFILE_H264_HIGH422PROFILE,
    VIRTIO_VIDEO_PROFILE_H264_HIGH444PREDICTIVEPROFILE,
    VIRTIO_VIDEO_PROFILE_H264_SCALABLEBASELINE,
    VIRTIO_VIDEO_PROFILE_H264_SCALABLEHIGH,
    VIRTIO_VIDEO_PROFILE_H264_STEREOHIGH,
    VIRTIO_VIDEO_PROFILE_H264_MULTIVIEWHIGH,
    VIRTIO_VIDEO_PROFILE_H264_MAX = VIRTIO_VIDEO_PROFILE_H264_MULTIVIEWHIGH,

    VIRTIO_VIDEO_PROFILE_HEVC_MIN = 0x200,
    VIRTIO_VIDEO_PROFILE_HEVC_MAIN = VIRTIO_VIDEO_PROFILE_HEVC_MIN,
    VIRTIO_VIDEO_PROFILE_HEVC_MAIN10,
    VIRTIO_VIDEO_PROFILE_HEVC_MAIN_STILL_PICTURE,
    VIRTIO_VIDEO_PROFILE_HEVC_MAX = VIRTIO_VIDEO_PROFILE_HEVC_MAIN_STILL_PICTURE,

    VIRTIO_VIDEO_PROFILE_VP8_MIN = 0x300,
    VIRTIO_VIDEO_PROFILE_VP8_PROFILE0 = VIRTIO_VIDEO_PROFILE_VP8_MIN,
    VIRTIO_VIDEO_PROFILE_VP8_PROFILE1,
    VIRTIO_VIDEO_PROFILE_VP8_PROFILE2,
    VIRTIO_VIDEO_PROFILE_VP8_PROFILE3,
    VIRTIO_VIDEO_PROFILE_VP8_MAX = VIRTIO_VIDEO_PROFILE_VP8_PROFILE3,

    VIRTIO_VIDEO_PROFILE_VP9_MIN = 0x400,
    VIRTIO_VIDEO_PROFILE_VP9_PROFILE0 = VIRTIO_VIDEO_PROFILE_VP9_MIN,
    VIRTIO_VIDEO_PROFILE_VP9_PROFILE1,
    VIRTIO_VIDEO_PROFILE_VP9_PROFILE2,
    VIRTIO_VIDEO_PROFILE_VP9_PROFILE3,
    VIRTIO_VIDEO_PROFILE_VP9_MAX = VIRTIO_VIDEO_PROFILE_VP9_PROFILE3,
};

/* Levels, only meaningful for encoder streams */
enum virtio_video_level
{
    VIRTIO_VIDEO_LEVEL_H264_MIN = 0x100,
    VIRTIO_VIDEO_LEVEL_H264_1_0 = VIRTIO_VIDEO_LEVEL_H264_MIN,
    VIRTIO_VIDEO_LEVEL_H264_1_1,
    VIRTIO_VIDEO_LEVEL_H264_1_2,
    VIRTIO_VIDEO_LEVEL_H264_1_3,
    VIRTIO_VIDEO_LEVEL_H264_2_0,
    VIRTIO_VIDEO_LEVEL_H264_2_1,
    VIRTIO_VIDEO_LEVEL_H264_2_2,
    VIRTIO_VIDEO_LEVEL_H264_3_0,
    VIRTIO_VIDEO_LEVEL_H264_3_1,
    VIRTIO_VIDEO_LEVEL_H264_3_2,
    VIRTIO_VIDEO_LEVEL_H264_4_0,
    VIRTIO_VIDEO_LEVEL_H264_4_1,
    VIRTIO_VIDEO_LEVEL_H264_4_2,
    VIRTIO_VIDEO_LEVEL_H264_5_0,
    VIRTIO_VIDEO_LEVEL_H264_5_1,
    VIRTIO_VIDEO_LEVEL_H264_MAX = VIRTIO_VIDEO_LEVEL_H264_5_1,
};

enum virtio_video_bitrate_mode
{
    VIRTIO_VIDEO_BITRATE_MODE_VBR = 0,
    VIRTIO_VIDEO_BITRATE_MODE_CBR = 1,
};

/* Device configuration space */
struct virtio_video_config
{
    UINT32 version;         /* protocol version, must be 0 */
    UINT32 max_caps_length; /* max size of a QUERY_CAPABILITY response */
    UINT32 max_resp_length; /* max size of any other response */
    UINT8 device_name[32];
};

/* Command and response types */
enum virtio_video_cmd_type
{
    /* Command */
    VIRTIO_VIDEO_CMD_QUERY_CAPABILITY = 0x0100,
    VIRTIO_VIDEO_CMD_STREAM_CREATE,
    VIRTIO_VIDEO_CMD_STREAM_DESTROY,
    VIRTIO_VIDEO_CMD_STREAM_DRAIN,
    VIRTIO_VIDEO_CMD_RESOURCE_CREATE,
    VIRTIO_VIDEO_CMD_RESOURCE_QUEUE,
    VIRTIO_VIDEO_CMD_RESOURCE_DESTROY_ALL,
    VIRTIO_VIDEO_CMD_QUEUE_CLEAR,
    /* GET/SET_PARAMS are being replaced with GET/SET_PARAMS_EXT */
    VIRTIO_VIDEO_CMD_GET_PARAMS__UNUSED,
    VIRTIO_VIDEO_CMD_SET_PARAMS__UNUSED,
    VIRTIO_VIDEO_CMD_QUERY_CONTROL,
    VIRTIO_VIDEO_CMD_GET_CONTROL,
    VIRTIO_VIDEO_CMD_SET_CONTROL,
    VIRTIO_VIDEO_CMD_GET_PARAMS_EXT,
    VIRTIO_VIDEO_CMD_SET_PARAMS_EXT,

    /* Successful response */
    VIRTIO_VIDEO_RESP_OK_NODATA = 0x0200,
    VIRTIO_VIDEO_RESP_OK_QUERY_CAPABILITY,
    VIRTIO_VIDEO_RESP_OK_RESOURCE_QUEUE,
    VIRTIO_VIDEO_RESP_OK_GET_PARAMS,
    VIRTIO_VIDEO_RESP_OK_QUERY_CONTROL,
    VIRTIO_VIDEO_RESP_OK_GET_CONTROL,

    /* Error response */
    VIRTIO_VIDEO_RESP_ERR_INVALID_OPERATION = 0x0300,
    VIRTIO_VIDEO_RESP_ERR_OUT_OF_MEMORY,
    VIRTIO_VIDEO_RESP_ERR_INVALID_STREAM_ID,
    VIRTIO_VIDEO_RESP_ERR_INVALID_RESOURCE_ID,
    VIRTIO_VIDEO_RESP_ERR_INVALID_PARAMETER,
    VIRTIO_VIDEO_RESP_ERR_UNSUPPORTED_CONTROL,
};

struct virtio_video_cmd_hdr
{
    UINT32 type; /* One of enum virtio_video_cmd_type */
    UINT32 stream_id;
};

/* VIRTIO_VIDEO_CMD_QUERY_CAPABILITY */
enum virtio_video_queue_type
{
    VIRTIO_VIDEO_QUEUE_TYPE_INPUT = 0x100,
    VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT,
};

struct virtio_video_query_capability
{
    struct virtio_video_cmd_hdr hdr;
    UINT32 queue_type; /* One of enum virtio_video_queue_type */
    UINT8 padding[4];
};

enum virtio_video_planes_layout_flag
{
    VIRTIO_VIDEO_PLANES_LAYOUT_SINGLE_BUFFER = 1 << 0,
    VIRTIO_VIDEO_PLANES_LAYOUT_PER_PLANE = 1 << 1,
};

struct virtio_video_format_range
{
    UINT32 min;
    UINT32 max;
    UINT32 step;
    UINT8 padding[4];
};

struct virtio_video_format_frame
{
    struct virtio_video_format_range width;
    struct virtio_video_format_range height;
    UINT32 num_rates;
    UINT8 padding[4];
    /* Followed by struct virtio_video_format_range frame_rates[] */
};

struct virtio_video_format_desc
{
    UINT64 mask;
    UINT32 format;        /* One of enum virtio_video_format */
    UINT32 planes_layout; /* Bitmask of enum virtio_video_planes_layout_flag */
    UINT32 plane_align;
    UINT32 num_frames;
    /* Followed by struct virtio_video_format_frame frames[] */
};

struct virtio_video_query_capability_resp
{
    struct virtio_video_cmd_hdr hdr;
    UINT32 num_descs;
    UINT8 padding[4];
    /* Followed by struct virtio_video_format_desc descs[] */
};

/* VIRTIO_VIDEO_CMD_STREAM_CREATE */
enum virtio_video_mem_type
{
    VIRTIO_VIDEO_MEM_TYPE_GUEST_PAGES,
    VIRTIO_VIDEO_MEM_TYPE_VIRTIO_OBJECT,
};

struct virtio_video_stream_create
{
    struct virtio_video_cmd_hdr hdr;
    UINT32 in_mem_type;  /* One of enum virtio_video_mem_type */
    UINT32 out_mem_type; /* One of enum virtio_video_mem_type */
    UINT32 coded_format; /* One of enum virtio_video_format */
    UINT8 padding[4];
    UINT8 tag[64]; /* UTF-8, NUL terminated */
};

/* VIRTIO_VIDEO_CMD_STREAM_DESTROY, VIRTIO_VIDEO_CMD_STREAM_DRAIN */
struct virtio_video_stream_destroy
{
    struct virtio_video_cmd_hdr hdr;
};

/* VIRTIO_VIDEO_CMD_RESOURCE_CREATE */
struct virtio_video_mem_entry
{
    UINT64 addr; /* guest physical address */
    UINT32 length;
    UINT8 padding[4];
};

struct virtio_video_object_entry
{
    UINT8 uuid[16];
};

#define VIRTIO_VIDEO_MAX_PLANES 8

struct virtio_video_resource_create
{
    struct virtio_video_cmd_hdr hdr;
    UINT32 queue_type;
    UINT32 resource_id;
    UINT32 planes_layout;
    UINT32 num_planes;
    UINT32 plane_offsets[VIRTIO_VIDEO_MAX_PLANES];
    UINT32 num_entries[VIRTIO_VIDEO_MAX_PLANES];
    /*
     * Followed by either
     * - struct virtio_video_mem_entry entries[] for VIRTIO_VIDEO_MEM_TYPE_GUEST_PAGES
     * - struct virtio_video_object_entry entries[] for VIRTIO_VIDEO_MEM_TYPE_VIRTIO_OBJECT
     */
};

/* VIRTIO_VIDEO_CMD_RESOURCE_QUEUE */
struct virtio_video_resource_queue
{
    struct virtio_video_cmd_hdr hdr;
    UINT32 queue_type;
    UINT32 resource_id;
    UINT64 timestamp;
    UINT32 num_data_sizes;
    UINT32 data_sizes[VIRTIO_VIDEO_MAX_PLANES];
    UINT8 padding[4];
};

enum virtio_video_buffer_flag
{
    VIRTIO_VIDEO_BUFFER_FLAG_ERR = 0x0001,
    VIRTIO_VIDEO_BUFFER_FLAG_EOS = 0x0002,
    /* Encoder only */
    VIRTIO_VIDEO_BUFFER_FLAG_IFRAME = 0x0004,
    VIRTIO_VIDEO_BUFFER_FLAG_PFRAME = 0x0008,
    VIRTIO_VIDEO_BUFFER_FLAG_BFRAME = 0x0010,
};

struct virtio_video_resource_queue_resp
{
    struct virtio_video_cmd_hdr hdr;
    UINT64 timestamp;
    UINT32 flags; /* Bitmask of enum virtio_video_buffer_flag */
    UINT32 size;  /* Encoded size, encoder only */
};

/* VIRTIO_VIDEO_CMD_RESOURCE_DESTROY_ALL, VIRTIO_VIDEO_CMD_QUEUE_CLEAR, VIRTIO_VIDEO_CMD_GET_PARAMS_EXT */
struct virtio_video_queue_command
{
    struct virtio_video_cmd_hdr hdr;
    UINT32 queue_type;
    UINT8 padding[4];
};

/* VIRTIO_VIDEO_CMD_GET_PARAMS_EXT / VIRTIO_VIDEO_CMD_SET_PARAMS_EXT */
struct virtio_video_plane_format
{
    UINT32 plane_size;
    UINT32 stride;
};

struct virtio_video_crop
{
    UINT32 left;
    UINT32 top;
    UINT32 width;
    UINT32 height;
};

struct virtio_video_params
{
    UINT32 queue_type; /* One of enum virtio_video_queue_type */
    UINT32 format;     /* One of enum virtio_video_format */
    UINT32 frame_width;
    UINT32 frame_height;
    UINT32 min_buffers;
    UINT32 max_buffers;
    struct virtio_video_crop crop;
    UINT32 frame_rate;
    UINT32 num_planes;
    struct virtio_video_plane_format plane_formats[VIRTIO_VIDEO_MAX_PLANES];
    UINT32 resource_type; /* One of enum virtio_video_mem_type */
    UINT8 padding[4];
};

struct virtio_video_set_params
{
    struct virtio_video_cmd_hdr hdr;
    struct virtio_video_params params;
};

struct virtio_video_get_params_resp
{
    struct virtio_video_cmd_hdr hdr;
    struct virtio_video_params params;
};

/* VIRTIO_VIDEO_CMD_QUERY_CONTROL / GET_CONTROL / SET_CONTROL */
enum virtio_video_control_type
{
    VIRTIO_VIDEO_CONTROL_BITRATE = 1,
    VIRTIO_VIDEO_CONTROL_PROFILE,
    VIRTIO_VIDEO_CONTROL_LEVEL,
    VIRTIO_VIDEO_CONTROL_FORCE_KEYFRAME,
    VIRTIO_VIDEO_CONTROL_BITRATE_MODE,
    VIRTIO_VIDEO_CONTROL_BITRATE_PEAK,
    VIRTIO_VIDEO_CONTROL_PREPEND_SPSPPS_TO_IDR,
};

struct virtio_video_query_control
{
    struct virtio_video_cmd_hdr hdr;
    UINT32 control; /* One of enum virtio_video_control_type */
    UINT8 padding[4];
    UINT32 format; /* One of enum virtio_video_format */
    UINT8 padding2[4];
};

struct virtio_video_query_control_resp
{
    struct virtio_video_cmd_hdr hdr;
    /* Followed by one of struct virtio_video_query_control_resp_* */
};

struct virtio_video_query_control_resp_profile
{
    UINT32 num;
    UINT8 padding[4];
    /* Followed by UINT32 profiles[] */
};

struct virtio_video_query_control_resp_level
{
    UINT32 num;
    UINT8 padding[4];
    /* Followed by UINT32 levels[] */
};

struct virtio_video_get_control
{
    struct virtio_video_cmd_hdr hdr;
    UINT32 control; /* One of enum virtio_video_control_type */
    UINT8 padding[4];
};

struct virtio_video_control_val_bitrate
{
    UINT32 bitrate;
    UINT8 padding[4];
};

struct virtio_video_control_val_bitrate_peak
{
    UINT32 bitrate_peak;
    UINT8 padding[4];
};

struct virtio_video_control_val_bitrate_mode
{
    UINT32 bitrate_mode;
    UINT8 padding[4];
};

struct virtio_video_control_val_profile
{
    UINT32 profile;
    UINT8 padding[4];
};

struct virtio_video_control_val_level
{
    UINT32 level;
    UINT8 padding[4];
};

struct virtio_video_control_val_prepend_spspps_to_idr
{
    UINT32 prepend_spspps_to_idr;
    UINT8 padding[4];
};

struct virtio_video_get_control_resp
{
    struct virtio_video_cmd_hdr hdr;
    /* Followed by one of struct virtio_video_control_val_* */
};

struct virtio_video_set_control
{
    struct virtio_video_cmd_hdr hdr;
    UINT32 control; /* One of enum virtio_video_control_type */
    UINT8 padding[4];
    /* Followed by one of struct virtio_video_control_val_* */
};

/* Events, delivered on the event queue */
enum virtio_video_event_type
{
    VIRTIO_VIDEO_EVENT_ERROR = 0x0100,
    VIRTIO_VIDEO_EVENT_DECODER_RESOLUTION_CHANGED = 0x0200,
};

struct virtio_video_event
{
    UINT32 event_type; /* One of enum virtio_video_event_type */
    UINT32 stream_id;
};

#pragma pack(pop)

/*
 * MAP_RESOURCE maps one dedicated payload into the stream owner.
 * RESOURCE_QUEUE exchanges only the request and completion metadata.
 */

#define FILE_DEVICE_VIOVIDEO    FILE_DEVICE_UNKNOWN

#define IOCTL_VIOVIDEO_GET_INFO CTL_CODE(FILE_DEVICE_VIOVIDEO, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VIOVIDEO_QUERY_CAPABILITY                                                                                \
    CTL_CODE(FILE_DEVICE_VIOVIDEO, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_VIOVIDEO_STREAM_CREATE                                                                                   \
    CTL_CODE(FILE_DEVICE_VIOVIDEO, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_VIOVIDEO_STREAM_DESTROY CTL_CODE(FILE_DEVICE_VIOVIDEO, 0x803, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_VIOVIDEO_STREAM_DRAIN   CTL_CODE(FILE_DEVICE_VIOVIDEO, 0x804, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_VIOVIDEO_RESOURCE_CREATE                                                                                 \
    CTL_CODE(FILE_DEVICE_VIOVIDEO, 0x805, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_VIOVIDEO_RESOURCE_QUEUE                                                                                  \
    CTL_CODE(FILE_DEVICE_VIOVIDEO, 0x806, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_VIOVIDEO_RESOURCE_DESTROY_ALL CTL_CODE(FILE_DEVICE_VIOVIDEO, 0x807, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_VIOVIDEO_QUEUE_CLEAR          CTL_CODE(FILE_DEVICE_VIOVIDEO, 0x808, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_VIOVIDEO_GET_PARAMS                                                                                      \
    CTL_CODE(FILE_DEVICE_VIOVIDEO, 0x809, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_VIOVIDEO_SET_PARAMS CTL_CODE(FILE_DEVICE_VIOVIDEO, 0x80A, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_VIOVIDEO_MAP_RESOURCE                                                                                    \
    CTL_CODE(FILE_DEVICE_VIOVIDEO, 0x80B, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_VIOVIDEO_GET_EVENT CTL_CODE(FILE_DEVICE_VIOVIDEO, 0x80E, METHOD_BUFFERED, FILE_READ_ACCESS)

#pragma pack(push, 1)

/* IOCTL_VIOVIDEO_GET_INFO */
typedef struct _VIOVIDEO_DEVICE_INFO
{
    UINT32 version;            /* protocol version from the device config */
    UINT32 max_caps_length;    /* largest supported QUERY_CAPABILITY response */
    UINT32 max_resp_length;    /* largest supported response for the other commands */
    UINT32 command_queue_size; /* descriptors of the command virtqueue, every RESOURCE_QUEUE takes two of them */
    CHAR device_name[32];
} VIOVIDEO_DEVICE_INFO, *PVIOVIDEO_DEVICE_INFO;

/* IOCTL_VIOVIDEO_STREAM_CREATE, output: UINT32 stream_id */
typedef struct _VIOVIDEO_STREAM_CREATE_INPUT
{
    UINT32 coded_format; /* One of enum virtio_video_format */
    CHAR tag[64];
} VIOVIDEO_STREAM_CREATE_INPUT, *PVIOVIDEO_STREAM_CREATE_INPUT;

/* Commands addressed by stream ID */
typedef struct _VIOVIDEO_STREAM_INPUT
{
    UINT32 stream_id;
} VIOVIDEO_STREAM_INPUT, *PVIOVIDEO_STREAM_INPUT;

/* IOCTL_VIOVIDEO_QUERY_CAPABILITY, input */
typedef struct _VIOVIDEO_QUEUE_TYPE_INPUT
{
    UINT32 queue_type; /* One of enum virtio_video_queue_type */
} VIOVIDEO_QUEUE_TYPE_INPUT, *PVIOVIDEO_QUEUE_TYPE_INPUT;

typedef struct _VIOVIDEO_QUEUE_INPUT
{
    UINT32 stream_id;
    UINT32 queue_type; /* One of enum virtio_video_queue_type */
} VIOVIDEO_QUEUE_INPUT, *PVIOVIDEO_QUEUE_INPUT;

/* MAP_RESOURCE returns one UINT64 process-local virtual address, including
 * for WOW64. The mapping is valid until resource or file teardown. */
typedef struct _VIOVIDEO_MAP_INPUT
{
    UINT32 stream_id;
    UINT32 queue_type;
    UINT32 resource_id;
} VIOVIDEO_MAP_INPUT, *PVIOVIDEO_MAP_INPUT;

/* IOCTL_VIOVIDEO_RESOURCE_CREATE, output: UINT32 resource_id */
typedef struct _VIOVIDEO_RESOURCE_CREATE_INPUT
{
    UINT32 stream_id;
    UINT32 queue_type; /* One of enum virtio_video_queue_type */
    UINT32 num_planes;
    UINT32 plane_offsets[VIRTIO_VIDEO_MAX_PLANES];
    UINT32 plane_sizes[VIRTIO_VIDEO_MAX_PLANES];
} VIOVIDEO_RESOURCE_CREATE_INPUT, *PVIOVIDEO_RESOURCE_CREATE_INPUT;

/* Queue a mapped plane. Only the completion record is returned. */
typedef struct _VIOVIDEO_RESOURCE_QUEUE_INPUT
{
    UINT32 stream_id;
    UINT32 queue_type;
    UINT32 resource_id;
    UINT32 size;      /* valid input bytes, zero for output */
    UINT64 timestamp; /* zero for output */
} VIOVIDEO_RESOURCE_QUEUE_INPUT, *PVIOVIDEO_RESOURCE_QUEUE_INPUT;

/* IOCTL_VIOVIDEO_SET_PARAMS, input */
typedef struct _VIOVIDEO_SET_PARAMS_INPUT
{
    UINT32 stream_id;
    struct virtio_video_params params;
} VIOVIDEO_SET_PARAMS_INPUT, *PVIOVIDEO_SET_PARAMS_INPUT;

#pragma pack(pop)

#endif /* _VIOVIDEO_H_ */
