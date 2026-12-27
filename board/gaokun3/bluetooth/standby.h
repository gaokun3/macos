// SPDX-License-Identifier: BSD-2-Clause-Patent
// Private to the serial BlueTool queue. No peer addresses or payload logs.
#pragma once
static int ce_command(int fd, unsigned op, uint8_t *result, size_t bytes) {
    uint8_t cmd[]={1,(uint8_t)op,(uint8_t)(op>>8),0};
    if(write(fd,cmd,sizeof cmd)!=(ssize_t)sizeof cmd)return EIO;
    uint8_t evt[32];
    if(bytes>sizeof(evt)-7)return EINVAL;
    const size_t want=7+bytes;
    size_t got=0;
    for(unsigned i=0;i<350 && got<want;++i){
        ssize_t n=read(fd,evt+got,want-got);
        if(n>0){got+=(size_t)n;continue;}
        if(n<0 && errno==EINTR)continue;
        if(n<0 && errno==EAGAIN){usleep(2000);continue;}
        return EIO;
    }
    if(got!=want)return ETIMEDOUT;
    if(evt[0]!=4 || evt[1]!=14 || evt[2]!=4+bytes || !evt[3] ||
       evt[4]!=cmd[1] || evt[5]!=cmd[2] || evt[6])return EPROTO;
    if(bytes)memcpy(result,evt+7,bytes);
    return 0;
}
static int check_line(int fd,int park) {
    int rc=0;
    if(park)rc=ce_command(fd,0x0c03,NULL,0); // Reset to standby.
    uint8_t scan=255,version[8]={0};
    if(!rc)rc=ce_command(fd,0x0c19,&scan,1); // Read Scan Enable.
    if(!rc && scan!=0)rc=EPROTO;
    if(!rc)rc=ce_command(fd,0x1001,version,sizeof version);
    if(!rc && (!version[0] || !version[3] || version[4]!=0x1d || version[5]!=0))rc=EPROTO;
    return rc;
}
static int standby_transition(int park) {
    // Never race the system HCI client. XNU enforces exclusive tty opens.
    int fd=node("/dev/cu.BLTH");
    if(fd<0)return errno;
    int result=fcntl(fd,F_SETFL,O_NONBLOCK)<0?errno:check_line(fd,park);
    if(close(fd)<0 && !result)result=EIO;
    return result;
}
