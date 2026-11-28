#include "Network/Socket.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <WinSock2.h>

namespace Network
{
    static_assert(Socket::InvalidNative == INVALID_SOCKET);
    static_assert(sizeof(SOCKET) == sizeof(std::uintptr_t));

    void Socket::Close() noexcept
    {
        if (IsValid())
        {
            closesocket(static_cast<SOCKET>(std::exchange(_native, InvalidNative)));
        }
    }
} // namespace Network
