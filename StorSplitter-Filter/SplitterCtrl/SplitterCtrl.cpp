#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winioctl.h>

// Point this to the shared header inside your driver project folder
#include "../StorSplitterFilter/SharedIoctls.h"

#pragma comment(lib, "advapi32.lib")

#define SPLITTER_SERVICE_NAME L"StorSplitterFilter"
#define DISK_CLASS_KEY        L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e967-e325-11ce-bfc1-08002be10318}"
#define UPPER_FILTERS_VALUE   L"UpperFilters"

// Reads the disk class UpperFilters value. On success *Value is a calloc'ed,
// double-NUL terminated REG_MULTI_SZ (NULL if the value does not exist).
static LSTATUS ReadUpperFilters(HKEY Key, wchar_t **Value)
{
    DWORD type = 0;
    DWORD size = 0;
    LSTATUS rc;

    *Value = NULL;

    rc = RegQueryValueExW(Key, UPPER_FILTERS_VALUE, NULL, &type, NULL, &size);
    if (rc == ERROR_FILE_NOT_FOUND)
    {
        return ERROR_SUCCESS;
    }
    if (rc != ERROR_SUCCESS)
    {
        return rc;
    }
    if (type != REG_MULTI_SZ)
    {
        return ERROR_INVALID_DATA;
    }

    // Two extra characters, zeroed, so the list is terminated whatever is stored.
    wchar_t *buffer = (wchar_t *)calloc(size / sizeof(wchar_t) + 2, sizeof(wchar_t));
    if (buffer == NULL)
    {
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    rc = RegQueryValueExW(Key, UPPER_FILTERS_VALUE, NULL, &type, (LPBYTE)buffer, &size);
    if (rc != ERROR_SUCCESS || type != REG_MULTI_SZ)
    {
        free(buffer);
        return rc != ERROR_SUCCESS ? rc : ERROR_INVALID_DATA;
    }

    *Value = buffer;
    return ERROR_SUCCESS;
}

// Returns TRUE if the REG_MULTI_SZ list names the filter.
static BOOL ListNamesFilter(const wchar_t *List)
{
    for (const wchar_t *entry = List; entry != NULL && *entry != L'\0'; entry += wcslen(entry) + 1)
    {
        if (_wcsicmp(entry, SPLITTER_SERVICE_NAME) == 0)
        {
            return TRUE;
        }
    }
    return FALSE;
}

// Uninstalls the filter: takes StorSplitterFilter out of the disk class
// UpperFilters value, verifies that it is gone, and only then deletes the service.
// The order matters. A disk class that still names a filter whose service no longer
// exists cannot start any disk, and Windows does not boot.
static int UninstallFilter(void)
{
    HKEY key = NULL;
    wchar_t *filters = NULL;
    LSTATUS rc;

    rc = RegOpenKeyExW(HKEY_LOCAL_MACHINE, DISK_CLASS_KEY, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key);
    if (rc != ERROR_SUCCESS)
    {
        printf("Cannot open the disk class key (Error %ld). Nothing was changed.\n", rc);
        if (rc == ERROR_ACCESS_DENIED)
        {
            printf("   -> Hint: Run as Administrator!\n");
        }
        return 1;
    }

    rc = ReadUpperFilters(key, &filters);
    if (rc != ERROR_SUCCESS)
    {
        printf("Cannot read UpperFilters (Error %ld). Nothing was changed.\n", rc);
        RegCloseKey(key);
        return 1;
    }

    if (ListNamesFilter(filters))
    {
        // Copy every other entry, in order, into a new list.
        size_t total = 0;
        for (const wchar_t *entry = filters; *entry != L'\0'; entry += wcslen(entry) + 1)
        {
            total += wcslen(entry) + 1;
        }

        wchar_t *kept = (wchar_t *)calloc(total + 1, sizeof(wchar_t));
        if (kept == NULL)
        {
            printf("Out of memory. Nothing was changed.\n");
            free(filters);
            RegCloseKey(key);
            return 1;
        }

        size_t used = 0;
        for (const wchar_t *entry = filters; *entry != L'\0'; entry += wcslen(entry) + 1)
        {
            if (_wcsicmp(entry, SPLITTER_SERVICE_NAME) != 0)
            {
                size_t length = wcslen(entry) + 1;
                memcpy(kept + used, entry, length * sizeof(wchar_t));
                used += length;
            }
        }

        if (used == 0)
        {
            rc = RegDeleteValueW(key, UPPER_FILTERS_VALUE);
        }
        else
        {
            rc = RegSetValueExW(key,
                                UPPER_FILTERS_VALUE,
                                0,
                                REG_MULTI_SZ,
                                (const BYTE *)kept,
                                (DWORD)((used + 1) * sizeof(wchar_t)));
        }
        free(kept);

        if (rc != ERROR_SUCCESS)
        {
            printf("Cannot update UpperFilters (Error %ld). The service was NOT deleted.\n", rc);
            free(filters);
            RegCloseKey(key);
            return 1;
        }
    }
    free(filters);
    filters = NULL;

    // Read the value back: the service is deleted only once the entry is really gone.
    rc = ReadUpperFilters(key, &filters);
    BOOL stillListed = (rc != ERROR_SUCCESS) || ListNamesFilter(filters);
    free(filters);
    RegCloseKey(key);

    if (stillListed)
    {
        printf("UpperFilters could not be verified (Error %ld). The service was NOT deleted.\n", rc);
        return 1;
    }
    printf("%ls is not listed in the disk class UpperFilters value.\n", SPLITTER_SERVICE_NAME);

    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm == NULL)
    {
        printf("Cannot open the service manager (Error %lu). The service is still registered;\n", GetLastError());
        printf("it is no longer used and can be removed with: sc.exe delete StorSplitterFilter\n");
        return 1;
    }

    int exitCode = 0;
    SC_HANDLE service = OpenServiceW(scm, SPLITTER_SERVICE_NAME, DELETE);
    if (service == NULL)
    {
        DWORD err = GetLastError();
        if (err == ERROR_SERVICE_DOES_NOT_EXIST)
        {
            printf("The service is not registered.\n");
        }
        else
        {
            printf("Cannot open the service (Error %lu).\n", err);
            exitCode = 1;
        }
    }
    else
    {
        if (DeleteService(service) || GetLastError() == ERROR_SERVICE_MARKED_FOR_DELETE)
        {
            printf("Deleted the service.\n");
        }
        else
        {
            printf("Cannot delete the service (Error %lu).\n", GetLastError());
            exitCode = 1;
        }
        CloseServiceHandle(service);
    }
    CloseServiceHandle(scm);

    printf("Reboot to unload the driver. %%windir%%\\System32\\drivers\\StorSplitterFilter.sys can be deleted "
           "afterwards.\n");
    return exitCode;
}

