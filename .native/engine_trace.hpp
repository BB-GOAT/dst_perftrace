#pragma once
#include <cstdint>

bool DCP_InstallGameHooks();
const char* DCP_HookError();
bool DCP_HooksInstalled();
void DCP_EnableEngineTrace(bool enabled);
uint64_t DCP_EngineFrames();
uint64_t DCP_EngineZones();
