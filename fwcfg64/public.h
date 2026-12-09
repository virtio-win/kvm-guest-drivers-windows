/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026 Alibaba Cloud Computing Ltd. */
#pragma once

/* Requests use fixed-width fields without pointers, so native and WOW64 layouts are identical.
 * A change of layout is expressed by new IOCTL codes, not by changing these structures. */
#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <windows.h>
#include <winioctl.h>
#endif
#include <guiddef.h>

DEFINE_GUID(GUID_DEVINTERFACE_FWCFG, 0x7e5b36aa, 0x3b28, 0x4b78, 0x9f, 0x47, 0x42, 0xb5, 0x91, 0x73, 0x10, 0x8c);

/* Longest entry name: the 56-byte name field of an fw_cfg directory record,
 * holding at most 55 characters plus the terminating NUL. */
#define FWCFG_NAME_LENGTH       56
/* Largest transfer accepted by READ and WRITE. The driver allocates a common
 * buffer of this size plus its DMA descriptor; larger entries are transferred
 * in segments through Offset. */
#define FWCFG_MAX_TRANSFER      65536UL

/*
 * All requests are synchronous METHOD_BUFFERED operations. Input sizes must match
 * the request exactly; larger output buffers are accepted. The device ACL allows
 * SYSTEM and administrators. The IOCTL access bits also apply to each open handle.
 *
 * ENUM:  ULONG directory index -> FWCFG_ENTRY_INFO; returns sizeof(FWCFG_ENTRY_INFO).
 * QUERY: FWCFG_NAME_REQUEST -> FWCFG_ENTRY_INFO; returns sizeof(FWCFG_ENTRY_INFO).
 * READ:  FWCFG_IO_REQUEST -> raw bytes; returns the actual number of bytes read.
 * WRITE: FWCFG_IO_REQUEST followed by Length bytes -> no output; returns zero bytes.
 *
 * Enumeration starts at zero and ends with STATUS_NO_MORE_ENTRIES. A missing name
 * returns STATUS_OBJECT_NAME_NOT_FOUND. Names are case-sensitive byte strings,
 * nonempty and NUL-terminated within FWCFG_NAME_LENGTH; invalid name-based headers
 * return STATUS_INVALID_PARAMETER.
 *
 * READ is clipped at the entry end; Offset == Size succeeds with zero bytes.
 * Offset > Size, oversized transfers and writes beyond the entry end are rejected.
 * Zero-length transfers still validate the header, name, range and access rights.
 * Writes are limited to names under opt/, the namespace the fw_cfg specification reserves
 * for users; whether such an entry accepts writes is decided by the host.
 */
#define IOCTL_FWCFG_ENUM_ENTRY  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_FWCFG_QUERY_ENTRY CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_FWCFG_READ_ENTRY  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_FWCFG_WRITE_ENTRY CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_WRITE_ACCESS)

typedef struct _FWCFG_NAME_REQUEST
{
    CHAR Name[FWCFG_NAME_LENGTH]; /* Exact name, including a terminating NUL. */
} FWCFG_NAME_REQUEST;

typedef struct _FWCFG_ENTRY_INFO
{
    ULONG Size;
    CHAR Name[FWCFG_NAME_LENGTH];
} FWCFG_ENTRY_INFO;

typedef struct _FWCFG_IO_REQUEST
{
    FWCFG_NAME_REQUEST Entry;
    ULONG Offset;
    ULONG Length; /* At most FWCFG_MAX_TRANSFER bytes; zero still requires a valid request. */
    /* WRITE appends Length input bytes; READ returns data without a response header. */
} FWCFG_IO_REQUEST;
