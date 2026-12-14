#pragma once
#include <cstdint>
#include "client/TracyCallstack.hpp"

bool DCP_DecodeFrame(uint64_t address, tracy::CallstackEntryData& result);
bool DCP_DecodeSymbol(uint64_t address, tracy::CallstackSymbolData& result);
bool DCP_IsSymbol(uint64_t address);

void DCP_SetListenPort(uint16_t port);
