// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunA690.h"
namespace gaokun {
int programDesktopBank(Device &);
int checkDesktopBank(Device &);
int attachDesktopBank(Device &,const ArmSmmu4KRange *,size_t);
int installDesktopRanges(Device &);
}
