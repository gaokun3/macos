// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "HimaxFrame.h"
namespace gaokun {
// One touch worker owns this bus, the early I2C path is never active at the same time.
bool openSpi();
int sampleSpi(GkContact contacts[10]);
void closeSpi();
}
