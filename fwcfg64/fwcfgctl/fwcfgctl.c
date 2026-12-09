/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026 Alibaba Cloud Computing Ltd. */
#include <stdio.h>
#include <string.h>
#include "../lib/fwcfg_api.h"

static void Usage(void)
{
    puts("Usage:\n"
         "  fwcfgctl list\n"
         "  fwcfgctl info <name>\n"
         "  fwcfgctl read <name> <new-output-file>\n"
         "  fwcfgctl write <name> <input-file>\n\n"
         "Run elevated with the fwcfg driver installed. Uses device index 0.\n"
         "Read creates a new binary file; existing files are never overwritten.\n"
         "Write sends one complete entry (at most 64 KiB). The input size must\n"
         "match the entry size. Host support and a writable entry are required.\n"
         "Writing an entry can change host device state. No writes occur unless\n"
         "the write command is explicitly selected.\n"
         "Exit codes: 0 success, 1 operation failed, 2 invalid command line.");
}

static int ReportError(const char *operation, DWORD error)
{
    char message[512] = {0}; /* System error text; oversized messages are simply omitted. */
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   NULL,
                   error,
                   0,
                   message,
                   sizeof(message),
                   NULL);
    fprintf(stderr, "%s failed: Win32 %lu %s\n", operation, error, message);
    return 1;
}

static DWORD ListEntries(HANDLE device)
{
    DWORD index;
    for (index = 0; index != MAXDWORD; ++index)
    {
        FWCFG_ENTRY_INFO info;
        if (!FwCfgEnumerate(device, index, &info))
        {
            DWORD error = GetLastError();
            return error == ERROR_NO_MORE_ITEMS ? ERROR_SUCCESS : error;
        }
        printf("%10lu  %s\n", info.Size, info.Name);
    }
    return ERROR_INVALID_DATA;
}

static DWORD ReadEntry(HANDLE device, const char *name, const char *path, DWORD size)
{
    BYTE buffer[FWCFG_MAX_TRANSFER];
    DWORD offset = 0, error = ERROR_SUCCESS;
    HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        return GetLastError();
    }
    while (offset < size)
    {
        DWORD received = 0, written = 0;
        DWORD length = min(size - offset, FWCFG_MAX_TRANSFER);
        if (!FwCfgRead(device, name, offset, buffer, length, &received))
        {
            error = GetLastError();
            break;
        }
        if (received != length)
        {
            error = ERROR_INVALID_DATA;
            break;
        }
        if (!WriteFile(file, buffer, received, &written, NULL))
        {
            error = GetLastError();
            break;
        }
        if (written != received)
        {
            error = ERROR_WRITE_FAULT;
            break;
        }
        offset += received;
    }
    if (error == ERROR_SUCCESS && !FlushFileBuffers(file))
    {
        error = GetLastError();
    }
    if (!CloseHandle(file) && error == ERROR_SUCCESS)
    {
        error = GetLastError();
    }
    if (error != ERROR_SUCCESS)
    {
        fprintf(stderr, "Output file is incomplete: %s\n", path);
    }
    else
    {
        printf("Read %lu bytes from %s\n", size, name);
    }
    return error;
}

static DWORD WriteEntry(HANDLE device, const char *name, const char *path, DWORD size)
{
    BYTE buffer[FWCFG_MAX_TRANSFER];
    LARGE_INTEGER fileSize;
    DWORD received = 0, error = ERROR_SUCCESS;
    HANDLE file;

    /* Submit one complete payload for host consumers that do not accept chunked updates. */
    if (size > FWCFG_MAX_TRANSFER)
    {
        fprintf(stderr, "Entry exceeds the single-write limit of %lu bytes.\n", FWCFG_MAX_TRANSFER);
        return ERROR_NOT_SUPPORTED;
    }
    file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        return GetLastError();
    }
    if (!GetFileSizeEx(file, &fileSize))
    {
        error = GetLastError();
    }
    else if (fileSize.QuadPart != size)
    {
        fprintf(stderr, "Input size must equal the entry size (%lu bytes).\n", size);
        error = ERROR_BAD_LENGTH;
    }
    else if (!ReadFile(file, buffer, size, &received, NULL))
    {
        error = GetLastError();
    }
    else if (received != size)
    {
        error = ERROR_HANDLE_EOF;
    }
    CloseHandle(file);
    if (error != ERROR_SUCCESS)
    {
        return error;
    }
    if (!FwCfgWrite(device, name, 0, buffer, size))
    {
        return GetLastError();
    }
    printf("Wrote %lu bytes to %s\n", size, name);
    return ERROR_SUCCESS;
}

int main(int argc, char **argv)
{
    HANDLE device;
    FWCFG_ENTRY_INFO info;
    DWORD error;
    BOOL list, query, read, write;

    if (argc == 2 && strcmp(argv[1], "--help") == 0)
    {
        Usage();
        return 0;
    }
    if (argc < 2)
    {
        Usage();
        return 2;
    }
    list = strcmp(argv[1], "list") == 0 && argc == 2;
    query = strcmp(argv[1], "info") == 0 && argc == 3;
    read = strcmp(argv[1], "read") == 0 && argc == 4;
    write = strcmp(argv[1], "write") == 0 && argc == 4;
    if (!list && !query && !read && !write)
    {
        Usage();
        return 2;
    }
    if (!list && (argv[2][0] == 0 || strlen(argv[2]) >= FWCFG_NAME_LENGTH))
    {
        fprintf(stderr, "Invalid entry name.\n");
        return 2;
    }
    device = FwCfgOpen(0);
    if (device == INVALID_HANDLE_VALUE)
    {
        return ReportError("FwCfgOpen", GetLastError());
    }
    if (list)
    {
        error = ListEntries(device);
    }
    else if (!FwCfgQuery(device, argv[2], &info))
    {
        error = GetLastError();
    }
    else if (query)
    {
        printf("Name: %s\nSize: %lu bytes\n", info.Name, info.Size);
        error = ERROR_SUCCESS;
    }
    else if (read)
    {
        error = ReadEntry(device, argv[2], argv[3], info.Size);
    }
    else
    {
        error = WriteEntry(device, argv[2], argv[3], info.Size);
    }
    if (!FwCfgClose(device) && error == ERROR_SUCCESS)
    {
        error = GetLastError();
    }
    return error == ERROR_SUCCESS ? 0 : ReportError(argv[1], error);
}
