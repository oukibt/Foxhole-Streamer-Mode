#pragma once
#include <Windows.h>
#include <stdint.h>

namespace HookEngine {

uintptr_t PatternScanModule(HMODULE module, const char* pattern);

bool InstallHook(void* target, void* detour, void** outOriginal);
void RemoveAllHooks();

} // namespace HookEngine
