/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026 Alibaba Cloud Computing Ltd. */
#pragma once
#include "../public.h"

#ifdef __cplusplus
extern "C"
{
#endif

    /*
     * Functions return FALSE on failure unless documented otherwise; use GetLastError
     * for the Win32 error. Successful calls do not define the last-error value.
     * Names are exact, case-sensitive byte strings of 1..55 bytes followed by NUL.
     */

    /*
     * Open a zero-based device interface index; index 0 selects the first device.
     * The handle is opened for read access.
     * The device ACL requires an elevated administrator or SYSTEM token.
     * Returns INVALID_HANDLE_VALUE on failure. The caller owns the handle and must
     * close it after all synchronous operations finish. No global handle is retained.
     */
    HANDLE WINAPI FwCfgOpen(DWORD deviceIndex);
    BOOL WINAPI FwCfgClose(HANDLE device);

    /* info is required. index starts at 0; FALSE/ERROR_NO_MORE_ITEMS marks the end. */
    BOOL WINAPI FwCfgEnumerate(HANDLE device, DWORD index, FWCFG_ENTRY_INFO *info);

    /* info is required. Missing names return FALSE/ERROR_FILE_NOT_FOUND. */
    BOOL WINAPI FwCfgQuery(HANDLE device, const char *name, FWCFG_ENTRY_INFO *info);
    /*
     * Read accepts at most FWCFG_MAX_TRANSFER bytes per call. bytesRead is required and is
     * cleared before validation; buffer may be NULL only if length is zero. Reads are clipped
     * at EOF: offset == entry size succeeds with zero bytes, while offset > size is invalid.
     */
    BOOL WINAPI FwCfgRead(HANDLE device, const char *name, DWORD offset, void *buffer, DWORD length, DWORD *bytesRead);

    /*
     * The driver serializes individual IOCTLs, but a sequence of calls is not atomic;
     * the application must serialize multi-call sequences itself. A transfer that the
     * device does not complete within the driver's polling limit is reported as
     * ERROR_SEM_TIMEOUT. The driver has no recovery from such a timeout.
     */

#ifdef __cplusplus
}
#endif
