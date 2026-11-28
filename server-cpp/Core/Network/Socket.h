#pragma once

#include <cstdint>
#include <utility>

// TCP 소켓 하나. 이동만 되고, 사라질 때 닫는다. 서버는 Listener 에게 받아 Session 에 넘기기만 한다(안을 보지 않는다).
// Windows SOCKET 은 정수(UINT_PTR)라 헤더에는 정수로 둔다(Windows 타입을 헤더에 넣지 않는다).
namespace Network
{
    class Socket
    {
    public:
        static constexpr std::uintptr_t InvalidNative{~std::uintptr_t{0}}; // INVALID_SOCKET

        Socket() noexcept = default;
        explicit Socket(const std::uintptr_t native) noexcept : _native{native}
        {
        }
        ~Socket()
        {
            Close();
        }

        Socket(Socket&& other) noexcept : _native{std::exchange(other._native, InvalidNative)}
        {
        }
        Socket& operator=(Socket&& other) noexcept
        {
            if (this != &other)
            {
                Close();
                _native = std::exchange(other._native, InvalidNative);
            }
            return *this;
        }
        Socket(const Socket&) = delete;
        Socket& operator=(const Socket&) = delete;

        [[nodiscard]] bool IsValid() const noexcept
        {
            return _native != InvalidNative;
        }

        // OS 소켓 값. Core/Network 안에서만 쓴다.
        [[nodiscard]] std::uintptr_t Native() const noexcept
        {
            return _native;
        }

        void Close() noexcept;

    private:
        std::uintptr_t _native{InvalidNative};
    };
} // namespace Network
