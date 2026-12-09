#include "client.h"
#include <limits.h>
#include <string.h>
_Static_assert(sizeof(struct sgpu_graphics_wire_submit)==3984,"graphics submit wire ABI must remain pointer-free v1");
static bool live(const struct sgfx_client *c)
{return c && c->initialized && !c->failed && !c->closed;}
static bool failed(struct sgfx_client *c) {c->failed=true;return false;}
static inline uint32_t ht_hash(uint32_t handle)
{return (handle*2654435761u)>>21;}
static void ht_insert(struct sgfx_client *c,uint32_t handle,unsigned slot)
{
    uint32_t idx=ht_hash(handle)&SGFX_BO_HT_MASK;
    while(c->bo_ht[idx])idx=(idx+1u)&SGFX_BO_HT_MASK;
    c->bo_ht[idx]=(uint16_t)(slot+1u);
}
static void ht_remove(struct sgfx_client *c,uint32_t handle)
{
    uint32_t idx=ht_hash(handle)&SGFX_BO_HT_MASK;
    while(c->bo_ht[idx]) {
        uint16_t ent=c->bo_ht[idx];
        if(c->bo[ent-1u].handle==handle) {
            uint32_t hole=idx,cur=(hole+1u)&SGFX_BO_HT_MASK;
            while(c->bo_ht[cur]) {
                uint16_t cent=c->bo_ht[cur];
                uint32_t home=ht_hash(c->bo[cent-1u].handle)&SGFX_BO_HT_MASK;
                if(((hole-home)&SGFX_BO_HT_MASK)<((cur-home)&SGFX_BO_HT_MASK)) {
                    c->bo_ht[hole]=cent;hole=cur;
                }
                cur=(cur+1u)&SGFX_BO_HT_MASK;
            }
            c->bo_ht[hole]=0;return;
        }
        idx=(idx+1u)&SGFX_BO_HT_MASK;
    }
}
struct sgfx_bo *sgfx_lookup(struct sgfx_client *c,uint32_t handle)
{
    if(!c || !handle)return NULL;
    uint32_t idx=ht_hash(handle)&SGFX_BO_HT_MASK;
    for(;;) {
        uint16_t ent=c->bo_ht[idx];
        if(!ent)return NULL;
        struct sgfx_bo *b=&c->bo[ent-1u];
        if(b->handle==handle)return b;
        idx=(idx+1u)&SGFX_BO_HT_MASK;
    }
}
static struct sgfx_bo *lookup(struct sgfx_client *c,uint32_t handle)
{return sgfx_lookup(c,handle);}
static bool call(struct sgfx_client *c,uint32_t selector,const uint64_t *in,uint32_t ni,
    uint64_t *out,uint32_t no,const void *wire,size_t bytes)
{return c->transport.call(c->transport.context,selector,in,ni,out,no,wire,bytes) || failed(c);}
bool sgfx_init(struct sgfx_client *c,const struct sgfx_transport *transport)
{
    if(!c || !transport || !transport->call || !transport->map || !transport->unmap || !transport->close ||
        c->initialized || c->closed || c->failed)return false;
    c->transport=*transport;
    memset(c->bo_ht,0,sizeof(c->bo_ht));
    c->submit_gen=c->cmd_gen=c->msm_gen=0;
    if(!call(c,SG_GFX_INFO,NULL,0,c->info,10,NULL,0))return false;
    if(c->info[0]!=SGPU_GRAPHICS_UAPI_VERSION || c->info[1]!=4096 || !c->info[2] || !c->info[3] ||
        !c->info[4] || c->info[4]>UINT32_MAX || c->info[5]<3*4096 || c->info[5]>UINT32_MAX-c->info[4] ||
        !c->info[6] || c->info[6]>c->info[5]-2*4096 || !c->info[7] || c->info[7]>c->info[6])return failed(c);
    c->initialized=true;return true;
}
static bool valid_bo_reply(const struct sgfx_client *c,uint32_t expected_bytes,
    uint64_t page,uint64_t rounded,const uint64_t output[4])
{
    if(!output[0] || output[0]>UINT32_MAX || output[3]!=output[0] ||
        !output[2] || (expected_bytes && output[2]!=expected_bytes) ||
        output[2]>c->info[6] || output[1]<c->info[4]+page ||
        output[1]>c->info[4]+c->info[5]-rounded-page || (output[1]&(page-1)))
        return false;
    for(unsigned i=0;i<SGFX_CLIENT_BOS;i++)if(c->bo[i].handle) {
        uint64_t old=c->bo[i].gpu_va,span=((uint64_t)c->bo[i].bytes+page-1)&~(page-1);
        if(output[1]<old+span+page && old<output[1]+rounded+page)return false;
    }
    return true;
}
struct sgfx_bo *sgfx_new(struct sgfx_client *c,uint32_t bytes,uint32_t flags)
{
    if(!live(c) || !bytes || bytes>c->info[6] || (flags!=SGFX_READ && flags!=SGFX_WRITE) ||
        c->submitted!=c->completed)return NULL;
    unsigned slot=0;while(slot<SGFX_CLIENT_BOS && c->bo[slot].handle)slot++;
    if(slot==SGFX_CLIENT_BOS)return NULL;
    uint64_t input[2]={bytes,flags},output[4]={};
    if(!c->transport.call(c->transport.context,SG_GFX_NEW,input,2,output,4,NULL,0))return NULL;
    uint64_t page=c->info[1],rounded=((uint64_t)bytes+page-1)&~(page-1);
    if(lookup(c,(uint32_t)output[0]) || !valid_bo_reply(c,bytes,page,rounded,output)) {failed(c);return NULL;}
    /* Preserve the kernel lease before a failed/malformed mapping response. */
    struct sgfx_bo *bo=&c->bo[slot];
    *bo=(struct sgfx_bo){.handle=(uint32_t)output[0],.gpu_va=(uint32_t)output[1],.bytes=bytes,.flags=flags,.cpu=NULL,.cpu_dirty=true};
    ht_insert(c,bo->handle,slot);
    uint64_t length=0;
    if(!c->transport.map(c->transport.context,bo->handle,&bo->cpu,&length) || !bo->cpu ||
        ((uintptr_t)bo->cpu&(page-1)) || length!=rounded || (uintptr_t)bo->cpu>UINTPTR_MAX-rounded) {
        failed(c);return NULL;
    }
    return bo;
}
struct sgfx_bo *sgfx_import_iosurface(struct sgfx_client *c,uint32_t surface_id,uint32_t flags)
{
    if(!live(c) || !surface_id || (flags!=SGFX_READ && flags!=SGFX_WRITE))return NULL;
    for(unsigned i=0;i<SGFX_CLIENT_BOS;i++) {
        struct sgfx_bo *b=&c->bo[i];
        if(b->handle && b->imported && b->ext_id==surface_id)
            return b->flags==flags?b:NULL;
    }
    if(c->submitted!=c->completed && !sgfx_wait(c,c->submitted))return NULL;
    unsigned slot=0;while(slot<SGFX_CLIENT_BOS && c->bo[slot].handle)slot++;
    if(slot==SGFX_CLIENT_BOS)return NULL;
    uint64_t input[2]={surface_id,flags},output[4]={};
    if(!c->transport.call(c->transport.context,SG_GFX_IMPORT_SURFACE,input,2,output,4,NULL,0))return NULL;
    uint64_t page=c->info[1];
    if(!output[0] || output[0]>UINT32_MAX || output[2]>UINT32_MAX || !output[2] || output[2]>c->info[6]) {
        failed(c);return NULL;
    }
    struct sgfx_bo *existing=lookup(c,(uint32_t)output[0]);
    if(existing) {
        if(existing->imported && existing->ext_id==surface_id && existing->flags==flags)return existing;
        failed(c);return NULL;
    }
    uint64_t rounded=((uint64_t)output[2]+page-1)&~(page-1);
    if(!valid_bo_reply(c,0,page,rounded,output)) {failed(c);return NULL;}
    struct sgfx_bo *bo=&c->bo[slot];
    *bo=(struct sgfx_bo){.handle=(uint32_t)output[0],.gpu_va=(uint32_t)output[1],
        .bytes=(uint32_t)output[2],.flags=flags,.cpu=NULL,.cpu_dirty=false,.imported=true,.ext_id=surface_id};
    ht_insert(c,bo->handle,slot);
    return bo;
}
bool sgfx_set_surface_fence(struct sgfx_client *c,uint32_t surface_id,uint32_t seq)
{
    if(!live(c) || !surface_id)return false;
    uint64_t input[2]={surface_id,seq};
    return c->transport.call(c->transport.context,SG_GFX_SURFACE_FENCE,input,2,NULL,0,NULL,0);
}
bool sgfx_wait(struct sgfx_client *c,uint32_t sequence)
{
    if(!live(c) || !sequence || sequence>c->submitted)return false;
    if(sequence<=c->completed)return true;
    uint64_t input=sequence;
    if(!call(c,SG_GFX_WAIT,&input,1,NULL,0,NULL,0))return false;
    c->completed=sequence;return true;
}
bool sgfx_cpu_prep(struct sgfx_client *c,uint32_t handle)
{
    if(!live(c) || !lookup(c,handle))return false;
    if(c->submitted!=c->completed && !sgfx_wait(c,c->submitted))return false;
    uint64_t input=handle;return call(c,SG_GFX_CPU_PREP,&input,1,NULL,0,NULL,0);
}
void sgfx_mark_dirty(struct sgfx_client *c,uint32_t handle)
{
    if(!live(c))return;
    struct sgfx_bo *bo=lookup(c,handle&~SGPU_GRAPHICS_HANDLE_SKIP_CLEAN);
    if(bo)bo->cpu_dirty=true;
}
bool sgfx_free(struct sgfx_client *c,uint32_t handle)
{
    if(!live(c))return false;
    struct sgfx_bo *bo=lookup(c,handle);
    if(!bo || (c->submitted!=c->completed && !sgfx_wait(c,c->submitted)))return false;
    uint64_t input=handle;
    if(!call(c,SG_GFX_FREE,&input,1,NULL,0,NULL,0))return false;
    if(bo->cpu)c->transport.unmap(c->transport.context,handle,bo->cpu);
    ht_remove(c,handle);
    memset(bo,0,sizeof(*bo));return true;
}
uint32_t sgfx_submit(struct sgfx_client *c,const struct sgpu_graphics_wire_ib *ibs,uint32_t ni,
    const uint32_t *handles,uint32_t nb)
{
    if(!live(c) || !ibs || !handles || !ni || ni>SGPU_GRAPHICS_UAPI_IBS || !nb ||
        nb>SGPU_GRAPHICS_UAPI_HANDLES || c->submitted==UINT32_MAX || c->submitted!=c->completed)return 0;
    if(++c->submit_gen==0u) {
        for(unsigned i=0;i<SGFX_CLIENT_BOS;i++)c->bo[i].submit_seen=0;
        c->submit_gen=1u;
    }
    uint32_t gen=c->submit_gen;
    struct sgfx_bo *resolved[SGPU_GRAPHICS_UAPI_HANDLES];
    for(unsigned i=0;i<nb;i++) {
        uint32_t hi=handles[i]&~SGPU_GRAPHICS_HANDLE_SKIP_CLEAN;
        struct sgfx_bo *bo=lookup(c,hi);
        if(!bo || bo->submit_seen==gen)return 0;
        bo->submit_seen=gen;
        resolved[i]=bo;
    }
    for(unsigned i=0;i<ni;i++) {
        struct sgfx_bo *bo=lookup(c,ibs[i].handle);
        if(!bo || bo->submit_seen!=gen || bo->bytes>c->info[7] || !ibs[i].bytes || ((ibs[i].offset|ibs[i].bytes)&3) ||
            ibs[i].offset>bo->bytes || ibs[i].bytes>bo->bytes-ibs[i].offset)return 0;
    }
    struct sgpu_graphics_wire_submit wire;
    wire.version=SGPU_GRAPHICS_UAPI_VERSION;wire.ibs=ni;wire.handles=nb;wire.reserved=0;
    memcpy(wire.ib,ibs,ni*sizeof(*ibs));
    if(ni<SGPU_GRAPHICS_UAPI_IBS)memset(&wire.ib[ni],0,(SGPU_GRAPHICS_UAPI_IBS-ni)*sizeof(*ibs));
    memcpy(wire.handle,handles,nb*sizeof(*handles));
    if(nb<SGPU_GRAPHICS_UAPI_HANDLES)memset(&wire.handle[nb],0,(SGPU_GRAPHICS_UAPI_HANDLES-nb)*sizeof(*handles));
    uint64_t output=0;
    if(!c->transport.call(c->transport.context,SG_GFX_SUBMIT,NULL,0,&output,1,&wire,sizeof(wire)))return 0;
    if(output!=c->submitted+1ull) {failed(c);return 0;}
    c->submitted=(uint32_t)output;
    for(unsigned i=0;i<nb;i++) {resolved[i]->cpu_dirty=false;resolved[i]->last_submit_seq=c->submitted;}
    return c->submitted;
}
void sgfx_close(struct sgfx_client *c)
{
    if(!c || c->closed || !c->transport.close)return;
    /* Closing userspace aliases cannot free a potentially live GPU allocation.
     * The kernel's close contract independently waits or quarantines backing. */
    if(c->cmd_free && c->cmd_state) {c->cmd_free(c->cmd_state);c->cmd_state=NULL;c->cmd_free=NULL;}
    for(unsigned i=0;i<SGFX_CLIENT_BOS;i++)if(c->bo[i].cpu)
        c->transport.unmap(c->transport.context,c->bo[i].handle,c->bo[i].cpu);
    memset(c->bo_ht,0,sizeof(c->bo_ht));
    memset(c->mirror_pool,0,sizeof(c->mirror_pool));
    c->transport.close(c->transport.context);c->closed=true;
}