// ---------------------------------------------------------------------------
// 2. Main CLI Logic
// ---------------------------------------------------------------------------
int __cdecl main(int argc, char *argv[])
{
    if (argc != 2)
    {
        printf("Usage: SplitterCtrl.exe [enable | disable | status | uninstall]\n");
        return 1;
    }

    if (_stricmp(argv[1], "uninstall") == 0)
    {
        return UninstallFilter();
    }

    DWORD ioctlCode = 0;
    const char *actionName = "";

    if (_stricmp(argv[1], "enable") == 0)
    {
        ioctlCode = IOCTL_SPLITTER_ENABLE;
        actionName = "ENABLE";
    }
    else if (_stricmp(argv[1], "disable") == 0)
    {
        ioctlCode = IOCTL_SPLITTER_DISABLE;
        actionName = "DISABLE";
    }
    else if (_stricmp(argv[1], "status") == 0)
    {
        ioctlCode = IOCTL_SPLITTER_QUERY_STATUS;
        actionName = "QUERY_STATUS";
    }
    else
    {
        printf("Invalid argument. Use 'enable', 'disable', 'status' or 'uninstall'.\n");
        return 1;
    }

    HANDLE hDevice = CreateFileA("\\\\.\\StorSplitterCtrl",
                                 GENERIC_READ | GENERIC_WRITE,
                                 0,
                                 NULL,
                                 OPEN_EXISTING,
                                 0,
                                 NULL);

    if (hDevice == INVALID_HANDLE_VALUE)
    {
        DWORD err = GetLastError();
        printf("Failed to open device handle (Error %lu).\n", err);
        if (err == ERROR_ACCESS_DENIED)
        {
            printf("   -> Hint: Run as Administrator!\n");
        }
        return 1;
    }

    DWORD bytesReturned = 0;
    LONG driverStatus = 0;
    BOOL result = FALSE;
    int exitCode = 0;

    if (ioctlCode == IOCTL_SPLITTER_QUERY_STATUS)
    {
        result = DeviceIoControl(hDevice,
                                 ioctlCode,
                                 NULL,
                                 0, // No input
                                 &driverStatus,
                                 sizeof(driverStatus), // Output buffer & size
                                 &bytesReturned,
                                 NULL);

        if (result && bytesReturned == sizeof(LONG))
        {
            printf("Splitter is currently: %s\n", driverStatus == 1 ? "ENABLED" : "DISABLED");
        }
        else
        {
            printf("Failed to query status. Error Code: %lu\n", GetLastError());
            exitCode = 1;
        }
    }
    else
    {
        result = DeviceIoControl(hDevice, ioctlCode, NULL, 0, NULL, 0, &bytesReturned, NULL);

        if (result)
        {
            printf("SUCCESS!\n");
        }
        else
        {
            printf("FAILED. Error Code: %lu\n", GetLastError());
            exitCode = 1;
        }
    }

    CloseHandle(hDevice);
    return exitCode;
}
