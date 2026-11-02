#pragma once
#include <winsock2.h>
#include "transport.h"

class USB {
    HANDLE cancellation;
    Handle finished;
    std::mutex mutex;
    std::vector<SOCKET> sockets;
    std::thread monitor, bridge;
    SOCKET own(SOCKET);
    SOCKET mux();
    void close();
public:
    unsigned short port = 0;
    USB(HANDLE stop, std::function<void(const std::string &)> failure);
    ~USB();
    USB(const USB &) = delete;
    USB &operator=(const USB &) = delete;
};
