#pragma once

namespace NetworkSelection
{
enum class Interface { wifi, ethernet };

void begin();
Interface active();
bool pending();
bool schedule(Interface target);
void update();
}
