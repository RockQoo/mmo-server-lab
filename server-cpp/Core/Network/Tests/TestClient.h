#pragma once

// Network 테스트가 같이 쓰는 클라이언트 쪽 도우미(진짜 소켓으로 접속·송수신). SessionTest(A안)에도 같은 것이 들어 있다:
// A·C 비교가 끝나 진 쪽을 지울 때 이 파일 하나로 정리한다.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <thread>
#include <vector>

#include "Network/PacketHeader.h"
#include "Network/Socket.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <WinSock2.h> // WS2tcpip.h 보다 먼저

#include <WS2tcpip.h>

namespace TestClient
{
    // cond 가 참이 될 때까지 최대 5초 기다린다(테스트가 영원히 멈추지 않게)
    template <typename Cond>
    bool WaitUntil(Cond cond)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (!cond())
        {
            if (std::chrono::steady_clock::now() > deadline)
            {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        return true;
    }

    inline Network::Socket Connect(const uint16_t port)
    {
        auto client = Network::Socket{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &remote.sin_addr);
        EXPECT_EQ(
            connect(static_cast<SOCKET>(client.Native()), reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)),
            0);
        const BOOL noDelay = TRUE; // 작은 send 가 합쳐지지 않게
        setsockopt(static_cast<SOCKET>(client.Native()), IPPROTO_TCP, TCP_NODELAY,
                   reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
        return client;
    }

    inline std::vector<std::byte> Body(const std::initializer_list<uint8_t> values)
    {
        auto bytes = std::vector<std::byte>{};
        for (const auto value : values)
        {
            bytes.push_back(static_cast<std::byte>(value));
        }
        return bytes;
    }

    inline std::vector<std::byte> Packet(const uint16_t id, const std::vector<std::byte>& body)
    {
        auto bytes = std::vector<std::byte>(Network::PacketHeaderSize + body.size());
        Network::WritePacketHeader(std::span{bytes}.first<Network::PacketHeaderSize>(),
                                   {.size = static_cast<uint16_t>(bytes.size()), .id = id});
        std::ranges::copy(body, bytes.begin() + Network::PacketHeaderSize);
        return bytes;
    }

    inline void Send(const Network::Socket& client, const std::span<const std::byte> bytes)
    {
        ASSERT_EQ(send(static_cast<SOCKET>(client.Native()), reinterpret_cast<const char*>(bytes.data()),
                       static_cast<int32_t>(bytes.size()), 0),
                  static_cast<int32_t>(bytes.size()));
    }

    // 정확히 size 바이트를 받는다. 서버가 닫거나 5초 동안 오지 않으면 받은 데까지(테스트가 멈추지 않게).
    inline std::vector<std::byte> RecvExactly(const Network::Socket& client, const std::size_t size)
    {
        const auto native = static_cast<SOCKET>(client.Native());
        const DWORD timeoutMs = 5000;
        setsockopt(native, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
        auto bytes = std::vector<std::byte>(size);
        auto received = std::size_t{};
        while (received < size)
        {
            const auto got = recv(native, reinterpret_cast<char*>(bytes.data() + received),
                                  static_cast<int32_t>(size - received), 0);
            if (got <= 0)
            {
                bytes.resize(received);
                break;
            }
            received += static_cast<std::size_t>(got);
        }
        return bytes;
    }

    // 서버가 연결을 닫았는지(recv 가 0 또는 오류). 5초 안에 닫히지 않으면 false(버그가 있어도 테스트가 멈추지 않고
    // 실패한다. 변이 시험에서 소켓을 닫지 않게 바꾸자 끝없이 기다렸다).
    inline bool ServerClosed(const Network::Socket& client)
    {
        const auto native = static_cast<SOCKET>(client.Native());
        const DWORD timeoutMs = 5000;
        setsockopt(native, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
        char byte{};
        const auto got = recv(native, &byte, 1, 0);
        return got == 0 || (got < 0 && WSAGetLastError() != WSAETIMEDOUT);
    }

    // 서버 쪽 소켓(Listener 가 받은 것)에 건다. SO_SNDBUF 0 이면 WSASend 가 커널 버퍼에 복사되고 바로 끝나지 않고,
    // 상대가 받을 때까지 걸려 있다.
    inline void DisableSendBuffering(const Network::Socket& socket)
    {
        const auto zero = int32_t{0};
        EXPECT_EQ(setsockopt(static_cast<SOCKET>(socket.Native()), SOL_SOCKET, SO_SNDBUF,
                             reinterpret_cast<const char*>(&zero), sizeof(zero)),
                  0);
    }

    // 상대가 받지 않아 서버 송신이 걸린 채로 남게 하는 클라이언트. 수신 버퍼는 접속 전에 정해야 수신 창이 작게 잡힌다
    // (접속 뒤에 바꾸면 이미 알린 창이 줄지 않는다). 받기는 5초까지만 기다린다.
    inline Network::Socket ConnectWithSmallWindow(const uint16_t port)
    {
        auto client = Network::Socket{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
        const auto native = static_cast<SOCKET>(client.Native());
        const auto receiveBuffer = int32_t{4096};
        EXPECT_EQ(setsockopt(native, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&receiveBuffer),
                             sizeof(receiveBuffer)),
                  0);
        const DWORD timeoutMs = 5000;
        setsockopt(native, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &remote.sin_addr);
        EXPECT_EQ(connect(native, reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)), 0);
        return client;
    }

    // 서버가 보낸 바이트가 도착할 때까지 기다린다(읽어 가지 않음: 수신 창은 그대로 찬다). 도착했으면 서버의 WSASend 가
    // 걸린 것이다. 5초 안에 오지 않으면 false.
    inline bool PeekArrived(const Network::Socket& client)
    {
        char byte{};
        return recv(static_cast<SOCKET>(client.Native()), &byte, 1, MSG_PEEK) == 1;
    }
} // namespace TestClient
