#pragma once

#include <cstdint>
#include <memory>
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

using SessionSnapshotPtr = std::shared_ptr<const SessionSnapshot>;

void StartSteamMonitor();
void PollSessionSnapshot(SessionSnapshotPtr& snapshot, uint64_t& version);
