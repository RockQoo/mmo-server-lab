#pragma once

// 서버가 들고 있는 네트워크 엔진. 서버·게임 코드는 이 이름만 쓴다(IOCP 를 모른다).
// 어느 구현을 쓸지는 컴파일할 때 고른다: 띄울 OS 를 정하고 빌드하므로 실행 중에 고를 이유가 없고, 별칭이라 비용도 0
// 이다. Linux 로 옮길 때는 Core/Network 안에 epoll 구현을 만들고 여기만 바꾼다(lint 가 Core/Network 밖의 IocpCore
// 사용을 막는다).
//
//     Network::IoEngine engine("Iocp", 4);   // 이름, 스레드 수
#if defined(_WIN32)
#include "Network/IocpCore.h"

namespace Network
{
    using IoEngine = IocpCore;
} // namespace Network
#else
#error "IoEngine: 이 OS 의 구현이 아직 없다(Linux 는 epoll 구현을 Core/Network 에 만든다)"
#endif
