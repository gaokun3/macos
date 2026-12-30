# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise XNU's actual socket identity predicates after applying the board patch."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT/"board/gaokun3/patches/xnu/necp-signing-identifier.patch"


class SigningRules(unittest.TestCase):
    def test_build_and_match(self):
        self.assertIn('"' + PATCH.name + '"', (ROOT/"tools/_lib/device.py").read_text())
        src=ROOT/".build/gaokun3/feeds/xnu-3199e8bc/bsd/net/necp.c"
        if not src.exists():
            self.skipTest("XNU feed not staged")
        with tempfile.TemporaryDirectory() as folder:
            work=Path(folder)
            path=work/"bsd/net/necp.c"
            path.parent.mkdir(parents=True)
            shutil.copyfile(src,path)
            subprocess.run(["git","apply","--no-index","--whitespace=error",PATCH],cwd=work,check=True)
            file=path.read_text()
            end=file.index("\n\tif (kernel_policy->condition_mask & NECP_KERNEL_CONDITION_REAL_APP_ID)",
                           file.index("// Check signing identifier independently of APP ID"))
            start=file.rindex("\n\tif (kernel_policy->condition_mask & NECP_KERNEL_CONDITION_APP_ID)",0,end)
            dedup=file.index("\n\t\tif (compared_policy->condition_mask & NECP_KERNEL_CONDITION_SIGNING_IDENTIFIER &&")
            next_term=file.index("\n\t\tif (compared_policy->condition_mask & NECP_KERNEL_CONDITION_REAL_APP_ID",dedup)
            body=r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#define u_int8_t uint8_t
#define __null_terminated
#define NECP_DATA_TRACE_LOG_CONDITION_SOCKET(...)
#define NECP_DATA_TRACE_LOG_CONDITION_SOCKET_STR(...)
#define NECP_KERNEL_CONDITION_APP_ID 1
#define NECP_KERNEL_CONDITION_SIGNING_IDENTIFIER 2
enum {FALSE=0, necp_boolean_state_false=0, necp_boolean_state_true=1};
struct policy { unsigned condition_mask, condition_negated_mask,cond_app_id; const char *cond_signing_identifier; };
static const char *cs_identity_get(const char *value){return value;}
static const char *current_proc(void){return NULL;}
static int matches(const struct policy *kernel_policy,unsigned app_id,const char *proc) {
""" + file[start:end] + r"""
    return 1;
}
static int same(const struct policy *compared_policy,const struct policy *policy) {
    do {
""" + file[dedup:next_term] + r"""
        return 1;
    } while(0);
    return 0;
}
int main(void) {
    for(unsigned mask=0;mask<4;mask++) for(unsigned neg=0;neg<4;neg++) {
        struct policy a={mask,neg&mask,123,"A"},b=a;
        b.cond_signing_identifier="B";
        assert(same(&a,&a) && same(&a,&b)==!(mask&2));
        for(unsigned id=0;id<2;id++) for(unsigned s=0;s<3;s++) {
            int app=!(mask&1) || (id!=!!(neg&1));
            int identity=!(mask&2) || ((s==1)!=!!(neg&2));
            assert(matches(&a,id?123:321,s==0?NULL:s==1?"A":"B")== (app && identity));
        }
    }
}
"""
            subprocess.run(["cc","-x","c","-std=c11","-Wall","-Wextra","-Werror","-fsanitize=address,undefined",
                            "-fno-sanitize-recover=all","-o",work/"test","-"],input=body,text=True,check=True)
            subprocess.run([work/"test"],check=True)


if __name__=="__main__":
    unittest.main()
