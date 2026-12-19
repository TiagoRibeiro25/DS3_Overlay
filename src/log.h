#pragma once

#include <windows.h>

void LogInit(HMODULE module);
void Log(const char* format, ...);
