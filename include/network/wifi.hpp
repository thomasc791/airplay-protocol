#pragma once

#include <functional>

bool wifi_onboard(const std::function<bool()> &stopRequested);
