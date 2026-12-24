// SPDX-License-Identifier: BSD-2-Clause-Patent
// NM4b: pinned Mesa A690 gen-6 single-RGBA8 SYSMEM triangle pass. Host-only
// register calibration; NOT GPU hardware qualified and NOT a general renderer.
#ifndef GAOKUN_A690_GRAPHICS_PM4_H
#define GAOKUN_A690_GRAPHICS_PM4_H
#include "../native/GaokunA690Pm4.h"
#include "GaokunA690TexturePm4.h"
namespace gaokun::a690::metal {
using gaokun::a690::TargetError; using gaokun::a690::kChipIdA690;
using gaokun::a690::pm4Type4Header; using gaokun::a690::pm4Type7Header; using gaokun::a690::pm4OddParityBit;
inline constexpr uint32_t kCpLoadState6Geom=0x32U,kCpLoadState6Frag=0x34U;
inline constexpr uint32_t kStateSrcIndirect=2U,kSbVsShader=8U,kSbFsShader=12U;
inline constexpr uint32_t kSpModeCntl=0xab00U,kSpUpdateCntl=0xbb08U,kHlsqSharedConsts=0xbb11U;
inline constexpr uint32_t kSpVsConstConfig=0xb800U,kSpFsConstConfig=0xbb10U;
inline constexpr uint32_t kSpVsConfig=0xa823U,kSpFsConfig=0xab04U;
inline constexpr uint32_t kSpVsCntl0=0xa800U,kSpFsCntl0=0xa980U;
inline constexpr uint32_t kSpVsInstrSize=0xa824U,kSpFsInstrSize=0xab05U;
inline constexpr uint32_t kSpVsPcOffset=0xa81bU,kSpFsPcOffset=0xa982U;
inline constexpr uint32_t kSpVsBase=0xa81cU,kSpFsBase=0xa983U;
// pinned freedreno_devices.py FD690[a6xx_base,a6xx_gen4,broken_ds_ubwc_quirk] magic_raw.
inline constexpr uint32_t kRestoreRegs[11][2]={{0xaaf2U,0x00c00000U},{0x9804U,0x1fU},{0x9805U,0x7U},{0xa0f8U,0x7U},{0xb600U,0x04c00000U},{0x8600U,0U},{0xae03U,0x1400U},{0xae00U,0x01200000U},{0xbe04U,0U},{0x9600U,0x02000400U},{0x0e12U,1U}};
inline uint64_t graphicsFnv1a64(const uint32_t *words,size_t dwords){const uint8_t*p=reinterpret_cast<const uint8_t*>(words);uint64_t h=14695981039346656037ULL;for(size_t i=0;i<dwords*4U;i++){h^=p[i];h*=1099511628211ULL;}return h;}
enum class GraphicsStage:uint32_t{Vertex=0U,Fragment=1U};
inline constexpr uint32_t kVertexPositionSlot=0U,kFragmentData0Slot=4U,kIr3InvalidRegId=0xfcU; // ir3 INVALID_REG, not six-bit hardware 0x3f
// NM12 additive calibration: pinned Turnip tu6_emit_vs writes
// ir3_find_sysval_regid(vs, SYSTEM_VALUE_VERTEX_ID) into VFD_CNTL_1.REGID4VTX.
// Zero keeps the legacy stream (all four invalid 0xfc). A nonzero opt-in is
// exactly kVertexIdWireFlag | valid full IR3 GPR regid (0,4,...,248).
inline constexpr uint32_t kVertexIdWireFlag=0x100U;
inline bool graphicsVertexIdRegValid(uint32_t r){return r<kIr3InvalidRegId&&(r&3U)==0U;}
inline uint32_t graphicsFloatBits(float f){union{float f;uint32_t u;}v;v.f=f;return v.u;}
// Caller extracts these fields from the exact pinned ir3_shader_variant.
struct GraphicsShaderMeta{
 GraphicsStage stage=GraphicsStage::Vertex;
 uint32_t instrLen=0U,constLenVec4=0U; int32_t maxReg=-1,maxHalfReg=-1; uint32_t branchstackHw=0U,numSamp=0U,numUavs=0U;
 bool doubleThreadsize=false,mergedRegs=false,earlyPreamble=false;
 uint32_t totalIn=0U,pvtmemSizeBytes=0U; bool needFullQuad=false,needPixLod=false;
 // Exactly one actual ir3_shader_output is supported. No guessed register IDs.
 uint32_t outputsCount=0U,outputRegId=0U,outputSlot=0U;
 bool outputHalf=false; uint32_t outputAliasedComponents=0U;
 // Explicit variant flags; this canonical single-position/no-input pass rejects non-baseline values.
 uint32_t attrIn=0U,clipMask=0U,cullMask=0U; bool multiPosOutput=false;
 uint32_t samplerPrefetch=0U; bool readsPrimid=false,sampleShading=false,fragFace=false;
 bool writesPosition=false,writesSampleMask=false,writesStencilRef=false;
 bool dualSrcBlend=false; uint32_t fragCoordCompMask=0U;
 // Count of sysval inputs whose register ID is valid (not pinned invalid 0xfc).
 // The canonical no-sysval pass rejects nonzero instead of guessing wiring.
 uint32_t validSysvalRegs=0U;
};
inline uint32_t graphicsAlignedConstLen(uint32_t n){return (n+3U)&~3U;}
inline uint32_t graphicsConfigWord(const GraphicsShaderMeta&m){return 0x100U|(m.numSamp<<9)|(m.numSamp<<17)|(m.numUavs<<22);}
inline uint32_t graphicsConstConfigWord(const GraphicsShaderMeta&m){return (graphicsAlignedConstLen(m.constLenVec4)>>2)|0x100U;}
inline TargetError validateGraphicsShaderMeta(const GraphicsShaderMeta&m,bool allowVsVertexId=false){
 if(m.constLenVec4>127U)return TargetError::RangeOverflow;
 if(m.instrLen==0U||m.instrLen>127U)return TargetError::RangeOverflow;
 if(m.maxReg<-1||m.maxReg>62||m.maxHalfReg<-1||m.maxHalfReg>62)return TargetError::RangeOverflow;
 if(m.branchstackHw>126U||(m.branchstackHw&1U)!=0U)return TargetError::RangeOverflow;
 if(m.numSamp!=0U||m.numUavs!=0U||m.earlyPreamble||m.pvtmemSizeBytes!=0U||m.needFullQuad||m.needPixLod)return TargetError::InvalidArgument;
 // NM12: only an explicitly wired VS vertex-ID system value (one scalar input,
 // no vertex attributes) relaxes total_in. The default public validation stays
 // byte-for-byte strict for every legacy caller.
 const bool vsVertexId=allowVsVertexId&&m.stage==GraphicsStage::Vertex;
 if(vsVertexId){if(m.totalIn!=1U||m.validSysvalRegs!=1U)return TargetError::InvalidArgument;}
 else if(m.totalIn!=0U||m.validSysvalRegs!=0U)return TargetError::InvalidArgument;
 if(m.outputsCount!=1U||m.outputRegId>62U||m.outputHalf||m.outputAliasedComponents!=0U)return TargetError::InvalidArgument;
 const uint32_t slot=m.stage==GraphicsStage::Vertex?kVertexPositionSlot:kFragmentData0Slot;
 if(m.outputSlot!=slot)return TargetError::InvalidArgument;
 if(m.attrIn!=0U||m.clipMask!=0U||m.cullMask!=0U||m.multiPosOutput||m.samplerPrefetch!=0U||m.readsPrimid||m.sampleShading||m.fragFace||m.writesSampleMask||m.writesStencilRef||m.dualSrcBlend||m.fragCoordCompMask!=0U)return TargetError::InvalidArgument;
 // VS writes_pos describes its required gl_Position output; FS writes_pos would write depth.
 if(m.stage==GraphicsStage::Vertex?!m.writesPosition:m.writesPosition)return TargetError::InvalidArgument;
 // Pinned SP_VS_CNTL_0 has no threadsize selection (only .threadmode, canonical 0);
 // double_threadsize is a FS-only control here. Reject rather than silently ignore.
 if(m.stage==GraphicsStage::Vertex&&m.doubleThreadsize)return TargetError::InvalidArgument;
 return TargetError::Ok;
}
inline uint32_t graphicsCntl0Word(const GraphicsShaderMeta&m){
 const uint32_t half=static_cast<uint32_t>(m.maxHalfReg+1),full=static_cast<uint32_t>(m.maxReg+1);
 const uint32_t footprint=((half&0x3fU)<<1)|((full&0x3fU)<<7)|(((full>>6)&1U)<<27)|(((half>>6)&1U)<<30);
 uint32_t w=footprint|(m.branchstackHw<<13);
 if(m.stage==GraphicsStage::Fragment)w|=(m.doubleThreadsize?0x00100000U:0U)|0x01000000U;
 if(m.mergedRegs)w|=(m.stage==GraphicsStage::Vertex?0x00100000U:0x80000000U);
 return w;
}
inline TargetError validateGraphicsIova(uint64_t p,uint32_t align){if(p==0ULL)return TargetError::InvalidArgument;if((p&(static_cast<uint64_t>(align)-1U))!=0ULL)return TargetError::BadAlignment;return TargetError::Ok;}
inline uint32_t graphicsStageOpcode(GraphicsStage s){return s==GraphicsStage::Fragment?kCpLoadState6Frag:kCpLoadState6Geom;}
inline uint32_t graphicsStageBlock(GraphicsStage s){return s==GraphicsStage::Fragment?kSbFsShader:kSbVsShader;}
inline uint32_t graphicsStageConfigReg(GraphicsStage s){return s==GraphicsStage::Fragment?kSpFsConfig:kSpVsConfig;}
inline uint32_t graphicsStageConstConfigReg(GraphicsStage s){return s==GraphicsStage::Fragment?kSpFsConstConfig:kSpVsConstConfig;}
inline uint32_t graphicsStageCntlReg(GraphicsStage s){return s==GraphicsStage::Fragment?kSpFsCntl0:kSpVsCntl0;}
inline uint32_t graphicsStageInstrReg(GraphicsStage s){return s==GraphicsStage::Fragment?kSpFsInstrSize:kSpVsInstrSize;}
inline uint32_t graphicsStagePcReg(GraphicsStage s){return s==GraphicsStage::Fragment?kSpFsPcOffset:kSpVsPcOffset;}
inline uint32_t graphicsStageBaseReg(GraphicsStage s){return s==GraphicsStage::Fragment?kSpFsBase:kSpVsBase;}
struct GraphicsSubmission{
 GraphicsShaderMeta vs{},fs{}; const uint32_t*vsCode=nullptr,*fsCode=nullptr; size_t vsDwords=0U,fsDwords=0U;
 uint64_t vsIova=0ULL,fsIova=0ULL; const uint32_t*vsConstants=nullptr,*fsConstants=nullptr;
 uint32_t width=0U,height=0U; uint64_t rtIova=0ULL; uint32_t rtArrayPitchBytes=0U;
 uint64_t fenceIova=0ULL; uint32_t fenceValue=0U;
 // Writable 8-byte scratch used for pinned CCU TS clean events, never a completion fence.
 uint64_t ccuScratchIova=0ULL;
 // NM11: appended so legacy aggregate/value initialization keeps its layout
 // and RGBA default. BGRA adds the calibrated RB_MRT_BUF_INFO=0x2030 packet;
 // RGBA remains the byte-identical legacy stream without that packet.
 PixelFormat rtFormat=PixelFormat::Rgba8Unorm;
 // NM12: fits the former six-byte tail padding at offset 324 (size stays 328,
 // so NM9/NM10 scratch sizes do not grow). Zero means legacy invalid-REGID4VTX;
 // nonzero is kVertexIdWireFlag | actual pinned VS input regid. A zero memset
 // of old WireBridge objects therefore remains safely unwired.
 uint32_t vsVertexIdWire=0U;
};
inline constexpr uint32_t kRbMrtBufInfoReg=0x8822U,kRbMrtBufInfoRgba8=0x00000030U,kRbMrtBufInfoBgra8=0x00002030U;
inline uint32_t graphicsMrtBufInfoWord(PixelFormat f){return f==PixelFormat::Bgra8Unorm?kRbMrtBufInfoBgra8:kRbMrtBufInfoRgba8;}
struct GraphicsIovaSpan{uint64_t lo,hi;};
inline TargetError validateGraphicsSubmission(const GraphicsSubmission&s){
 TargetError e; if(!isSupportedPixelFormat(s.rtFormat))return TargetError::InvalidArgument;
 if(s.vs.stage!=GraphicsStage::Vertex||s.fs.stage!=GraphicsStage::Fragment)return TargetError::InvalidArgument;
 const bool vsVertexId=s.vsVertexIdWire!=0U;
 if(vsVertexId&&((s.vsVertexIdWire&~0xffU)!=kVertexIdWireFlag||!graphicsVertexIdRegValid(s.vsVertexIdWire&0xffU)))return TargetError::InvalidArgument;
 if((e=validateGraphicsShaderMeta(s.vs,vsVertexId))!=TargetError::Ok)return e; if((e=validateGraphicsShaderMeta(s.fs))!=TargetError::Ok)return e;
 if(s.vsCode==nullptr||s.fsCode==nullptr||s.vsDwords==0U||s.fsDwords==0U)return TargetError::InvalidArgument;
 if(static_cast<uint64_t>(s.vsDwords)>static_cast<uint64_t>(s.vs.instrLen)*32ULL||static_cast<uint64_t>(s.fsDwords)>static_cast<uint64_t>(s.fs.instrLen)*32ULL)return TargetError::RangeOverflow;
 if((e=validateGraphicsIova(s.vsIova,128U))!=TargetError::Ok)return e; if((e=validateGraphicsIova(s.fsIova,128U))!=TargetError::Ok)return e;
 if((e=validateGraphicsIova(s.rtIova,64U))!=TargetError::Ok)return e; if((e=validateGraphicsIova(s.fenceIova,8U))!=TargetError::Ok)return e; if((e=validateGraphicsIova(s.ccuScratchIova,8U))!=TargetError::Ok)return e;
 if(s.width==0U||s.height==0U||s.width>1024U||s.height>1024U)return TargetError::RangeOverflow;
 const uint32_t rowBytes=s.width*4U; if((rowBytes&63U)!=0U)return TargetError::BadAlignment;
 if((s.rtArrayPitchBytes&63U)!=0U)return TargetError::BadAlignment; const uint64_t rtBytes=static_cast<uint64_t>(rowBytes)*s.height;
 if(static_cast<uint64_t>(s.rtArrayPitchBytes)<rtBytes)return TargetError::RangeOverflow;
 const uint32_t*ct[2]={s.vsConstants,s.fsConstants}; const GraphicsShaderMeta*mm[2]={&s.vs,&s.fs};
 for(int k=0;k<2;k++){if(mm[k]->constLenVec4==0U){if(ct[k]!=nullptr)return TargetError::InvalidArgument;}else if(ct[k]==nullptr)return TargetError::InvalidArgument;}
 const uint64_t codeBytes[2]={static_cast<uint64_t>(s.vsDwords)*4ULL,static_cast<uint64_t>(s.fsDwords)*4ULL};
 const uint64_t base[5]={s.vsIova,s.fsIova,s.rtIova,s.fenceIova,s.ccuScratchIova};
 const uint64_t len[5]={codeBytes[0],codeBytes[1],rtBytes,8ULL,8ULL};
 for(int i=0;i<5;i++){if(base[i]>UINT64_MAX-len[i])return TargetError::RangeOverflow; for(int j=0;j<i;j++)if(base[i]<base[j]+len[j]&&base[j]<base[i]+len[i])return TargetError::InvalidArgument;}
 return TargetError::Ok;
}
struct GraphicsReg{uint32_t reg,value;};
// Pinned default single-viewport state. Values are A690/Turnip calibration, not silicon qualification.
inline constexpr GraphicsReg kGraphicsCoreRegs[]={
 {0xa009U,3U},{0x8811U,0x10U},{0xa007U,0U},{0x8110U,0U},{0x80afU,0U},{0x8004U,0U},
 {0xa000U,0U},{0xa001U,0xfcfcfcfcU},{0xa006U,0U},{0x9806U,0U},{0xb982U,7U},
 {0xb983U,0xfcfcfcfcU},{0xb984U,0xfcfcfcfcU},{0xb985U,0xfcfcfcfcU},{0xb986U,0xfcfcU},
 {0x8005U,0U},{0x8809U,0U},{0x880aU,0U},{0x8810U,0U},{0x8101U,0U},{0x8109U,0U},
 {0x9212U,0xffffffffU},{0x9213U,0xffffffffU},{0x9214U,0xffffffffU},{0x9215U,0xffffffffU},{0x9304U,0xff00ff00U},{0xa99eU,8U},
 {0xa98cU,0xfcfcfc00U},{0xa98bU,0xfU},{0x880bU,0U},{0x880dU,0xfU},
 {0xa008U,6U},{0x9b07U,6U},{0xa802U,1U},{0x9101U,0x00ffff00U},{0x9311U,0x00ffff00U},{0x8001U,0U},{0x9104U,0x00ffffffU},{0x9314U,0x00ffffffU},{0x809bU,0U},
 {0xa989U,0x100U},{0x8865U,0x00010100U},{0x8820U,0x780U},{0x8821U,0U},{0xa98dU,1U},{0x880cU,1U},
 {0x8860U,0U},{0x8861U,0U},{0x8862U,0U},{0x8863U,0U},
 {0x8090U,0x2010U},{0x8000U,0xc0U},{0x9108U,0U},{0x9981U,0U},{0x9980U,0U},{0x9107U,0U},{0x8a00U,0U},{0x8a10U,0U},{0x8a20U,0U},{0x8a30U,0U},
 {0x8091U,0xffc00001U},{0x8092U,0x10U},{0x8099U,0U},{0x980aU,0U},{0x8801U,0x10U},{0x8864U,0U},
 {0x8871U,0U},{0x8114U,0U},{0x8878U,0U},{0x8879U,0U},{0x8880U,0U},{0x8115U,0U},{0x8888U,0U},{0x8889U,0U},{0x8887U,0U},
 {0x8872U,0U},{0x8873U,0U},{0x8874U,0U},{0x8881U,0U},{0x8098U,0U},
 {0x8100U,0U},{0x8898U,0U},{0x8102U,0x30U},{0x880eU,0U},{0x880fU,0U},{0xa98aU,0U},
 {0xa996U,0x30U},{0x8905U,0U}
};
inline constexpr size_t kGraphicsCoreRegCount=sizeof(kGraphicsCoreRegs)/sizeof(kGraphicsCoreRegs[0]);
struct GraphicsSink{uint32_t*out;size_t cap,n;bool counting;};
inline bool gsWords(GraphicsSink&s,size_t words){return s.n<=s.cap&&words<=s.cap-s.n;}
inline bool gsPut(GraphicsSink&s,uint32_t w){if(!s.counting){if(s.n>=s.cap)return false;s.out[s.n]=w;}++s.n;return true;}
inline bool gsType4(GraphicsSink&s,uint32_t reg,uint32_t val){if(!gsWords(s,2U))return false;gsPut(s,pm4Type4Header(reg,1U));gsPut(s,val);return true;}
inline bool gsPair(GraphicsSink&s,uint32_t reg,uint64_t val){if(!gsWords(s,3U))return false;gsPut(s,pm4Type4Header(reg,2U));gsPut(s,static_cast<uint32_t>(val));gsPut(s,static_cast<uint32_t>(val>>32));return true;}
inline bool gsType7(GraphicsSink&s,uint32_t op,uint32_t count,const uint32_t*payload){if(!gsWords(s,1U+count))return false;gsPut(s,pm4Type7Header(op,count));for(uint32_t i=0;i<count;i++)gsPut(s,payload[i]);return true;}
inline bool gsOne7(GraphicsSink&s,uint32_t op,uint32_t payload){return gsType7(s,op,1U,&payload);}
inline bool gsEvent(GraphicsSink&s,uint32_t event,uint64_t addr,uint32_t val){uint32_t p[4]={event,static_cast<uint32_t>(addr),static_cast<uint32_t>(addr>>32),val};return gsType7(s,0x46U,4U,p);}
inline bool gsStageState(GraphicsSink&s,const GraphicsShaderMeta&m,uint64_t iova){
 return gsType4(s,graphicsStageConstConfigReg(m.stage),graphicsConstConfigWord(m))&&gsType4(s,graphicsStageConfigReg(m.stage),graphicsConfigWord(m))&&gsType4(s,graphicsStageCntlReg(m.stage),graphicsCntl0Word(m))&&gsType4(s,graphicsStageInstrReg(m.stage),m.instrLen)&&gsType4(s,graphicsStagePcReg(m.stage),0U)&&gsPair(s,graphicsStageBaseReg(m.stage),iova);
}
inline bool gsPreload(GraphicsSink&s,const GraphicsShaderMeta&m,uint64_t iova){uint32_t p[3]={(kStateSrcIndirect<<16)|(graphicsStageBlock(m.stage)<<18)|(m.instrLen<<22),static_cast<uint32_t>(iova),static_cast<uint32_t>(iova>>32)};return gsType7(s,graphicsStageOpcode(m.stage),3U,p);}
inline bool gsConstants(GraphicsSink&s,const GraphicsShaderMeta&m,const uint32_t*data){const uint32_t d=m.constLenVec4*4U;if(!gsWords(s,4U+d))return false;gsPut(s,pm4Type7Header(graphicsStageOpcode(m.stage),3U+d));gsPut(s,(1U<<14)|(graphicsStageBlock(m.stage)<<18)|(m.constLenVec4<<22));gsPut(s,0U);gsPut(s,0U);for(uint32_t i=0;i<d;i++)gsPut(s,data[i]);return true;}
inline bool emitGraphicsAll(GraphicsSink&s,const GraphicsSubmission&sub){
 for(uint32_t r=0;r<11U;r++){if(r==1U){if(!gsWords(s,3U))return false;gsPut(s,pm4Type4Header(kRestoreRegs[r][0],2U));gsPut(s,kRestoreRegs[r][1]);gsPut(s,kRestoreRegs[++r][1]);}else if(!gsType4(s,kRestoreRegs[r][0],kRestoreRegs[r][1]))return false;}
 if(!gsType4(s,kHlsqSharedConsts,0U)||!gsType4(s,kSpModeCntl,5U)||!gsType4(s,kSpUpdateCntl,0x9fU))return false;
 if(!gsStageState(s,sub.vs,sub.vsIova)||!gsStageState(s,sub.fs,sub.fsIova))return false;
 if(!gsPreload(s,sub.vs,sub.vsIova)||!gsPreload(s,sub.fs,sub.fsIova))return false;
 if(sub.vs.constLenVec4!=0U&&!gsConstants(s,sub.vs,sub.vsConstants))return false; if(sub.fs.constLenVec4!=0U&&!gsConstants(s,sub.fs,sub.fsConstants))return false;
 const uint32_t br=(sub.height-1U)<<16|(sub.width-1U),row=sub.width*4U;
 // SYSMEM begin: window -> bin -> CP_SET_MARKER(DIRECT_RENDER) -> cache reset -> visibility/mode.
 const GraphicsReg begin[]={{0x80f0U,0U},{0x80f1U,br},{0x840aU,0U},{0x840bU,br},{0x8890U,0U},{0x88d4U,0U},{0xb4d1U,0U},{0xb307U,0U},{0x80a1U,0x03c00000U},{0x8800U,0x03c00000U},{0x88d3U,0U}};
 for(const auto&r:begin)if(!gsType4(s,r.reg,r.value))return false;
 if(!gsOne7(s,0x65U,1U)||!gsOne7(s,0x1dU,0U))return false;
 if(!gsEvent(s,29U,sub.ccuScratchIova,0U)||!gsEvent(s,28U,sub.ccuScratchIova,0U))return false;
 if(!gsOne7(s,0x46U,25U)||!gsOne7(s,0x46U,24U)||!gsType7(s,0x26U,0U,nullptr)||!gsType4(s,0x8e07U,0x40000000U))return false;
 if(!gsOne7(s,0x64U,1U)||!gsOne7(s,0x63U,0U))return false;
 if(!gsType4(s,0xb980U,sub.fs.doubleThreadsize?1U:0U))return false;
 for(const auto&r:kGraphicsCoreRegs){
  const uint32_t value=(r.reg==0xa001U&&sub.vsVertexIdWire!=0U)?((r.value&0xffffff00U)|(sub.vsVertexIdWire&0xffU)):r.value;
  if(!gsType4(s,r.reg,value))return false;
 }
 // Additive NM11 packet only for BGRA8: legacy RGBA8 stream stays word-identical.
 if(sub.rtFormat==PixelFormat::Bgra8Unorm&&!gsType4(s,kRbMrtBufInfoReg,graphicsMrtBufInfoWord(sub.rtFormat)))return false;
 for(uint32_t r=0;r<32U;r++)if(!gsType4(s,0xa0d0U+r,0U))return false;
 if(!gsType4(s,0xa803U,sub.vs.outputRegId|0x00000f00U)||!gsType4(s,0xa813U,0U)||!gsType4(s,0x9301U,0x00ff0004U)||!gsType4(s,0x9b01U,4U))return false;
 if(!gsType4(s,0xa98eU,sub.fs.outputRegId))return false;
 if(!gsType4(s,0x8010U,graphicsFloatBits(static_cast<float>(sub.width)/2.0f))||!gsType4(s,0x8011U,graphicsFloatBits(static_cast<float>(sub.width)/2.0f))||!gsType4(s,0x8012U,graphicsFloatBits(static_cast<float>(sub.height)/2.0f))||!gsType4(s,0x8013U,graphicsFloatBits(static_cast<float>(sub.height)/2.0f))||!gsType4(s,0x8014U,0U)||!gsType4(s,0x8015U,0x3f800000U))return false;
 if(!gsType4(s,0x80d0U,0U)||!gsType4(s,0x80d1U,br)||!gsType4(s,0x8070U,0U)||!gsType4(s,0x8071U,0x3f800000U)||!gsType4(s,0x88c0U,0U)||!gsType4(s,0x88c1U,0x3f800000U)||!gsType4(s,0x8006U,0x0007fdffU)||!gsType4(s,0x80b0U,0U)||!gsType4(s,0x80b1U,br))return false;
 if(!gsType4(s,0x8823U,row>>6)||!gsType4(s,0x8824U,sub.rtArrayPitchBytes>>6)||!gsPair(s,0x8825U,sub.rtIova)||!gsType4(s,0x8827U,0U)||!gsPair(s,0x8903U,0ULL))return false;
 for(uint32_t i=1;i<8U;i++){const uint32_t b=0x8820U+8U*i;if(!gsType4(s,b,0U)||!gsType4(s,b+3U,0U)||!gsType4(s,b+4U,0U)||!gsPair(s,b+5U,0ULL)||!gsType4(s,b+7U,0U)||!gsType4(s,0xa996U+i,0U)||!gsPair(s,0x8903U+3U*i,0ULL)||!gsType4(s,0x8905U+3U*i,0U))return false;}
 const uint32_t draw[3]={0x84U,1U,3U};if(!gsType7(s,0x38U,3U,draw))return false;
 if(!gsOne7(s,0x1dU,0U)||!gsType4(s,0x8100U,0U)||!gsOne7(s,0x46U,38U)||!gsEvent(s,29U,sub.ccuScratchIova,0U)||!gsEvent(s,4U,sub.fenceIova,sub.fenceValue))return false;
 return true;
}
// All arguments are validated and a counting pass completes before the first output write.
inline TargetError emitA690GraphicsSubmission(const GraphicsSubmission&s,uint32_t*out,size_t cap,size_t*outDwords,uint64_t*outVsDigest=nullptr,uint64_t*outFsDigest=nullptr){
 if(outDwords==nullptr)return TargetError::InvalidArgument;TargetError e=validateGraphicsSubmission(s);if(e!=TargetError::Ok)return e;if(out==nullptr)return TargetError::InvalidArgument;
 GraphicsSink dry{nullptr,SIZE_MAX,0U,true};if(!emitGraphicsAll(dry,s))return TargetError::InvalidPayload;if(dry.n>cap)return TargetError::BufferOverflow;
 GraphicsSink sink{out,cap,0U,false};if(!emitGraphicsAll(sink,s)||sink.n!=dry.n)return TargetError::InvalidPayload;*outDwords=sink.n;
 if(outVsDigest!=nullptr)*outVsDigest=graphicsFnv1a64(s.vsCode,s.vsDwords);if(outFsDigest!=nullptr)*outFsDigest=graphicsFnv1a64(s.fsCode,s.fsDwords);return TargetError::Ok;
}
// ---------------------------------------------------------------------------
// Independent NM4b verifier: parses raw PM4, owns its protocol order and
// expected constants, checks parity/truncation/trailing words and semantic cross links.
// It neither calls emitter helpers nor reads submission structures.
// ---------------------------------------------------------------------------
struct GraphicsVerification {
 size_t dwords=0U; uint32_t type4Packets=0U,type7Packets=0U,drawPackets=0U;
 uint32_t width=0U,height=0U,rtRowPitchWords=0U,rtArrayPitchWords=0U;
 uint32_t vsConstSlots=0U,fsConstSlots=0U,vsInstrLen=0U,fsInstrLen=0U;
 uint32_t vsOutputRegId=0U,fsOutputRegId=0U,vsCntl0=0U,fsCntl0=0U;
 uint64_t vsIova=0ULL,fsIova=0ULL,rtIova=0ULL,fenceIova=0ULL,ccuScratchIova=0ULL;
 uint32_t fenceValue=0U; uint64_t streamFnv1a64=0ULL;
 uint32_t rbMrtBufInfo=0U; PixelFormat rtFormat=PixelFormat::Rgba8Unorm; bool rbMrtExplicit=false;
 // NM12: reported VFD_CNTL_1.REGID4VTX wiring; zero is the legacy all-invalid word.
 uint32_t vsVertexIdWire=0U;
};
struct GraphicsVerifyToken { uint8_t kind; uint16_t count; uint32_t id; };
inline constexpr GraphicsVerifyToken kGraphicsVerifyOrder[]={
 { 4U, 1U, 0xAAF2U }, { 4U, 2U, 0x9804U }, { 4U, 1U, 0xA0F8U }, { 4U, 1U, 0xB600U }, { 4U, 1U, 0x8600U }, { 4U, 1U, 0xAE03U },
 { 4U, 1U, 0xAE00U }, { 4U, 1U, 0xBE04U }, { 4U, 1U, 0x9600U }, { 4U, 1U, 0x0E12U }, { 4U, 1U, 0xBB11U }, { 4U, 1U, 0xAB00U },
 { 4U, 1U, 0xBB08U }, { 4U, 1U, 0xB800U }, { 4U, 1U, 0xA823U }, { 4U, 1U, 0xA800U }, { 4U, 1U, 0xA824U }, { 4U, 1U, 0xA81BU },
 { 4U, 2U, 0xA81CU }, { 4U, 1U, 0xBB10U }, { 4U, 1U, 0xAB04U }, { 4U, 1U, 0xA980U }, { 4U, 1U, 0xAB05U }, { 4U, 1U, 0xA982U },
 { 4U, 2U, 0xA983U }, { 7U, 3U, 0x0032U }, { 7U, 3U, 0x0034U }, { 7U, 0xffffU, 0x0032U }, { 7U, 0xffffU, 0x0034U }, { 4U, 1U, 0x80F0U },
 { 4U, 1U, 0x80F1U }, { 4U, 1U, 0x840AU }, { 4U, 1U, 0x840BU }, { 4U, 1U, 0x8890U }, { 4U, 1U, 0x88D4U }, { 4U, 1U, 0xB4D1U },
 { 4U, 1U, 0xB307U }, { 4U, 1U, 0x80A1U }, { 4U, 1U, 0x8800U }, { 4U, 1U, 0x88D3U }, { 7U, 1U, 0x0065U }, { 7U, 1U, 0x001DU },
 { 7U, 4U, 0x0046U }, { 7U, 4U, 0x0046U }, { 7U, 1U, 0x0046U }, { 7U, 1U, 0x0046U }, { 7U, 0U, 0x0026U }, { 4U, 1U, 0x8E07U },
 { 7U, 1U, 0x0064U }, { 7U, 1U, 0x0063U }, { 4U, 1U, 0xB980U }, { 4U, 1U, 0xA009U }, { 4U, 1U, 0x8811U }, { 4U, 1U, 0xA007U },
 { 4U, 1U, 0x8110U }, { 4U, 1U, 0x80AFU }, { 4U, 1U, 0x8004U }, { 4U, 1U, 0xA000U }, { 4U, 1U, 0xA001U }, { 4U, 1U, 0xA006U },
 { 4U, 1U, 0x9806U }, { 4U, 1U, 0xB982U }, { 4U, 1U, 0xB983U }, { 4U, 1U, 0xB984U }, { 4U, 1U, 0xB985U }, { 4U, 1U, 0xB986U },
 { 4U, 1U, 0x8005U }, { 4U, 1U, 0x8809U }, { 4U, 1U, 0x880AU }, { 4U, 1U, 0x8810U }, { 4U, 1U, 0x8101U }, { 4U, 1U, 0x8109U },
 { 4U, 1U, 0x9212U }, { 4U, 1U, 0x9213U }, { 4U, 1U, 0x9214U }, { 4U, 1U, 0x9215U }, { 4U, 1U, 0x9304U }, { 4U, 1U, 0xA99EU },
 { 4U, 1U, 0xA98CU }, { 4U, 1U, 0xA98BU }, { 4U, 1U, 0x880BU }, { 4U, 1U, 0x880DU }, { 4U, 1U, 0xA008U }, { 4U, 1U, 0x9B07U },
 { 4U, 1U, 0xA802U }, { 4U, 1U, 0x9101U }, { 4U, 1U, 0x9311U }, { 4U, 1U, 0x8001U }, { 4U, 1U, 0x9104U }, { 4U, 1U, 0x9314U },
 { 4U, 1U, 0x809BU }, { 4U, 1U, 0xA989U }, { 4U, 1U, 0x8865U }, { 4U, 1U, 0x8820U }, { 4U, 1U, 0x8821U }, { 4U, 1U, 0xA98DU },
 { 4U, 1U, 0x880CU }, { 4U, 1U, 0x8860U }, { 4U, 1U, 0x8861U }, { 4U, 1U, 0x8862U }, { 4U, 1U, 0x8863U }, { 4U, 1U, 0x8090U },
 { 4U, 1U, 0x8000U }, { 4U, 1U, 0x9108U }, { 4U, 1U, 0x9981U }, { 4U, 1U, 0x9980U }, { 4U, 1U, 0x9107U }, { 4U, 1U, 0x8A00U },
 { 4U, 1U, 0x8A10U }, { 4U, 1U, 0x8A20U }, { 4U, 1U, 0x8A30U }, { 4U, 1U, 0x8091U }, { 4U, 1U, 0x8092U }, { 4U, 1U, 0x8099U },
 { 4U, 1U, 0x980AU }, { 4U, 1U, 0x8801U }, { 4U, 1U, 0x8864U }, { 4U, 1U, 0x8871U }, { 4U, 1U, 0x8114U }, { 4U, 1U, 0x8878U },
 { 4U, 1U, 0x8879U }, { 4U, 1U, 0x8880U }, { 4U, 1U, 0x8115U }, { 4U, 1U, 0x8888U }, { 4U, 1U, 0x8889U }, { 4U, 1U, 0x8887U },
 { 4U, 1U, 0x8872U }, { 4U, 1U, 0x8873U }, { 4U, 1U, 0x8874U }, { 4U, 1U, 0x8881U }, { 4U, 1U, 0x8098U }, { 4U, 1U, 0x8100U },
 { 4U, 1U, 0x8898U }, { 4U, 1U, 0x8102U }, { 4U, 1U, 0x880EU }, { 4U, 1U, 0x880FU }, { 4U, 1U, 0xA98AU }, { 4U, 1U, 0xA996U },
 { 4U, 1U, 0x8905U }, { 4U, 1U, 0xA0D0U }, { 4U, 1U, 0xA0D1U }, { 4U, 1U, 0xA0D2U }, { 4U, 1U, 0xA0D3U }, { 4U, 1U, 0xA0D4U },
 { 4U, 1U, 0xA0D5U }, { 4U, 1U, 0xA0D6U }, { 4U, 1U, 0xA0D7U }, { 4U, 1U, 0xA0D8U }, { 4U, 1U, 0xA0D9U }, { 4U, 1U, 0xA0DAU },
 { 4U, 1U, 0xA0DBU }, { 4U, 1U, 0xA0DCU }, { 4U, 1U, 0xA0DDU }, { 4U, 1U, 0xA0DEU }, { 4U, 1U, 0xA0DFU }, { 4U, 1U, 0xA0E0U },
 { 4U, 1U, 0xA0E1U }, { 4U, 1U, 0xA0E2U }, { 4U, 1U, 0xA0E3U }, { 4U, 1U, 0xA0E4U }, { 4U, 1U, 0xA0E5U }, { 4U, 1U, 0xA0E6U },
 { 4U, 1U, 0xA0E7U }, { 4U, 1U, 0xA0E8U }, { 4U, 1U, 0xA0E9U }, { 4U, 1U, 0xA0EAU }, { 4U, 1U, 0xA0EBU }, { 4U, 1U, 0xA0ECU },
 { 4U, 1U, 0xA0EDU }, { 4U, 1U, 0xA0EEU }, { 4U, 1U, 0xA0EFU }, { 4U, 1U, 0xA803U }, { 4U, 1U, 0xA813U }, { 4U, 1U, 0x9301U },
 { 4U, 1U, 0x9B01U }, { 4U, 1U, 0xA98EU }, { 4U, 1U, 0x8010U }, { 4U, 1U, 0x8011U }, { 4U, 1U, 0x8012U }, { 4U, 1U, 0x8013U },
 { 4U, 1U, 0x8014U }, { 4U, 1U, 0x8015U }, { 4U, 1U, 0x80D0U }, { 4U, 1U, 0x80D1U }, { 4U, 1U, 0x8070U }, { 4U, 1U, 0x8071U },
 { 4U, 1U, 0x88C0U }, { 4U, 1U, 0x88C1U }, { 4U, 1U, 0x8006U }, { 4U, 1U, 0x80B0U }, { 4U, 1U, 0x80B1U }, { 4U, 1U, 0x8823U },
 { 4U, 1U, 0x8824U }, { 4U, 2U, 0x8825U }, { 4U, 1U, 0x8827U }, { 4U, 2U, 0x8903U }, { 4U, 1U, 0x8828U }, { 4U, 1U, 0x882BU },
 { 4U, 1U, 0x882CU }, { 4U, 2U, 0x882DU }, { 4U, 1U, 0x882FU }, { 4U, 1U, 0xA997U }, { 4U, 2U, 0x8906U }, { 4U, 1U, 0x8908U },
 { 4U, 1U, 0x8830U }, { 4U, 1U, 0x8833U }, { 4U, 1U, 0x8834U }, { 4U, 2U, 0x8835U }, { 4U, 1U, 0x8837U }, { 4U, 1U, 0xA998U },
 { 4U, 2U, 0x8909U }, { 4U, 1U, 0x890BU }, { 4U, 1U, 0x8838U }, { 4U, 1U, 0x883BU }, { 4U, 1U, 0x883CU }, { 4U, 2U, 0x883DU },
 { 4U, 1U, 0x883FU }, { 4U, 1U, 0xA999U }, { 4U, 2U, 0x890CU }, { 4U, 1U, 0x890EU }, { 4U, 1U, 0x8840U }, { 4U, 1U, 0x8843U },
 { 4U, 1U, 0x8844U }, { 4U, 2U, 0x8845U }, { 4U, 1U, 0x8847U }, { 4U, 1U, 0xA99AU }, { 4U, 2U, 0x890FU }, { 4U, 1U, 0x8911U },
 { 4U, 1U, 0x8848U }, { 4U, 1U, 0x884BU }, { 4U, 1U, 0x884CU }, { 4U, 2U, 0x884DU }, { 4U, 1U, 0x884FU }, { 4U, 1U, 0xA99BU },
 { 4U, 2U, 0x8912U }, { 4U, 1U, 0x8914U }, { 4U, 1U, 0x8850U }, { 4U, 1U, 0x8853U }, { 4U, 1U, 0x8854U }, { 4U, 2U, 0x8855U },
 { 4U, 1U, 0x8857U }, { 4U, 1U, 0xA99CU }, { 4U, 2U, 0x8915U }, { 4U, 1U, 0x8917U }, { 4U, 1U, 0x8858U }, { 4U, 1U, 0x885BU },
 { 4U, 1U, 0x885CU }, { 4U, 2U, 0x885DU }, { 4U, 1U, 0x885FU }, { 4U, 1U, 0xA99DU }, { 4U, 2U, 0x8918U }, { 4U, 1U, 0x891AU },
 { 7U, 3U, 0x0038U }, { 7U, 1U, 0x001DU }, { 4U, 1U, 0x8100U }, { 7U, 1U, 0x0046U }, { 7U, 4U, 0x0046U }, { 7U, 4U, 0x0046U },
};
inline constexpr size_t kGraphicsVerifyTokens=sizeof(kGraphicsVerifyOrder)/sizeof(kGraphicsVerifyOrder[0]);
inline constexpr GraphicsReg kGraphicsVerifyExact[]={
 {0xa009U,3U},{0x8811U,0x10U},{0xa007U,0U},{0x8110U,0U},{0x80afU,0U},{0x8004U,0U},
 {0xa000U,0U},{0xa001U,0xfcfcfcfcU},{0xa006U,0U},{0x9806U,0U},{0xb982U,7U},
 {0xb983U,0xfcfcfcfcU},{0xb984U,0xfcfcfcfcU},{0xb985U,0xfcfcfcfcU},{0xb986U,0xfcfcU},
 {0x8005U,0U},{0x8809U,0U},{0x880aU,0U},{0x8810U,0U},{0x8101U,0U},{0x8109U,0U},
 {0x9212U,0xffffffffU},{0x9213U,0xffffffffU},{0x9214U,0xffffffffU},{0x9215U,0xffffffffU},{0x9304U,0xff00ff00U},{0xa99eU,8U},
 {0xa98cU,0xfcfcfc00U},{0xa98bU,0xfU},{0x880bU,0U},{0x880dU,0xfU},
 {0xa008U,6U},{0x9b07U,6U},{0xa802U,1U},{0x9101U,0x00ffff00U},{0x9311U,0x00ffff00U},{0x8001U,0U},{0x9104U,0x00ffffffU},{0x9314U,0x00ffffffU},{0x809bU,0U},
 {0xa989U,0x100U},{0x8865U,0x00010100U},{0x8820U,0x780U},{0x8821U,0U},{0xa98dU,1U},{0x880cU,1U},
 {0x8860U,0U},{0x8861U,0U},{0x8862U,0U},{0x8863U,0U},
 {0x8090U,0x2010U},{0x8000U,0xc0U},{0x9108U,0U},{0x9981U,0U},{0x9980U,0U},{0x9107U,0U},{0x8a00U,0U},{0x8a10U,0U},{0x8a20U,0U},{0x8a30U,0U},
 {0x8091U,0xffc00001U},{0x8092U,0x10U},{0x8099U,0U},{0x980aU,0U},{0x8801U,0x10U},{0x8864U,0U},
 {0x8871U,0U},{0x8114U,0U},{0x8878U,0U},{0x8879U,0U},{0x8880U,0U},{0x8115U,0U},{0x8888U,0U},{0x8889U,0U},{0x8887U,0U},
 {0x8872U,0U},{0x8873U,0U},{0x8874U,0U},{0x8881U,0U},{0x8098U,0U},
 {0x8100U,0U},{0x8898U,0U},{0x8102U,0x30U},{0x880eU,0U},{0x880fU,0U},{0xa98aU,0U},
 {0xa996U,0x30U},{0x8905U,0U},
 // Independent copies of pinned restore/preamble constants (pair 0x9804 is checked separately).
 {0xaaf2U,0x00c00000U},{0xa0f8U,7U},{0xb600U,0x04c00000U},{0x8600U,0U},{0xae03U,0x1400U},{0xae00U,0x01200000U},{0xbe04U,0U},{0x9600U,0x02000400U},{0x0e12U,1U},
 {0xbb11U,0U},{0xab00U,5U},{0xbb08U,0x9fU},
 // Single-viewport linkage scalars calibrated from pinned tu_pipeline.cc.
 {0x9301U,0x00ff0004U},{0x9b01U,4U}
};
inline bool gvExact(uint32_t reg,uint32_t &value){for(size_t i=0;i<sizeof(kGraphicsVerifyExact)/sizeof(kGraphicsVerifyExact[0]);i++)if(kGraphicsVerifyExact[i].reg==reg){value=kGraphicsVerifyExact[i].value;return true;}return false;}
inline uint32_t gvFloatBits(float f){union{float f;uint32_t u;}v;v.f=f;return v.u;}
inline uint64_t gvQword(const uint32_t*p){return static_cast<uint64_t>(p[0])|(static_cast<uint64_t>(p[1])<<32);}
inline TargetError verifyA690GraphicsStream(const uint32_t*stream,size_t dwords,GraphicsVerification*out=nullptr){
 if(stream==nullptr||dwords==0U)return TargetError::InvalidArgument; GraphicsVerification f{};
 size_t wi=0U,ti=0U; uint32_t have=0U; uint32_t eventSlot=0U; constexpr uint32_t kEvents[7]={29U,28U,25U,24U,38U,29U,4U};
 while(wi<dwords){
  if(ti>=kGraphicsVerifyTokens)return TargetError::InvalidPayload; const GraphicsVerifyToken t=kGraphicsVerifyOrder[ti];
  // NM11 optional format state sits after the core table and before A0D0.
  // BGRA requires this packet; RGBA legacy streams omit it, while an explicitly
  // supplied RGBA word is still checked. All other bits must be zero.
  if(t.kind==4U&&t.id==0xa0d0U&&wi<dwords&&stream[wi]==pm4Type4Header(kRbMrtBufInfoReg,1U)){
   if(wi+2U>dwords)return TargetError::Truncated; ++wi; const uint32_t val=stream[wi++]; ++f.type4Packets;
   // NM11 canonical streams: RGBA8 is represented by the legacy absent
   // packet; only an explicit, exactly calibrated BGRA8 packet is accepted.
   // In particular a BGRA->RGBA swap-bit flip cannot silently become RGBA8.
   if(val!=kRbMrtBufInfoBgra8)return TargetError::InvalidPayload;
   f.rbMrtBufInfo=val;f.rtFormat=PixelFormat::Bgra8Unorm;f.rbMrtExplicit=true; continue;
  }
  if(t.kind==7U&&t.count==0xffffU){const uint32_t need=t.id==0x32U?f.vsConstSlots:f.fsConstSlots;if(need==0U){++ti;continue;}}
  const uint32_t h=stream[wi]; const uint32_t nib=h>>28;
  if(t.kind==4U){
   if(nib!=4U)return TargetError::InvalidOpcode; const uint32_t cnt=h&0x7fU,reg=(h>>8)&0x3ffffU;
   if(cnt==0U||((h>>7)&1U)!=pm4OddParityBit(cnt)||((h>>27)&1U)!=pm4OddParityBit(reg))return TargetError::ParityMismatch;
   if((h&(1U<<26))!=0U)return TargetError::InvalidPayload; if(reg!=t.id||cnt!=t.count)return TargetError::InvalidPayload; if(cnt>dwords-wi-1U)return TargetError::Truncated;
   const uint32_t*p=stream+wi+1U; ++f.type4Packets;
   if(cnt==2U){
    const uint64_t q=gvQword(p);
    if(reg==0x9804U){if(p[0]!=0x1fU||p[1]!=7U)return TargetError::InvalidPayload;}
    else if(reg==0xa81cU||reg==0xa983U){if(q==0ULL||(q&127ULL)!=0ULL)return TargetError::BadAlignment;if(reg==0xa81cU){if(f.vsIova!=0ULL)return TargetError::InvalidPayload;f.vsIova=q;have|=1U;}else{if(f.fsIova!=0ULL)return TargetError::InvalidPayload;f.fsIova=q;have|=2U;}}
    else if(reg==0x8825U){if(q==0ULL||(q&63ULL)!=0ULL)return TargetError::BadAlignment;if(f.rtIova!=0ULL)return TargetError::InvalidPayload;f.rtIova=q;have|=4U;}
    else {bool zero=false,bad=false;if(reg==0x8827U)bad=true; // GMEM base is a dword register, never a pair
     if(!bad){if(reg>=0x8828U&&reg<=0x885fU&&((reg-0x8820U)%8U)==5U)zero=true; if(reg>=0x8903U&&reg<=0x8918U&&((reg-0x8903U)%3U)==0U)zero=true;}
     if(!zero)return TargetError::InvalidPayload; if(p[0]!=0U||p[1]!=0U)return TargetError::InvalidPayload; }
   } else if(cnt!=1U)return TargetError::InvalidPayload;
   if(cnt==1U){const uint32_t val=p[0];uint32_t expected=0U;
    if(reg==0xa001U){
     if(val==0xfcfcfcfcU){}
     else if((val&0xffffff00U)==0xfcfcfc00U&&graphicsVertexIdRegValid(val&0xffU)){f.vsVertexIdWire=kVertexIdWireFlag|(val&0xffU);}
     else return TargetError::InvalidPayload;
    }
    else if(gvExact(reg,expected)){if(val!=expected)return TargetError::InvalidPayload;}
    else if(reg==0x80f0U||reg==0x840aU||reg==0x8890U||reg==0x88d4U||reg==0xb4d1U||reg==0xb307U||reg==0x88d3U||reg==0xa813U){if(val!=0U)return TargetError::InvalidPayload;}
    else if(reg==0x80a1U||reg==0x8800U){if(val!=0x03c00000U)return TargetError::InvalidPayload;}
    else if(reg==0x8e07U){if(val!=0x40000000U)return TargetError::InvalidPayload;}
    else if(reg==0x80f1U){const uint32_t ww=(val&0xffffU)+1U,hh=(val>>16)+1U;if(ww>1024U||hh>1024U||(ww*4U&63U)!=0U)return TargetError::InvalidPayload;f.width=ww;f.height=hh;have|=8U;}
    else if(reg==0x840bU||reg==0x80d1U||reg==0x80b1U){if(f.width==0U||val!=(((f.height-1U)<<16)|(f.width-1U)))return TargetError::InvalidPayload;}
    else if(reg==0x80d0U||reg==0x80b0U){if(val!=0U||f.width==0U)return TargetError::InvalidPayload;}
    else if(reg==0x8010U||reg==0x8011U||reg==0x8012U||reg==0x8013U||reg==0x8014U||reg==0x8015U){if(f.width==0U)return TargetError::InvalidPayload;const float sw=static_cast<float>(f.width)/2.0f,sh=static_cast<float>(f.height)/2.0f;uint32_t ex=0U;if(reg==0x8010U||reg==0x8011U)ex=gvFloatBits(sw);else if(reg==0x8012U||reg==0x8013U)ex=gvFloatBits(sh);else if(reg==0x8015U)ex=0x3f800000U;if(val!=ex)return TargetError::InvalidPayload;}
    else if(reg==0x8070U||reg==0x88c0U){if(val!=0U)return TargetError::InvalidPayload;}
    else if(reg==0x8071U||reg==0x88c1U){if(val!=0x3f800000U)return TargetError::InvalidPayload;}
    else if(reg==0x8006U){if(val!=0x0007fdffU)return TargetError::InvalidPayload;}
    else if(reg==0x8823U){if(f.width==0U||val!=(f.width*4U>>6))return TargetError::InvalidPayload;f.rtRowPitchWords=val; if(val==0U)return TargetError::InvalidPayload;}
    else if(reg==0x8824U){if(val==0U||val>0x3ffffffU)return TargetError::InvalidPayload;f.rtArrayPitchWords=val;}
    else if(reg==0x8827U){if(val!=0U)return TargetError::InvalidPayload;}
    else if(reg==0xa803U){const uint32_t rid=val&0xffU;if(rid>62U||val!=(rid|0xf00U))return TargetError::InvalidPayload;f.vsOutputRegId=rid;have|=16U;}
    else if(reg==0xa98eU){if(val>62U)return TargetError::InvalidPayload;f.fsOutputRegId=val;have|=32U;}
    else if(reg==0xb980U){if(val>1U||val!=((f.fsCntl0>>20)&1U))return TargetError::InvalidPayload;}
    else if(reg==0xa0d0U||(reg>0xa0d0U&&reg<=0xa0efU)){if(val!=0U)return TargetError::InvalidPayload;}
    else if(!(reg==0xb800U||reg==0xbb10U||reg==0xa823U||reg==0xab04U||reg==0xa800U||reg==0xa980U||reg==0xa824U||reg==0xab05U||reg==0xa81bU||reg==0xa982U)){bool zero=false;for(uint32_t i=1U;i<8U;i++){const uint32_t b=0x8820U+8U*i;if(reg==b||reg==b+3U||reg==b+4U||reg==b+7U||reg==0xa996U+i||reg==0x8905U+3U*i)zero=true;}if(!zero||val!=0U)return TargetError::InvalidPayload;}
    switch(reg){
     case 0xb800U:f.vsConstSlots=val&0x7fU;if((val&~0x17fU)!=0U)return TargetError::InvalidPayload;have|=64U;break;
     case 0xbb10U:f.fsConstSlots=val&0x7fU;if((val&~0x17fU)!=0U)return TargetError::InvalidPayload;have|=128U;break;
     case 0xa823U:if(val!=0x100U)return TargetError::InvalidPayload;break;
     case 0xab04U:if(val!=0x100U)return TargetError::InvalidPayload;break;
     case 0xa800U:case 0xa980U:{const uint32_t allowed=0x7eU|0x1f80U|(0x7fU<<13)|0x100000U|(1U<<27)|(1U<<30)|(1U<<24)|(1U<<31);if((val&~allowed)!=0U||(val&(1U<<13))!=0U)return TargetError::InvalidPayload;if(reg==0xa800U){if((val&((1U<<24)|(1U<<31)))!=0U)return TargetError::InvalidPayload;f.vsCntl0=val;have|=256U;}else{if((val&(1U<<24))==0U||(val&1U)!=0U)return TargetError::InvalidPayload;f.fsCntl0=val;have|=512U;}break;}
     case 0xa824U:if(val==0U||val>127U||f.vsInstrLen!=0U)return TargetError::InvalidPayload;f.vsInstrLen=val;have|=1024U;break;
     case 0xab05U:if(val==0U||val>127U||f.fsInstrLen!=0U)return TargetError::InvalidPayload;f.fsInstrLen=val;have|=2048U;break;
     case 0xa81bU:case 0xa982U:if(val!=0U)return TargetError::InvalidPayload;break;
     default:break;
    }
   }
   wi+=1U+t.count; ++ti; continue;
  }
  if(nib!=7U)return TargetError::InvalidOpcode; const uint32_t cnt=h&0x3fffU,op=(h>>16)&0x7fU;
  if((h&0x0f000000U)!=0U||(h&(1U<<14))!=0U)return TargetError::InvalidPayload;
  if((((h>>15)&1U)!=pm4OddParityBit(cnt))||(((h>>23)&1U)!=pm4OddParityBit(op)))return TargetError::ParityMismatch;
  if(cnt>dwords-wi-1U)return TargetError::Truncated;const uint32_t*p=stream+wi+1U;
  if(op!=t.id||(t.count!=0xffffU&&cnt!=t.count)||(t.count==0xffffU&&cnt<7U))return TargetError::InvalidPayload;
  if(t.id==0x32U||t.id==0x34U){
   const uint32_t block=t.id==0x32U?8U:12U;
   if(cnt==3U){const uint32_t len=t.id==0x32U?f.vsInstrLen:f.fsInstrLen;if(len==0U||p[0]!=((2U<<16)|(block<<18)|(len<<22)))return TargetError::InvalidPayload;const uint64_t q=gvQword(p+1U);if(q==0ULL||(q&127ULL)!=0ULL||q!=(t.id==0x32U?f.vsIova:f.fsIova))return TargetError::InvalidPayload;}
   else {if(cnt<7U||((cnt-3U)&3U)!=0U)return TargetError::InvalidPayload;const uint32_t len=(cnt-3U)/4U;if(len==0U||len>127U||p[0]!=((1U<<14)|(block<<18)|(len<<22))||p[1]!=0U||p[2]!=0U)return TargetError::InvalidPayload;const uint32_t slots=t.id==0x32U?f.vsConstSlots:f.fsConstSlots;if(slots!=((len+3U)>>2))return TargetError::InvalidPayload;if(t.id==0x32U)have|=4096U;else have|=8192U;} ++f.type7Packets;
  } else {
   if(t.id==0x65U){if(cnt!=1U||p[0]!=1U)return TargetError::InvalidPayload;}
   else if(t.id==0x1dU){if(cnt!=1U||p[0]!=0U)return TargetError::InvalidPayload;}
   else if(t.id==0x46U){
    if(eventSlot>=7U||p[0]!=kEvents[eventSlot])return TargetError::InvalidPayload; ++eventSlot;
    if(cnt==4U){const uint32_t ev=p[0];const uint64_t addr=gvQword(p+1U);if(addr==0ULL||(addr&7ULL)!=0ULL)return TargetError::BadAlignment;
     if(ev==29U||ev==28U){if(p[3]!=0U)return TargetError::InvalidPayload;if(f.ccuScratchIova==0ULL){f.ccuScratchIova=addr;have|=16384U;}else if(addr!=f.ccuScratchIova)return TargetError::InvalidPayload;}
     else if(ev==4U){if(f.fenceIova!=0ULL||addr==f.ccuScratchIova||addr==f.rtIova)return TargetError::InvalidPayload;if(f.rtArrayPitchWords==0U)return TargetError::InvalidPayload;f.fenceIova=addr;f.fenceValue=p[3];have|=32768U;}
     else return TargetError::InvalidPayload;
    } else if(cnt!=1U)return TargetError::InvalidPayload;
   } else if(t.id==0x26U){if(cnt!=0U)return TargetError::InvalidPayload;}
   else if(t.id==0x64U){if(cnt!=1U||p[0]!=1U)return TargetError::InvalidPayload;}
   else if(t.id==0x63U){if(cnt!=1U||p[0]!=0U)return TargetError::InvalidPayload;}
   else if(t.id==0x38U){if(cnt!=3U||p[0]!=0x84U||p[1]!=1U||p[2]!=3U||f.drawPackets!=0U)return TargetError::InvalidPayload;++f.drawPackets;}
   else return TargetError::InvalidPayload; ++f.type7Packets;
  }
  wi+=1U+cnt; ++ti;
 }
 if(ti!=kGraphicsVerifyTokens)return TargetError::Truncated;
 if(eventSlot!=7U)return TargetError::InvalidPayload;
 if((have&0xcfffU)!=0xcfffU||f.drawPackets!=1U||f.type7Packets<7U||f.fenceIova==0ULL||f.ccuScratchIova==0ULL)return TargetError::InvalidPayload;
 if(f.rtFormat==PixelFormat::Bgra8Unorm&&(!f.rbMrtExplicit||f.rbMrtBufInfo!=kRbMrtBufInfoBgra8))return TargetError::InvalidPayload;
 if(f.vsInstrLen==0U||f.vsInstrLen>127U||f.fsInstrLen==0U||f.fsInstrLen>127U)return TargetError::InvalidPayload;
 if(f.vsOutputRegId>62U||f.fsOutputRegId>62U)return TargetError::InvalidPayload;
 if(f.vsConstSlots>32U||f.fsConstSlots>32U)return TargetError::InvalidPayload;
 if((have&4096U)!=0U&&f.vsConstSlots==0U)return TargetError::InvalidPayload;if(f.vsConstSlots!=0U&&(have&4096U)==0U)return TargetError::InvalidPayload;
 if((have&8192U)!=0U&&f.fsConstSlots==0U)return TargetError::InvalidPayload;if(f.fsConstSlots!=0U&&(have&8192U)==0U)return TargetError::InvalidPayload;
 const uint64_t rowBytes=static_cast<uint64_t>(f.width)*4ULL,rtBytes=rowBytes*f.height; if(static_cast<uint64_t>(f.rtArrayPitchWords)*64ULL<rtBytes)return TargetError::RangeOverflow;
 const uint64_t vsBytes=static_cast<uint64_t>(f.vsInstrLen)*128ULL,fsBytes=static_cast<uint64_t>(f.fsInstrLen)*128ULL;
 const uint64_t base[5]={f.vsIova,f.fsIova,f.rtIova,f.fenceIova,f.ccuScratchIova};const uint64_t len[5]={vsBytes,fsBytes,rtBytes,8ULL,8ULL};
 for(int i=0;i<5;i++){if(base[i]==0ULL||base[i]>UINT64_MAX-len[i])return TargetError::RangeOverflow;for(int j=0;j<i;j++)if(base[i]<base[j]+len[j]&&base[j]<base[i]+len[i])return TargetError::InvalidPayload;}
 if((f.vsIova&127ULL)!=0ULL||(f.fsIova&127ULL)!=0ULL||(f.rtIova&63ULL)!=0ULL||(f.fenceIova&7ULL)!=0ULL||(f.ccuScratchIova&7ULL)!=0ULL||f.vsIova==f.fsIova)return TargetError::BadAlignment;
 f.dwords=dwords;f.streamFnv1a64=graphicsFnv1a64(stream,dwords);if(out!=nullptr)*out=f;return TargetError::Ok;
}
// end independent verifier
} // namespace gaokun::a690::metal
#endif
