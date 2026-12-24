// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>
extern "C" {
#include "himax_protocol.h"
}

namespace gaokun::hxrate {
// Use the pinned EwokOS 865484bf SPI, detect and sense-on functions. Its
// cold probe deliberately waits 2 seconds and polls for up to 60 seconds.
// Only the post-VFP path uses the Linux fc0dc32e1 runtime reload budget.
inline bool put(himax_dev_t &d, uint32_t reg, uint32_t value) {
    uint8_t data[4]={uint8_t(value),uint8_t(value>>8),uint8_t(value>>16),uint8_t(value>>24)};
    return !himax_reg_write(&d,reg,data,sizeof(data));
}
inline bool getWord(himax_dev_t &d,uint32_t reg,uint32_t &value) {
    uint8_t p[4]{};
    if(himax_reg_read(&d,reg,p,sizeof(p)))return false;
    value=uint32_t(p[0])|(uint32_t(p[1])<<8)|(uint32_t(p[2])<<16)|(uint32_t(p[3])<<24);
    return true;
}
inline bool checked(himax_dev_t &d,uint32_t reg,uint32_t value) {
    uint32_t actual=0;
    return put(d,reg,value) && getWord(d,reg,actual) && actual==value;
}
enum Step : unsigned { Idle, Detect, DisableReload, Sorting, Nframe, Clear, Sense,
                       Reload, Raw, Mailbox, Ready };
inline Step resume(himax_dev_t &d) {
    if(!d.reset || !d.delay_us || !d.bus.xfer || d.ic_id!=HIMAX_IC_ID)return Detect;
    // himax_hw_reinit(false) / himax_mcu_power_on_init, himax-spi-core.c
    if(himax_chip_detect(&d) || d.ic_id!=HIMAX_IC_ID)return Detect;
    if(himax_disable_fw_reload(&d))return DisableReload;
    for(unsigned i=0;i<3;++i) {
        if(!put(d,HIMAX_DSRAM_SORTING_MODE_EN,0))return Sorting;
        d.delay_us(d.hw_ctx,1000);
        uint32_t word=0;
        if(!getWord(d,HIMAX_DSRAM_SORTING_MODE_EN,word))return Sorting;
        if(!word)break;
        if(i==2)return Sorting;
    }
    if(!put(d,HIMAX_DSRAM_SET_NFRAME,1))return Nframe;
    if(!put(d,HIMAX_DSRAM_2ND_FLASH_RELOAD,0))return Clear;
    if(himax_sense_on(&d,false))return Sense;
    for(unsigned i=0;i<30;++i) {
        uint32_t word=0;
        if(!getWord(d,HIMAX_DSRAM_2ND_FLASH_RELOAD,word))return Reload;
        if(word==HIMAX_DSRAM_FW_RELOAD_DONE)
            return put(d,HIMAX_DSRAM_RAW_OUT_SEL,HIMAX_RAW_OUT_SELECT)?Ready:Raw;
        if(i!=29)d.delay_us(d.hw_ctx,10000);
    }
    return Reload;
}

// HakiOS cd0835c himax_sense_on, same HX83121A. Only run after a
// successful Linux restart and five *entirely* blank SPI reads. No
// calibration, flash programming, panel commands or synthetic contacts.
enum Arm : unsigned { NotTried, Pointer, Mode, Single, Latch, Select, Armed };
inline Arm armSingle(himax_dev_t &d) {
    if(d.ic_id!=HIMAX_IC_ID || !d.bus.xfer)return NotTried;
    if(!checked(d,0x10000000U,0))return Pointer;
    if(!checked(d,HIMAX_DSRAM_SORTING_MODE_EN,0))return Mode;
    if(!checked(d,HIMAX_DSRAM_SET_NFRAME,1))return Single;
    if(!checked(d,HIMAX_DSRAM_SET_NFRAME,0x7f0c0001U))return Latch;
    if(!checked(d,HIMAX_DSRAM_RAW_OUT_SEL,HIMAX_RAW_OUT_SELECT))return Select;
    return Armed;
}
} // namespace gaokun::hxrate
