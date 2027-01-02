// SPDX-License-Identifier: BSD-2-Clause-Patent
// For the isolated bundle, use our own compiler in the application process.
// The system's Metal compiler service only knows installed GPU bundles.
#import "Compiler.h"
#import "Pipeline.h"

@protocol GKFunctionData
- (NSData *)bitcodeData;
@end

extern "C" {
void *MTLCompilerCreate(const void *,size_t);
int MTLCompilerBuildRequestWithSerializedBitcode(void *,const void *,size_t,uint32_t,const void *,size_t,
                                                const void **,size_t *,const void **,size_t *,const void **,size_t *,const char **);
void MTLCompilerDelete(void *);
}
namespace {
AdrenoFunctionVariant *variant(id<MTLFunction> fn,const shader::CompileKey &key,NSString **failure) {
    NSData *data=nil;
    if ([fn respondsToSelector:@selector(bitcodeData)]) data=[(id<GKFunctionData>)fn bitcodeData];
    if (![data isKindOfClass:NSData.class] || data.length<4 || data.length>256u*1024*1024) {
        *failure=@"The Metal function has no serialized AIR";return nil;
    }
    uint32_t chip=shader::chipID;
    void *compiler=MTLCompilerCreate(&chip,sizeof chip);
    if (!compiler){*failure=@"Cannot initialize the A690 compiler";return nil;}
    const void *bytes=nullptr,*statistics=nullptr,*times=nullptr;
    size_t size=0,ns=0,nt=0;
    const char *msg=nullptr;
    int rc=MTLCompilerBuildRequestWithSerializedBitcode(compiler,&key,sizeof key,0,data.bytes,data.length,&bytes,&size,
                                                       &statistics,&ns,&times,&nt,&msg);
    dispatch_data_t binary=nil;
    if(rc==0 && bytes && size>=sizeof(shader::CompiledStage)){
        binary=dispatch_data_create(bytes,size,nil,DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    } else {
        *failure=msg?[NSString stringWithUTF8String:msg]:@"A690 compiler returned no binary";
    }
    MTLCompilerDelete(compiler);
    if(!binary)return nil;
    return [[AdrenoFunctionVariant alloc] initWithCompilerOutput:binary];
}
void problem(NSString *reason,NSError **out) {
    if(out)*out=[NSError errorWithDomain:@"Gaokun3.TurnipMetal" code:1 userInfo:@{NSLocalizedDescriptionKey:reason?:@"Pipeline failure"}];
}
}
@implementation AdrenoDevice (LocalCompiler)
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function error:(NSError **)error {
    MTLComputePipelineDescriptor *d=[MTLComputePipelineDescriptor new];
    d.computeFunction=function;
    NSString *reason=nil;
    auto v=variant(function,compileKey(d),&reason);
    auto result=v?[[AdrenoComputePipeline alloc] initWithDevice:self descriptor:d kernel:v error:&reason]:nil;
    if (!result)problem(reason,error);
    return result;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)error {
    NSString *reason=nil;
    auto f=d.fragmentFunction?variant(d.fragmentFunction,fragmentKey(d),&reason):nil;
    auto v=(!d.fragmentFunction || f)?variant(d.vertexFunction,vertexKey(d,f),&reason):nil;
    auto result=v?[[AdrenoRenderPipeline alloc] initWithDevice:self descriptor:d object:nil vertex:v fragment:f error:&reason]:nil;
    if (!result)problem(reason,error);
    return result;
}
@end
