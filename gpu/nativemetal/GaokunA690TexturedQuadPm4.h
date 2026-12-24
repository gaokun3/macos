// SPDX-License-Identifier: BSD-2-Clause-Patent
// NM6: host-only pinned-Mesa A690 gen-6 SYSMEM pass with two real generic
// vertex attributes fetched from one interleaved VBO, optional premultiplied
// SrcOver blending, and the NM5 smooth texel/sample path. No GPU run or pixels.
#ifndef GAOKUN_A690_TEXTURED_QUAD_PM4_H
#define GAOKUN_A690_TEXTURED_QUAD_PM4_H
#include "GaokunA690VaryingTexturePm4.h"
namespace gaokun::a690::metal {
using gaokun::a690::TargetError;
// Pinned ir3 VERT_ATTRIB_GENERIC0 is 15. These are attributes, not sysvals.
inline constexpr uint32_t kQuadVertexGeneric0Slot=15U,kQuadVertexGeneric1Slot=16U;
inline constexpr uint32_t kQuadVertexStride=16U; // float2 position + float2 uv
inline constexpr uint32_t kQuadVfdFormatR32G32Sfloat=0x67U; // FMT6_32_32_FLOAT
inline constexpr uint32_t kQuadVboIovaAlign=64U; // explicit host-model policy
enum class QuadPrimitive : uint8_t { TriangleStrip=0U,TriangleList=1U };
enum class QuadBlendMode : uint8_t { Opaque=0U,PremultipliedSrcOver=1U };
inline bool texturedQuadValidPrimitive(QuadPrimitive p){return p==QuadPrimitive::TriangleStrip||p==QuadPrimitive::TriangleList;}
inline bool texturedQuadValidBlend(QuadBlendMode b){return b==QuadBlendMode::Opaque||b==QuadBlendMode::PremultipliedSrcOver;}
// Strip: even count >=4. List: multiple of three >=6. Longer strips/lists emit
// several quads; all indices are AUTO_INDEX, so there is no index buffer.
inline bool texturedQuadValidVertexCount(QuadPrimitive p,uint32_t n){
 if(p==QuadPrimitive::TriangleStrip)return n>=4U&&(n&1U)==0U;
 if(p==QuadPrimitive::TriangleList)return n>=6U&&n%3U==0U;return false;
}
inline uint32_t texturedQuadDrawWord0(QuadPrimitive p){return p==QuadPrimitive::TriangleStrip?0x86U:0x84U;} // TRIFAN/TRISTRIP/TRILIST + AUTO_INDEX
// A690 VFD state calibrated from pinned a6xx.xml/Tu (there is no VFD_DECODE here).
inline constexpr uint32_t kQuadVfdCntl0Word=0x202U; // fetch=decode=2, no tess/GS
inline constexpr uint32_t kQuadVfdCntl1Word=0xfcfcfcfcU; // all four sysval regids invalid(0xfc)
inline constexpr uint32_t kQuadVfdCntl2Word=0x0000fcfcU;
inline constexpr uint32_t kQuadVfdCntl3Word=0xfcfcfcfcU;
inline constexpr uint32_t kQuadVfdCntl4Word=0x000000fcU;
inline constexpr uint32_t kQuadVfdCntl5Word=0x0000fcfcU;
inline constexpr uint32_t kQuadVfdCntl6Word=0x00000000U; // FS does not read PRIMID
inline constexpr uint32_t kQuadVfdStepRatePerVertex=1U; // Tu binding divisor default is 1
inline uint32_t texturedQuadVfdFetchWord(uint32_t byteOffset){return ((byteOffset&0xfffU)<<5)|(kQuadVfdFormatR32G32Sfloat<<20)|(1U<<30)|(1U<<31);}
inline constexpr uint32_t kQuadVfdFetch0Word=0xc6700000U,kQuadVfdFetch1Word=0xc6700100U; // stride16, offsets 0/8, WZYX swap=0, float
inline uint32_t texturedQuadVfdDestWord(const TexturedShaderInput&i){return ((uint32_t(i.regid)&0xffU)<<4)|(i.compmask&0xfu);}
inline constexpr uint32_t kQuadVfdDest0Word=0x00000003U,kQuadVfdDest1Word=0x00000043U;
// RB_MRT_CONTROL0/0x8820, RB_MRT_BLEND_CONTROL0/0x8821, SP_BLEND_CNTL/0xa989, RB_BLEND_CNTL/0x8865.
inline uint32_t texturedQuadMrtControlWord(QuadBlendMode b){return b==QuadBlendMode::Opaque?0x780U:0x783U;}
inline uint32_t texturedQuadMrtBlendWord(QuadBlendMode b){return b==QuadBlendMode::Opaque?0U:0x07010701U;} // RGB & A: ONE, ONE_MINUS_SRC_ALPHA, ADD
inline uint32_t texturedQuadSpBlendWord(QuadBlendMode b){return b==QuadBlendMode::Opaque?0x100U:0x101U;} // independent blend, MRT0 enable mask
inline uint32_t texturedQuadRbBlendWord(QuadBlendMode b){return b==QuadBlendMode::Opaque?0x00010100U:0x00010101U;} // independent, sample mask1, reads-dest only for SrcOver
// The pinned VS variant has exactly GENERIC0 vec2 in r0 and GENERIC1 vec2 in r1.
inline TargetError validateTexturedQuadVertexMeta(const TexturedShaderMeta&m,const TexturedShaderInput in[2]){
 if(m.stage!=GraphicsStage::Vertex)return TargetError::InvalidArgument;
 if(m.constLenVec4>127U)return TargetError::RangeOverflow;
 if(m.instrLen==0U||m.instrLen>127U)return TargetError::RangeOverflow;
 if(m.maxReg<-1||m.maxReg>62||m.maxHalfReg<-1||m.maxHalfReg>62)return TargetError::RangeOverflow;
 if(m.branchstackHw>126U||(m.branchstackHw&1U)!=0U)return TargetError::RangeOverflow;
 if(m.numUavs!=0U||m.numSamp!=0U||m.earlyPreamble||m.pvtmemSizeBytes!=0U||m.needFullQuad)return TargetError::InvalidArgument;
 if(m.attrIn!=2U||m.clipMask!=0U||m.cullMask!=0U||m.multiPosOutput||m.readsPrimid||m.sampleShading||m.fragFace||m.writesSampleMask||m.writesStencilRef||m.dualSrcBlend||m.fragCoordCompMask!=0U)return TargetError::InvalidArgument;
 if(m.doubleThreadsize||m.totalIn!=4U||m.sysvalIn!=0U||m.varyingIn!=0U||!m.writesPosition||m.needPixLod||m.samplerPrefetch!=0U||m.prefetchEndOfQuad||m.prefetchBaryType!=0U||m.validSysvalRegs!=0U)return TargetError::InvalidArgument;
 if(m.inputsCount!=2U||m.outputsCount!=2U)return TargetError::InvalidArgument;
 if(in==nullptr)return TargetError::InvalidArgument;
 for(uint32_t i=0;i<2U;i++){const TexturedShaderInput&x=in[i];const uint32_t slot=i==0U?kQuadVertexGeneric0Slot:kQuadVertexGeneric1Slot;const uint32_t rid=i==0U?0U:4U;if(x.slot!=slot||x.regid!=rid||x.compmask!=3U||x.inloc!=0U||x.sysval||x.bary||x.rasterflat||x.half||!x.flat)return TargetError::InvalidArgument;}
 // Real ir3 variant output order is POS first, then smooth VAR0.
 if(m.outputs[0].slot!=kVertexPositionSlot||m.outputs[1].slot!=kVaryingVar0Slot)return TargetError::InvalidArgument;
 for(uint32_t i=0;i<2U;i++){const TexturedShaderOutput&o=m.outputs[i];if(o.regid>62U||o.half||o.aliasedComponents!=0U||o.view!=0U)return TargetError::InvalidArgument;}
 if(m.outputs[0].regid!=in[0].regid||m.outputs[1].regid!=in[1].regid)return TargetError::InvalidArgument; // POS aliases input r0, VAR0 aliases input r1
 return TargetError::Ok;
}
struct TexturedQuadSubmission {
 TexturedShaderMeta vs{},fs{}; const uint32_t*vsCode=nullptr,*fsCode=nullptr; size_t vsDwords=0U,fsDwords=0U;
 uint64_t vsIova=0ULL,fsIova=0ULL; const uint32_t*vsConstants=nullptr,*fsConstants=nullptr;
 uint32_t width=0U,height=0U; uint64_t rtIova=0ULL; uint32_t rtArrayPitchBytes=0U;
 uint64_t fenceIova=0ULL; uint32_t fenceValue=0U; uint64_t ccuScratchIova=0ULL;
 uint64_t texStateIova=0ULL; const uint32_t*texState=nullptr;
 Texture2DLinearRgba8Descriptor texture{}; Sampler2DDescriptor sampler{};
 // NM6: actual ir3 variant.inputs[0..1] plus one interleaved VBO and draw/blend.
 TexturedShaderInput vertexInputs[2]{}; uint32_t vertexStride=kQuadVertexStride;
 uint64_t vboIova=0ULL; uint32_t vboSize=0U,vertexCount=0U;
 QuadPrimitive primitive=QuadPrimitive::TriangleStrip; QuadBlendMode blend=QuadBlendMode::Opaque;
 // NM11 appended RGBA8-default render-target format. Sample texture carries
 // its own format independently (Wire enforces its BO/state consistency).
 PixelFormat rtFormat=PixelFormat::Rgba8Unorm;
};
inline TargetError validateTexturedQuadSubmission(const TexturedQuadSubmission&s){
 TargetError e;if(!isSupportedPixelFormat(s.rtFormat))return TargetError::InvalidArgument;
 if(s.vs.stage!=GraphicsStage::Vertex||s.fs.stage!=GraphicsStage::Fragment)return TargetError::InvalidArgument;
 if((e=validateTexturedQuadVertexMeta(s.vs,s.vertexInputs))!=TargetError::Ok)return e;
 if((e=validateTexturedShaderMeta(s.fs))!=TargetError::Ok)return e;
 if(!texturedQuadValidPrimitive(s.primitive)||!texturedQuadValidBlend(s.blend)||!texturedQuadValidVertexCount(s.primitive,s.vertexCount)||s.vertexStride!=kQuadVertexStride)return TargetError::InvalidArgument;
 if(s.vsCode==nullptr||s.fsCode==nullptr||s.vsDwords==0U||s.fsDwords==0U||s.texState==nullptr)return TargetError::InvalidArgument;
 if(uint64_t(s.vsDwords)>uint64_t(s.vs.instrLen)*32ULL||uint64_t(s.fsDwords)>uint64_t(s.fs.instrLen)*32ULL)return TargetError::RangeOverflow;
 if((e=validateGraphicsIova(s.vsIova,128U))!=TargetError::Ok)return e;if((e=validateGraphicsIova(s.fsIova,128U))!=TargetError::Ok)return e;
 if((e=validateGraphicsIova(s.rtIova,64U))!=TargetError::Ok)return e;if((e=validateGraphicsIova(s.fenceIova,8U))!=TargetError::Ok)return e;if((e=validateGraphicsIova(s.ccuScratchIova,8U))!=TargetError::Ok)return e;
 if((e=validateGraphicsIova(s.texStateIova,64U))!=TargetError::Ok)return e;
 // NM6 VBO: 64-bit IOVA + byte size. The bound range must cover every vertex.
 if((e=validateGraphicsIova(s.vboIova,kQuadVboIovaAlign))!=TargetError::Ok)return e;
 const uint64_t needed=uint64_t(s.vertexCount)*uint64_t(kQuadVertexStride);
 if(needed==0ULL||needed>uint64_t(UINT32_MAX)||uint64_t(s.vboSize)<needed||s.vboSize==0U)return TargetError::RangeOverflow;
 if(s.width==0U||s.height==0U||s.width>1024U||s.height>1024U)return TargetError::RangeOverflow;
 const uint32_t rowBytes=s.width*4U;if((rowBytes&63U)!=0U)return TargetError::BadAlignment;if((s.rtArrayPitchBytes&63U)!=0U)return TargetError::BadAlignment;
 const uint64_t rtBytes=uint64_t(rowBytes)*s.height;if(uint64_t(s.rtArrayPitchBytes)<rtBytes)return TargetError::RangeOverflow;
 const uint32_t*ct[2]={s.vsConstants,s.fsConstants};const TexturedShaderMeta*mm[2]={&s.vs,&s.fs};
 for(int k=0;k<2;k++){if(mm[k]->constLenVec4==0U){if(ct[k]!=nullptr)return TargetError::InvalidArgument;}else if(ct[k]==nullptr)return TargetError::InvalidArgument;}
 if((e=validateTexture2DLinearRgba8(s.texture))!=TargetError::Ok)return e;if(s.sampler.filter!=GraphicsTexFilter::Nearest&&s.sampler.filter!=GraphicsTexFilter::Linear)return TargetError::InvalidArgument;
 uint32_t expected[kVaryingTextureStateDwords]={0};uint32_t tex[kTextureDescriptorDwords]={0},sam[kSamplerDescriptorDwords]={0};
 encodeValidatedTexture2DLinearRgba8(tex,s.texture);if(encodeA690Sampler2D(sam,s.sampler)!=TargetError::Ok)return TargetError::InvalidPayload;
 for(uint32_t i=0;i<kTextureDescriptorDwords;i++)expected[i]=tex[i];for(uint32_t i=0;i<kSamplerDescriptorDwords;i++)expected[kTextureDescriptorDwords+i]=sam[i];
 for(uint32_t i=0;i<kVaryingTextureStateDwords;i++)if(s.texState[i]!=expected[i])return TargetError::InvalidPayload;
 const uint64_t texBytes=texturedTextureRegionBytes(s.texture),descBytes=uint64_t(kVaryingTextureStateDwords)*4ULL;
 if(s.texture.iova>((1ULL<<49)-texBytes)||s.texStateIova>((1ULL<<49)-descBytes)||s.vboIova>((1ULL<<49)-uint64_t(s.vboSize)))return TargetError::RangeOverflow;
 const uint64_t codeBytes[2]={uint64_t(s.vs.instrLen)*128ULL,uint64_t(s.fs.instrLen)*128ULL};
 // Eight disjoint 49-bit IOVA spans: NM5's seven + the NM6 vertex buffer.
 const uint64_t base[8]={s.vsIova,s.fsIova,s.rtIova,s.fenceIova,s.ccuScratchIova,s.texStateIova,s.texture.iova,s.vboIova};
 const uint64_t len[8]={codeBytes[0],codeBytes[1],rtBytes,8ULL,8ULL,descBytes,texBytes,uint64_t(s.vboSize)};
 for(int i=0;i<8;i++){if(base[i]==0ULL||base[i]>(1ULL<<49)||len[i]>(1ULL<<49)-base[i])return TargetError::RangeOverflow;for(int j=0;j<i;j++)if(texturedOverlap(base[i],len[i],base[j],len[j]))return TargetError::InvalidArgument;}
 return TargetError::Ok;
}

inline bool emitTexturedQuadGraphicsAll(GraphicsSink&s,const TexturedQuadSubmission&sub){
 const TexturedLinkage l=texturedLinkage(sub.vs,sub.fs);
 for(uint32_t r=0;r<11U;r++){if(r==1U){if(!vtWords(s,3U))return false;vtPut(s,pm4Type4Header(kRestoreRegs[r][0],2U));vtPut(s,kRestoreRegs[r][1]);vtPut(s,kRestoreRegs[++r][1]);}else if(!vtType4(s,kRestoreRegs[r][0],kRestoreRegs[r][1]))return false;}
 if(!vtType4(s,kHlsqSharedConsts,0U)||!vtType4(s,kSpModeCntl,5U)||!vtType4(s,kSpUpdateCntl,0x9fU))return false;
 if(!vtStageState(s,sub.vs,sub.vsIova)||!vtStageState(s,sub.fs,sub.fsIova))return false;
 if(!vtPreload(s,sub.vs,sub.vsIova)||!vtPreload(s,sub.fs,sub.fsIova))return false;
 if(sub.vs.constLenVec4!=0U&&!vtConstants(s,sub.vs,sub.vsConstants))return false;if(sub.fs.constLenVec4!=0U&&!vtConstants(s,sub.fs,sub.fsConstants))return false;
 // Real FS variant: sampler prefetch consumes r0.xy IJ, produces DATA0, and needs end-of-quad.
 if(!vtType4(s,0xa99eU,0x11U)||!vtType4(s,0xa99fU,texturedPrefetchLoadWord(sub.fs))||!vtType4(s,0xa9a3U,0U))return false;
 if(!vtType4(s,0xb984U,texturedProgId1Word(sub.fs))||!vtType4(s,0xb980U,texturedWaveCntlWord(sub.fs)))return false;
 if(!vtType4(s,0x8005U,1U)||!vtType4(s,0x8809U,0x401U))return false;
 // Sampler descriptor first, then texture descriptor; both are 64-byte aligned indirect state.
 uint32_t st[3]={(1U<<22)|(kStateSrcIndirect<<16)|(4U<<18)|0U,uint32_t(sub.texStateIova+kTextureDescriptorDwords*4U),uint32_t((sub.texStateIova+kTextureDescriptorDwords*4U)>>32)};
 if(!vtType7(s,0x34U,3U,st)||!vtPair(s,0xa9e0U,sub.texStateIova+kTextureDescriptorDwords*4U))return false;
 st[0]=(1U<<22)|(1U<<14)|(kStateSrcIndirect<<16)|(4U<<18)|0U;st[1]=uint32_t(sub.texStateIova);st[2]=uint32_t(sub.texStateIova>>32);
 if(!vtType7(s,0x34U,3U,st)||!vtPair(s,0xa9e4U,sub.texStateIova)||!vtType4(s,0xa9a7U,1U))return false;
 const uint32_t br=(sub.height-1U)<<16|(sub.width-1U),row=sub.width*4U;
 const GraphicsReg begin[]={{0x80f0U,0U},{0x80f1U,br},{0x840aU,0U},{0x840bU,br},{0x8890U,0U},{0x88d4U,0U},{0xb4d1U,0U},{0xb307U,0U},{0x80a1U,0x03c00000U},{0x8800U,0x03c00000U},{0x88d3U,0U}};
 for(const auto&r:begin)if(!vtType4(s,r.reg,r.value))return false;
 if(!vtOne7(s,0x65U,1U)||!vtOne7(s,0x1dU,0U))return false;
 if(!vtEvent(s,29U,sub.ccuScratchIova,0U)||!vtEvent(s,28U,sub.ccuScratchIova,0U))return false;
 if(!vtOne7(s,0x46U,25U)||!vtOne7(s,0x46U,24U)||!vtType7(s,0x26U,0U,nullptr)||!vtType4(s,0x8e07U,0x40000000U))return false;
 if(!vtOne7(s,0x64U,1U)||!vtOne7(s,0x63U,0U))return false;
 // NM6 emits VFD_CNTL_0/1/6, the four blend words and MRT dest words here in
 // their original core-table slots, substituting the calibrated dynamic value.
 // NM6 VFD_CNTL_2..5 (HS/DS/GS sysval regids invalid, no tess/GS), one interleaved
 // VBO at a010/a011 + SIZE a012 + STRIDE a013, and two R32G32_SFLOAT fetches.
 // Fetch/instr regs: a090/a091 for position offset 0, a092/a093 for uv offset 8.
 if(!vtPair(s,0xa010U,sub.vboIova)||!vtType4(s,0xa012U,sub.vboSize)||!vtType4(s,0xa013U,kQuadVertexStride))return false;
 if(!vtType4(s,0xa002U,kQuadVfdCntl2Word)||!vtType4(s,0xa003U,kQuadVfdCntl3Word)||!vtType4(s,0xa004U,kQuadVfdCntl4Word)||!vtType4(s,0xa005U,kQuadVfdCntl5Word))return false;
 if(!vtType4(s,0xa090U,kQuadVfdFetch0Word)||!vtType4(s,0xa091U,kQuadVfdStepRatePerVertex)||!vtType4(s,0xa092U,kQuadVfdFetch1Word)||!vtType4(s,0xa093U,kQuadVfdStepRatePerVertex))return false;
 for(const auto&r:kGraphicsCoreRegs){if(vtCoreOverridden(r.reg))continue;uint32_t v=r.value;
  if(r.reg==0xa000U)v=kQuadVfdCntl0Word;else if(r.reg==0xa001U)v=kQuadVfdCntl1Word;else if(r.reg==0xa006U)v=kQuadVfdCntl6Word;
  else if(r.reg==0xa989U)v=texturedQuadSpBlendWord(sub.blend);else if(r.reg==0x8865U)v=texturedQuadRbBlendWord(sub.blend);else if(r.reg==0x8820U)v=texturedQuadMrtControlWord(sub.blend);else if(r.reg==0x8821U)v=texturedQuadMrtBlendWord(sub.blend);
  if(!vtType4(s,r.reg,v))return false;}
 // NM11 additive BGRA8 RB_MRT_BUF_INFO; RGBA8 legacy bytes are unchanged.
 if(sub.rtFormat==PixelFormat::Bgra8Unorm&&!vtType4(s,kRbMrtBufInfoReg,graphicsMrtBufInfoWord(sub.rtFormat)))return false;
 for(uint32_t r=0;r<32U;r++){const uint32_t v=r<2U?texturedQuadVfdDestWord(sub.vertexInputs[r]):0U;if(!vtType4(s,0xa0d0U+r,v))return false;}
 // Linkage order is FS varying first (loc 0), then VS position (loc 2), stride 6.
 if(!vtType4(s,0xa802U,l.vsOutputCntl)||!vtType4(s,0xa803U,l.vsOut[0])||!vtType4(s,0xa804U,l.vsOut[1]))return false;
 if(!vtType4(s,0xa813U,l.vpcDest)||!vtType4(s,0x9301U,l.vpcVsCntl)||!vtType4(s,0x9b01U,l.pcVsCntl))return false;
 if(!vtType4(s,0x9200U,l.vpcInterp)||!vtType4(s,0x9208U,l.vpcRepl))return false;
 if(!vtType4(s,0x9212U,0xfffffffcU)||!vtType4(s,0x9213U,0xffffffffU)||!vtType4(s,0x9214U,0xffffffffU)||!vtType4(s,0x9215U,0xffffffffU))return false;
 if(!vtType4(s,0x9304U,texturedVpcPsCntlWord(sub.fs))||!vtType4(s,0xa98eU,sub.fs.outputs[0].regid))return false;
 if(!vtType4(s,0x8010U,graphicsFloatBits(static_cast<float>(sub.width)/2.0f))||!vtType4(s,0x8011U,graphicsFloatBits(static_cast<float>(sub.width)/2.0f))||!vtType4(s,0x8012U,graphicsFloatBits(static_cast<float>(sub.height)/2.0f))||!vtType4(s,0x8013U,graphicsFloatBits(static_cast<float>(sub.height)/2.0f))||!vtType4(s,0x8014U,0U)||!vtType4(s,0x8015U,0x3f800000U))return false;
 if(!vtType4(s,0x80d0U,0U)||!vtType4(s,0x80d1U,br)||!vtType4(s,0x8070U,0U)||!vtType4(s,0x8071U,0x3f800000U)||!vtType4(s,0x88c0U,0U)||!vtType4(s,0x88c1U,0x3f800000U)||!vtType4(s,0x8006U,0x0007fdffU)||!vtType4(s,0x80b0U,0U)||!vtType4(s,0x80b1U,br))return false;
 if(!vtType4(s,0x8823U,row>>6)||!vtType4(s,0x8824U,sub.rtArrayPitchBytes>>6)||!vtPair(s,0x8825U,sub.rtIova)||!vtType4(s,0x8827U,0U)||!vtPair(s,0x8903U,0ULL))return false;
 for(uint32_t i=1;i<8U;i++){const uint32_t b=0x8820U+8U*i;if(!vtType4(s,b,0U)||!vtType4(s,b+3U,0U)||!vtType4(s,b+4U,0U)||!vtPair(s,b+5U,0ULL)||!vtType4(s,b+7U,0U)||!vtType4(s,0xa996U+i,0U)||!vtPair(s,0x8903U+3U*i,0ULL)||!vtType4(s,0x8905U+3U*i,0U))return false;}
 const uint32_t draw[3]={texturedQuadDrawWord0(sub.primitive),1U,sub.vertexCount};if(!vtType7(s,0x38U,3U,draw))return false;
 if(!vtOne7(s,0x1dU,0U)||!vtType4(s,0x8100U,0U)||!vtOne7(s,0x46U,38U)||!vtEvent(s,29U,sub.ccuScratchIova,0U)||!vtEvent(s,4U,sub.fenceIova,sub.fenceValue))return false;
 return true;
}

inline TargetError emitA690TexturedQuadSubmission(const TexturedQuadSubmission&s,uint32_t*out,size_t cap,size_t*outDwords,uint64_t*outVsDigest=nullptr,uint64_t*outFsDigest=nullptr,uint64_t*outTexStateDigest=nullptr){
 if(outDwords==nullptr)return TargetError::InvalidArgument;TargetError e=validateTexturedQuadSubmission(s);if(e!=TargetError::Ok)return e;if(out==nullptr)return TargetError::InvalidArgument;
 GraphicsSink dry{nullptr,SIZE_MAX,0U,true};if(!emitTexturedQuadGraphicsAll(dry,s))return TargetError::InvalidPayload;if(dry.n>cap)return TargetError::BufferOverflow;
 GraphicsSink sink{out,cap,0U,false};if(!emitTexturedQuadGraphicsAll(sink,s)||sink.n!=dry.n)return TargetError::InvalidPayload;*outDwords=sink.n;
 if(outVsDigest!=nullptr)*outVsDigest=graphicsFnv1a64(s.vsCode,s.vsDwords);if(outFsDigest!=nullptr)*outFsDigest=graphicsFnv1a64(s.fsCode,s.fsDwords);if(outTexStateDigest!=nullptr)*outTexStateDigest=graphicsFnv1a64(s.texState,kVaryingTextureStateDwords);return TargetError::Ok;
}
// ---------------------------------------------------------------------------
// Independent NM6 raw-PM4 verifier. It parses ordered tokens, VFD/BLEND state,
// draw words and descriptor dwords itself; it never calls an emitter/validator
// and never reads a submission struct.
// ---------------------------------------------------------------------------
struct TexturedQuadVerifyToken { uint8_t kind; uint16_t count; uint32_t id; };
inline constexpr TexturedQuadVerifyToken kQtVerifyOrder[]={
 {4U, 1U, 0xAAF2U}, {4U, 2U, 0x9804U}, {4U, 1U, 0xA0F8U}, {4U, 1U, 0xB600U}, {4U, 1U, 0x8600U}, {4U, 1U, 0xAE03U}, {4U, 1U, 0xAE00U}, {4U, 1U, 0xBE04U},
 {4U, 1U, 0x9600U}, {4U, 1U, 0x0E12U}, {4U, 1U, 0xBB11U}, {4U, 1U, 0xAB00U}, {4U, 1U, 0xBB08U}, {4U, 1U, 0xB800U}, {4U, 1U, 0xA823U}, {4U, 1U, 0xA800U},
 {4U, 1U, 0xA824U}, {4U, 1U, 0xA81BU}, {4U, 2U, 0xA81CU}, {4U, 1U, 0xBB10U}, {4U, 1U, 0xAB04U}, {4U, 1U, 0xA980U}, {4U, 1U, 0xAB05U}, {4U, 1U, 0xA982U},
 {4U, 2U, 0xA983U}, {7U, 3U, 0x0032U}, {7U, 3U, 0x0034U}, {7U, 0xffffU, 0x0032U}, {7U, 0xffffU, 0x0034U}, {4U, 1U, 0xA99EU}, {4U, 1U, 0xA99FU}, {4U, 1U, 0xA9A3U},
 {4U, 1U, 0xB984U}, {4U, 1U, 0xB980U}, {4U, 1U, 0x8005U}, {4U, 1U, 0x8809U}, {7U, 3U, 0x0034U}, {4U, 2U, 0xA9E0U}, {7U, 3U, 0x0034U}, {4U, 2U, 0xA9E4U},
 {4U, 1U, 0xA9A7U}, {4U, 1U, 0x80F0U}, {4U, 1U, 0x80F1U}, {4U, 1U, 0x840AU}, {4U, 1U, 0x840BU}, {4U, 1U, 0x8890U}, {4U, 1U, 0x88D4U}, {4U, 1U, 0xB4D1U},
 {4U, 1U, 0xB307U}, {4U, 1U, 0x80A1U}, {4U, 1U, 0x8800U}, {4U, 1U, 0x88D3U}, {7U, 1U, 0x0065U}, {7U, 1U, 0x001DU}, {7U, 4U, 0x0046U}, {7U, 4U, 0x0046U},
 {7U, 1U, 0x0046U}, {7U, 1U, 0x0046U}, {7U, 0U, 0x0026U}, {4U, 1U, 0x8E07U}, {7U, 1U, 0x0064U}, {7U, 1U, 0x0063U}, {4U, 2U, 0xA010U}, {4U, 1U, 0xA012U}, {4U, 1U, 0xA013U}, {4U, 1U, 0xA002U}, {4U, 1U, 0xA003U}, {4U, 1U, 0xA004U}, {4U, 1U, 0xA005U},
 {4U, 1U, 0xA090U}, {4U, 1U, 0xA091U}, {4U, 1U, 0xA092U}, {4U, 1U, 0xA093U},
 {4U, 1U, 0xA009U}, {4U, 1U, 0x8811U},
 {4U, 1U, 0xA007U}, {4U, 1U, 0x8110U}, {4U, 1U, 0x80AFU}, {4U, 1U, 0x8004U}, {4U, 1U, 0xA000U}, {4U, 1U, 0xA001U}, {4U, 1U, 0xA006U}, {4U, 1U, 0x9806U},
 {4U, 1U, 0xB982U}, {4U, 1U, 0xB983U}, {4U, 1U, 0xB985U}, {4U, 1U, 0xB986U}, {4U, 1U, 0x880AU}, {4U, 1U, 0x8810U}, {4U, 1U, 0x8101U}, {4U, 1U, 0x8109U},
 {4U, 1U, 0xA98CU}, {4U, 1U, 0xA98BU}, {4U, 1U, 0x880BU}, {4U, 1U, 0x880DU}, {4U, 1U, 0xA008U}, {4U, 1U, 0x9B07U}, {4U, 1U, 0x9101U}, {4U, 1U, 0x9311U},
 {4U, 1U, 0x8001U}, {4U, 1U, 0x9104U}, {4U, 1U, 0x9314U}, {4U, 1U, 0x809BU}, {4U, 1U, 0xA989U}, {4U, 1U, 0x8865U}, {4U, 1U, 0x8820U}, {4U, 1U, 0x8821U},
 {4U, 1U, 0xA98DU}, {4U, 1U, 0x880CU}, {4U, 1U, 0x8860U}, {4U, 1U, 0x8861U}, {4U, 1U, 0x8862U}, {4U, 1U, 0x8863U}, {4U, 1U, 0x8090U}, {4U, 1U, 0x8000U},
 {4U, 1U, 0x9108U}, {4U, 1U, 0x9981U}, {4U, 1U, 0x9980U}, {4U, 1U, 0x9107U}, {4U, 1U, 0x8A00U}, {4U, 1U, 0x8A10U}, {4U, 1U, 0x8A20U}, {4U, 1U, 0x8A30U},
 {4U, 1U, 0x8091U}, {4U, 1U, 0x8092U}, {4U, 1U, 0x8099U}, {4U, 1U, 0x980AU}, {4U, 1U, 0x8801U}, {4U, 1U, 0x8864U}, {4U, 1U, 0x8871U}, {4U, 1U, 0x8114U},
 {4U, 1U, 0x8878U}, {4U, 1U, 0x8879U}, {4U, 1U, 0x8880U}, {4U, 1U, 0x8115U}, {4U, 1U, 0x8888U}, {4U, 1U, 0x8889U}, {4U, 1U, 0x8887U}, {4U, 1U, 0x8872U},
 {4U, 1U, 0x8873U}, {4U, 1U, 0x8874U}, {4U, 1U, 0x8881U}, {4U, 1U, 0x8098U}, {4U, 1U, 0x8100U}, {4U, 1U, 0x8898U}, {4U, 1U, 0x8102U}, {4U, 1U, 0x880EU},
 {4U, 1U, 0x880FU}, {4U, 1U, 0xA98AU}, {4U, 1U, 0xA996U}, {4U, 1U, 0x8905U}, {4U, 1U, 0xA0D0U}, {4U, 1U, 0xA0D1U}, {4U, 1U, 0xA0D2U}, {4U, 1U, 0xA0D3U}, {4U, 1U, 0xA0D4U}, {4U, 1U, 0xA0D5U}, {4U, 1U, 0xA0D6U}, {4U, 1U, 0xA0D7U},
 {4U, 1U, 0xA0D8U}, {4U, 1U, 0xA0D9U}, {4U, 1U, 0xA0DAU}, {4U, 1U, 0xA0DBU}, {4U, 1U, 0xA0DCU}, {4U, 1U, 0xA0DDU}, {4U, 1U, 0xA0DEU}, {4U, 1U, 0xA0DFU},
 {4U, 1U, 0xA0E0U}, {4U, 1U, 0xA0E1U}, {4U, 1U, 0xA0E2U}, {4U, 1U, 0xA0E3U}, {4U, 1U, 0xA0E4U}, {4U, 1U, 0xA0E5U}, {4U, 1U, 0xA0E6U}, {4U, 1U, 0xA0E7U},
 {4U, 1U, 0xA0E8U}, {4U, 1U, 0xA0E9U}, {4U, 1U, 0xA0EAU}, {4U, 1U, 0xA0EBU}, {4U, 1U, 0xA0ECU}, {4U, 1U, 0xA0EDU}, {4U, 1U, 0xA0EEU}, {4U, 1U, 0xA0EFU}, {4U, 1U, 0xA802U}, {4U, 1U, 0xA803U}, {4U, 1U, 0xA804U}, {4U, 1U, 0xA813U},
 {4U, 1U, 0x9301U}, {4U, 1U, 0x9B01U}, {4U, 1U, 0x9200U}, {4U, 1U, 0x9208U}, {4U, 1U, 0x9212U}, {4U, 1U, 0x9213U}, {4U, 1U, 0x9214U}, {4U, 1U, 0x9215U},
 {4U, 1U, 0x9304U}, {4U, 1U, 0xA98EU}, {4U, 1U, 0x8010U}, {4U, 1U, 0x8011U}, {4U, 1U, 0x8012U}, {4U, 1U, 0x8013U}, {4U, 1U, 0x8014U}, {4U, 1U, 0x8015U},
 {4U, 1U, 0x80D0U}, {4U, 1U, 0x80D1U}, {4U, 1U, 0x8070U}, {4U, 1U, 0x8071U}, {4U, 1U, 0x88C0U}, {4U, 1U, 0x88C1U}, {4U, 1U, 0x8006U}, {4U, 1U, 0x80B0U},
 {4U, 1U, 0x80B1U}, {4U, 1U, 0x8823U}, {4U, 1U, 0x8824U}, {4U, 2U, 0x8825U}, {4U, 1U, 0x8827U}, {4U, 2U, 0x8903U}, {4U, 1U, 0x8828U}, {4U, 1U, 0x882BU},
 {4U, 1U, 0x882CU}, {4U, 2U, 0x882DU}, {4U, 1U, 0x882FU}, {4U, 1U, 0xA997U}, {4U, 2U, 0x8906U}, {4U, 1U, 0x8908U}, {4U, 1U, 0x8830U}, {4U, 1U, 0x8833U},
 {4U, 1U, 0x8834U}, {4U, 2U, 0x8835U}, {4U, 1U, 0x8837U}, {4U, 1U, 0xA998U}, {4U, 2U, 0x8909U}, {4U, 1U, 0x890BU}, {4U, 1U, 0x8838U}, {4U, 1U, 0x883BU},
 {4U, 1U, 0x883CU}, {4U, 2U, 0x883DU}, {4U, 1U, 0x883FU}, {4U, 1U, 0xA999U}, {4U, 2U, 0x890CU}, {4U, 1U, 0x890EU}, {4U, 1U, 0x8840U}, {4U, 1U, 0x8843U},
 {4U, 1U, 0x8844U}, {4U, 2U, 0x8845U}, {4U, 1U, 0x8847U}, {4U, 1U, 0xA99AU}, {4U, 2U, 0x890FU}, {4U, 1U, 0x8911U}, {4U, 1U, 0x8848U}, {4U, 1U, 0x884BU},
 {4U, 1U, 0x884CU}, {4U, 2U, 0x884DU}, {4U, 1U, 0x884FU}, {4U, 1U, 0xA99BU}, {4U, 2U, 0x8912U}, {4U, 1U, 0x8914U}, {4U, 1U, 0x8850U}, {4U, 1U, 0x8853U},
 {4U, 1U, 0x8854U}, {4U, 2U, 0x8855U}, {4U, 1U, 0x8857U}, {4U, 1U, 0xA99CU}, {4U, 2U, 0x8915U}, {4U, 1U, 0x8917U}, {4U, 1U, 0x8858U}, {4U, 1U, 0x885BU},
 {4U, 1U, 0x885CU}, {4U, 2U, 0x885DU}, {4U, 1U, 0x885FU}, {4U, 1U, 0xA99DU}, {4U, 2U, 0x8918U}, {4U, 1U, 0x891AU}, {7U, 3U, 0x0038U}, {7U, 1U, 0x001DU},
 {4U, 1U, 0x8100U}, {7U, 1U, 0x0046U}, {7U, 4U, 0x0046U}, {7U, 4U, 0x0046U},
};

inline constexpr size_t kQtVerifyTokenCount=sizeof(kQtVerifyOrder)/sizeof(kQtVerifyOrder[0]);
// Independent NM6 raw-PM4 parser results. All offsets and fields come from tokens.
struct TexturedQuadVerification {
 size_t dwords=0U; uint32_t type4Packets=0U,type7Packets=0U,drawPackets=0U;
 uint32_t width=0U,height=0U,rtRowPitchWords=0U,rtArrayPitchWords=0U;
 uint32_t vsConstSlots=0U,fsConstSlots=0U,vsInstrLen=0U,fsInstrLen=0U,vsConfig=0U,fsConfig=0U;
 uint32_t vsOutputRegId=0U,fsOutputRegId=0U,vsCntl0=0U,fsCntl0=0U;
 uint32_t prefetchCntl=0U,prefetchLoad=0U,prefetchIndex=0U,waveCntl=0U,progId1=0U;
 uint32_t vsOutputCntl=0U,vsOutputWord0=0U,vsOutputWord1=0U,vsVpcDest=0U,vpcVsCntl=0U,pcVsCntl=0U;
 uint32_t vpcInterpWord=0U,vpcReplaceWord=0U,vpcLmWords[4]={0,0,0,0},vpcPsCntl=0U;
 uint32_t grasInterpCntl=0U,rbInterpCntl=0U,textureSize=0U;
 uint32_t textureFormat=0U,textureWidth=0U,textureHeight=0U,texturePitchBytes=0U,textureArrayPitch=0U;
 uint32_t textureWord5=0U,samplerWord0=0U,samplerWord1=0U;
 uint64_t vsIova=0ULL,fsIova=0ULL,rtIova=0ULL,fenceIova=0ULL,ccuScratchIova=0ULL;
 uint64_t texStateIova=0ULL,samplerStateIova=0ULL,textureIova=0ULL;
 uint32_t fenceValue=0U;uint64_t streamFnv1a64=0ULL,texStateFnv1a64=0ULL;
 // NM6 decoded VBO/fetch/draw and blend state.
 uint64_t vboIova=0ULL; uint32_t vboSize=0U,vboStride=0U,vertexCount=0U,drawWord0=0U;
 QuadPrimitive primitive=QuadPrimitive::TriangleStrip; QuadBlendMode blend=QuadBlendMode::Opaque;
 uint32_t vfdCntl0=0U,vfdCntl1=0U,vfdCntl2=0U,vfdCntl3=0U,vfdCntl4=0U,vfdCntl5=0U,vfdCntl6=0U;
 uint32_t vfdFetch0=0U,vfdFetch1=0U,vfdStepRate0=0U,vfdStepRate1=0U,vfdDest0=0U,vfdDest1=0U;
 uint32_t mrtControl=0U,mrtBlendControl=0U,spBlendCntl=0U,rbBlendCntl=0U;
 uint32_t rbMrtBufInfo=0U; PixelFormat rtFormat=PixelFormat::Rgba8Unorm; PixelFormat texturePixelFormat=PixelFormat::Rgba8Unorm; bool rbMrtExplicit=false;
};
inline TargetError verifyA690TexturedQuadStream(const uint32_t*stream,size_t dwords,const uint32_t*textureState,size_t textureStateDwords,TexturedQuadVerification*out=nullptr){
 if(stream==nullptr||dwords==0U||textureState==nullptr)return TargetError::InvalidArgument;if(textureStateDwords!=kVaryingTextureStateDwords)return TargetError::InvalidPayload;
 TexturedQuadVerification f{};size_t wi=0U,ti=0U;uint32_t have=0U,eventSlot=0U;uint64_t descLoadIova=0ULL;constexpr uint32_t kEvents[7]={29U,28U,25U,24U,38U,29U,4U};
 constexpr uint32_t kHaveTexState=1U<<17,kHaveSamplerBase=1U<<18,kHaveTexBase=1U<<19,kHavePrefetchIndex=1U<<20,kHaveVboBase=1U<<21,kHaveVboSize=1U<<22,kHaveVboStride=1U<<23,kHaveDest0=1U<<24,kHaveDest1=1U<<25,kHaveMrtCntl=1U<<26,kHaveMrtBlend=1U<<27,kHaveSpBlend=1U<<28,kHaveRbBlend=1U<<29,kHaveVfd0=1U<<30;
 while(wi<dwords){
  if(ti>=kQtVerifyTokenCount)return TargetError::InvalidPayload;const TexturedQuadVerifyToken t=kQtVerifyOrder[ti];
  // NM11 optional RB_MRT_BUF_INFO packet emitted only for BGRA8 after the
  // core table and before A0D0. Independent raw parse; legacy needs no packet.
  if(t.kind==4U&&t.id==0xa0d0U&&wi<dwords&&stream[wi]==pm4Type4Header(kRbMrtBufInfoReg,1U)){
   if(wi+2U>dwords)return TargetError::Truncated; ++wi;const uint32_t rval=stream[wi++];++f.type4Packets;
   // Canonical NM11 streams use absent packet for RGBA8 and only exact
   // calibrated BGRA8 0x2030 explicitly; RGBA8 explicit is not emitted nor accepted.
   if(rval!=kRbMrtBufInfoBgra8)return TargetError::InvalidPayload;
   f.rbMrtBufInfo=rval;f.rtFormat=PixelFormat::Bgra8Unorm;f.rbMrtExplicit=true;
  }
  if(ti<kQtVerifyTokenCount&&kQtVerifyOrder[ti].kind==4U&&kQtVerifyOrder[ti].id==0xa0d0U&&wi>=dwords)return TargetError::Truncated;
  if(t.kind==7U&&t.count==0xffffU){const uint32_t need=t.id==0x32U?f.vsConstSlots:f.fsConstSlots;if(need==0U){++ti;continue;}}
  const uint32_t h=stream[wi],nib=h>>28;
  if(t.kind==4U){
   if(nib!=4U)return TargetError::InvalidOpcode;const uint32_t cnt=h&0x7fU,reg=(h>>8)&0x3ffffU;
   if(cnt==0U||((h>>7)&1U)!=pm4OddParityBit(cnt)||((h>>27)&1U)!=pm4OddParityBit(reg))return TargetError::ParityMismatch;
   if((h&(1U<<26))!=0U)return TargetError::InvalidPayload;if(reg!=t.id||cnt!=t.count)return TargetError::InvalidPayload;if(cnt>dwords-wi-1U)return TargetError::Truncated;
   const uint32_t*p=stream+wi+1U;++f.type4Packets;
   if(cnt==2U){const uint64_t q=gvQword(p);
    if(reg==0xa010U){if(q==0ULL||(q&63ULL)!=0ULL||q>(1ULL<<49))return TargetError::BadAlignment;if(f.vboIova!=0ULL)return TargetError::InvalidPayload;f.vboIova=q;have|=kHaveVboBase;}
    else if(reg==0x9804U){if(p[0]!=0x1fU||p[1]!=7U)return TargetError::InvalidPayload;}
    else if(reg==0xa81cU||reg==0xa983U){if(q==0ULL||(q&127ULL)!=0ULL)return TargetError::BadAlignment;if(reg==0xa81cU){if(f.vsIova!=0ULL)return TargetError::InvalidPayload;f.vsIova=q;have|=1U;}else{if(f.fsIova!=0ULL)return TargetError::InvalidPayload;f.fsIova=q;have|=2U;}}
    else if(reg==0x8825U){if(q==0ULL||(q&63ULL)!=0ULL)return TargetError::BadAlignment;if(f.rtIova!=0ULL)return TargetError::InvalidPayload;f.rtIova=q;have|=4U;}
    else if(reg==0xa9e0U||reg==0xa9e4U){if(q==0ULL||(q&63ULL)!=0ULL||q>(1ULL<<49))return TargetError::BadAlignment;
     if(reg==0xa9e0U){if(f.samplerStateIova!=0ULL)return TargetError::InvalidPayload;f.samplerStateIova=q;have|=kHaveSamplerBase;}
     else{if(f.texStateIova!=0ULL)return TargetError::InvalidPayload;f.texStateIova=q;have|=kHaveTexBase;}}
    else {bool zero=false,bad=false;if(reg==0x8827U)bad=true;
     if(!bad){if(reg>=0x8828U&&reg<=0x885fU&&((reg-0x8820U)%8U)==5U)zero=true;if(reg>=0x8903U&&reg<=0x8918U&&((reg-0x8903U)%3U)==0U)zero=true;}
     if(!zero)return TargetError::InvalidPayload;if(p[0]!=0U||p[1]!=0U)return TargetError::InvalidPayload;}
   } else if(cnt!=1U)return TargetError::InvalidPayload;
   if(cnt==1U){const uint32_t val=p[0];uint32_t expected=0U;
    // NM6 dynamic VFD/VBO/blend state. Raw fields are checked exactly; no emitter call.
    if(reg==0xa000U){if(val!=kQuadVfdCntl0Word)return TargetError::InvalidPayload;f.vfdCntl0=val;have|=kHaveVfd0;}
    else if(reg==0xa001U){if(val!=kQuadVfdCntl1Word)return TargetError::InvalidPayload;f.vfdCntl1=val;}
    else if(reg==0xa002U){if(val!=kQuadVfdCntl2Word)return TargetError::InvalidPayload;f.vfdCntl2=val;}
    else if(reg==0xa003U){if(val!=kQuadVfdCntl3Word)return TargetError::InvalidPayload;f.vfdCntl3=val;}
    else if(reg==0xa004U){if(val!=kQuadVfdCntl4Word)return TargetError::InvalidPayload;f.vfdCntl4=val;}
    else if(reg==0xa005U){if(val!=kQuadVfdCntl5Word)return TargetError::InvalidPayload;f.vfdCntl5=val;}
    else if(reg==0xa006U){if(val!=kQuadVfdCntl6Word)return TargetError::InvalidPayload;f.vfdCntl6=val;}
    else if(reg==0xa012U){if(val==0U)return TargetError::InvalidPayload;f.vboSize=val;have|=kHaveVboSize;}
    else if(reg==0xa013U){if(val!=kQuadVertexStride)return TargetError::InvalidPayload;f.vboStride=val;have|=kHaveVboStride;}
    else if(reg==0xa090U){if(val!=kQuadVfdFetch0Word)return TargetError::InvalidPayload;f.vfdFetch0=val;}
    else if(reg==0xa091U){if(val!=kQuadVfdStepRatePerVertex)return TargetError::InvalidPayload;f.vfdStepRate0=val;}
    else if(reg==0xa092U){if(val!=kQuadVfdFetch1Word)return TargetError::InvalidPayload;f.vfdFetch1=val;}
    else if(reg==0xa093U){if(val!=kQuadVfdStepRatePerVertex)return TargetError::InvalidPayload;f.vfdStepRate1=val;}
    else if(reg==0xa0d2U){if(val!=0U)return TargetError::InvalidPayload;}
    else if(reg==0xa0d0U){if(val!=kQuadVfdDest0Word)return TargetError::InvalidPayload;f.vfdDest0=val;have|=kHaveDest0;}
    else if(reg==0xa0d1U){if(val!=kQuadVfdDest1Word)return TargetError::InvalidPayload;f.vfdDest1=val;have|=kHaveDest1;}
    else if(reg==0xa989U){if(val!=0x100U&&val!=0x101U)return TargetError::InvalidPayload;f.spBlendCntl=val;have|=kHaveSpBlend;}
    else if(reg==0x8865U){if(val!=0x00010100U&&val!=0x00010101U)return TargetError::InvalidPayload;f.rbBlendCntl=val;have|=kHaveRbBlend;}
    else if(reg==0x8820U){if(val!=0x780U&&val!=0x783U)return TargetError::InvalidPayload;f.mrtControl=val;have|=kHaveMrtCntl;}
    else if(reg==0x8821U){if(val!=0U&&val!=0x07010701U)return TargetError::InvalidPayload;f.mrtBlendControl=val;have|=kHaveMrtBlend;}
    else if(reg==0xa800U||reg==0xa980U){
     if(reg==0xa800U){const uint32_t allowed=0x7eU|0x1f80U|(0x7fU<<13)|0x100000U;if((val&~allowed)!=0U||(val&(1U<<13))!=0U||(val&0x1f80U)==0U)return TargetError::InvalidPayload;f.vsCntl0=val;have|=256U;}
     else{const uint32_t allowed=0x7eU|0x1f80U|(0x7fU<<13)|0x100000U|0x00400000U|0x01000000U|0x04000000U|0x80000000U;if((val&~allowed)!=0U||(val&(1U<<13))!=0U||(val&(0x00400000U|0x01000000U|0x04000000U))!=(0x00400000U|0x01000000U|0x04000000U)||(val&0x1f80U)==0U)return TargetError::InvalidPayload;f.fsCntl0=val;have|=512U;}
    } else if(reg==0xb800U||reg==0xbb10U){const uint32_t slots=val&0x7fU;if((val&~0x17fU)!=0U||slots>32U)return TargetError::InvalidPayload;if(reg==0xb800U){f.vsConstSlots=slots;have|=64U;}else{f.fsConstSlots=slots;have|=128U;}}
    else if(reg==0xa823U){if(val!=0x100U)return TargetError::InvalidPayload;f.vsConfig=val;}else if(reg==0xab04U){if(val!=0x20300U)return TargetError::InvalidPayload;f.fsConfig=val;}
    else if(reg==0xa824U||reg==0xab05U){if(val==0U||val>127U)return TargetError::InvalidPayload;if(reg==0xa824U){if(f.vsInstrLen!=0U)return TargetError::InvalidPayload;f.vsInstrLen=val;have|=1024U;}else{if(f.fsInstrLen!=0U)return TargetError::InvalidPayload;f.fsInstrLen=val;have|=2048U;}}
    else if(reg==0xa98eU){if(val>62U)return TargetError::InvalidPayload;f.fsOutputRegId=val;have|=32U;}
    else if(reg==0xb980U){if(val!=3U)return TargetError::InvalidPayload;f.waveCntl=val;}
    else if(reg==0xa99eU){if(val!=0x11U)return TargetError::InvalidPayload;f.prefetchCntl=val;}
    else if(reg==0xa99fU){if((val&~0x003f0000U)!=0x23c00000U||((val>>16)&0x3fU)>62U)return TargetError::InvalidPayload;f.prefetchLoad=val;}
    else if(reg==0xa9a3U){if(val!=0U)return TargetError::InvalidPayload;f.prefetchIndex=val;have|=kHavePrefetchIndex;}
    else if(reg==0xa9a7U){if(val!=1U)return TargetError::InvalidPayload;f.textureSize=val;}
    else if(reg==0xb984U){if(val!=0xfcfcfc00U)return TargetError::InvalidPayload;f.progId1=val;}
    else if(reg==0xa802U){if(val!=2U)return TargetError::InvalidPayload;f.vsOutputCntl=val;have|=65536U;}
    else if(reg==0xa803U||reg==0xa804U){if((val&~0xfffU)!=0U)return TargetError::InvalidPayload;const uint32_t rid=val&0xffU,cm=(val>>8)&0xfU;if(rid>62U)return TargetError::InvalidPayload;
     if(reg==0xa803U){if(cm!=3U||rid!=4U)return TargetError::InvalidPayload;f.vsOutputRegId=rid;f.vsOutputWord0=val;have|=131072U;}else{if(cm!=0xfU||rid!=0U)return TargetError::InvalidPayload;f.vsOutputWord1=val;have|=262144U;}}
    else if(reg==0xa813U){if(val!=0x200U)return TargetError::InvalidPayload;f.vsVpcDest=val;}
    else if(reg==0x9301U){if(val!=0x00ff0206U)return TargetError::InvalidPayload;f.vpcVsCntl=val;}
    else if(reg==0x9b01U){if(val!=6U)return TargetError::InvalidPayload;f.pcVsCntl=val;}
    else if(reg==0x9200U){if(val!=0U)return TargetError::InvalidPayload;f.vpcInterpWord=val;}
    else if(reg==0x9208U){if(val!=0U)return TargetError::InvalidPayload;f.vpcReplaceWord=val;}
    else if(reg==0x9212U||reg==0x9213U||reg==0x9214U||reg==0x9215U){const uint32_t ex=reg==0x9212U?0xfffffffcU:0xffffffffU;if(val!=ex)return TargetError::InvalidPayload;f.vpcLmWords[reg-0x9212U]=val;}
    else if(reg==0x9304U){if(val!=0xff01ff02U)return TargetError::InvalidPayload;f.vpcPsCntl=val;}
    else if(reg==0x8005U){if(val!=1U)return TargetError::InvalidPayload;f.grasInterpCntl=val;}
    else if(reg==0x8809U){if(val!=0x401U)return TargetError::InvalidPayload;f.rbInterpCntl=val;}
    else if(reg==0xa81bU||reg==0xa982U){if(val!=0U)return TargetError::InvalidPayload;}
    else if(gvExact(reg,expected)){if(val!=expected)return TargetError::InvalidPayload;}
    else if(reg==0x80f0U||reg==0x840aU||reg==0x8890U||reg==0x88d4U||reg==0xb4d1U||reg==0xb307U||reg==0x88d3U){if(val!=0U)return TargetError::InvalidPayload;}
    else if(reg==0x80a1U||reg==0x8800U){if(val!=0x03c00000U)return TargetError::InvalidPayload;}
    else if(reg==0x8e07U){if(val!=0x40000000U)return TargetError::InvalidPayload;}
    else if(reg==0x80f1U){const uint32_t ww=(val&0xffffU)+1U,hh=(val>>16)+1U;if(ww>1024U||hh>1024U||(ww*4U&63U)!=0U)return TargetError::InvalidPayload;f.width=ww;f.height=hh;have|=8U;}
    else if(reg==0x840bU||reg==0x80d1U||reg==0x80b1U){if(f.width==0U||val!=(((f.height-1U)<<16)|(f.width-1U)))return TargetError::InvalidPayload;}
    else if(reg==0x80d0U||reg==0x80b0U){if(val!=0U||f.width==0U)return TargetError::InvalidPayload;}
    else if(reg==0x8010U||reg==0x8011U||reg==0x8012U||reg==0x8013U||reg==0x8014U||reg==0x8015U){if(f.width==0U)return TargetError::InvalidPayload;const float sw=static_cast<float>(f.width)/2.0f,sh=static_cast<float>(f.height)/2.0f;uint32_t ex=0U;if(reg==0x8010U||reg==0x8011U)ex=gvFloatBits(sw);else if(reg==0x8012U||reg==0x8013U)ex=gvFloatBits(sh);else if(reg==0x8015U)ex=0x3f800000U;if(val!=ex)return TargetError::InvalidPayload;}
    else if(reg==0x8070U||reg==0x88c0U){if(val!=0U)return TargetError::InvalidPayload;}
    else if(reg==0x8071U||reg==0x88c1U){if(val!=0x3f800000U)return TargetError::InvalidPayload;}
    else if(reg==0x8006U){if(val!=0x0007fdffU)return TargetError::InvalidPayload;}
    else if(reg==0x8823U){if(f.width==0U||val!=(f.width*4U>>6)||val==0U)return TargetError::InvalidPayload;f.rtRowPitchWords=val;}
    else if(reg==0x8824U){if(val==0U||val>0x3ffffffU)return TargetError::InvalidPayload;f.rtArrayPitchWords=val;}
    else if(reg==0x8827U){if(val!=0U)return TargetError::InvalidPayload;}
    else if(reg==0xa0d0U||(reg>0xa0d0U&&reg<=0xa0efU)){if(val!=0U)return TargetError::InvalidPayload;}
    else{bool zero=false;for(uint32_t i=1U;i<8U;i++){const uint32_t b=0x8820U+8U*i;if(reg==b||reg==b+3U||reg==b+4U||reg==b+7U||reg==0xa996U+i||reg==0x8905U+3U*i)zero=true;}if(!zero||val!=0U)return TargetError::InvalidPayload;}
   }
   wi+=1U+t.count;++ti;continue;
  }
  if(nib!=7U)return TargetError::InvalidOpcode;const uint32_t cnt=h&0x3fffU,op=(h>>16)&0x7fU;
  if((h&0x0f000000U)!=0U||(h&(1U<<14))!=0U)return TargetError::InvalidPayload;
  if((((h>>15)&1U)!=pm4OddParityBit(cnt))||(((h>>23)&1U)!=pm4OddParityBit(op)))return TargetError::ParityMismatch;
  if(cnt>dwords-wi-1U)return TargetError::Truncated;const uint32_t*p=stream+wi+1U;
  if(op!=t.id||(t.count!=0xffffU&&cnt!=t.count)||(t.count==0xffffU&&cnt<7U))return TargetError::InvalidPayload;
  if(t.id==0x32U||t.id==0x34U){
   if(t.id==0x34U&&cnt==3U&&((p[0]>>18)&0xfU)==4U){
    if(p[0]==0x00520000U){const uint64_t q=gvQword(p+1U);if(q==0ULL||(q&63ULL)!=0ULL||q<=64ULL||q>(1ULL<<49))return TargetError::BadAlignment;if((have&kHaveTexState)!=0U)return TargetError::InvalidPayload;descLoadIova=q-64ULL;have|=kHaveTexState;}
    else if(p[0]==0x00524000U){const uint64_t q=gvQword(p+1U);if((have&kHaveTexState)==0U||q!=descLoadIova)return TargetError::InvalidPayload;}
    else return TargetError::InvalidPayload;
   } else {
    const uint32_t block=t.id==0x32U?8U:12U;
    if(cnt==3U){const uint32_t len=t.id==0x32U?f.vsInstrLen:f.fsInstrLen;if(len==0U||p[0]!=((2U<<16)|(block<<18)|(len<<22)))return TargetError::InvalidPayload;const uint64_t q=gvQword(p+1U);if(q==0ULL||(q&127ULL)!=0ULL||q!=(t.id==0x32U?f.vsIova:f.fsIova))return TargetError::InvalidPayload;}
    else{if(cnt<7U||((cnt-3U)&3U)!=0U)return TargetError::InvalidPayload;const uint32_t len=(cnt-3U)/4U;if(len==0U||len>127U||p[0]!=((1U<<14)|(block<<18)|(len<<22))||p[1]!=0U||p[2]!=0U)return TargetError::InvalidPayload;const uint32_t slots=t.id==0x32U?f.vsConstSlots:f.fsConstSlots;if(slots!=((len+3U)>>2))return TargetError::InvalidPayload;if(t.id==0x32U)have|=4096U;else have|=8192U;}
   }++f.type7Packets;
  } else {
   if(t.id==0x65U){if(cnt!=1U||p[0]!=1U)return TargetError::InvalidPayload;}
   else if(t.id==0x1dU){if(cnt!=1U||p[0]!=0U)return TargetError::InvalidPayload;}
   else if(t.id==0x46U){if(eventSlot>=7U||p[0]!=kEvents[eventSlot])return TargetError::InvalidPayload;++eventSlot;
    if(cnt==4U){const uint32_t ev=p[0];const uint64_t addr=gvQword(p+1U);if(addr==0ULL||(addr&7ULL)!=0ULL)return TargetError::BadAlignment;
     if(ev==29U||ev==28U){if(p[3]!=0U)return TargetError::InvalidPayload;if(f.ccuScratchIova==0ULL){f.ccuScratchIova=addr;have|=16384U;}else if(addr!=f.ccuScratchIova)return TargetError::InvalidPayload;}
     else if(ev==4U){if(f.fenceIova!=0ULL||addr==f.ccuScratchIova||addr==f.rtIova)return TargetError::InvalidPayload;if(f.rtArrayPitchWords==0U)return TargetError::InvalidPayload;f.fenceIova=addr;f.fenceValue=p[3];have|=32768U;}
     else return TargetError::InvalidPayload;
    }else if(cnt!=1U)return TargetError::InvalidPayload;
   }else if(t.id==0x26U){if(cnt!=0U)return TargetError::InvalidPayload;}
   else if(t.id==0x64U){if(cnt!=1U||p[0]!=1U)return TargetError::InvalidPayload;}
   else if(t.id==0x63U){if(cnt!=1U||p[0]!=0U)return TargetError::InvalidPayload;}
   else if(t.id==0x38U){if(cnt!=3U||f.drawPackets!=0U||p[1]!=1U)return TargetError::InvalidPayload;bool strip=false;if(p[0]==0x86U)strip=true;else if(p[0]!=0x84U)return TargetError::InvalidPayload;if(strip){if(p[2]<4U||(p[2]&1U)!=0U)return TargetError::InvalidPayload;f.primitive=QuadPrimitive::TriangleStrip;}else{if(p[2]<6U||p[2]%3U!=0U)return TargetError::InvalidPayload;f.primitive=QuadPrimitive::TriangleList;}f.drawWord0=p[0];f.vertexCount=p[2];++f.drawPackets;}
   else return TargetError::InvalidPayload;++f.type7Packets;
  }
  wi+=1U+cnt;++ti;
 }
 if(ti!=kQtVerifyTokenCount)return TargetError::Truncated;if(eventSlot!=7U)return TargetError::InvalidPayload;
 if((have&0x7fe00000U)!=0x7fe00000U||(have&0x1fcfefU)!=0x1fcfefU)return TargetError::InvalidPayload;if(descLoadIova!=f.texStateIova)return TargetError::InvalidPayload;
 if(f.drawPackets!=1U||f.type7Packets<9U||f.fenceIova==0ULL||f.ccuScratchIova==0ULL)return TargetError::InvalidPayload;
 if(f.rtFormat==PixelFormat::Bgra8Unorm&&(!f.rbMrtExplicit||f.rbMrtBufInfo!=kRbMrtBufInfoBgra8))return TargetError::InvalidPayload;
 if(f.vsInstrLen==0U||f.vsInstrLen>127U||f.fsInstrLen==0U||f.fsInstrLen>127U||f.vsConstSlots>32U||f.fsConstSlots>32U)return TargetError::InvalidPayload;
 if(f.vsOutputRegId>62U||f.fsOutputRegId>62U)return TargetError::InvalidPayload;
 if((have&4096U)!=0U&&f.vsConstSlots==0U)return TargetError::InvalidPayload;if(f.vsConstSlots!=0U&&(have&4096U)==0U)return TargetError::InvalidPayload;
 if((have&8192U)!=0U&&f.fsConstSlots==0U)return TargetError::InvalidPayload;if(f.fsConstSlots!=0U&&(have&8192U)==0U)return TargetError::InvalidPayload;
 const uint32_t rid0=f.vsOutputWord0&0xffU,rid1=f.vsOutputWord1&0xffU;if(rid0==rid1||f.vsOutputCntl!=2U)return TargetError::InvalidPayload;if(((f.prefetchLoad>>16)&0x3fU)!=f.fsOutputRegId)return TargetError::InvalidPayload;
 if(f.vpcVsCntl!=0x00ff0206U||f.pcVsCntl!=6U||f.vsVpcDest!=0x200U||f.waveCntl!=3U||(f.fsCntl0&0x100000U)==0U)return TargetError::InvalidPayload;
 if(f.vboSize==0U||uint64_t(f.vboSize)<uint64_t(f.vertexCount)*uint64_t(kQuadVertexStride))return TargetError::InvalidPayload;
 if(f.vboIova>(1ULL<<49)-uint64_t(f.vboSize))return TargetError::RangeOverflow;
 const bool opaque=f.spBlendCntl==0x100U&&f.rbBlendCntl==0x00010100U&&f.mrtControl==0x780U&&f.mrtBlendControl==0U;
 const bool srcover=f.spBlendCntl==0x101U&&f.rbBlendCntl==0x00010101U&&f.mrtControl==0x783U&&f.mrtBlendControl==0x07010701U;
 if(!opaque&&!srcover)return TargetError::InvalidPayload;f.blend=srcover?QuadBlendMode::PremultipliedSrcOver:QuadBlendMode::Opaque;
 if(f.samplerStateIova!=f.texStateIova+64ULL||(f.texStateIova&63ULL)!=0ULL||f.texStateIova>(1ULL<<49)-80ULL)return TargetError::RangeOverflow;
 if(textureState[0]==kTextureConst0Rgba8)f.texturePixelFormat=PixelFormat::Rgba8Unorm;
 else if(textureState[0]==kTextureConst0Bgra8)f.texturePixelFormat=PixelFormat::Bgra8Unorm;
 else return TargetError::InvalidPayload;
 if((textureState[1]>>29)!=0U)return TargetError::InvalidPayload;
 const uint32_t tw=textureState[1]&0x7fffU,th=(textureState[1]>>15)&0x3fffU;if(tw==0U||th==0U)return TargetError::InvalidPayload;
 if((textureState[2]>>29)!=1U||(textureState[2]&0x7fU)!=0U)return TargetError::InvalidPayload;const uint32_t tp=(textureState[2]>>7)&0x3fffffU;
 if(tp==0U||tp>0x3fff00U||(tp&255U)!=0U||tp<tw*4U)return TargetError::InvalidPayload;
 const uint64_t rows=(uint64_t(th)+3U)&~3ULL;const uint64_t expArray=(uint64_t(tp)*rows+4095ULL)>>12U;if(expArray>0x7fffffULL||textureState[3]!=uint32_t(expArray)||(textureState[3]>>23)!=0U)return TargetError::InvalidPayload;
 if((textureState[5]>>17)!=1U)return TargetError::InvalidPayload;const uint64_t tiov=uint64_t(textureState[4])|(uint64_t(textureState[5]&0x1ffffU)<<32);
 if(tiov==0ULL||(tiov&63ULL)!=0ULL||tiov>0x1ffffffffffc0ULL)return TargetError::InvalidPayload;
 for(uint32_t i=6U;i<16U;i++)if(textureState[i]!=0U)return TargetError::InvalidPayload;
 if((textureState[16]!=0x920U&&textureState[16]!=0x92aU)||textureState[17]!=0x000fff00U||textureState[18]!=0U||textureState[19]!=0U)return TargetError::InvalidPayload;
 const uint64_t rowBytes=uint64_t(f.width)*4ULL,rtBytes=rowBytes*f.height;if(uint64_t(f.rtArrayPitchWords)*64ULL<rtBytes)return TargetError::RangeOverflow;
 const uint64_t vsBytes=uint64_t(f.vsInstrLen)*128ULL,fsBytes=uint64_t(f.fsInstrLen)*128ULL,texBytes=uint64_t(tp)*rows;
 if(tiov>(1ULL<<49)-texBytes)return TargetError::RangeOverflow;
 const uint64_t base[8]={f.vsIova,f.fsIova,f.rtIova,f.fenceIova,f.ccuScratchIova,f.texStateIova,tiov,f.vboIova};const uint64_t len[8]={vsBytes,fsBytes,rtBytes,8ULL,8ULL,80ULL,texBytes,uint64_t(f.vboSize)};
 for(int i=0;i<8;i++){if(base[i]==0ULL||base[i]>(1ULL<<49)||len[i]>(1ULL<<49)-base[i])return TargetError::RangeOverflow;for(int j=0;j<i;j++)if(texturedOverlap(base[i],len[i],base[j],len[j]))return TargetError::InvalidPayload;}
 if((f.vsIova&127ULL)!=0ULL||(f.fsIova&127ULL)!=0ULL||(f.rtIova&63ULL)!=0ULL||(f.fenceIova&7ULL)!=0ULL||(f.ccuScratchIova&7ULL)!=0ULL||(f.texStateIova&63ULL)!=0ULL||(tiov&63ULL)!=0ULL||(f.vboIova&63ULL)!=0ULL||f.vsIova==f.fsIova)return TargetError::BadAlignment;
 f.dwords=dwords;f.textureFormat=textureState[0];f.textureWidth=tw;f.textureHeight=th;f.texturePitchBytes=tp;f.textureArrayPitch=textureState[3];f.textureWord5=textureState[5];f.samplerWord0=textureState[16];f.samplerWord1=textureState[17];f.textureIova=tiov;
 f.streamFnv1a64=graphicsFnv1a64(stream,dwords);f.texStateFnv1a64=graphicsFnv1a64(textureState,kVaryingTextureStateDwords);if(out!=nullptr)*out=f;return TargetError::Ok;
}
// end independent NM6 verifier
} // namespace gaokun::a690::metal
#endif
