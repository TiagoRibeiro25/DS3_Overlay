#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct PlayerInfo
{
    uint64_t steamId = 0;
    std::wstring name;
    bool relay = false;
};

struct SessionSnapshot
{
    bool steamReady = false;
    std::vector<PlayerInfo> players;
};

void StartSteamMonitor();
SessionSnapshot GetSessionSnapshot();
