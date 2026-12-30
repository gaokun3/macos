// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <fcntl.h>

static int bound(void) {
    char buf[2048]={0};
    size_t n=sizeof(buf);
    if(sysctlbyname("kern.bootargs",buf,&n,NULL,0) || n>=sizeof(buf))return 0;
    const char *required[]={"gaokun-bt-power=1", "gaokun-bt-bootstrap=1",
        "gaokun-bt-live=1", "gaokun-bt-core=1", "bt-transport-override=1"};
    for(size_t i=0;i<sizeof(required)/sizeof(required[0]);++i) {
        const char *p=buf;
        size_t len=strlen(required[i]);
        while((p=strstr(p,required[i]))) {
            if((p==buf || p[-1]==' ') && (!p[len] || p[len]==' '))break;
            ++p;
        }
        if(!p)return 0;
    }
    return !access("/dev/gkbtctl",F_OK) && !access("/dev/cu.BLTH",F_OK);
}
static int state(void) {
    int result=EIO;
    size_t size=sizeof(result);
    if(sysctlbyname("kern.qbt_boot",&result,&size,NULL,0))return EIO;
    return size==sizeof(result)?result:EPROTO;
}

static int check_firmware(void) {
    char firmware[64]={0};
    size_t n=sizeof(firmware);
    if(sysctlbyname("kern.qbt_firmware",firmware,&n,NULL,0))return errno;
    return n==sizeof("WCN6855") && !memcmp(firmware,"WCN6855",n)?0:EPROTO;
}
static int ctl=-1;
static int node(const char *path) {
    int fd=open(path,O_RDWR|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return -1;
    struct stat st;
    if(fstat(fd,&st) || !S_ISCHR(st.st_mode) || st.st_uid || (st.st_mode&0777)!=0600){
        close(fd);errno=EPERM;return -1;
    }
    return fd;
}
static int phase(void) {
    unsigned value;
    return ctl<0 || ioctl(ctl,_IOR('Q',4,unsigned),&value)?-1:(int)value;
}
static int open_control(void){
    int cb=bound(), st=state(), ac=access("/dev/cu.BLTH",F_OK);
    if(ctl>=0 || !cb || st!=ENETDOWN || ac)return EBUSY;
    errno=0; ctl=node("/dev/gkbtctl");
    if(ctl<0)return errno;
    if(phase()!=0 || ioctl(ctl,_IO('Q',8),0) || phase()!=9){
        close(ctl);ctl=-1;return EIO;
    }
    return 0;
}

static int allowed(void) { return geteuid()==0 && bound(); }
static void drop_control(void) {
    if(ctl>=0) {close(ctl);ctl=-1;}
}
static int request_shutdown(void) {
    if(ctl<0)return ENETDOWN;
    return ioctl(ctl,_IO('Q',11),0) ? errno : 0;
}
#include "standby.h"
#include "owner.h"
