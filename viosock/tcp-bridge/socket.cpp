#pragma once

#include "stdafx.h"

CSocket::CSocket()
{
    m_Socket = INVALID_SOCKET;
    m_Mutex = CreateMutex(NULL, FALSE, NULL);
}

CSocket::~CSocket()
{
    Cleanup();
    CloseHandle(m_Mutex);
}

void CSocket::SetSocket(SOCKET s)
{
    m_Socket = s;
}

SOCKET CSocket::GetSocket()
{
    return m_Socket;
}

void CSocket::Cleanup()
{
    CloseInternal(TRUE);
}

// For vsock sockets, shutdown() may block if the device is being removed.
// Closing the socket directly lets the driver handle pending I/O cleanup.
void CSocket::Close()
{
    CloseInternal(FALSE);
}

void CSocket::CloseInternal(BOOL bShutdown)
{
    DWORD dwWaitResult = WaitForSingleObject(m_Mutex, INFINITE);
    if (dwWaitResult != WAIT_OBJECT_0)
    {
        return;
    }

    if (m_Socket == INVALID_SOCKET)
    {
        ReleaseMutex(m_Mutex);
        return;
    }

    if (bShutdown)
    {
        shutdown(m_Socket, SD_BOTH);
    }
    closesocket(m_Socket);
    m_Socket = INVALID_SOCKET;
    ReleaseMutex(m_Mutex);
}
