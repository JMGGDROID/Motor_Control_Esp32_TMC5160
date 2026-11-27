#pragma once

#include "WifiStorage.h"

namespace EthernetConnection
{
struct Status
{
    bool ready;
    bool link;
    bool pending;
    bool applyFailed;
    WifiAddress configured;
    WifiAddress current;
};

void preparePins();
void loadAddress();
void begin();
void update(bool motorIdle);
Status status();
bool saveAddress(const WifiAddress& address);
}
