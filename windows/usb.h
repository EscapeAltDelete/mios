#pragma once
#include "transport.h"
std::vector<uint32_t> listUSBDevices();
SOCKET connectUSB(uint32_t device, HANDLE cancellation);
