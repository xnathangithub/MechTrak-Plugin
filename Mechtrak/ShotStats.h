#pragma once
#include <vector>

// One shot's numbers in a session
struct ShotStats {
    int attempts = 0;
    int goals = 0;
    std::vector<bool> attemptHistory;   // oldest first: true = goal
};
