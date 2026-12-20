#pragma once

#include <wtypes.h>
#include <winsock2.h>

class CSocket
{
  public:
    CSocket();
    ~CSocket();

    void SetSocket(SOCKET s);
    SOCKET GetSocket();

    void Cleanup();

    // Close the socket without calling shutdown().
    void Close();

  private:
    void CloseInternal(BOOL bShutdown);

    SOCKET m_Socket;
    HANDLE m_Mutex;
};