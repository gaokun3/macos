// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

namespace gaokun {
// CB101, CB15, CB103 and CB104 share the SMR allocator under one lease.
// CB102 temporarily uses an existing SMR.
struct MediaRoutes {
    bool busy=false;
    unsigned owned=0,first=~0u,second=~0u;
    unsigned arpFirst=~0u,arpSecond=~0u;
    bool videoRetained=false,arpRetained=false;
    struct Lease {
        MediaRoutes &state;
        explicit Lease(MediaRoutes &s):state(s) {lock();}
        Lease(const Lease &)=delete;
        Lease &operator=(const Lease &)=delete;
        ~Lease(){unlock();}
        unsigned first() const {return state.first;}
        unsigned second() const {return state.second;}
        template<class F> int video(unsigned a,unsigned b,F action) {
            state.first=a;state.second=b;
            const int rc=streaming(2,action);
            state.first=state.second=~0u;
            return rc;
        }
        unsigned capacity(unsigned freeSlots) const {return freeSlots+state.owned;}
        void claimPersistent(unsigned count) {state.owned+=count;}
        void releasePersistent(unsigned count) {
            state.owned = state.owned>=count ? state.owned-count : 0;
        }
        // Called only after verifying the exact bindings. The owner's
        // private lock and wired pages remain held for the entire action.
        template<class F> int streaming(unsigned count,F action) {
            state.owned+=count;
            unlock();
            const int rc=action();
            lock();
            state.owned-=count;
            return rc;
        }
    private:
        void lock() {
            while (__atomic_exchange_n(&state.busy,true,__ATOMIC_ACQUIRE)) IOSleep(1);
        }
        void unlock() {__atomic_store_n(&state.busy,false,__ATOMIC_RELEASE);}
    };
};
class MediaLease final:public MediaRoutes::Lease {
public:
    using MediaRoutes::Lease::Lease;
};
extern MediaRoutes mediaRoutes;
}
