/*
 * This file contains fw_cfg routines
 *
 * Copyright (C) 2018 Virtuozzo International GmbH
 *
 */
#include "fwcfg.h"
#include "trace.h"
#include "fwcfg.tmh"

VOID FWCfgReadBlob(PVOID ioBase, UINT16 key, PVOID buf, ULONG count)
{
    WRITE_PORT_USHORT((PUSHORT)FW_CFG_CTL(ioBase), key);
    READ_PORT_BUFFER_UCHAR(FW_CFG_DAT(ioBase), (PUCHAR)buf, count);
}

NTSTATUS FWCfgCheckSig(PVOID ioBase)
{
    UCHAR signature[FW_CFG_SIG_SIZE];

    FWCfgReadBlob(ioBase, FW_CFG_SIGNATURE, signature, FW_CFG_SIG_SIZE);
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_ALL, "Signature is [%.4s]", (PCHAR)signature);
    if (memcmp(signature, FW_CFG_QEMU, FW_CFG_SIG_SIZE))
    {
        TraceEvents(TRACE_LEVEL_ERROR,
                    DBG_ALL,
                    "Signature check failed, "
                    "[" FW_CFG_QEMU "] expected");
        return STATUS_BAD_DATA;
    }

    return STATUS_SUCCESS;
}

NTSTATUS FWCfgCheckFeatures(PVOID ioBase, UINT32 features)
{
    UINT32 f_bitmap;

    FWCfgReadBlob(ioBase, FW_CFG_ID, &f_bitmap, sizeof(f_bitmap));
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_ALL, "Features are 0x%lx", f_bitmap);
    if ((f_bitmap & features) != features)
    {
        TraceEvents(TRACE_LEVEL_ERROR,
                    DBG_ALL,
                    "Features check failed, "
                    " 0x%lx expected",
                    features);
        return STATUS_BAD_DATA;
    }

    return STATUS_SUCCESS;
}

UINT64 FWCfgReadDmaReg(PVOID ioBase)
{
    UINT64 dma_reg;

    ((UINT32 *)&dma_reg)[0] = READ_PORT_ULONG((PULONG)FW_CFG_DMA(ioBase));
    ((UINT32 *)&dma_reg)[1] = READ_PORT_ULONG((PULONG)FW_CFG_DMA(ioBase) + 1);

    return RtlUlonglongByteSwap(dma_reg);
}

VOID FWCfgWriteDmaReg(PVOID ioBase, UINT64 val)
{
    val = RtlUlonglongByteSwap(val);
    WRITE_PORT_ULONG((PULONG)FW_CFG_DMA(ioBase), ((PULONG)&val)[0]);
    WRITE_PORT_ULONG((PULONG)FW_CFG_DMA(ioBase) + 1, ((PULONG)&val)[1]);
}

NTSTATUS FWCfgCheckDma(PVOID ioBase)
{
    UINT64 test = FWCfgReadDmaReg(ioBase);
    if (test != FW_CFG_QEMU_DMA)
    {
        return STATUS_BAD_DATA;
    }

    return STATUS_SUCCESS;
}

/*
    At the end of this routine selector points at first file entry
*/
UINT32 FWCfgGetEntriesNum(PVOID ioBase)
{
    UINT32 num;

    FWCfgReadBlob(ioBase, FW_CFG_FILE_DIR, &num, sizeof(num));
    num = RtlUlongByteSwap(num);
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_ALL, "Total %lu entries", num);

    return num;
}

NTSTATUS FWCfgFindEntry(PVOID ioBase, ULONG ordinal, const char *name, FWCfgFile *file)
{
    UINT32 i;
    UINT32 total = FWCfgGetEntriesNum(ioBase);
    FWCfgFile f;

    if (total > MAXUINT16)
    {
        return STATUS_BAD_DATA;
    }
    if (name == NULL && ordinal >= total)
    {
        return STATUS_NO_MORE_ENTRIES;
    }
    for (i = 0; i < total; i++)
    {
        READ_PORT_BUFFER_UCHAR(FW_CFG_DAT(ioBase), (PUCHAR)&f, sizeof(f));
        if (memchr(f.name, 0, sizeof(f.name)) == NULL || f.name[0] == 0)
        {
            return STATUS_BAD_DATA;
        }
        if ((name != NULL && !strcmp(f.name, name)) || (name == NULL && i == ordinal))
        {
            *file = f;
            file->size = RtlUlongByteSwap(f.size);
            file->select = RtlUshortByteSwap(f.select);
            return STATUS_SUCCESS;
        }
    }
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

NTSTATUS FWCfgDmaSend(PVOID ioBase,
                      LONGLONG data_pa,
                      UINT32 control,
                      UINT32 size,
                      FWCfgDmaAccess *access,
                      LONGLONG access_pa)
{
    ULONG i;
    volatile UINT32 *completion = &access->control;

    access->length = RtlUlongByteSwap(size);
    access->address = RtlUlonglongByteSwap(data_pa);
    *completion = RtlUlongByteSwap(control);
    KeMemoryBarrier();
    FWCfgWriteDmaReg(ioBase, (UINT64)access_pa);

    /* QEMU normally completes synchronously. Bound polling to 1000 iterations of 10 us,
     * a nominal 10 ms per descriptor. */
    for (i = 0; i < 1000; i++)
    {
        UINT32 pending = RtlUlongByteSwap(*completion);
        if (pending == 0)
        {
            KeMemoryBarrier();
            TraceEvents(TRACE_LEVEL_VERBOSE, DBG_ALL, "Transfer succeed");
            return STATUS_SUCCESS;
        }
        if (pending & FW_CFG_DMA_CTL_ERROR)
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_ALL, "Transfer failed, 0x%x", pending);
            return STATUS_IO_DEVICE_ERROR;
        }
        KeStallExecutionProcessor(10);
    }

    TraceEvents(TRACE_LEVEL_ERROR, DBG_ALL, "Transfer timed out");
    return STATUS_IO_TIMEOUT;
}
