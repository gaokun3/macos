// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "OskPolicy.h"
#include <initializer_list>
#include <cassert>
int main() {
    assert(gaokun_osk_boot("-v gaokun-osk=1 cpus=7"));
    for (auto s : {"", "gaokun-osk=0", "gaokun-osk=2", "gaokun-osk=10",
                   "othergaokun-osk=1", "gaokun-osk=1 gaokun-osk=1", "gaokun-osk=1 gaokun-osk=0"})
        assert(!gaokun_osk_boot(s));
    assert(!erhai_osk_is_external_keyboard(false,0x12d1,0x10b8,"USB",1,6));
    assert(!erhai_osk_is_external_keyboard(true,0x12d1,0,"Embedded",1,6));
    assert(!erhai_osk_is_external_keyboard(false,1,1,"USB",1,2));
    assert(!erhai_osk_is_external_keyboard(false,1,1,"Virtual",1,6));
    assert(erhai_osk_is_external_keyboard(false,1,1,"USB",1,6));
    assert(erhai_osk_is_external_keyboard(false,1,1,"Bluetooth Low Energy",1,6));
    ErhaiOskPolicy p{};
    auto action=[&](bool cover,unsigned count,bool shown,bool control=false) {
        return erhai_osk_evaluate(&p,cover,count,shown,control).action;
    };
    assert(action(false,0,false)==ERHAI_OSK_SHOW);
    assert(action(false,0,true)==ERHAI_OSK_NONE);
    assert(action(true,0,true)==ERHAI_OSK_HIDE);
    assert(action(false,1,false)==ERHAI_OSK_NONE);
    assert(action(false,0,false)==ERHAI_OSK_SHOW);
    assert(action(false,0,false,true)==ERHAI_OSK_NONE);
    assert(gaokun_osk_flag("gaokun-osk=1 gaokun-osk-lock=1","gaokun-osk-lock="));
    assert(!gaokun_osk_flag("gaokun-osk=1 gaokun-osk-fix=1","gaokun-osk-lock="));
    assert(!gaokun_osk_flag("gaokun-osk-lock=1 gaokun-osk-lock=1","gaokun-osk-lock="));
    GaokunOskLock lock{};
    auto recover=[&](unsigned generation, GaokunPanel panel=GK_PANEL_MISSING,
                     bool physical=false, bool enabled=true, bool shared=false) {
        return gaokun_osk_recover(&lock,generation,physical,enabled,shared,panel);
    };
    assert(!recover(0));
    gaokun_osk_transition(&lock,true);
    unsigned first=lock.generation;
    assert(!recover(first,GK_PANEL_UNKNOWN));
    assert(!recover(first,GK_PANEL_PRESENT));
    assert(!recover(first,GK_PANEL_MISSING,true));
    assert(!recover(first,GK_PANEL_MISSING,false,false));
    assert(!recover(first,GK_PANEL_MISSING,false,true,true));
    assert(recover(first));
    gaokun_osk_transition(&lock,true);
    assert(!recover(first));
    gaokun_osk_transition(&lock,false);
    assert(!recover(first));
    gaokun_osk_transition(&lock,true);
    assert(!recover(first));
    assert(recover(lock.generation));
}
