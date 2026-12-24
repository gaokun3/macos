// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "HimaxFrame.h"
namespace gaokun {
// One touch worker owns this bus, the early I2C path is never active at the same time.
bool openSpi();
#if GK3_MAIN
bool geniTrunks();
bool geniPending();
bool geniStartingContact();
bool requestScan120();
bool reprobeScan120();
bool armRawScan120();
bool restoreRawScan60();
int sampleScan120(GkContact contacts[10]);
#endif
int sampleSpiFirst(GkContact contacts[10], uint16_t hdr[2]);
int sampleSpi(GkContact contacts[10]);
void closeSpi();
}
